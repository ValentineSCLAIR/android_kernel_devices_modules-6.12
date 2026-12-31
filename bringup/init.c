// SPDX-License-Identifier: GPL-2.0
/*
 * LH7n bring-up init. Loads the modules in /lh7n/modules.list one at a time,
 * logs every result to the kernel log and pmsg (both kept in ramoops), then
 * restarts. It opens only the super partition, read-only, and mounts
 * the system partitions in it read-only. Nothing else on the storage is used.
 * The kernel log is also sent over USB as a serial port (CDC ACM).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/statfs.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdlib.h>

#define MODULE_TIMEOUT_MS 20000
/* Stop before the kernel turns off unused regulators, 30 s after boot */
#define USB_END_MS 25000
#define GADGET "/sys/kernel/config/usb_gadget/lh7n"

static int kmsg = -1, pmsg = -1;

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void say(const char *fmt, ...)
{
	char b[700];
	int n, h = snprintf(b, sizeof(b), "<4>LH7N: ");
	va_list a;

	va_start(a, fmt);
	n = vsnprintf(b + h, sizeof(b) - h - 1, fmt, a);
	va_end(a);
	n = n < 0 ? h : h + n;
	if (n > (int)sizeof(b) - 2)
		n = sizeof(b) - 2;
	b[n++] = '\n';
	if (kmsg >= 0 && write(kmsg, b, n) < 0)
		;
	if (pmsg >= 0 && write(pmsg, b + 3, n - 3) < 0)
		;
}

static void put(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return;
	if (write(fd, val, strlen(val)) < 0)
		;
	close(fd);
}

/* GKI has no devtmpfs, so make the node from the number in sysfs. */
static int open_dev(const char *node, const char *sysfs)
{
	unsigned int ma, mi;
	FILE *f = fopen(sysfs, "re");

	if (!f)
		return -1;
	if (fscanf(f, "%u:%u", &ma, &mi) == 2)
		mknod(node, S_IFCHR | 0600, makedev(ma, mi));
	fclose(f);
	return open(node, O_WRONLY | O_CLOEXEC);
}

static void show_file(const char *tag, const char *path)
{
	char line[400];
	FILE *f = fopen(path, "re");

	if (!f) {
		say("%s: cannot read %s (%s)", tag, path, strerror(errno));
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = 0;
		say("%s: %s", tag, line);
	}
	fclose(f);
}

static void show_dir(const char *path, const char *attr)
{
	char out[600] = "", p[500], v[64];
	struct dirent *e;
	size_t used = 0;
	DIR *d = opendir(path);

	if (!d) {
		say("DIR %s: %s", path, strerror(errno));
		return;
	}
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		v[0] = 0;
		if (attr) {
			FILE *f;

			snprintf(p, sizeof(p), "%s/%s/%s", path, e->d_name, attr);
			f = fopen(p, "re");
			if (f) {
				if (fgets(v, sizeof(v), f))
					v[strcspn(v, "\n")] = 0;
				fclose(f);
			}
		}
		if (used + strlen(e->d_name) + strlen(v) + 4 > sizeof(out)) {
			say("DIR %s: %s", path, out);
			used = 0;
			out[0] = 0;
		}
		used += snprintf(out + used, sizeof(out) - used, "%s%s%s ",
				 e->d_name, v[0] ? "=" : "", v);
	}
	closedir(d);
	say("DIR %s: %s", path, out);
}

/* Parameters for modules that need other values than their own. rt9471: 2 A
 * for wall chargers, 10 W, what LH7n's own settings allow; a PC still gets
 * 500 mA. */
static const char *params_of(const char *name)
{
	const char *base = strrchr(name, '/');

	return strcmp(base ? base + 1 : name, "rt9471.ko") ? "" : "max_ma=2000";
}

/* Loads in a child, so a module that hangs does not stop the others. */
static int load(const char *name)
{
	char path[300];
	long t0 = now_ms();
	pid_t pid;
	int st;

	say("LOAD %s", name);
	pid = fork();
	if (pid == 0) {
		int fd;

		snprintf(path, sizeof(path), "%s%s", name[0] == '/' ? "" : "/lh7n/modules/", name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			_exit(errno & 0xff);
		_exit(syscall(SYS_finit_module, fd, params_of(name), 0) ? errno & 0xff : 0);
	}
	if (pid < 0) {
		say("RESULT FAIL %s fork %s", name, strerror(errno));
		return -1;
	}
	while (waitpid(pid, &st, WNOHANG) == 0) {
		if (now_ms() - t0 > MODULE_TIMEOUT_MS) {
			say("RESULT HANG %s after %ld ms", name, now_ms() - t0);
			return -1;
		}
		usleep(2000);
	}
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
		say("RESULT OK %s %ld ms", name, now_ms() - t0);
		return 0;
	}
	if (WIFSIGNALED(st))
		say("RESULT FAIL %s signal %d", name, WTERMSIG(st));
	else
		say("RESULT FAIL %s errno %d (%s)", name, WEXITSTATUS(st),
		    strerror(WEXITSTATUS(st)));
	return -1;
}

static void usb_start(void)
{
	char udc[256] = "";
	struct dirent *e;
	int i, fd;
	DIR *d;

	for (i = 0; i < 30 && !udc[0]; i++) {
		d = opendir("/sys/class/udc");
		while (d && (e = readdir(d)))
			if (e->d_name[0] != '.')
				snprintf(udc, sizeof(udc), "%s", e->d_name);
		if (d)
			closedir(d);
		if (!udc[0])
			usleep(100000);
	}
	if (!udc[0]) {
		say("USB no controller");
		return;
	}
	mount("configfs", "/sys/kernel/config", "configfs", 0, "");
	/* Android only listens to the first gadget, android0. With the serial link
	 * there, it took "serial off" for a pulled cable and ended file transfer. */
	mkdir("/sys/kernel/config/usb_gadget/g1", 0770);
	if (mkdir(GADGET, 0755)) {
		say("USB gadget: %s", strerror(errno));
		return;
	}
	put(GADGET "/idVendor", "0x1d6b");
	put(GADGET "/idProduct", "0x0104");
	put(GADGET "/bDeviceClass", "0x02");
	mkdir(GADGET "/strings/0x409", 0755);
	put(GADGET "/strings/0x409/manufacturer", "LH7n");
	put(GADGET "/strings/0x409/product", "LH7n bring-up log");
	put(GADGET "/strings/0x409/serialnumber", "bringup");
	mkdir(GADGET "/configs/c.1", 0755);
	if (mkdir(GADGET "/functions/acm.0", 0755) ||
	    symlink(GADGET "/functions/acm.0", GADGET "/configs/c.1/acm.0")) {
		say("USB serial function: %s", strerror(errno));
		return;
	}
	fd = open(GADGET "/UDC", O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, udc, strlen(udc)) < 0)
		say("USB bind to %s: %s", udc, strerror(errno));
	else
		say("USB serial on %s", udc);
	if (fd >= 0)
		close(fd);
}

