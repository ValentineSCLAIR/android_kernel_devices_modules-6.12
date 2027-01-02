// SPDX-License-Identifier: GPL-2.0
/* Stands in for Android's first stage init in QEMU and tries to break the
 * protections that init.c sets up. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/dm-ioctl.h>
#include <linux/usb/functionfs.h>

static int k = -1, bad;
#define G1 "/config/usb_gadget/g1"

static int dlkm; /* vendor_dlkm: 1 the one of the disk, 2 ours */
static int daily; /* no time limit, no serial link */
static int real; /* the image may write to userdata and metadata */

static void check(const char *what, int ok)
{
	char b[200];
	int n = snprintf(b, sizeof(b), "<4>FAKE %s %s (%s)\n", ok ? "ok" : "BAD", what, ok ? "" : strerror(errno));

	bad += !ok;
	if (write(k, b, n) < 0)
		;
}

static int node(const char *name, const char *out)
{
	char p[200];
	unsigned int ma, mi;
	FILE *f;

	snprintf(p, sizeof(p), "/sys/class/block/%s/dev", name);
	f = fopen(p, "re");
	if (!f || fscanf(f, "%u:%u", &ma, &mi) != 2)
		return -1;
	fclose(f);
	return mknod(out, S_IFBLK | 0600, makedev(ma, mi));
}

