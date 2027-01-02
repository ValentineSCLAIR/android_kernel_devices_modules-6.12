// SPDX-License-Identifier: GPL-2.0-only
/* Runs as init in QEMU: do oplus_sepolicy's labels and rules work, and no more? */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define FB "/proc/oplus_frame_boost/sys_ctrl"
#define UX "/proc/oplus_scheduler/sched_assist/ux_task_app"
/* Stands in for perf_ioctl: has its label in policy.cil */
#define FPSGO "/proc/loadavg"

static int bad;

static void say(const char *f, ...)
{
	char b[512];
	va_list a;
	int fd = open("/dev/kmsg", O_WRONLY), n = snprintf(b, sizeof(b), "<4>SEPOLTEST ");

	va_start(a, f);
	n += vsnprintf(b + n, sizeof(b) - n, f, a);
	va_end(a);
	if (write(fd, b, n) < 0)
		bad++;
	close(fd);
}

static void check(int ok, const char *what)
{
	say("%s %s", ok ? "ok" : "BAD", what);
	bad += !ok;
}

static int put(const char *p, const void *v, size_t n)
{
	int fd = open(p, O_RDWR), r = fd >= 0 && write(fd, v, n) == (ssize_t)n;

	close(fd);
	return r;
}

/* Everything but the permissive module, or only that one */
static void load_modules(int permissive)
{
	FILE *f = fopen("/lh7n/modules.list", "r");
	char l[128], p[200];

	while (f && fgets(l, sizeof(l), f)) {
		int fd;

		l[strcspn(l, "\n")] = 0;
		if ((strcmp(l, "lh7n-permissive.ko") == 0) != permissive)
			continue;
		snprintf(p, sizeof(p), "/lh7n/modules/%s", l);
		fd = open(p, O_RDONLY);
		if (syscall(SYS_finit_module, fd, "", 0) && (permissive || strstr(l, "oplus"))) {
			say("BAD module %s: %s", l, strerror(errno));
			bad++;
		}
		close(fd);
	}
}

static char enforcing(void)
{
	char c = 0;
	int fd = open("/sys/fs/selinux/enforce", O_RDONLY);

	if (read(fd, &c, 1) != 1)
		c = 0;
	close(fd);
	return c;
}

static int added(const char *what)
{
	char p[100], c[32] = "";
	int fd;

	snprintf(p, sizeof(p), "/sys/module/oplus_sepolicy/parameters/added_%s", what);
	fd = open(p, O_RDONLY);
	if (read(fd, c, sizeof(c) - 1) < 0)
		bad++;
	close(fd);
	say("added %s: %s", what, c);
	return atoi(c);
}

static void label(const char *p, const char *type)
{
	char l[128] = "", want[128], what[400];

	snprintf(want, sizeof(want), "u:object_r:%s:s0", type);
	getxattr(p, "security.selinux", l, sizeof(l) - 1);
	snprintf(what, sizeof(what), "%s is %s", p, l);
	check(!strcmp(l, want), what);
}

/* May this domain use this command? Each answer comes from the kernel */
static void command(const char *domain, const char *file, unsigned int cmd, int want)
{
	char l[128], what[300];
	int st;

	if (!fork()) {
		int fd, n = snprintf(l, sizeof(l), "u:r:%s:s0", domain);

		if (!put("/proc/thread-self/attr/current", l, n))
			_exit(3);
		fd = open(file, O_RDWR);
		if (fd < 0)
			fd = open(file, O_RDONLY);
		if (fd < 0)
			_exit(errno == EACCES ? 0 : 4);
		if (!cmd)
			_exit(1);
		/* No argument: the driver refuses it, but not with EACCES */
		_exit(ioctl(fd, cmd, 0) < 0 && errno == EACCES ? 0 : 1);
	}
	wait(&st);
	snprintf(what, sizeof(what), "%s %s 0x%x: %s (0x%x)", domain, file, cmd,
		 WEXITSTATUS(st) == 1 ? "allowed" : "denied", st);
	check(WIFEXITED(st) && WEXITSTATUS(st) == want, what);
}