/* Sends the kernel log from its start, until USB_END_MS after boot. */
static void usb_send_log(void)
{
	static char b[8192];
	struct termios t;
	long total = 0;
	ssize_t n, w, off;
	int in, out;

	out = open_dev("/dev/ttyGS0", "/sys/class/tty/ttyGS0/dev");
	in = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (out < 0 || in < 0) {
		say("USB serial port not available");
		return;
	}
	fcntl(out, F_SETFL, O_NONBLOCK);
	if (!tcgetattr(out, &t)) {
		cfmakeraw(&t);
		tcsetattr(out, TCSANOW, &t);
	}
	while (now_ms() < USB_END_MS) {
		n = read(in, b, sizeof(b));
		if (n <= 0) {
			if (n < 0 && errno == EPIPE)
				continue; /* old records were overwritten */
			usleep(20000);
			continue;
		}
		for (off = 0; off < n && now_ms() < USB_END_MS;) {
			w = write(out, b + off, n - off);
			if (w > 0) {
				off += w;
				total += w;
			} else {
				usleep(2000);
			}
		}
	}
	say("USB log bytes %ld", total);
}

/* Android logical partitions (liblp metadata 10.x, slot 0) */
#define LP_GEOMETRY_MAGIC 0x616c4467
#define LP_HEADER_MAGIC 0x414c5030
#define LP_METADATA_OFFSET 12288
#define LP_MAX_EXTENTS 16

struct lp_table {
	uint32_t offset, count, size;
} __attribute__((packed));

struct lp_header {
	uint32_t magic;
	uint16_t major, minor;
	uint32_t header_size;
	uint8_t header_sum[32];
	uint32_t tables_size;
	uint8_t tables_sum[32];
	struct lp_table parts, extents, groups, devices;
} __attribute__((packed));

struct lp_part {
	char name[36];
	uint32_t attributes, first_extent, extents, group;
} __attribute__((packed));

struct lp_extent {
	uint64_t sectors;
	uint32_t type;
	uint64_t start;
	uint32_t source;
} __attribute__((packed));

static int dm_call(int ctl, unsigned long cmd, struct dm_ioctl *d, const char *name)
{
	d->version[0] = DM_VERSION_MAJOR;
	d->data_start = sizeof(*d);
	snprintf(d->name, sizeof(d->name), "%s", name);
	return ioctl(ctl, cmd, d);
}

/* QEMU only: map without the read-only flag and do not mount, like Android */
static int map_only;

/* Creates a read-only linear mapping and its node /dev/lp-NAME. */
static int dm_map(int ctl, dev_t super, const char *name,
		  const struct lp_extent *x, uint32_t n)
{
	static char b[8192] __attribute__((aligned(8)));
	struct dm_ioctl *d = (void *)b;
	uint64_t at = 0;
	size_t pos = sizeof(*d);
	char node[80];
	uint32_t k;

	memset(b, 0, sizeof(b));
	d->data_size = sizeof(b);
	if (dm_call(ctl, DM_DEV_CREATE, d, name))
		return -1;
	snprintf(node, sizeof(node), "/dev/lp-%s", name);
	mknod(node, S_IFBLK | 0400,
	      makedev((d->dev >> 8) & 0xfff, (d->dev & 0xff) | ((d->dev >> 12) & 0xfff00)));

	memset(b, 0, sizeof(b));
	d->data_size = sizeof(b);
	d->flags = map_only ? 0 : DM_READONLY_FLAG;
	d->target_count = n;
	for (k = 0; k < n; k++) {
		struct dm_target_spec *t = (void *)(b + pos);
		char *arg = (char *)(t + 1);

		t->sector_start = at;
		t->length = x[k].sectors;
		strcpy(t->target_type, "linear");
		snprintf(arg, 64, "%u:%u %llu", major(super), minor(super),
			 (unsigned long long)x[k].start);
		t->next = sizeof(*t) + 64;
		pos += t->next;
		at += x[k].sectors;
	}
	if (dm_call(ctl, DM_TABLE_LOAD, d, name))
		return -1;
	memset(b, 0, sizeof(b));
	d->data_size = sizeof(b);
	d->flags = map_only ? 0 : DM_READONLY_FLAG;
	return dm_call(ctl, DM_DEV_SUSPEND, d, name); /* no suspend flag: resume */
}

static void show_props(const char *path)
{
	static const char *const want[] = {
		"ro.build.version.release=", "ro.system.build.version.release=",
		"ro.system.build.id=", "ro.vendor.build.version.release=",
		"ro.product.vendor.device=", "ro.test=",
	};
	char line[400];
	size_t k;
	FILE *f = fopen(path, "re");

	if (!f)
		return;
	while (fgets(line, sizeof(line), f))
		for (k = 0; k < sizeof(want) / sizeof(want[0]); k++)
			if (!strncmp(line, want[k], strlen(want[k]))) {
				line[strcspn(line, "\n")] = 0;
				say("PROP %s", line);
			}
	fclose(f);
}

/* Reads the logical partition table; maps and mounts everything if ctl >= 0. */
static int super_partitions(int fd, dev_t dev, int ctl)
{
	static char m[65536] __attribute__((aligned(8)));
	struct lp_header *h = (void *)m;
	struct lp_extent x[LP_MAX_EXTENTS];
	uint32_t geometry[1], p, k;
	const char *t;
	int mounted = 0;

	/* Primary, then backup copy, like liblp. The primary is damaged on this phone. */
	if ((pread(fd, geometry, 4, 4096) != 4 || geometry[0] != LP_GEOMETRY_MAGIC) &&
	    (pread(fd, geometry, 4, 8192) != 4 || geometry[0] != LP_GEOMETRY_MAGIC)) {
		say("SUPER no geometry");
		return -1;
	}
	if (pread(fd, m, sizeof(m), LP_METADATA_OFFSET) != sizeof(m) ||
	    h->magic != LP_HEADER_MAGIC || h->major != 10 ||
	    h->parts.size != sizeof(struct lp_part) ||
	    h->extents.size != sizeof(struct lp_extent) ||
	    h->header_size > 4096 || h->tables_size > sizeof(m) - h->header_size ||
	    h->parts.count > 64 || h->extents.count > 256 ||
	    h->parts.offset + h->parts.count * sizeof(struct lp_part) > h->tables_size ||
	    h->extents.offset + h->extents.count * sizeof(struct lp_extent) > h->tables_size) {
		say("SUPER unexpected metadata");
		return -1;
	}
	t = m + h->header_size;
	for (p = 0; p < h->parts.count; p++) {
		struct lp_part q;
		uint64_t total = 0;
		char name[37] = "", dir[80], node[80], path[160];

		memcpy(&q, t + h->parts.offset + p * sizeof(q), sizeof(q));
		memcpy(name, q.name, 36);
		if (!q.extents || q.extents > LP_MAX_EXTENTS ||
		    q.first_extent + q.extents > h->extents.count) {
			say("SUPER %s: %u extents, skipped", name, q.extents);
			continue;
		}
		memcpy(x, t + h->extents.offset + q.first_extent * sizeof(x[0]),
		       q.extents * sizeof(x[0]));
		for (k = 0; k < q.extents; k++) {
			total += x[k].sectors;
			if (x[k].type || x[k].source)
				break;
			if (ctl < 0)
				say("SUPER %s extent %u: %llu sectors at %llu", name, k,
				    (unsigned long long)x[k].sectors,
				    (unsigned long long)x[k].start);
		}
		if (k < q.extents) {
			say("SUPER %s: not linear, skipped", name);
			continue;
		}
		if (ctl < 0)
			continue;
		if (dm_map(ctl, dev, name, x, q.extents)) {
			say("SUPER map %s: %s", name, strerror(errno));
			continue;
		}
		if (map_only)
			continue;
		snprintf(node, sizeof(node), "/dev/lp-%s", name);
		snprintf(dir, sizeof(dir), "/mnt/%s", name);
		mkdir("/mnt", 0755);
		mkdir(dir, 0755);
		if (mount(node, dir, "erofs", MS_RDONLY | MS_NOATIME, "")) {
			say("SUPER mount %s: %s", name, strerror(errno));
			continue;
		}
		mounted++;
		snprintf(path, sizeof(path), "%s/big", dir);
		if (!access(path, F_OK)) { /* QEMU test disk */
			int bf = open(path, O_RDONLY | O_CLOEXEC);
			static char c[65536];
			long sum = 0;
			ssize_t r;

			while ((r = read(bf, c, sizeof(c))) > 0)
				sum += r;
			say("SUPER big file %ld bytes %s", sum, r ? "ERROR" : "ok");
			close(bf);
		}
		say("SUPER mounted %s read-only, %llu sectors", name,
		    (unsigned long long)total);
		snprintf(path, sizeof(path), "%s/system/build.prop", dir);
		show_props(path);
		snprintf(path, sizeof(path), "%s/build.prop", dir);
		show_props(path);
	}
	return mounted;
}