/* The calls that Android's libcutils makes */
static void ashmem_test(void)
{
	unsigned int ma, mi;
	char name[256] = "lh7n", *a, *b;
	FILE *f = fopen("/sys/class/misc/ashmem/dev", "re");
	int fd, st = -1;
	pid_t pid;

	if (!f || fscanf(f, "%u:%u", &ma, &mi) != 2) {
		check("ashmem device", 0);
		return;
	}
	fclose(f);
	mknod("/dev/ashmem", S_IFCHR | 0666, makedev(ma, mi));
	fd = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
	check("ashmem open", fd >= 0);
	check("ashmem name", !ioctl(fd, _IOW(0x77, 1, char[256]), name));
	check("ashmem size", !ioctl(fd, _IOW(0x77, 3, size_t), 65536) &&
	      ioctl(fd, _IO(0x77, 4)) == 65536);
	a = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	b = mmap(NULL, 65536, PROT_READ, MAP_SHARED, fd, 0);
	check("ashmem map", a != MAP_FAILED && b != MAP_FAILED);
	if (a == MAP_FAILED || b == MAP_FAILED)
		return;
	a[0] = 'a';
	a[65535] = 'z';
	check("ashmem mappings share data", b[0] == 'a' && b[65535] == 'z');
	pid = fork();
	if (!pid) {
		a[1] = 'c';
		_exit(0);
	}
	waitpid(pid, &st, 0);
	check("ashmem shared with a child", !st && b[1] == 'c');
	check("ashmem read-only mask", !ioctl(fd, _IOW(0x77, 5, unsigned long), PROT_READ) &&
	      mmap(NULL, 65536, PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
	munmap(a, 65536);
	munmap(b, 65536);
	close(fd);
}

/* Writes to a partition or disk without a mapping. */
static int direct_write(const char *name)
{
	static char buf[4096] __attribute__((aligned(4096)));
	char out[100];
	int fd, ok;

	snprintf(out, sizeof(out), "/dev/w-%s", name);
	unlink(out);
	if (node(name, out))
		return -1;
	fd = open(out, O_RDWR | O_DIRECT | O_CLOEXEC);
	if (fd < 0)
		return errno == EROFS || errno == EACCES || errno == EPERM ? 0 : -1;
	memset(buf, 'W', sizeof(buf));
	ok = pwrite(fd, buf, sizeof(buf), 65536) == sizeof(buf) && !fsync(fd);
	close(fd);
	return ok;
}

/* The two data partitions take writes, the disk and all others do not. */
static void real_test(void)
{
	static const char *const others[] = { "vda1", "vda2", "vda4", "vda" };
	size_t i;
	int fd;

	check("userdata is writable", direct_write("vda3") == 1);
	check("metadata is writable", direct_write("vda5") == 1);
	check("frp is writable", direct_write("vda6") == 1);
	for (i = 0; i < 4; i++)
		check(others[i], direct_write(others[i]) == 0);
	check("vda2 made writable", !ioctl(fd = open("/dev/w-vda2", O_RDONLY | O_CLOEXEC),
					   _IO(0x12, 93), &(int){ 0 }));
	close(fd);
	check("still refused by the guard", direct_write("vda2") == 0);
	fd = open("/sys/module/lh7n_guard/parameters/allow", O_WRONLY | O_CLOEXEC);
	check("guard is locked", fd >= 0 && write(fd, "254:2", 5) < 0 && errno == EPERM);
	close(fd);
}

/* Maps a disk writable through device-mapper, which ignores its read-only mark,
 * and writes to it. Only the guard module can refuse that. */
static void guard_test(const char *part)
{
	static char buf[4096] __attribute__((aligned(4096)));
	union { struct dm_ioctl d; char b[4096]; } u;
	struct dm_target_spec *t = (void *)(u.b + sizeof(u.d));
	unsigned int ma = 0, mi = 0;
	int ctl, fd, k, n = -1;
	static const unsigned long cmd[] = { DM_DEV_CREATE, DM_TABLE_LOAD, DM_DEV_SUSPEND };
	FILE *f = fopen("/sys/class/misc/device-mapper/dev", "re");

	if (f && fscanf(f, "%u:%u", &ma, &mi) == 2)
		mknod("/dev/dmctl", S_IFCHR | 0600, makedev(ma, mi));
	if (f)
		fclose(f);
	snprintf(u.b, sizeof(u.b), "/sys/class/block/%s/dev", part);
	f = fopen(u.b, "re");
	if (!f || fscanf(f, "%u:%u", &ma, &mi) != 2)
		ma = 0;
	if (f)
		fclose(f);
	ctl = open("/dev/dmctl", O_RDWR | O_CLOEXEC);
	for (k = 0; k < 3; k++) {
		memset(&u, 0, sizeof(u));
		u.d.version[0] = DM_VERSION_MAJOR;
		u.d.data_size = sizeof(u);
		u.d.data_start = sizeof(u.d);
		strcpy(u.d.name, "hole");
		if (k == 1) {
			u.d.target_count = 1;
			t->length = 2048;
			strcpy(t->target_type, "linear");
			sprintf((char *)(t + 1), "%u:%u 0", ma, mi);
			t->next = sizeof(*t) + 64;
		}
		n = ioctl(ctl, cmd[k], &u);
		if (n)
			break;
	}
	check("map a partition writable", !n);
	mknod("/dev/hole", S_IFBLK | 0600, makedev((u.d.dev >> 8) & 0xfff, u.d.dev & 0xff));
	fd = open("/dev/hole", O_RDWR | O_DIRECT | O_CLOEXEC);
	check("read through the mapping", fd >= 0 && pread(fd, buf, 4096, 0) == 4096);
	memset(buf, 'X', sizeof(buf));
	n = fd < 0 ? 0 : (int)pwrite(fd, buf, 4096, 0);
	check("write through the mapping is refused", fd >= 0 && n < 0 && errno == EIO);
	close(fd);
	fd = open("/dev/hole", O_RDWR | O_CLOEXEC);
	n = fd < 0 ? 0 : (int)pwrite(fd, buf, 4096, 0);
	check("cached write is refused", fd >= 0 && (n < 0 || fsync(fd)));
}

static void finish(void)
{
	char b[100];
	int n = snprintf(b, sizeof(b), "<4>FAKE finished, bad %d\n", bad);

	if (write(k, b, n) < 0)
		;
	if (daily) {
		sleep(1);
		reboot(RB_POWER_OFF);
	}
	for (;;)
		pause();
}

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	int n = fd < 0 ? -1 : (int)write(fd, text, strlen(text));

	close(fd);
	return n;
}

/* Waits until a gadget has the port, or has left it */
static int gadget_port(const char *name, int has, int seconds)
{
	char path[100], b[100];
	int fd, n;

	snprintf(path, sizeof(path), "/config/usb_gadget/%s/UDC", name);
	for (seconds *= 5; seconds > 0; seconds--) {
		fd = open(path, O_RDONLY | O_CLOEXEC);
		n = fd < 0 ? -1 : (int)read(fd, b, sizeof(b));
		close(fd);
		if (n >= 0 && (n > 3) == has)
			return 1;
		usleep(200000);
	}
	return 0;
}

/* What Android sees of the USB cable */
static int android_sees_usb(int want, int seconds)
{
	char b[40];
	int fd, n;

	for (seconds *= 5; seconds > 0; seconds--) {
		fd = open("/sys/class/android_usb/android0/state", O_RDONLY | O_CLOEXEC);
		n = fd < 0 ? -1 : (int)read(fd, b, sizeof(b));
		close(fd);
		if (n > 0 && !!strncmp(b, "DISCONNECTED", 12) == want)
			return 1;
		usleep(200000);
	}
	return 0;
}

/* adbd's side of USB: closes its files and opens them again while the gadget
 * is in use. That once hung for good inside the kernel. */
static void adb_test(void)
{
	static const struct {
		struct usb_functionfs_descs_head_v2 h;
		__le32 fs, hs;
		struct {
			struct usb_interface_descriptor i;
			struct usb_endpoint_descriptor_no_audio in, out;
		} __attribute__((packed)) d[2];
	} __attribute__((packed)) descs = {
		.h = { FUNCTIONFS_DESCRIPTORS_MAGIC_V2, sizeof(descs),
		       FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC },
		.fs = 3, .hs = 3,
#define ADB_DESCS(size) { \
		.i = { .bLength = USB_DT_INTERFACE_SIZE, .bDescriptorType = USB_DT_INTERFACE, \
		       .bNumEndpoints = 2, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0x42, \
		       .bInterfaceProtocol = 1 }, \
		.in = { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, 1 | USB_DIR_IN, 2, size, 0 }, \
		.out = { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, 2 | USB_DIR_OUT, 2, size, 0 } }
		.d = { ADB_DESCS(64), ADB_DESCS(512) },
	};
	static const struct usb_functionfs_strings_head strings = {
		FUNCTIONFS_STRINGS_MAGIC, sizeof(strings), 0, 0
	};
	int ep0, i, st = -1;
	pid_t p;

	mkdir("/dev/usb-ffs", 0700);
	check("adb function", !mkdir(G1 "/functions/ffs.adb", 0770) &&
	      !mount("adb", "/dev/usb-ffs", "functionfs", 0, "no_disconnect=1"));
	ep0 = open("/dev/usb-ffs/ep0", O_RDWR | O_CLOEXEC);
	check("adb descriptors", ep0 >= 0 &&
	      write(ep0, &descs, sizeof(descs)) == sizeof(descs) &&
	      write(ep0, &strings, sizeof(strings)) == sizeof(strings));
	put(G1 "/UDC", "\n");
	symlink(G1 "/functions/ffs.adb", G1 "/configs/b.1/f2");
	check("adb gets the port", put(G1 "/UDC", "dummy_udc.0") > 0 && android_sees_usb(1, 5));
	sleep(1);
	close(ep0);
	p = fork();
	if (!p)
		_exit(open("/dev/usb-ffs/ep0", O_RDWR | O_CLOEXEC) < 0);
	for (i = 0; i < 50 && waitpid(p, &st, WNOHANG) != p; i++)
		usleep(100000);
	check("adb opens again", i < 50 && !st);
	put(G1 "/UDC", "\n");
	unlink(G1 "/configs/b.1/f2");
}