static int become(const char *context)
{
	return put("/proc/thread-self/attr/current", context, strlen(context));
}

/* May this service change the priority of an app, which has a level of its own? */
static void priority(const char *domain, int want)
{
	char l[128], what[200];
	int st, ready[2];
	pid_t app;

	if (pipe(ready))
		bad++;
	app = fork();
	if (!app) {
		if (become("u:r:untrusted_app_32:s0:c0") && write(ready[1], "x", 1) == 1)
			pause();
		_exit(1);
	}
	close(ready[1]);
	st = read(ready[0], l, 1);
	close(ready[0]);
	check(st == 1, "app with a level");
	if (!fork()) {
		snprintf(l, sizeof(l), "u:r:%s:s0", domain);
		if (!become(l))
			_exit(3);
		_exit(setpriority(PRIO_PROCESS, app, 5) ? (errno == EACCES ? 0 : 4) : 1);
	}
	wait(&st);
	snprintf(what, sizeof(what), "%s app priority (0x%x)", domain, st);
	check(WIFEXITED(st) && WEXITSTATUS(st) == want, what);
	kill(app, SIGKILL);
	wait(&st);
}

/* A writer whose level differs from the file's */
static void other_level(const char *file, int want)
{
	char what[200];
	int st;

	if (!fork()) {
		if (!become("u:r:system_server:s0:c0"))
			_exit(3);
		_exit(open(file, O_WRONLY) < 0 ? (errno == EACCES ? 0 : 4) : 1);
	}
	wait(&st);
	snprintf(what, sizeof(what), "write %s from another level (0x%x)", file, st);
	check(WIFEXITED(st) && WEXITSTATUS(st) == want, what);
}