static void read_speed(int fd)
{
	const size_t len = 4 << 20;
	char *b = malloc(len);
	long t0 = now_ms(), total = 0;
	ssize_t n;

	while (b && total < 256 && now_ms() - t0 < 4000) {
		n = pread(fd, b, len, (off_t)(total + 1) << 20);
		if (n != (ssize_t)len) {
			if (n < 0)
				say("SUPER read error at %ld MiB: %s", total, strerror(errno));
			break;
		}
		total += 4;
	}
	free(b);
	say("SUPER read %ld MiB in %ld ms", total, now_ms() - t0);
}

static void storage_test(void)
{
	char path[400], line[200], node[] = "/dev/super";
	unsigned int ma = 0, mi = 0;
	int fd, ctl, n;
	struct dirent *e;
	FILE *f;
	DIR *d = opendir("/sys/class/block");

	while (d && !ma && (e = readdir(d))) {
		int hit = 0;

		snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", e->d_name);
		f = fopen(path, "re");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f))
			hit |= !strcmp(line, "PARTNAME=super\n");
		fclose(f);
		snprintf(path, sizeof(path), "/sys/class/block/%s/dev", e->d_name);
		if (hit && (f = fopen(path, "re"))) {
			if (fscanf(f, "%u:%u", &ma, &mi) != 2)
				ma = 0;
			fclose(f);
		}
	}
	if (d)
		closedir(d);
	if (!ma) {
		say("SUPER not found");
		return;
	}
	mknod(node, S_IFBLK | 0400, makedev(ma, mi));
	fd = open(node, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		say("SUPER open: %s", strerror(errno));
		return;
	}
	ctl = open_dev("/dev/dm-control", "/sys/class/misc/device-mapper/dev");
	if (ctl < 0) {
		say("SUPER no device mapper");
	} else {
		n = super_partitions(fd, makedev(ma, mi), ctl);
		say("SUPER mounted %d partitions", n);
		close(ctl);
	}
	if (!map_only)
		read_speed(fd);
	close(fd);
}

static void restart_to(const char *mode)
{
	sleep(1);
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_RESTART2, mode);
	reboot(RB_AUTOBOOT);
}

static void restart_bootloader(void)
{
	restart_to("bootloader");
}

static int file_has(const char *path, const char *text)
{
	static char b[16384];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);

	if (fd >= 0)
		close(fd);
	b[n > 0 ? n : 0] = 0;
	return !!strstr(b, text);
}

static int normal_boot(void)
{
	return file_has("/proc/bootconfig", "androidboot.force_normal_boot = \"1\"") ||
	       file_has("/proc/cmdline", "androidboot.force_normal_boot=1");
}

/* Finds a partition by its name. Returns how many have it, dev gets its name. */
static int find_part(const char *part, char dev[80], unsigned int *ma, unsigned int *mi)
{
	char path[400], name[80];
	struct dirent *e;
	int found = 0;
	DIR *d = opendir("/sys/class/block");

	snprintf(name, sizeof(name), "PARTNAME=%s\n", part);
	while (d && (e = readdir(d))) {
		FILE *f;

		snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", e->d_name);
		if (!file_has(path, name))
			continue;
		snprintf(path, sizeof(path), "/sys/class/block/%s/dev", e->d_name);
		f = fopen(path, "re");
		if (f && fscanf(f, "%u:%u", ma, mi) == 2) {
			snprintf(dev, 80, "%.79s", e->d_name);
			found++;
		}
		if (f)
			fclose(f);
	}
	if (d)
		closedir(d);
	return found;
}

/* The image has this file if Android may use the real /data and /metadata. */
#define REAL_DATA "/lh7n/real-data"
#define GUARD_ALLOW "/sys/module/lh7n_guard/parameters/allow"

/* The partitions that stay writable, and their disk (the guard refuses writes
 * to the disk itself, but a partition of a read-only disk is read-only too) */
static char writable[4][80];

static int real_data(void)
{
	return !access(REAL_DATA, F_OK);
}