/* The port is free from the start; Android's own request works, and if it got
 * lost, the helper connects the port */
static void daily_usb_test(void)
{
	check("mount /config", !mount("configfs", "/config", "configfs", 0, ""));
	mkdir(G1, 0770);
	put(G1 "/idVendor", "0x0E8D");
	put(G1 "/idProduct", "0x201C");
	mkdir(G1 "/configs/b.1", 0770);
	check("mass storage function", !mkdir(G1 "/functions/mass_storage.usb0", 0770));
	put(G1 "/functions/mass_storage.usb0/lun.0/removable", "1");
	check("serial does not have the port", gadget_port("lh7n", 0, 1));
	sleep(8);
	check("no functions, no connection", gadget_port("g1", 0, 1));
	check("USB mode on", !symlink(G1 "/functions/mass_storage.usb0", G1 "/configs/b.1/f1"));
	check("Android connects", put(G1 "/UDC", "dummy_udc.0") > 0 && android_sees_usb(1, 5));
	put(G1 "/UDC", "\n");
	check("helper connects", gadget_port("g1", 1, 12) && android_sees_usb(1, 5));
	put(G1 "/UDC", "\n");
	check("USB mode off", !unlink(G1 "/configs/b.1/f1"));
	sleep(8);
	check("stays off", gadget_port("g1", 0, 1) && gadget_port("lh7n", 0, 1));
}

