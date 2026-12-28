// SPDX-License-Identifier: GPL-2.0-only
/* Runs as init in QEMU: do oplus_sepolicy's labels and rules work, and no more? */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define FB "/proc/oplus_frame_boost/sys_ctrl"
#define UX "/proc/oplus_scheduler/sched_assist/ux_task_app"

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

static void load_modules(void)
{
	FILE *f = fopen("/lh7n/modules.list", "r");
	char l[128], p[200];

	while (f && fgets(l, sizeof(l), f)) {
		int fd;

		l[strcspn(l, "\n")] = 0;
		snprintf(p, sizeof(p), "/lh7n/modules/%s", l);
		fd = open(p, O_RDONLY);
		if (syscall(SYS_finit_module, fd, "", 0) && strstr(l, "oplus")) {
			say("BAD module %s: %s", l, strerror(errno));
			bad++;
		}
		close(fd);
	}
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
	load_modules();

	fd = open("/lh7n/policy", O_RDONLY);
	while (fd >= 0 && (k = read(fd, policy + n, sizeof(policy) - n)) > 0)
		n += k;
	for (round = 0; round < 2; round++) {
		char c[64] = "";

		check(put("/sys/fs/selinux/load", policy, n), "policy loaded");
		fd = open("/sys/module/oplus_sepolicy/parameters/added_rules", O_RDONLY);
		if (read(fd, c, sizeof(c) - 1) < 0)
			bad++;
		close(fd);
		/* hal_allocator_default is not in the test policy: 2 rules less */
		check(atoi(c) == 11, c);
		label("/proc/version", "proc");
		label("/proc/cpuinfo", "proc_cpuinfo");
		label("/proc/devinfo/ufs", "proc_cpuinfo");
		label("/proc/oplusVersion/prjName", "proc_cpuinfo");
		label(FB, "proc_frame_boost_ctrl");
		label(UX, "proc_frame_boost_ctrl");
		label("/sys/devices/virtual/oplus_chg", "sysfs_batteryinfo");
		label("/sys/kernel", "sysfs");

		check(put("/sys/fs/selinux/enforce", "1", 1), "enforcing");
		command("surfaceflinger", FB, 0xde02, 1);
		command("surfaceflinger", FB, 0xde08, 1);
		command("surfaceflinger", FB, 0xde0b, 1);
		command("surfaceflinger", FB, 0xde0c, 0);
		command("untrusted_app_32", UX, 0x2700, 1);
		command("untrusted_app", UX, 0x2701, 1);
		command("untrusted_app", UX, 0x2702, 0);
		command("untrusted_app", FB, 0xde08, 0);
		command("midasd", FB, 0, 0);
		command("midasd", "/proc/devinfo/ufs", 0, 1);
		command("untrusted_app", "/proc/version", 0, 0);
		check(put("/sys/fs/selinux/enforce", "0", 1), "permissive");
	}
	fd = open("/sys/fs/selinux/policy", O_RDONLY);
	k = read(fd, policy, sizeof(policy));
	check(k > n, "policy can be read back and is larger");
	say("finished, bad %d", bad);
	sync();
	sleep(1);
	reboot(RB_POWER_OFF);
	return 0;
}