static int guard_allow(const char *what)
{
	int fd = open(GUARD_ALLOW, O_WRONLY | O_CLOEXEC);
	int ok = fd >= 0 && write(fd, what, strlen(what)) == (ssize_t)strlen(what);

	if (!ok)
		say("PROTECT guard %s: %s", what, strerror(errno));
	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

/* Lets the guard module pass writes to /data, /metadata and frp, and nothing
 * else. Android keeps the factory reset lock in frp: read-only, the lock stays on
 * for ever and no app can be installed. */
static int allow_data(void)
{
	static const char *const parts[] = { "userdata", "metadata", "frp" };
	unsigned int ma, mi;
	char text[40], disk[80];
	size_t k;

	for (k = 0; real_data() && k < 3; k++) {
		int n = find_part(parts[k], writable[k], &ma, &mi);

		if (k == 2 && !n) {
			say("PROTECT no frp");
			break;
		}
		if (n != 1) {
			say("PROTECT not exactly one %s", parts[k]);
			return -1;
		}
		snprintf(text, sizeof(text), "%u:%u", ma, mi);
		snprintf(disk, sizeof(disk), "%.*s",
			 (int)strcspn(writable[k], "0123456789"), writable[k]);
		if (k && strcmp(disk, writable[3])) {
			say("PROTECT data on two disks");
			return -1;
		}
		strcpy(writable[3], disk);
		if (guard_allow(text))
			return -1;
		say("PROTECT %s is %s, writable", parts[k], writable[k]);
	}
	/* A test image without the guard has no real partition in its fstab */
	return !real_data() && access("/sys/module/lh7n_guard", F_OK) ? 0 : guard_allow("lock");
}

/* Marks every disk and partition of the phone read-only, except the writable
 * ones and, with the guard, the SD card: Android may write to that. Returns the
 * number done, or -1 if one could not be protected. */
static int protect_storage(void)
{
	char path[400], node[300], ro[8];
	struct dirent *e;
	int n = 0, bad = 0, fd, one = 1;
	DIR *d = opendir("/sys/class/block");

	while (d && (e = readdir(d))) {
		unsigned int ma, mi;
		FILE *f;

		if (strncmp(e->d_name, "sd", 2) && strncmp(e->d_name, "vd", 2) &&
		    (strncmp(e->d_name, "mmcblk", 6) ||
		     !access("/sys/module/lh7n_guard", F_OK)))
			continue;
		if (!strcmp(e->d_name, writable[0]) || !strcmp(e->d_name, writable[1]) ||
		    !strcmp(e->d_name, writable[2]) || !strcmp(e->d_name, writable[3]))
			continue;
		snprintf(path, sizeof(path), "/sys/class/block/%s/dev", e->d_name);
		f = fopen(path, "re");
		if (!f || fscanf(f, "%u:%u", &ma, &mi) != 2) {
			if (f)
				fclose(f);
			bad++;
			continue;
		}
		fclose(f);
		snprintf(node, sizeof(node), "/dev/ro-%s", e->d_name);
		mknod(node, S_IFBLK | 0400, makedev(ma, mi));
		fd = open(node, O_RDONLY | O_CLOEXEC);
		if (fd < 0 || ioctl(fd, BLKROSET, &one))
			say("PROTECT %s: %s", e->d_name, strerror(errno));
		if (fd >= 0)
			close(fd);
		snprintf(path, sizeof(path), "/sys/class/block/%s/ro", e->d_name);
		f = fopen(path, "re");
		if (f && fgets(ro, sizeof(ro), f) && ro[0] == '1')
			n++;
		else
			bad++;
		if (f)
			fclose(f);
	}
	if (d)
		closedir(d);
	say("PROTECT read-only %d, failed %d", n, bad);
	return bad ? -1 : n;
}

/* Backs a loop device with an empty file in RAM. The bootloader drops our
 * command line, so the size of /dev/ram0 cannot be changed. */
static int ram_disk(const char *loop, off_t size)
{
	char path[100], node[100];
	unsigned int ma, mi;
	long sectors = 0;
	int file, fd, ret;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/block/%s/dev", loop);
	f = fopen(path, "re");
	if (!f || fscanf(f, "%u:%u", &ma, &mi) != 2)
		return -1;
	fclose(f);
	snprintf(node, sizeof(node), "/dev/%s", loop);
	mknod(node, S_IFBLK | 0600, makedev(ma, mi));
	snprintf(path, sizeof(path), "/lh7n-ram/%s", loop);
	file = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	fd = open(node, O_RDWR | O_CLOEXEC);
	ret = file < 0 || fd < 0 || ftruncate(file, size) || ioctl(fd, LOOP_SET_FD, file);
	if (ret)
		say("ANDROID %s: %s", loop, strerror(errno));
	if (file >= 0)
		close(file);
	if (fd >= 0)
		close(fd);
	snprintf(path, sizeof(path), "/sys/class/block/%s/size", loop);
	f = fopen(path, "re");
	if (f && fscanf(f, "%ld", &sectors) != 1)
		sectors = 0;
	if (f)
		fclose(f);
	return ret || sectors != size / 512 ? -1 : 0;
}

/* Android's boot control needs /misc: give it a copy in RAM. */
/* Returns 1 if there is no such partition. */
static int part_copy(const char *part, const char *loop)
{
	static char b[1 << 20];
	char node[80], dev[80];
	unsigned int ma = 0, mi = 0;
	int in, out, ret = -1;
	off_t size, done = 0;
	ssize_t n;

	if (!find_part(part, dev, &ma, &mi))
		return 1;
	snprintf(node, sizeof(node), "/dev/ro-%s", part);
	mknod(node, S_IFBLK | 0400, makedev(ma, mi));
	in = open(node, O_RDONLY | O_CLOEXEC);
	size = in < 0 ? -1 : lseek(in, 0, SEEK_END);
	if (size >= 4096 && size <= 64 << 20 && !ram_disk(loop, size)) {
		snprintf(node, sizeof(node), "/dev/%s", loop);
		out = open(node, O_WRONLY | O_CLOEXEC);
		while (out >= 0 && done < size &&
		       (n = pread(in, b, sizeof(b), done)) > 0 &&
		       pwrite(out, b, n, done) == n)
			done += n;
		if (out >= 0 && done == size && !fsync(out))
			ret = 0;
		if (out >= 0)
			close(out);
	}
	if (in >= 0)
		close(in);
	say("ANDROID %s copy %ld of %ld bytes", part, (long)done, (long)size);
	return ret;
}

/* The only real partitions an fstab may name are /data and /metadata, and only
 * in an image that is made for them. */
static int fstab_ok(const char *fstab)
{
	const char *p = fstab;
	int n = 0;

	while ((p = strstr(p, "by-name"))) {
		p++;
		n++;
	}
	if (!real_data())
		return !n;
	return n == 2 && strstr(fstab, "/dev/block/by-name/userdata") &&
	       strstr(fstab, "/dev/block/by-name/metadata") &&
	       !access("/sys/module/lh7n_guard", F_OK);
}

/* The image has this file ("SIZE CRC32") if Android shall get our vendor_dlkm
 * from DLKM_IMAGE on /metadata, in place of the partition with 5.10's modules.
 * Then MODULES_LATE lists the modules that it holds; they are also in this
 * image, for the case that the file is missing or wrong. */
#define DLKM_SUM "/lh7n/dlkm"
#define DLKM_IMAGE "/lh7n-meta/lh7n/vendor_dlkm.img"
#define DLKM_LOOP "loop5"
#define MODULES_LATE "/lh7n/modules.late"

static dev_t dlkm_dev;

static uint32_t crc32_add(uint32_t c, const unsigned char *p, size_t n)
{
	int k;

	while (n--)
		for (c ^= *p++, k = 0; k < 8; k++)
			c = c >> 1 ^ (c & 1 ? 0xedb88320 : 0);
	return c;
}

/* Copies the file to a loop device in RAM. Only if the copy is right, Android
 * gets it. Reads /metadata without its journal: nothing is written. */
static int dlkm_copy(void)
{
	static unsigned char b[1 << 20];
	char dev[80], node[80] = "/dev/ro-metadata", path[200];
	unsigned int ma, mi, want, crc = ~0u;
	long size, done = 0, back = 0;
	int in = -1, out = -1, ret = -1;
	struct stat st;
	ssize_t n;
	FILE *f = fopen(DLKM_SUM, "re");

	if (!f)
		return -1;
	n = fscanf(f, "%ld %x", &size, &want);
	fclose(f);
	if (n != 2 || size < 4096 || size > 64 << 20 || find_part("metadata", dev, &ma, &mi) != 1)
		return -1;
	mknod(node, S_IFBLK | 0400, makedev(ma, mi));
	mkdir("/lh7n-meta", 0700);
	if (mount(node, "/lh7n-meta", "ext4", MS_RDONLY, "noload")) {
		say("DLKM metadata: %s", strerror(errno));
		return -1;
	}
	in = open(DLKM_IMAGE, O_RDONLY | O_CLOEXEC);
	if (in < 0 || fstat(in, &st) || st.st_size != size || ram_disk(DLKM_LOOP, size)) {
		say("DLKM no usable image: %s", in < 0 ? strerror(errno) : "size");
		goto end;
	}
	out = open("/dev/" DLKM_LOOP, O_RDWR | O_CLOEXEC);
	while (out >= 0 && (n = read(in, b, sizeof(b))) > 0 && write(out, b, n) == n)
		done += n;
	if (done == size && !fsync(out))
		while (back < size && (n = pread(out, b, sizeof(b), back)) > 0) {
			crc = crc32_add(crc, b, n);
			back += n;
		}
	if (back == size && ~crc == want && !fstat(out, &st)) {
		dlkm_dev = st.st_rdev;
		ret = 0;
	}
	snprintf(path, sizeof(path), "%ld of %ld bytes, crc %08x, want %08x", back, size, ~crc, want);
	say("DLKM %s: %s", ret ? "WRONG IMAGE" : "image ok", path);
end:
	if (in >= 0)
		close(in);
	if (out >= 0)
		close(out);
	umount("/lh7n-meta");
	return ret;
}

/* Prepares our vendor_dlkm, or else loads its modules here. */
static void dlkm_prepare(void)
{
	char line[256];
	int ok = 0, bad = 0;
	FILE *f;

	if (access(DLKM_SUM, F_OK) || !dlkm_copy())
		return;
	f = fopen(MODULES_LATE, "re");
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (line[0])
			load(line) ? bad++ : ok++;
	}
	if (f)
		fclose(f);
	say("DLKM not used, modules loaded here: ok %d failed %d", ok, bad);
}

