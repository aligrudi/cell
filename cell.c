/*
 * CELL - A SMALL LINUX SANDBOX
 *
 * Copyright (C) 2022-2026 Ali Gholami Rudi <ali at rudi dot ir>
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <signal.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/loop.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>

#define NMNT		128
#define NDEV		128
#define NENV		128

#define LEN(a)		(sizeof(a) / sizeof((a)[0]))

static char *cenv[NENV] = {
	"PATH=/foe/bin:/opt/bin:/bin:/sbin:/usr/bin:/usr/sbin",
	"TERM=linux",
	"EDITOR=vi",
	"USER=foe",
	"HOME=/foe",
	"PS1=> ",
};

int pivot_root(const char *new_root, const char *put_old);

static void die_nosys(char *msg)
{
	fprintf(stderr, "cell: %s\n", msg);
	exit(1);
}

static void die(char *fmt, ...)
{
	fprintf(stderr, "cell: ");
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, " (%s)\n", strerror(errno));
	exit(1);
}

static int csplit(char **dst, int sz, char *s, int c)
{
	int n = 0;
	dst[n++] = s;
	while (n < sz && (s = strchr(s, c)) != NULL) {
		*s++ = '\0';
		dst[n++] = s;
	}
	while (n < sz)
		dst[n++] = NULL;
	return n;
}

static int dupnod(char *src, int mod)
{
	DIR *dir = opendir(src);
	struct stat st;
	if (dir) {
		struct dirent *dp;
		char path[256];
		mkdir(src + 1, 0755);
		while ((dp = readdir(dir)) != NULL) {
			snprintf(path, sizeof(path), "%s/%s", src, dp->d_name);
			if (dp->d_name[0] != '.')
				dupnod(path, mod);
		}
		closedir(dir);
		return 0;
	}
	if (stat(src, &st) != 0 || !S_ISCHR(st.st_mode))
		return 1;
	if (mknod(src + 1, S_IFCHR | mod, st.st_rdev))
		return 1;
	return 0;
}

static int writefile(char *dir, char *ent, char *dat)
{
	char path[256];
	int fd;
	long res;
	snprintf(path, sizeof(path), "%s/%s", dir, ent);
	if ((fd = open(path, O_WRONLY)) < 0)
		return 1;
	res = write(fd, dat, strlen(dat));
	close(fd);
	return res != strlen(dat);
}

static int cgroup_limit(char *dir, int pid, char **opts)
{
	char ctl[256], grp[256], key[256], dat[32];
	char *ctls[] = {"memory", "cpu", "pids", "io", "cpuset"};
	int mark[LEN(ctls)] = {0};
	char *val;
	int i, j;
	for (i = 0; opts[i] != NULL; i++) {
		for (j = 0; j < LEN(ctls); j++)
			if (strncmp(ctls[j], opts[i], strlen(ctls[j])) == 0)
				if (opts[i][strlen(ctls[j])] == '.')
					mark[j] = 1;
	}
	ctl[0] = '\0';
	for (i = 0; i < LEN(ctls); i++) {
		if (mark[i]) {
			strcat(ctl, " +");
			strcat(ctl, ctls[i]);
		}
	}
	snprintf(grp, sizeof(grp), "%s", dir);
	if (writefile(dirname(grp), "cgroup.subtree_control", ctl))
		return 1;
	snprintf(dat, sizeof(dat), "%d", pid);
	if (mkdir(dir, 0755) < 0 && errno != EEXIST)
		return 1;
	if (writefile(dir, "cgroup.procs", dat))
		return 1;
	for (i = 0; opts[i] != NULL; i++) {
		snprintf(key, sizeof(key), "%s", opts[i]);
		if ((val = strchr(key, '='))) {
			val[0] = '\0';
			if (writefile(dir, key, val + 1))
				return 1;
		}
	}
	return 0;
}

static int env_set(char *envs[], int env_n, char *val)
{
	char *eq = strchr(val, '=');
	int i;
	if (!eq)
		return 1;
	for (i = 0; i + 1 < env_n; i++)
		if (!envs[i] || !strncmp(envs[i], val, eq - val + 1))
			break;
	if (i + 1 < env_n)
		envs[i] = val;
	return i + 1 >= env_n;
}

static int ns_flag[256] = {
	['c'] = CLONE_NEWCGROUP,
	['i'] = CLONE_NEWIPC,
	['m'] = CLONE_NEWNS,
	['n'] = CLONE_NEWNET,
	['p'] = CLONE_NEWPID,
	['t'] = CLONE_NEWTIME,
	['U'] = CLONE_NEWUSER,
	['u'] = CLONE_NEWUTS,
};
static char *ns_name[256] = {
	['c'] = "cgroup",
	['i'] = "ipc",
	['m'] = "mnt",
	['n'] = "net",
	['p'] = "pid",
	['t'] = "time",
	['U'] = "user",
	['u'] = "uts",
};

static int mount_flags(char *flags_s)
{
	unsigned long flags = MS_RDONLY | MS_NOSUID | MS_NOEXEC | MS_NODEV | MS_NOATIME;
	int i;
	for (i = 0; flags_s[i]; i++) {
		switch (flags_s[i]) {
		case 's':
			flags &= ~MS_NOSUID;
			break;
		case 'd':
			flags &= ~MS_NODEV;
			break;
		case 'x':
			flags &= ~MS_NOEXEC;
			break;
		case 'a':
			flags &= ~MS_NOATIME;
			break;
		case 'w':
			flags &= ~MS_RDONLY;
			break;
		case 'r':
			flags |= MS_RELATIME;
			break;
		case 'h':
			flags |= MS_SYNCHRONOUS;
			break;
		case 'b':
			flags |= MS_BIND;
			break;
		}
	}
	return flags;
}

static void mount_loop(char *src, char *dst, char *fs, unsigned long flags, char *opts)
{
	char loop[32];
	int cfd, lfd, fd;
	int loopidx;
	struct loop_info info = {0};
	info.lo_flags = LO_FLAGS_AUTOCLEAR;
	if ((cfd = open("/dev/loop-control", O_RDWR)) < 0)
		die("failed to open /dev/loop-control");
	if ((loopidx = ioctl(cfd, LOOP_CTL_GET_FREE)) < 0)
		die("failed to find a free loopback index");
	close(cfd);
	if ((fd = open(src, (flags & MS_RDONLY) ? O_RDWR : O_RDONLY)) < 0)
		die("failed to open %s", src);
	snprintf(loop, sizeof(loop), "/dev/loop%d", loopidx);
	if ((lfd = open(loop, (flags & MS_RDONLY) ? O_RDWR : O_RDONLY)) < 0)
		die("failed to open %s", loop);
	if ((ioctl(lfd, LOOP_SET_FD, fd)) < 0)
		die("failed to set up loop device");
	if (ioctl(lfd, LOOP_SET_STATUS, &info) < 0)
		die("failed to set loop autoclear flag");
	if (mount(loop, dst, fs, flags, opts) < 0)
		die("failed to mount %s", src);
	close(lfd);
	close(fd);
}

static void mount_full(char *src, char *dst, char *type, char *flags_s, char *opts)
{
	unsigned long flags = mount_flags(flags_s ? flags_s : "") | (type ? 0 : MS_BIND);
	int o_loop = flags_s && !!strchr(flags_s, 'L');
	int o_make = flags_s && !!strchr(flags_s, 'M');
	int o_file = flags_s && !!strchr(flags_s, 'F');
	int o_ignore = flags_s && !!strchr(flags_s, 'I');
	if (o_make) {
		char dir[1024];
		int i;
		for (i = 0; i < sizeof(dir) - 1 && dst[i]; i++) {
			if (i > 1 && dst[i] == '/')
				mkdir(dir, 0755);
			dir[i] = dst[i];
			dir[i + 1] = '\0';
		}
		if (o_file)
			close(open(dst, O_WRONLY | O_CREAT, 0755));
		else
			mkdir(dst, 0755);
	}
	if (o_loop) {
		mount_loop(src, dst, type, flags, opts);
	} else if (mount(src, dst, type ? type : "", flags, opts) < 0 && !o_ignore) {
		die("failed to mount %s", dst);
	}
}

static int mount_find(char *mnt[][5], int mnt_n, char *dst)
{
	int i;
	for (i = 0; i < mnt_n; i++)
		if (mnt[i][1] && !strcmp(dst, mnt[i][1]))
			return i;
	return -1;
}

static void mount_new(char *mnt[5], char *src, char *dst, char *type, char *flags, char *opts)
{
	mnt[0] = src;
	mnt[1] = dst;
	mnt[2] = type;
	mnt[3] = flags;
	mnt[4] = opts;
}

static int cell_pid;

static void sigredirect(int n)
{
	if (cell_pid > 0)
		kill(cell_pid, n);
}

int main(int argc, char *argv[])
{
	char *init_base[4] = {"/bin/sh"};
	char *base[4] = {NULL};
	char **init = init_base;
	char *mnt[NMNT][5];
	char *devcp[NMNT];
	char *netns = NULL;
	int mnt_n = 0;
	int devcp_n = 0;
	char *rlim[8];
	char *cgrp[32];
	int rlim_n = 0;
	int audio = 0, vgafb = 0, kvm = 0, video = 0;
	char *mkproc = "subset=pid";
	char *hostname = "localhost";
	char *cwd = NULL;
	int uid = 99, gid = 99;
	char *umap = NULL, *gmap = NULL;
	int child_st;
	char *enter[16];
	int enter_n = 0;
	char *cln_list = "cimptu";
	unsigned long cln_flags = 0;
	unsigned long cap = 0, caparg;
	char *arg;
	int i;
	for (i = 1; i < argc && argv[i][0] == '-'; i++) {
		int o = argv[i][1];
		switch (o) {
		case 'n':
			netns = argv[i] + 2;
			break;
		case 'u':
			uid = atoi(argv[i][2] ? argv[i] + 2 : argv[++i]);
			break;
		case 'g':
			gid = atoi(argv[i][2] ? argv[i] + 2 : argv[++i]);
			break;
		case 'U':
			umap = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'G':
			gmap = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'r':
		case 'R':
			csplit(base, 3, argv[i][2] ? argv[i] + 2 : argv[++i], ':');
			base[1] = base[1] ? base[1] : (o == 'R' ? "xw" : "x");
			break;
		case 'm':
		case 'M':
			if (mnt_n == NMNT)
				die_nosys("reached -m limit");
			csplit(mnt[mnt_n], 5, argv[i][2] ? argv[i] + 2 : argv[++i], ':');
			mnt[mnt_n][3] = mnt[mnt_n][3] ? mnt[mnt_n][3] : (o == 'M' ? "w" : "");
			mnt_n++;
			break;
		case 'l':
			if (rlim_n == LEN(rlim))
				die_nosys("reached -l limit");
			rlim[rlim_n++] = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'L':
			csplit(cgrp, LEN(cgrp), argv[i][2] ? argv[i] + 2 : argv[++i], ',');
			break;
		case 'c':
			sscanf(argv[i][2] ? argv[i] + 2 : argv[++i], "%lx", &caparg);
			cap = caparg ? cap | caparg : 0;
			break;
		case 'e':
			env_set(cenv, LEN(cenv), argv[i][2] ? argv[i] + 2 : argv[++i]);
			break;
		case 't':
			if (mnt_n == NMNT)
				die_nosys("reached -m limit");
			mount_new(mnt[mnt_n++], "tmp", "tmp", "tmpfs", "wx",
				argv[i][2] ? argv[i] + 2 : "size=256m,nr_inodes=4k,mode=777");
			break;
		case 'i':
			init_base[0] = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'd':
			arg = argv[i][2] ? argv[i] + 2 : argv[++i];
			if (mnt_n == NMNT)
				die_nosys("reached -m limit");
			if (arg[0] == 'm')
				mount_new(mnt[mnt_n++], "dev", "dev", "tmpfs", "wd", arg + 1);
			if (arg[0] == 'M')
				mount_new(mnt[mnt_n++], "dev", "dev", "devtmpfs", "wd", arg + 1);
			if (arg[0] == 's')
				mount_new(mnt[mnt_n++], "shm", "dev/shm", "tmpfs", "wxM", arg + 1);
			if (arg[0] == 'r')
				mount_new(mnt[mnt_n++], "run", "run", "tmpfs", "wx", arg + 1);
			if (arg[0] == '/' && devcp_n < LEN(devcp))
				devcp[devcp_n++] = arg;
			if (arg[0] == 'a')
				audio = 1;
			if (arg[0] == 'v')
				video = 1;
			if (arg[0] == 'f')
				vgafb = 1;
			if (arg[0] == 'k')
				kvm = 1;
			break;
		case 's':
			arg = argv[i][2] ? argv[i] + 2 : argv[++i];
			if (mnt_n == NMNT)
				die_nosys("reached -m limit");
			if (arg[0] == 'g')
				mount_new(mnt[mnt_n++], "cgroup", "sys/fs/cgroup", "cgroup2", "wM", arg + 1);
			if (arg[0] == 'm')
				mount_new(mnt[mnt_n++], "sys", "sys", "sysfs", "w", arg + 1);
			if (arg[0] == 'p')
				mkproc = arg + 1;
			break;
		case 'w':
			cwd = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'H':
			hostname = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'x':
			cln_list = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		case 'j':
			if (enter_n == LEN(enter))
				die_nosys("reached -j limit");
			enter[enter_n++] = argv[i][2] ? argv[i] + 2 : argv[++i];
			break;
		default:
			argc = 1;
			break;
		}
	}
	if (i < argc)
		init = argv + i;
	if (argc < 2) {
		printf("Usage: %s [options] init\n\n", argv[0]);
		printf("Options:\n");
		printf("  -r root[:flags]\n");
		printf("                 root directory (ro -r, rw -R)\n");
		printf("  -m src:dst[:type:flags:opts]\n");
		printf("                 mount a file/directory, e.g. -m/mnt/foe:foe (ro -m, rw -M)\n");
		printf("  -u pid         process uid (%d)\n", uid);
		printf("  -g gid         process gid (%d)\n", gid);
		printf("  -U a:b:c       user namespace UID mapping (a: namespace UID, b: UID, c: count)\n");
		printf("  -G a:b:c       user namespace GID mapping (a: namespace GID, b: GID, c: count)\n");
		printf("  -i str         set the default init (can also be used to specify a sandbox ID)\n");
		printf("  -e E=V         set an environment variable\n");
		printf("  -s p[opts]     mount /proc (mounted by default with %s)\n", mkproc);
		printf("  -d /dev/name   create a copy of /dev/name in sandbox's /dev\n");
		printf("  -l Xn          resource limits (p: nproc, f: nofiles, d: data, c: core; e.g. -lp10)\n");
		printf("  -L /grp,key=n  cgroup v2 limits (i.e., -L/sys/fs/cgroup/foe,memory.max=1000000)\n");
		printf("  -H hostname    set hostname (\"\" to use host's)\n");
		printf("  -w path        set process working directory\n");
		printf("  -c msk         mask of additional capabilities not to drop\n");
		printf("  -c 0           drop all capabilites\n");
		printf("  -n             create a new network namespace\n");
		printf("  -nnetns        switch to the given named network namespace\n");
		printf("  -x list        namespaces to create (default: cimptu)\n");
		printf("  -j Xn          enter another process' namespace (X: NS type, n: process PID)\n");
		printf("\n");
		printf("Helper options:\n");
		printf("  -t[opts]       -m tmp:tmp:tmpfs:wx:opts\n");
		printf("  -sm[opts]      -m sys:sys:sysfs:w:opts\n");
		printf("  -sg[opts]      -m cgroup:/sys/fs/cgroup:cgroup2:wM:opts\n");
		printf("  -dm[opts]      -m dev:dev:tmpfs:wd:opts\n");
		printf("  -dM[opts]      -m dev:dev:devtmpfs:wd:opts\n");
		printf("  -ds[opts]      -m shm:dev/shm:tmpfs:wxM:opts\n");
		printf("  -dr[opts]      -m run:run:tmpfs:wx:opts\n");
		printf("  -da            -d /dev/mixer1 -d /dev/dsp1 -d /dev/snd\n");
		printf("  -dv            -d /dev/video1 -d /dev/media0\n");
		printf("  -df            -d /dev/fb0\n");
		printf("  -dk            -d /dev/kvm\n");
		printf("\n");
		printf("Namespaces (-x and -j):\n");
		printf("    c=cgroup, i=ipc, n=net, m=mnt, p=pid, t=time, U=user, u=uts\n");
		printf("Mount flags (the default is ro, nosuid, noexec, nodev, noatime):\n");
		printf("    w=rw, s=suid, x=exec, d=dev, a=atime, r=relatime, h=sync, b=bind,\n");
		printf("    L=loopback, M=mkdir, F=file (with M), I=ignore failure (with b)\n");
		return 0;
	}
	/* the default file systems for /dev and /dev/pts */
	if (mount_find(mnt, mnt_n, "dev") < 0 && mnt_n < NMNT)
		mount_new(mnt[mnt_n++], "dev", "dev", "tmpfs", "wd",
			"size=64k,nr_inodes=64,mode=755");
	if (mount_find(mnt, mnt_n, "dev/pts") < 0 && mnt_n < NMNT)
		mount_new(mnt[mnt_n++], "pts", "dev/pts", "devpts", "wdM", NULL);
	/* unshare namespace flags */
	for (i = 0; cln_list[i]; i++)
		cln_flags |= ns_flag[(unsigned char) cln_list[i]];
	if (umap && !gmap)
		die_nosys("got -U without -G");
	if (umap && gmap)
		cln_flags |= CLONE_NEWUSER;
	/* enter other namespaces */
	for (i = 0; i < enter_n; i++) {
		if (ns_name[(unsigned char) enter[i][0]]) {
			char path[256];
			int nsfd;
			snprintf(path, sizeof(path), "/proc/%s/ns/%s",
				enter[i] + 1, ns_name[(unsigned char) enter[i][0]]);
			nsfd = open(path, O_RDONLY);
			if (nsfd < 0 || setns(nsfd, ns_flag[(unsigned char) enter[i][0]]) < 0)
				die("-j%s failed", enter[i]);
			close(nsfd);
			cln_flags &= ~ns_flag[(unsigned char) enter[i][0]];
		}
	}
	/* change the network namespace */
	if (netns) {
		char path[256];
		int nsfd;
		if (netns[0]) {
			snprintf(path, sizeof(path), "/var/run/netns/%s", netns);
			nsfd = open(path, O_RDONLY);
			if (nsfd < 0 || setns(nsfd, CLONE_NEWNET) < 0)
				die("changing netns failed");
			close(nsfd);
			cln_flags &= ~CLONE_NEWNET;
		} else {
			cln_flags |= CLONE_NEWNET;
		}
	}
	/* create new namespaces */
	if (unshare(cln_flags) < 0)
		die("unshare failed");
	/* user namespace */
	if (umap && gmap) {
		for (i = 0; umap[i]; i++) {
			if (umap[i] == ':')
				umap[i] = ' ';
			if (umap[i] == ',')
				umap[i] = '\n';
		}
		for (i = 0; gmap[i]; i++) {
			if (gmap[i] == ':')
				gmap[i] = ' ';
			if (gmap[i] == ',')
				gmap[i] = '\n';
		}
		if (writefile("/proc/self", "uid_map", umap))
			die("writing uid_map failed");
		if (writefile("/proc/self", "setgroups", "deny"))
			die("writing setgroups failed");
		if (writefile("/proc/self", "gid_map", gmap))
			die("writing gid_map failed");
	}
	/* make FS private */
	if (mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		die("mount / failed");
	if (mount(base[0], base[0], NULL, MS_BIND | MS_NOSUID, NULL) < 0)
		die("mount base failed");
	if (chdir(base[0]) < 0)
		die("chdir root failed");
	/* mounts */
	for (i = 0; i < mnt_n; i++) {
		mount_full(mnt[i][0], mnt[i][1], mnt[i][2], mnt[i][3], mnt[i][4]);
		if (!strcmp(".", mnt[i][1]) && chdir(base[0]) < 0)
			die("chdir root failed");
	}
	umask(0);
	/* base devices */
	mknod("dev/null", S_IFCHR | 0666, makedev(1, 3));
	mknod("dev/zero", S_IFCHR | 0666, makedev(1, 5));
	mknod("dev/full", S_IFCHR | 0666, makedev(1, 7));
	mknod("dev/random", S_IFCHR | 0666, makedev(1, 8));
	mknod("dev/urandom", S_IFCHR | 0666, makedev(1, 9));
	mknod("dev/ptmx", S_IFCHR | 0666, makedev(5, 2));
	mknod("dev/tty", S_IFCHR | 0666, makedev(5, 0));
	mkdir("dev/net", 0755);
	mknod("dev/net/tun", S_IFCHR | 0666, makedev(10, 200));
	/* audio devices */
	if (audio) {
		dupnod("/dev/mixer", 0666);
		dupnod("/dev/mixer1", 0666);
		dupnod("/dev/mixer2", 0666);
		dupnod("/dev/dsp", 0666);
		dupnod("/dev/dsp1", 0666);
		dupnod("/dev/dsp2", 0666);
		dupnod("/dev/snd", 0666);
	}
	/* video capture devices */
	if (video) {
		dupnod("/dev/video0", 0666);
		dupnod("/dev/video1", 0666);
		dupnod("/dev/media0", 0666);
	}
	/* framebuffer devices */
	if (vgafb) {
		dupnod("/dev/fb0", 0666);
		dupnod("/dev/fb1", 0666);
	}
	/* kvm device */
	if (kvm)
		mknod("dev/kvm", S_IFCHR | 0666, makedev(10, 232));
	/* copy devices */
	for (i = 0; i < devcp_n; i++)
		if (devcp[i][0])
			dupnod(devcp[i], 0666);
	/* set cgroup limits */
	if (cgrp[0] && cgroup_limit(cgrp[0], getpid(), cgrp + 1) != 0)
		die("cannot set cgroup limits");
	/* switch to the new root */
	if (pivot_root(".", ".") < 0)
		die("pivot_root failed");
	if (umount2(".", MNT_DETACH) < 0)
		die("umount2 root failed");
	mount("/", "/", NULL, mount_flags(base[1]) | MS_REMOUNT | MS_BIND, NULL);
	if ((cell_pid = fork()) < 0)
		die("fork failed");
	if (cell_pid == 0) {
		char *cell_path = NULL;
		gid_t groups[] = {gid};
		if (mount("proc", "proc", "proc", 0, mkproc) < 0)
			die("mount proc failed");
		if (setgroups(1, groups) < 0 && !umap)
			die("setgroups failed");
		for (i = 0; i < 64; i++)
			if (~cap & (1ul << i))
				prctl(PR_CAPBSET_DROP, i, 0, 0, 0);
		for (i = 0; i < rlim_n && rlim[i][0]; i++) {
			struct rlimit rl;
			rl.rlim_cur = rlim[i][1] ? atol(rlim[i] + 1) : RLIM_INFINITY;
			rl.rlim_max = rlim[i][1] ? atol(rlim[i] + 1) : RLIM_INFINITY;
			if (rlim[i][0] == 'p')
				setrlimit(RLIMIT_NPROC, &rl);
			if (rlim[i][0] == 'f')
				setrlimit(RLIMIT_NOFILE, &rl);
			if (rlim[i][0] == 'd')
				setrlimit(RLIMIT_DATA, &rl);
			if (rlim[i][0] == 'c')
				setrlimit(RLIMIT_CORE, &rl);
		}
		if (hostname[0])
			sethostname(hostname, strlen(hostname));
		if (setresgid(gid, gid, gid) < 0)
			die("setresgid failed");
		if (setresuid(uid, uid, uid) < 0)
			die("setresuid failed");
		if (cwd && chdir(cwd))
			die("chdir failed");
		for (i = 0; cenv[i]; i++) {
			if (!strncmp(cenv[i], "PATH=", 5))
				cell_path = cenv[i] + 5;
		}
		if (cell_path)
			setenv("PATH", cell_path, 1);
		execvpe(init[0], init, cenv);
		exit(1);
	}
	/* redirect signals to the child */
	signal(SIGINT, sigredirect);
	signal(SIGTERM, sigredirect);
	signal(SIGPIPE, sigredirect);
	signal(SIGHUP, sigredirect);
	while (wait(&child_st) != cell_pid)
		;
	return WEXITSTATUS(child_st);
}