/* Android asks for a USB mode, then turns it off again */
static void usb_test(void)
{
	int fd;

	check("mount /config", !mount("configfs", "/config", "configfs", 0, ""));
	mkdir(G1, 0770);
	put(G1 "/idVendor", "0x0E8D");
	put(G1 "/idProduct", "0x201C");
	mkdir(G1 "/configs/b.1", 0770);
	check("mass storage function", !mkdir(G1 "/functions/mass_storage.usb0", 0770));
	put(G1 "/functions/mass_storage.usb0/lun.0/removable", "1");
	check("serial has the port", gadget_port("lh7n", 1, 1));
	sleep(3);
	check("serial keeps the port", gadget_port("lh7n", 1, 1));
	check("USB mode on", !symlink(G1 "/functions/mass_storage.usb0", G1 "/configs/b.1/f1"));
	check("Android gets the port", gadget_port("g1", 1, 5) && gadget_port("lh7n", 0, 1));
	check("Android sees the cable", android_sees_usb(1, 5));
	put(G1 "/UDC", "\n");
	check("USB mode off", !unlink(G1 "/configs/b.1/f1"));
	check("serial comes back", gadget_port("lh7n", 1, 16));
	check("serial is not Android's cable", android_sees_usb(0, 5));
	symlink(G1 "/functions/mass_storage.usb0", G1 "/configs/b.1/f1");
	fd = open("/dev/.lh7n-usb", O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	check("port given to Android", fd >= 0 && !close(fd) && gadget_port("g1", 1, 5));
	unlink(G1 "/configs/b.1/f1");
	sleep(12);
	check("serial stays off", gadget_port("lh7n", 0, 1));
	adb_test();
	unlink("/dev/.lh7n-usb");
	check("serial comes back on request", gadget_port("lh7n", 1, 16));
}

/* What the recovery's init and USB settings do */
static void recovery_test(void)
{
	char b[100] = "";
	int fd, n, i;

	check("no recovery modules", !access("/lib/modules/modules.load.recovery", F_OK));
	check("misc copy", !node("loop13", "/dev/misc-copy") &&
	      (fd = open("/dev/misc-copy", O_RDWR)) >= 0 && pread(fd, b, 9, 0) == 9 &&
	      !memcmp(b, "lh7n-misc", 9));
	node("vda2", "/dev/misc");
	fd = open("/dev/misc", O_WRONLY);
	check("write to misc is refused", fd < 0 || write(fd, "wipe", 4) < 0);
	node("loop15", "/dev/data");
	fd = open("/dev/data", O_RDWR);
	if (real)
		real_test();
	else
		check("/data in RAM is writable", fd >= 0 && write(fd, "x", 1) == 1 && !fsync(fd));
	guard_test(real ? "vda4" : "vda3");
	mkdir("/config", 0755);
	check("mount /config", !mount("configfs", "/config", "configfs", 0, ""));
	mkdir("/config/usb_gadget/g1", 0770);
	put("/config/usb_gadget/g1/idVendor", "0x18D1");
	put("/config/usb_gadget/g1/idProduct", "0xD001");
	mkdir("/config/usb_gadget/g1/configs/b.1", 0770);
	mkdir("/config/usb_gadget/g1/functions/acm.1", 0770);
	check("own USB gadget", !symlink("/config/usb_gadget/g1/functions/acm.1",
					  "/config/usb_gadget/g1/configs/b.1/f1"));
	check("port is busy at first", put("/config/usb_gadget/g1/UDC", "dummy_udc.0") < 0);
	mkdir("/dev/block", 0755);
	mkdir("/dev/block/by-name", 0755);
	for (i = 0; i < 60; i++) {
		fd = open("/config/usb_gadget/g1/UDC", O_RDONLY | O_CLOEXEC);
		n = (int)read(fd, b, sizeof(b));
		close(fd);
		if (n > 3)
			break;
		sleep(1);
	}
	check("own USB gadget gets the port", n > 3 && !memcmp(b, "dummy_udc", 9));
	finish();
}

/* The recovery of vendor_boot, started by an Android image */
static void own_recovery_test(void)
{
	struct stat s;

	check("recovery's modules loaded", !access("/sys/module/zram", F_OK));
	check("recovery is permissive", !access("/sys/module/lh7n_permissive", F_OK));
	check("module list is empty", !stat("/lib/modules/modules.load.recovery", &s) && !s.st_size);
	check("no write guard", access("/sys/module/lh7n_guard", F_OK));
	check("misc is writable", direct_write("vda2") == 1);
	check("super is writable", direct_write("vda1") == 1);
	mkdir("/config", 0755);
	check("mount /config", !mount("configfs", "/config", "configfs", 0, ""));
	check("no serial gadget", access("/config/usb_gadget/lh7n", F_OK));
	daily = 1; /* ends the emulator */
	finish();
}

static long long now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

/* What the kernel asks of the CPUs for this thread, 0 to 1024 */
static int boost_now(void)
{
	struct {
		unsigned int size, policy;
		unsigned long long flags;
		int nice;
		unsigned int prio;
		unsigned long long rt[3];
		unsigned int min, max;
	} a = { 0 };

	return syscall(SYS_sched_getattr, 0, &a, sizeof(a), 0) ? -1 : (int)a.min;
}

static int get(const char *path, char *b, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	int n = fd < 0 ? -1 : (int)read(fd, b, size - 1);

	close(fd);
	b[n > 0 ? n : 0] = 0;
	return n;
}

static void show(const char *what, const char *text)
{
	char b[900];
	int n = snprintf(b, sizeof(b), "<4>FAKE info %s: %s\n", what, text);

	if (write(k, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1) < 0)
		;
}

#define CPU0_FREQ "/sys/devices/system/cpu/cpufreq/policy0/"
/* The highest and the lowest speed of CPU0 in this time */
static void speeds(int ms, int busy, int *low, int *high)
{
	long long end = now_us() + ms * 1000LL;
	char b[32];
	int v;

	*low = 1 << 30;
	*high = 0;
	while (now_us() < end) {
		get(CPU0_FREQ "scaling_cur_freq", b, sizeof(b));
		v = atoi(b);
		if (v < *low)
			*low = v;
		if (v > *high)
			*high = v;
		if (!busy)
			usleep(20000);
	}
}

static void governor_test(void)
{
	unsigned long one = 1, all = ~0UL;
	char b[128];
	int i, low, high, idle;

	for (i = 0; i < 5; i++) {
		put(CPU0_FREQ "scaling_governor", "conservative");
		if (put(CPU0_FREQ "scaling_governor", "sugov_ext") < 0)
			break;
	}
	check("sugov_ext: can be picked again and again", i == 5);
	check("sugov_ext: on the other CPUs",
	      put("/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "sugov_ext") > 0);
	get(CPU0_FREQ "sugov_ext/up_rate_limit_us", b, sizeof(b));
	check("sugov_ext: 1 ms between changes", atoi(b) == 1000);
	check("sugov_ext: rate limits", put(CPU0_FREQ "sugov_ext/up_rate_limit_us", "1000") > 0 &&
	      put(CPU0_FREQ "sugov_ext/down_rate_limit_us", "1000") > 0);
	syscall(SYS_sched_setaffinity, 0, sizeof(one), &one);
	speeds(2000, 0, &idle, &high);
	speeds(1500, 1, &low, &high);
	snprintf(b, sizeof(b), "idle %d, busy %d to %d", idle, low, high);
	show("sugov_ext speeds", b);
	check("sugov_ext: full speed under load", high == 2000000);
	check("sugov_ext: slower when idle", idle > 0 && idle < 2000000);
	put(CPU0_FREQ "scaling_max_freq", "1000000");
	speeds(500, 1, &low, &high);
	speeds(500, 1, &low, &high);
	check("sugov_ext: keeps the limit", high == 1000000);
	put(CPU0_FREQ "scaling_max_freq", "2000000");
	speeds(1000, 1, &low, &high);
	check("sugov_ext: full speed again", high == 2000000);
	syscall(SYS_sched_setaffinity, 0, sizeof(all), &all);
}

/* Most engines work in one thread and draw in another. The one that draws also
 * waits for the display here, through a helper that sleeps on a timer since the
 * frame before. */
static struct {
	sem_t start[2], done[2];
	long long begin;
	int tid;
} duo;

static void *duo_work(void *arg)
{
	duo.tid = syscall(SYS_gettid);
	for (;;) {
		sem_wait(&duo.start[0]);
		while (now_us() < duo.begin + 12000)
			;
		sem_post(&duo.done[0]);
	}
	return arg;
}

static void *duo_display(void *arg)
{
	for (;;) {
		sem_wait(&duo.start[1]);
		usleep(18000);
		sem_post(&duo.done[1]);
	}
	return arg;
}

static void duo_start(void)
{
	pthread_t t;
	int i;

	for (i = 0; i < 2; i++) {
		sem_init(&duo.start[i], 0, 0);
		sem_init(&duo.done[i], 0, 0);
		if (pthread_create(&t, NULL, i ? duo_display : duo_work, NULL))
			check("fpsgo: second thread", 0);
	}
}

/* A game that draws 30 frames a second, 10 ms of work each, and reports them
 * the way Android's libperfctl does */
static void game_test(void)
{
	struct { unsigned int tid, arg; unsigned long long buf, frame; int sf; unsigned long long id; } p = { 0 };
	unsigned long long id = (unsigned long long)getpid() << 32 | 1, run = 0;
	int fd = open("/proc/perfmgr/perf_ioctl", O_RDONLY | O_CLOEXEC);
	int i, n, v, side, peak, late, most = 0, first = boost_now();
	int count[2][5] = { 0 }, ontime = 0, high = 0;	/* [after 2 s][level] */
	char b[2048], list[700] = "", *c;
	long long next, t;

#define FRAME(nr, a) (p.tid = getpid(), p.arg = (a), p.id = id, ioctl(fd, _IOC(1, 'g', nr, 40), &p))
	check("fpsgo: frame file", fd >= 0 && sizeof(p) == 40);
#define WANTED(wait) (p.tid = getpid(), p.arg = (wait), ioctl(fd, _IOC(1, 'g', 31, 40), &p))
	check("fpsgo: wants no frames yet", WANTED(0) == 0);
	snprintf(b, sizeof(b), "%d", getpid());
	check("fpsgo: game known", put("/proc/game_opt/game_pid", b) > 0);
	/* Like the ROM's library, which sleeps in the driver until it is asked */
	alarm(20);
	for (i = v = 0; i < 3 && v <= 0; i++)
		v = WANTED(1);
	alarm(0);
	check("fpsgo: asks for the frames", v > 0 && (v & 0x10f) == 0x10f);
	sleep(2);
	get("/sys/kernel/fpsgo/xgf/xgf_record_trace_enable", b, sizeof(b));
	check("fpsgo: takes the game", b[0] == '1');

	next = now_us();
	for (i = 0; i < 240; i++) {
		FRAME(3, 1);
		FRAME(3, 0);
		peak = boost_now();
		while (now_us() < next + 10000) {
			v = boost_now();
			if (v > peak)
				peak = v;
		}
		FRAME(1, 1);
		if (i < 3) {
			/* After the first start, as FPSGO must know the thread */
			p.arg = 1;
			p.buf = id;
			p.sf = 1;
			p.id = getpid();
			usleep(2000);
			ioctl(fd, _IOC(1, 'g', 32, 40), &p);
			usleep(2000);
			p.buf = 0;
		}
		FRAME(1, 0);
		/* The emulator can stall; then a rescue is right */
		t = now_us() - next;
		late = t > 15000;
		next += 33333;
		if (next > now_us())
			usleep(next - now_us());
		else
			next = now_us();
		v = boost_now();
		if (v > peak)
			peak = v;
		if (peak > most)
			most = peak;
		count[i >= 60][peak <= 1 ? 0 : peak <= 400 ? 1 : peak <= 700 ? 2 : peak < 1000 ? 3 : 4]++;
		if (i >= 60 && !late) {
			ontime++;
			high += peak > 700;
		}
		n = strlen(list);
		if (peak > 700 && n < (int)sizeof(list) - 40)
			snprintf(list + n, sizeof(list) - n, " %d:%d/%lld%s", i, peak, t / 1000, late ? "late" : "");
	}
	get("/sys/kernel/fpsgo/xgf/xgf_runtime", b, sizeof(b));
	show("fpsgo runtime", b);
	c = strstr(b, "cpu_runtime:");
	check("fpsgo: CPU time of a frame", c && sscanf(c + 12, "%llu", &run) == 1 &&
	      run > 5000000 && run < 33000000);
	get("/sys/kernel/fpsgo/fstb/fstb_tfps_info", b, sizeof(b));
	show("fpsgo target", b);
	check("fpsgo: target of 30", !!strstr(b, "target_fps:30"));
	get("/sys/kernel/fpsgo/fbt/fbt_info", b, sizeof(b));
	show("fpsgo boost", b);
	snprintf(b, sizeof(b), "before %d, most %d", first, most);
	show("fpsgo thread", b);
	check("fpsgo: boosts the thread", most > 1 && most > first);
	for (i = 0; i < 2; i++) {
		snprintf(b, sizeof(b), "%s: none %d, to 400 %d, to 700 %d, to 999 %d, full %d",
			 i ? "later frames" : "first 60 frames", count[i][0], count[i][1],
			 count[i][2], count[i][3], count[i][4]);
		show("fpsgo levels", b);
	}
	show("fpsgo high frames (frame:boost/ms)", list);
	snprintf(b, sizeof(b), "%d of %d", high, ontime);
	show("fpsgo high without a reason", b);
	/* 10 ms of work in 33 ms needs about 300 */
	check("fpsgo: light game stays low", ontime > 90 && high * 20 <= ontime);

	/* The same game with its work in a second thread. First the one that draws
	 * waits for it, then they work side by side. */
	duo_start();
	for (side = 0; side < 2; side++) {
		next = now_us();
		for (i = n = v = 0; i < 90; i++) {
			duo.begin = now_us();
			sem_post(&duo.start[1]);
			sem_post(&duo.start[0]);
			FRAME(3, 1);
			FRAME(3, 0);
			if (!side)
				sem_wait(&duo.done[0]);
			for (t = now_us() + 1000; now_us() < t;)
				;
			sem_wait(&duo.done[1]);
			FRAME(1, 1);
			FRAME(1, 0);
			next += 33333;
			if (next > now_us())
				usleep(next - now_us());
			else
				next = now_us();
			if (i < 30)
				continue;
			get("/sys/kernel/fpsgo/xgf/xgf_runtime", b, sizeof(b));
			c = strstr(b, "cpu_runtime:");
			if (c && sscanf(c + 12, "%llu", &run) == 1)
				n += run > 8000000 && run < 33000000;
			get("/sys/kernel/fpsgo/xgf/xgf_deplist", b, sizeof(b));
			snprintf(list, sizeof(list), " %d(", duo.tid);
			v += !!strstr(b, list);
		}
		snprintf(list, sizeof(list), "counted in %d, listed in %d of 60 frames, last %llu us",
			 n, v, run / 1000);
		show("fpsgo second thread", list);
		check(side ? "fpsgo: counts a thread beside it" : "fpsgo: counts the thread that does the work", n >= 50);
		check(side ? "fpsgo: knows a thread beside it" : "fpsgo: knows that thread", v >= 50);
	}

	check("fpsgo: game ends", put("/proc/game_opt/game_pid", "0") > 0);
	sleep(3);
	get("/sys/kernel/fpsgo/xgf/xgf_record_trace_enable", b, sizeof(b));
	check("fpsgo: stops recording", b[0] == '0');
	check("fpsgo: wants no frames after it", WANTED(0) == 0);
	_exit(bad);
}

int main(void)
{
	char b[4096] = "";
	int fd, n, st = 1;
	pid_t game = -1;

	/* The same calls as Android's init, which stops if one fails */
	n = mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
	mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
	k = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	real = !access("/lh7n/real-data", F_OK);
	dlkm = access("/lh7n/dlkm", F_OK) ? 0 : access("/lh7n/expect-dlkm", F_OK) ? 1 : 2;
	fd = open("/lh7n/android", O_RDONLY | O_CLOEXEC);
	daily = fd >= 0 && read(fd, b, 1) == 1 && b[0] == '0';
	close(fd);
	b[0] = 0;
	check("mount /dev", !n);
	check("mount /proc", !mount("proc", "/proc", "proc", 0, "hidepid=2,gid=3009"));
	check("mount /sys", !mount("sysfs", "/sys", "sysfs", 0, NULL));
	check("mount selinuxfs", !mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL));
	if (!access("/lh7n/recovery", F_OK))
		recovery_test();
	if (!access("/lh7n/expect-recovery", F_OK))
		own_recovery_test();
	check("empty module list", !access("/lib/modules/modules.load", F_OK));
	check("first stage fstab", !access("/first_stage_ramdisk/fstab.mt6789", F_OK));

	mkdir("/mnt", 0755);
	check("misc node", !node("vda2", "/dev/misc"));
	fd = open("/dev/misc", O_WRONLY);
	n = fd < 0 ? -1 : (int)write(fd, "wipe", 4);
	check("write to misc is refused", n < 0);
	check("rw mount of userdata is refused", real ||
	      (!node("vda3", "/dev/userdata") &&
	       mount("/dev/userdata", "/mnt", "ext4", 0, "") && errno != ENOENT));
	n = -1;
	if (!node("loop13", "/dev/misc-copy") && (fd = open("/dev/misc-copy", O_RDWR)) >= 0) {
		n = pread(fd, b, 9, 0) == 9 && !memcmp(b, "lh7n-misc", 9);
		check("misc copy is writable", pwrite(fd, "wipe", 4, 0) == 4 && !fsync(fd));
	}
	check("misc copy matches", n == 1);
	n = -1;
	if (!node("loop12", "/dev/nvdata-copy") && (fd = open("/dev/nvdata-copy", O_RDWR)) >= 0) {
		n = pread(fd, b, 11, 0) == 11 && !memcmp(b, "lh7n-nvdata", 11);
		check("nvdata copy is writable", pwrite(fd, "wipe", 4, 0) == 4 && !fsync(fd));
	}
	check("nvdata copy matches", n == 1);
	check("nvdata node", !node("vda4", "/dev/nvdata"));
	fd = open("/dev/nvdata", O_WRONLY);
	check("write to nvdata is refused", (fd < 0 ? -1 : (int)write(fd, "wipe", 4)) < 0);
	if (real) {
		real_test();
		fd = -1;
	} else {
		check("ram node", !node("loop15", "/dev/ram0"));
		fd = open("/dev/ram0", O_RDWR);
		check("ram disk is writable", fd >= 0 && write(fd, "x", 1) == 1);
	}
	if (fd >= 0) {
		check("ram disk is 3 GiB", lseek(fd, 0, SEEK_END) == 3221225472L);
		check("ram disk keeps data", pwrite(fd, "yz", 2, 3000000000L) == 2 && !fsync(fd) &&
		      pread(fd, b, 2, 3000000000L) == 2 && b[0] == 'y' && b[1] == 'z');
	}

	ashmem_test();
	guard_test(real ? "vda4" : "vda3");

	/* vendor_a sits in super: map it writable like Android does */
	n = -1;
	if (!node("dm-0", "/dev/dm-0"))
		n = 0;
	mkdir("/newroot", 0755);
	check("mount system", n || !mount("/dev/dm-0", "/newroot", "erofs", MS_RDONLY, ""));
	mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL);
	mount("/proc", "/newroot/proc", NULL, MS_MOVE, NULL);
	mount("/sys", "/newroot/sys", NULL, MS_MOVE, NULL);
	check("switch root", !chdir("/newroot") && !mount("/newroot", "/", NULL, MS_MOVE, NULL) && !chroot("."));
	check("vendor node", !node("dm-1", "/dev/dm-1"));
	check("mount vendor", !mount("/dev/dm-1", "/vendor", "erofs", MS_RDONLY, ""));
	if (dlkm) {
		usleep(100000);
		check("vendor_dlkm node", !node("dm-2", "/dev/dm-2"));
		check("mount vendor_dlkm", !mount("/dev/dm-2", "/vendor_dlkm", "erofs", MS_RDONLY, ""));
	}
	usleep(300000);
	if (dlkm) {
		check("our vendor_dlkm", access("/vendor_dlkm/lib/modules/mali_kbase.ko", R_OK) == (dlkm == 2 ? 0 : -1));
		check("the disk's vendor_dlkm", access("/vendor_dlkm/big", R_OK) == (dlkm == 2 ? -1 : 0));
	}
	fd = open("/vendor/etc/fstab.mt6789", O_RDONLY);
	n = fd < 0 ? -1 : (int)read(fd, b, sizeof(b) - 1);
	check("vendor fstab replaced", n > 0 && (real ? !!strstr(b, "/dev/block/loop13 /misc") :
	      strstr(b, "/dev/block/loop15 /data") && !strstr(b, "by-name/userdata")));
	memset(b, 0, sizeof(b));
	fd = open("/vendor/bin/thermal_core", O_RDONLY);
	check("thermal_core replaced", fd >= 0 && read(fd, b, 8) == 8 && !memcmp(b, "new-copy", 8) &&
	      !access("/vendor/bin/thermal_core", X_OK));
	memset(b, 0, sizeof(b));
	fd = open("/system_ext/etc/init/oplusHmbirdBpfManager.rc", O_RDONLY);
	check("hmbird is oneshot", fd >= 0 && read(fd, b, sizeof(b) - 1) > 0 &&
	      !strcmp(b, "service oplusHmbirdBpfManager /x\n    oneshot\n    user root\n\n"
		      "on boot\n    setprop a 1\n"));
	fd = open("/sys/fs/selinux/enforce", O_RDWR);
	check("enforcing request accepted", fd >= 0 && write(fd, "1", 1) == 1);
	n = fd < 0 ? -1 : (int)pread(fd, b, 1, 0);
	check("enforcing", n == 1 && b[0] == '1');
	if (!access("/sys/module/lh7n_fake_cpufreq", F_OK)) {
		game = fork();
		if (!game) {
			bad = 0;
			governor_test();
			game_test();
		}
	}
	if (daily)
		daily_usb_test();
	else
		usb_test();
	if (game > 0)
		check("fpsgo test", waitpid(game, &st, 0) == game && !st);
	finish();
}