/* In Android's root: puts our vendor_dlkm over the mounted one. Android's
 * second stage starts after that mount, and loads the modules 2 s later. */
static void dlkm_show(void)
{
	struct stat root, st;
	int i;

	if (!dlkm_dev)
		return;
	mknod("/dev/.lh7n-dlkm", S_IFBLK | 0400, dlkm_dev);
	for (i = 0; i < 10000; i++, usleep(500))
		if (!stat("/", &root) && !stat("/vendor_dlkm", &st) && st.st_dev != root.st_dev)
			break;
	if (i == 10000 || mount("/dev/.lh7n-dlkm", "/vendor_dlkm", "erofs", MS_RDONLY | MS_NOATIME, "")) {
		/* Without its modules there would not even be a picture */
		say("DLKM mount: %s, stopping", i == 10000 ? "no partition" : strerror(errno));
		restart_bootloader();
	}
	say("DLKM in place at %ld ms", now_ms());
}

/* A root shell on the USB serial port, in Android's mount namespace. */
static pid_t serial_shell(int proc)
{
	static char *const env[] = {
		"PATH=/product/bin:/apex/com.android.runtime/bin:/system/bin:/system_ext/bin:/vendor/bin",
		"ANDROID_ROOT=/system", "ANDROID_DATA=/data", "HOME=/", "TERM=dumb", NULL
	};
	static char *const env_recovery[] = {
		"PATH=/sbin:/system/bin", "LD_LIBRARY_PATH=/system/lib64:/vendor/lib64:/vendor/lib64/hw",
		"ANDROID_ROOT=/system", "ANDROID_DATA=/data", "HOME=/", "TERM=dumb", NULL
	};
	pid_t pid = fork();
	int fd;

	if (pid)
		return pid;
	setsid();
	fd = openat(proc, "1/ns/mnt", O_RDONLY | O_CLOEXEC);
	if (fd >= 0)
		setns(fd, CLONE_NEWNS);
	if (chdir("/"))
		;
	fd = open("/dev/.lh7n-tty", O_RDWR);
	if (fd < 0)
		_exit(1);
	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	if (fd > 2)
		close(fd);
	execle("/system/bin/sh", "sh", (char *)NULL, access("/lh7n/recovery", F_OK) ? env : env_recovery);
	_exit(127);
}

#define MGLRU "/sys/kernel/mm/lru_gen/enabled"
#define THERMAL "/vendor/bin/thermal_core"
#define THERMAL_COPY "/dev/.lh7n-thermal_core"

/*
 * The vendor's thermal_core only runs on 5.10. If the image has a copy without
 * that check, put it over the original. label gets the original's SELinux label.
 */