int main(void)
{
	static char policy[1 << 20];
	int fd, n = 0, k, round;

	mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
	put("/proc/sys/kernel/printk_devkmsg", "on\n", 3);
	mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL);
	fd = open("/lh7n/policy", O_RDONLY);
	while (fd >= 0 && (k = read(fd, policy + n, sizeof(policy) - n)) > 0)
		n += k;
	for (round = 0; round < 3; round++) {
		check(put("/sys/fs/selinux/load", policy, n), "policy loaded");
		/* As on the phone: vendor_dlkm comes after the first policy */
		if (!round) {
			check(put("/sys/fs/selinux/enforce", "1", 1), "enforcing before the modules");
			load_modules(0);
		}
		check(added("types") == 9, "all types");
		check(added("rules") > 30, "rules");
		label("/proc/version", "proc");
		label("/proc/cpuinfo", "proc_cpuinfo");
		label("/proc/devinfo/ufs", "proc_oplus_device");
		label("/proc/oplusVersion/prjName", "proc_oplus_device");
		label("/proc/oplus_hw_state", "proc_oplus_hw");
		label("/proc/oplus_cpu/ua_ctrl", "proc_oplus_sched");
		label("/proc/pwkMonitorParam", "proc_oplus_theia");
		label("/proc/cpu_loading/curr_cpu_loading", "proc_oplus_hw");
		label("/proc/sys/fbg/frame_boost_enabled", "proc_oplus_sched");
		label(FB, "proc_frame_boost_ctrl");
		label(UX, "proc_frame_boost_ctrl");
		label("/sys/devices/virtual/oplus_chg", "sysfs_batteryinfo");
		label("/sys/kernel", "sysfs");
		label(FPSGO, "proc_perfmgr");
		label("/sys/kernel/uevent_seqnum", "sysfs_fpsgo");

		check(put("/sys/fs/selinux/enforce", "1", 1), "enforcing");
		command("surfaceflinger", FB, 0xde02, 1);
		command("surfaceflinger", FB, 0xde08, 1);
		command("surfaceflinger", FB, 0xde0b, 1);
		command("surfaceflinger", FB, 0xde0c, 0);
		command("untrusted_app_32", UX, 0x2700, 1);
		command("untrusted_app", UX, 0x2701, 1);
		command("untrusted_app", UX, 0x2702, 0);
		command("untrusted_app", FB, 0xde08, 0);
		/* FPSGO: old commands stay, new ones come, others don't */
		command("untrusted_app_32", FPSGO, 0x6701, 1);
		command("untrusted_app_32", FPSGO, 0x6717, 1);
		command("untrusted_app_32", FPSGO, 0x6718, 1);
		command("untrusted_app_32", FPSGO, 0x671d, 0);
		command("untrusted_app_32", FPSGO, 0x671e, 0);
		command("untrusted_app_32", FPSGO, 0x671f, 1);
		command("untrusted_app_32", FPSGO, 0x6720, 1);
		command("untrusted_app_32", FPSGO, 0x6721, 0);
		command("surfaceflinger", FPSGO, 0x6705, 1);
		command("surfaceflinger", FPSGO, 0x6717, 0);
		command("surfaceflinger", FPSGO, 0x671d, 1);
		command("surfaceflinger", FPSGO, 0x671f, 1);
		command("surfaceflinger", FPSGO, 0x6720, 1);
		command("system_server", FPSGO, 0x6703, 1);
		command("system_server", FPSGO, 0x671f, 1);
		command("system_server", FPSGO, 0x6720, 0);
		command("midasd", FPSGO, 0, 0);
		command("oiface", "/sys/kernel/uevent_seqnum", 0, 1);
		command("untrusted_app", "/sys/kernel/uevent_seqnum", 0, 0);
		command("midasd", FB, 0, 0);
		command("midasd", "/proc/devinfo/ufs", 0, 1);
		command("untrusted_app", "/proc/version", 0, 0);
		/* Rules that the new types got from the old label */
		command("system_server", "/proc/version", 0, 1);
		command("system_server", "/proc/oplus_hw_state", 0, 1);
		command("untrusted_app", "/proc/oplus_hw_state", 0, 0);
		command("untrusted_app", "/proc/devinfo/ufs", 0, 1);
		/* Rules of their own */
		command("system_server", "/proc/oplus_cpu/ua_ctrl", 0, 1);
		command("untrusted_app", "/proc/oplus_cpu/ua_ctrl", 0, 0);
		command("hal_allocator_default", "/proc/cpu_loading/curr_cpu_loading", 0, 1);
		command("untrusted_app", "/proc/cpu_loading/curr_cpu_loading", 0, 0);
		command("system_server", "/proc/sys/fbg/frame_boost_enabled", 0, 1);
		command("untrusted_app", "/proc/sys/fbg/frame_boost_enabled", 0, 0);
		command("hal_allocator_default", "/proc/version", 0, 0);
		/* Levels: both services have a rule, and only the first is trusted */
		priority("hal_allocator_default", 1);
		priority("midasd", 0);
		other_level("/proc/oplus_cpu/ua_ctrl", 1);
		check(put("/sys/fs/selinux/enforce", "0", 1), "permissive");
	}
	fd = open("/sys/fs/selinux/policy", O_RDONLY);
	k = read(fd, policy, sizeof(policy));
	check(k > n, "policy can be read back and is larger");
	/* The kernel checks all of it again, and finds the types already there */
	check(put("/sys/fs/selinux/load", policy, k), "what was read back is a valid policy");
	check(added("types") == 0, "no type twice");
	label("/proc/oplus_hw_state", "proc_oplus_hw");
	check(put("/sys/fs/selinux/enforce", "1", 1) && enforcing() == '1', "enforcing again");
	load_modules(1);
	check(enforcing() == '0', "permissive module ends it");
	check(put("/sys/fs/selinux/enforce", "1", 1) && enforcing() == '0', "stays permissive");
	say("finished, bad %d", bad);
	sync();
	sleep(1);
	reboot(RB_POWER_OFF);
	return 0;
}