static void replace_thermal(const char *data, size_t len, char *label, size_t max)
{
	ssize_t n;
	int fd;

	if (!len)
		return;
	n = getxattr(THERMAL, "security.selinux", label, max - 1);
	label[n > 0 ? n : 0] = 0;
	fd = open(THERMAL_COPY, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
	if (fd < 0 || write(fd, data, len) != (ssize_t)len || fchmod(fd, 0755) ||
	    close(fd) || mount(THERMAL_COPY, THERMAL, NULL, MS_BIND, NULL))
		say("ANDROID thermal_core: %s", strerror(errno));
	else
		say("ANDROID thermal_core replaced, label %s", label);
}

#define HMBIRD_RC "/system_ext/etc/init/oplusHmbirdBpfManager.rc"
#define HMBIRD_COPY "/dev/.lh7n-hmbird.rc"

/*
 * OPlus's scheduler manager needs a library from an APEX that ports lack. It
 * exits at once then, and Android starts it again every 5 s for ever. Make it a
 * oneshot service: one try, so it still works where the library exists.
 */
static void hmbird_once(void)
{
	static const char service[] = "service oplusHmbirdBpfManager ";
	static const char oneshot[] = "    oneshot\n";
	char b[4096], *at, *rest;
	ssize_t n;
	int fd, i;

	/* system_ext is mounted a little after vendor; other ROMs lack the file */
	for (i = 0; i < 1000 && access(HMBIRD_RC, F_OK); i++)
		usleep(1000);
	fd = open(HMBIRD_RC, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0 || n == sizeof(b) - 1)
		return;
	b[n] = 0;
	at = strstr(b, service);
	rest = at ? strchr(at, '\n') : NULL;
	if (!rest || strstr(b, "oneshot"))
		return;
	rest++;
	fd = open(HMBIRD_COPY, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || write(fd, b, rest - b) != rest - b ||
	    write(fd, oneshot, strlen(oneshot)) != (ssize_t)strlen(oneshot) ||
	    write(fd, rest, strlen(rest)) != (ssize_t)strlen(rest) || fchmod(fd, 0644) ||
	    close(fd) || mount(HMBIRD_COPY, HMBIRD_RC, NULL, MS_BIND, NULL))
		say("ANDROID hmbird: %s", strerror(errno));
	else
		say("ANDROID hmbird set to one try at %ld ms", now_ms());
}

static int usb_bind(const char *gadget, const char *udc);

#define USB_ANDROID "/dev/.lh7n-usb"
#define USB_SERIAL "/data/local/tmp/lh7n-serial"

/* The USB_ANDROID file gives the port to Android until USB_SERIAL, which adb
 * can create, or removing the first file asks for the serial link again.
 * Without it: Android has set up another USB mode than adb. */
static int android_wants_usb(void)
{
	char path[300], to[300];
	struct dirent *e;
	int want = 0;
	ssize_t n;
	DIR *d;

	if (!access(USB_SERIAL, F_OK)) {
		unlink(USB_ANDROID);
		unlink(USB_SERIAL);
	}
	if (!access(USB_ANDROID, F_OK))
		return 1;
	d = opendir("/config/usb_gadget/g1/configs/b.1");
	while (d && (e = readdir(d))) {
		snprintf(path, sizeof(path), "/config/usb_gadget/g1/configs/b.1/%.200s", e->d_name);
		n = readlink(path, to, sizeof(to) - 1);
		if (n <= 0)
			continue;
		to[n] = 0;
		if (!strstr(to, "/ffs.adb") && !strstr(to, "/acm."))
			want = 1;
	}
	if (d)
		closedir(d);
	return want;
}

/* Android has set up its USB functions, but they are not connected to the port. */
static int android_usb_idle(void)
{
	char b[80];
	struct dirent *e;
	int fd, links = 0;
	ssize_t n;
	DIR *d;

	fd = open("/config/usb_gadget/g1/UDC", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, b, sizeof(b));
	close(fd);
	if (n < 0 || n > 1) /* only a line end if it is not connected */
		return 0;
	d = opendir("/config/usb_gadget/g1/configs/b.1");
	while (d && (e = readdir(d)))
		links += e->d_type == DT_LNK;
	if (d)
		closedir(d);
	return links > 0;
}

/* Runs next to Android: swaps the vendor fstab, gives a shell, ends the test.
 * With limit 0 (daily use) there is no shell and no end, and the USB port is
 * Android's from the start. */
static void android_helper(int proc, const char *fstab, size_t len, long limit_s,
			   const char *thermal, size_t thermal_len)
{
	char label[128] = "", now[128];
	ssize_t n;
	unsigned int ma = 0, mi = 0;
	struct statfs s;
	int fd, i, up, found = 0, serial = 1, idle = 0, mglru = 0;
	char udc[64] = "";
	struct dirent *e;
	pid_t shell = -1;
	DIR *d;
	FILE *f;

	f = fopen("/sys/class/tty/ttyGS0/dev", "re");
	if (f) {
		if (fscanf(f, "%u:%u", &ma, &mi) != 2)
			ma = 0;
		fclose(f);
	}
	put("/proc/self/oom_score_adj", "-1000");
	for (i = 0; i < 60000; i++) {
		fd = openat(proc, "1/root/vendor/etc/fstab.mt6789", O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			up = !fstatfs(fd, &s) && s.f_type == 0xE0F5E1E2;
			close(fd);
			if (up) {
				found = 1;
				break;
			}
		}
		if (now_ms() > (limit_s ? limit_s : 120) * 1000)
			break;
		usleep(500);
	}
	fd = openat(proc, "1/root", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (!found || fd < 0 || fchdir(fd) || chroot(".") || chdir("/")) {
		say("ANDROID system not mounted, stopping");
		restart_bootloader();
	}
	close(fd);
	fd = open("/dev/.lh7n-fstab", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || write(fd, fstab, len) != (ssize_t)len || close(fd) ||
	    mount("/dev/.lh7n-fstab", "/vendor/etc/fstab.mt6789", NULL, MS_BIND, NULL)) {
		/* The original one would use the real /data */
		say("ANDROID fstab: %s, stopping", strerror(errno));
		restart_bootloader();
	}
	say("ANDROID fstab replaced at %ld ms", now_ms());
	dlkm_show();
	replace_thermal(thermal, thermal_len, label, sizeof(label));
	hmbird_once();
	if (ma)
		mknod("/dev/.lh7n-tty", S_IFCHR | 0600, makedev(ma, mi));
	d = opendir("/sys/class/udc");
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.')
			snprintf(udc, sizeof(udc), "%.60s", e->d_name);
	if (d)
		closedir(d);
	for (;;) {
		up = now_ms() / 1000;
		/* Only sticks once Android has loaded its SELinux policy */
		if (label[0]) {
			n = getxattr(THERMAL_COPY, "security.selinux", now, sizeof(now) - 1);
			now[n > 0 ? n : 0] = 0;
			if (strcmp(now, label))
				setxattr(THERMAL_COPY, "security.selinux", label, strlen(label) + 1, 0);
		}
		/* Something in the ROM turns MGLRU off during the start. Only once,
		 * so that it can still be turned off for a comparison. */
		if (!mglru && up >= 60) {
			mglru = 1;
			put(MGLRU, "y");
			say("ANDROID MGLRU %s", file_has(MGLRU, "0x0000") ? "is still off" : "on");
		}
		if (limit_s && up >= (access("/dev/.lh7n-stay", F_OK) ? limit_s : 4 * limit_s))
			break;
		if (!limit_s) {
			sleep(2);
			idle = android_usb_idle() ? idle + 1 : 0;
			if (idle >= 3) {
				say("ANDROID USB: connected by the helper %d", usb_bind("g1", udc));
				idle = 0;
			}
			continue;
		}
		if (serial && ma && (shell <= 0 || waitpid(shell, NULL, WNOHANG) == shell))
			shell = serial_shell(proc);
		if (up % 30 < 2)
			say("ANDROID running, %d s", up);
		/* The phone has one USB port: the serial link leaves it to Android's
		 * file transfer and returns 10 s after that has been turned off. */
		for (i = 0; i < 4; i++, usleep(500000)) {
			if (!udc[0])
				continue;
			if (android_wants_usb()) {
				idle = 0;
				if (!serial)
					continue;
				if (shell > 0) {
					kill(-shell, SIGKILL);
					waitpid(shell, NULL, 0);
					shell = -1;
				}
				serial = 0;
				fd = usb_bind("lh7n", "");
				say("ANDROID USB: serial off %d, Android's on %d", fd, usb_bind("g1", udc));
			} else if (!serial && ++idle >= 20) {
				usb_bind("g1", "");
				serial = usb_bind("lh7n", udc);
				idle = 0;
				say("ANDROID USB: serial back %d", serial);
			}
		}
	}
	say("ANDROID time limit, restarting");
	restart_bootloader();
	_exit(0);
}

/* Repeats the end of the previous kernel log, which shows why it restarted.
 * With find, only tells if the log has that text. */
static int old_log(const char *find)
{
	static char b[(256 << 10) + 1];
	char path[300], *p, *line;
	struct dirent *e;
	ssize_t n;
	int fd;
	int found = 0;
	DIR *d;

	mkdir("/lh7n-pstore", 0700);
	if (mount("pstore", "/lh7n-pstore", "pstore", 0, "")) {
		say("OLD no pstore: %s", strerror(errno));
		return 0;
	}
	d = opendir("/lh7n-pstore");
	while (d && (e = readdir(d))) {
		size_t got = 0;

		if (strncmp(e->d_name, "console-", 8))
			continue;
		snprintf(path, sizeof(path), "/lh7n-pstore/%s", e->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		while (got < sizeof(b) - 1 &&
		       (n = read(fd, b + got, sizeof(b) - 1 - got)) > 0)
			got += n;
		close(fd);
		b[got] = 0;
		if (find) {
			found |= !!memmem(b, got, find, strlen(find));
			continue;
		}
		say("OLD %s, %zu bytes", e->d_name, got);
		/* Half of it, so that this log still fits in the same buffer */
		p = got > 128 << 10 ? b + got - (128 << 10) : b;
		while ((line = strsep(&p, "\n")))
			if (line[0] && !strstr(line, "avc:"))
				say("OLD %.400s", line);
	}
	if (d)
		closedir(d);
	umount("/lh7n-pstore");
	return found;
}

/* Waits for the disks, makes them read-only, gives /misc a copy in RAM. */
static int safe_storage(void)
{
	int i;

	mkdir("/lh7n-ram", 0700);
	if (mount("tmpfs", "/lh7n-ram", "tmpfs", 0, "size=3600m,mode=0700") ||
	    (!real_data() && (ram_disk("loop15", (off_t)3 << 30) || ram_disk("loop14", 64 << 20)))) {
		say("ANDROID no ram disk, stopping");
		return -1;
	}

	/* Wait for the disks, then for their number to settle */
	for (i = 0; i < 50; i++) {
		if (file_has("/proc/partitions", "vda3") ||
		    (file_has("/proc/partitions", "sdc65") &&
		     file_has("/proc/partitions", "sda") &&
		     file_has("/proc/partitions", "sdb")))
			break;
		usleep(100000);
	}
	usleep(500000);
	if (i == 50 || allow_data() || protect_storage() < (real_data() ? 3 : 4)) {
		say("ANDROID storage not protected, stopping");
		return -1;
	}
	if (part_copy("misc", "loop13")) {
		say("ANDROID no misc copy, stopping");
		return -1;
	}
	return 0;
}

/* Hands over to the port's first stage init. KernelSU's patcher uses the name
 * init.real for this program, so the port's init must have another one. */
static void start_init(void)
{
	static char *const args[] = { "/init", NULL };
	static const char *const mounts[] = {
		"/sys/kernel/config", "/sys/kernel/debug", "/sys", "/proc", "/dev",
	};
	size_t k;

	usleep(200000);
	for (k = 0; k < sizeof(mounts) / sizeof(mounts[0]); k++)
		umount2(mounts[k], MNT_DETACH);
	execv("/init.android", args);
	say("ANDROID init: %s", strerror(errno));
	restart_bootloader();
}

/* Connects a USB gadget to the port, or disconnects it (udc ""). */
static int usb_bind(const char *gadget, const char *udc)
{
	char path[200];
	int fd, ok;

	snprintf(path, sizeof(path), "/config/usb_gadget/%s/UDC", gadget);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	ok = fd >= 0 && write(fd, udc[0] ? udc : "\n", udc[0] ? strlen(udc) : 1) > 0;
	if (fd >= 0)
		close(fd);
	return ok;
}

static int usb_configured(const char *udc)
{
	char path[200];

	snprintf(path, sizeof(path), "/sys/class/udc/%s/state", udc);
	return file_has(path, "configured");
}

/* Runs next to the recovery: a shell on USB serial first, then the port goes to
 * the recovery's own USB (adb). Comes back to serial if a PC does not accept it. */
static void recovery_helper(int proc, long limit_s, long usb_s, const char *udc)
{
	unsigned int ma = 0, mi = 0;
	int serial = 1, up, i;
	long back = 0;
	pid_t shell = -1;
	FILE *f;

	f = fopen("/sys/class/tty/ttyGS0/dev", "re");
	if (f) {
		if (fscanf(f, "%u:%u", &ma, &mi) != 2)
			ma = 0;
		fclose(f);
	}
	put("/proc/self/oom_score_adj", "-1000");
	for (i = 0; i < 200 && access("/dev/block/by-name", F_OK); i++)
		usleep(100000);
	say("RECOVERY %s at %ld ms", i < 200 ? "has its disks" : "without disks", now_ms());
	if (ma)
		mknod("/dev/.lh7n-tty", S_IFCHR | 0600, makedev(ma, mi));
	while ((up = now_ms() / 1000) < limit_s) {
		if (serial == 1 && up >= usb_s && udc[0]) {
			if (shell > 0) {
				kill(-shell, SIGKILL);
				waitpid(shell, NULL, 0);
				shell = -1;
			}
			i = usb_bind("lh7n", "");
			sleep(1);
			say("RECOVERY serial off %d, own USB on %d", i, usb_bind("g1", udc));
			serial = 0;
			back = up + 40;
		}
		if (!serial && back && up >= back) {
			back = 0;
			if (!usb_configured(udc)) {
				usb_bind("g1", "");
				sleep(1);
				say("RECOVERY own USB not used by a PC, serial on %d", usb_bind("lh7n", udc));
				serial = 2; /* keep it */
			} else {
				say("RECOVERY own USB works");
			}
		}
		if (serial && ma && (shell <= 0 || waitpid(shell, NULL, WNOHANG) == shell))
			shell = serial_shell(proc);
		if (up % 30 < 2)
			say("RECOVERY running, %d s", up);
		sleep(2);
	}
	say("RECOVERY time limit, restarting");
	restart_bootloader();
	_exit(0);
}

/* Starts the recovery of vendor_boot, with writes to the phone's storage refused. */
static void recovery_boot(void)
{
	static char fstab[8192];
	char udc[100] = "";
	long limit = 0, usb = 0;
	struct dirent *e;
	size_t len = 0;
	int proc;
	FILE *f;
	DIR *d;

	if (normal_boot()) {
		/* The bootloader only loads the recovery's files in recovery mode */
		if (old_log("LH7N: RECOVERY ")) {
			say("RECOVERY was here before, stopping");
			return;
		}
		say("RECOVERY normal start, restarting to recovery");
		restart_to("recovery");
	}
	f = fopen("/lh7n/recovery", "re");
	if (!f || fscanf(f, "%ld %ld", &limit, &usb) != 2 || limit < 10)
		return;
	fclose(f);
	f = fopen("/system/etc/recovery.fstab", "re");
	if (f) {
		len = fread(fstab, 1, sizeof(fstab) - 1, f);
		fclose(f);
	}
	if (!len || !fstab_ok(fstab) || access("/sys/module/lh7n_guard", F_OK)) {
		say("RECOVERY bad fstab or no write guard, stopping");
		return;
	}
	if (safe_storage())
		return;
	umount2("/lh7n-ram", MNT_DETACH);
	d = opendir("/sys/class/udc");
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.')
			snprintf(udc, sizeof(udc), "%.99s", e->d_name);
	if (d)
		closedir(d);
	proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (proc < 0)
		return;
	say("RECOVERY starting, limit %ld s, own USB at %ld s", limit, usb);
	if (fork() == 0)
		recovery_helper(proc, limit, usb, udc);
	start_init();
}

/* Starts the port's own init with the real /data out of reach. */
static void android_boot(void)
{
	static char fstab[8192], thermal[1 << 20];
	static const char *const settings[][2] = {
		{ "nvdata", "loop12" }, { "nvcfg", "loop11" }, { "nvram", "loop10" },
		{ "protect1", "loop9" }, { "protect2", "loop8" }, { "proinfo", "loop7" },
		{ "persist", "loop6" }, /* the TEE keeps its secure storage here */
	};
	long limit = 0;
	size_t len = 0, thermal_len = 0, k;
	int proc;
	FILE *f;

	if (!normal_boot()) {
		old_log(NULL);
		say("ANDROID not a normal boot, stopping");
		return;
	}
	f = fopen("/lh7n/android", "re");
	if (!f || fscanf(f, "%ld", &limit) != 1 || (limit && limit < 10))
		return;
	fclose(f);
	f = fopen("/lh7n/fstab", "re");
	if (f) {
		len = fread(fstab, 1, sizeof(fstab) - 1, f);
		fclose(f);
	}
	if (!strstr(fstab, " /data ") || !fstab_ok(fstab)) {
		say("ANDROID bad fstab, stopping");
		return;
	}
	f = fopen("/lh7n/thermal_core", "re");
	if (f) {
		thermal_len = fread(thermal, 1, sizeof(thermal), f);
		fclose(f);
		if (thermal_len == sizeof(thermal))
			thermal_len = 0; /* does not fit */
	}
	if (safe_storage())
		return;
	/* The modem's and Wi-Fi's settings: Android gets copies it can write to */
	for (k = 0; k < sizeof(settings) / sizeof(settings[0]); k++)
		if (part_copy(settings[k][0], settings[k][1]) < 0) {
			say("ANDROID no %s copy, stopping", settings[k][0]);
			return;
		}
	dlkm_prepare();
	umount2("/lh7n-ram", MNT_DETACH); /* the loop devices keep it alive */
	if (file_has("/proc/cmdline", "lh7n.map")) {
		map_only = 1;
		storage_test();
	}
	proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (proc < 0)
		return;
	if (!limit) { /* the serial link would keep the port from Android */
		put(GADGET "/UDC", "\n");
		say("ANDROID USB: serial off");
	}
	say("ANDROID starting, limit %ld s", limit);
	if (fork() == 0)
		android_helper(proc, fstab, len, limit, thermal, thermal_len);
	start_init();
}

#define RECOVERY_LIST "/lib/modules/modules.load.recovery"

/* An Android image in recovery mode: the bootloader has added the recovery of
 * vendor_boot, which gets the phone as it is, without the write guard. */
static void recovery_start(void)
{
	char line[200], path[260], *c;
	int ok = 0, bad = 0;
	FILE *f;

	if (access("/system/bin/recovery", F_OK)) {
		say("RECOVERY no files in vendor_boot, stopping");
		restart_bootloader();
	}
	/* The first stage init stops for good if one module fails: load them
	 * here, and leave it an empty list */
	f = fopen(RECOVERY_LIST, "re");
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0] || line[0] == '#' || strlen(line) < 4)
			continue;
		snprintf(path, sizeof(path), "/sys/module/%s", line);
		path[strlen(path) - 3] = 0;
		for (c = path + 12; *c; c++)
			if (*c == '-')
				*c = '_';
		if (!access(path, F_OK))
			continue;
		snprintf(path, sizeof(path), "/lib/modules/%s", line);
		load(path) ? bad++ : ok++;
	}
	if (f)
		fclose(f);
	unlink(RECOVERY_LIST);
	close(open(RECOVERY_LIST, O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
	say("RECOVERY starting, more modules: ok %d failed %d", ok, bad);
	start_init();
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--show-super")) {
		int fd = open(argv[2], O_RDONLY | O_CLOEXEC);

		pmsg = 1; /* print instead of logging */
		return fd < 0 || super_partitions(fd, 0, -1) < 0;
	}
	char line[256];
	int ok = 0, bad = 0, recovery;
	FILE *f;

	if (getpid() != 1)
		return 1;
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, "");
	mount("sysfs", "/sys", "sysfs", 0, "");
	mount("tmpfs", "/dev", "tmpfs", 0, "mode=0755");
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, "");
	put("/proc/sys/kernel/printk_devkmsg", "on\n");
	kmsg = open_dev("/dev/kmsg", "/sys/class/mem/kmsg/dev");
	pmsg = open_dev("/dev/pmsg0", "/sys/class/pmsg/pmsg0/dev");

	say("START kmsg %s pmsg %s", kmsg >= 0 ? "ok" : "MISSING",
	    pmsg >= 0 ? "ok" : "MISSING");
	show_file("VERSION", "/proc/version");

	recovery = !normal_boot() && !access("/lh7n/android", F_OK) && access("/lh7n/recovery", F_OK);
	f = fopen("/lh7n/modules.list", "re");
	if (!f)
		say("no module list: %s", strerror(errno));
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0] || line[0] == '#' || (recovery && !strcmp(line, "lh7n-guard.ko")))
			continue;
		if (load(line))
			bad++;
		else
			ok++;
	}
	if (f)
		fclose(f);
	say("MODULES ok %d failed %d", ok, bad);

	if (recovery)
		recovery_start();
	/* On the way to the recovery, a serial port would only be there for a moment */
	if (access("/lh7n/recovery", F_OK) || !normal_boot())
		usb_start();
	if (!access("/lh7n/recovery", F_OK)) {
		recovery_boot();
		restart_bootloader();
	}
	if (!access("/lh7n/android", F_OK)) {
		android_boot();
		restart_bootloader();
	}
	sleep(3);
	storage_test();
	sleep(7); /* deferred probes */
	show_file("CHRDEV", "/proc/devices");
	show_file("CRYPTO xts", "/sys/class/block/sdc/queue/crypto/modes/AES-256-XTS");
	show_dir("/sys/bus/scsi/devices", "model");
	show_dir("/sys/class/block", "size");
	show_dir("/sys/class/drm", "status");
	show_dir("/sys/class/backlight", NULL);
	show_dir("/sys/class/leds", NULL);
	show_dir("/sys/class/udc", "state");
	show_dir("/sys/class/input", NULL);
	show_dir("/sys/class/regulator", "name");
	show_dir("/sys/class/watchdog", NULL);
	show_dir("/sys/class/iommu", NULL);
	show_dir("/sys/bus/scmi/devices", NULL);
	show_dir("/sys/bus/i2c/devices", "name");
	show_dir("/sys/bus/spi/devices", NULL);
	show_dir("/sys/devices/system/cpu/cpufreq", "scaling_cur_freq");
	show_file("DEFERRED", "/sys/kernel/debug/devices_deferred");
	say("END ok %d failed %d", ok, bad);
	usb_send_log();
	sleep(1);
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_RESTART2, "bootloader");
	reboot(RB_AUTOBOOT);
	for (;;)
		pause();
}
