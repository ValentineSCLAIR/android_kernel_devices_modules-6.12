// SPDX-License-Identifier: GPL-2.0-only
/*
 * Runs as init in QEMU: uses hybridswap the way the ROM's script does, with
 * more memory in use than there is, and checks every page that comes back.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define Z "/sys/block/zram0/"
#define M "/memcg/"
#define PG 4096UL
#define MB (1UL << 20)
#define KIDS 4
#define KID_MB 200UL

static int bad;

static void say(const char *f, ...)
{
	char b[1024];
	va_list a;
	int fd = open("/dev/kmsg", O_WRONLY), n;

	va_start(a, f);
	n = snprintf(b, sizeof(b), "<4>SWAPTEST ");
	n += vsnprintf(b + n, sizeof(b) - n, f, a);
	va_end(a);
	if (n > (int)sizeof(b) - 1)
		n = sizeof(b) - 1;
	if (fd >= 0) {
		if (write(fd, b, n) < 0)
			bad++;
		close(fd);
	}
}

static int put(const char *p, const char *v)
{
	int fd = open(p, O_WRONLY), r = -1;

	if (fd >= 0) {
		r = write(fd, v, strlen(v)) < 0 ? -1 : 0;
		close(fd);
	}
	if (r) {
		say("BAD write %s to %s: %s", v, p, strerror(errno));
		bad++;
	}
	return r;
}

static int put_fails(const char *p, const char *v)
{
	int fd = open(p, O_WRONLY), r = write(fd, v, strlen(v)) < 0;

	close(fd);
	return r;
}

static char *get(const char *p)
{
	static char b[8192];
	int fd = open(p, O_RDONLY), n = 0, k;

	while (fd >= 0 && n < (int)sizeof(b) - 1 && (k = read(fd, b + n, sizeof(b) - 1 - n)) > 0)
		n += k;
	if (fd >= 0)
		close(fd);
	b[n] = 0;
	return b;
}

static void show(const char *p)
{
	char *s = get(p), *l, *save;

	for (l = strtok_r(s, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
		say("%s: %s", strrchr(p, '/') + 1, l);
}

/* Reading must be harmless at any time */
static void read_all(const char *when)
{
	static const char *dirs[] = { Z, M, M "apps/", M "apps/a/" };
	char p[400];
	int n = 0;

	for (unsigned int i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		DIR *d = opendir(dirs[i]);
		struct dirent *e;

		while (d && (e = readdir(d))) {
			if (e->d_type != DT_REG || strstr(e->d_name, "pressure_level"))
				continue;
			snprintf(p, sizeof(p), "%s%s", dirs[i], e->d_name);
			get(p);
			n++;
		}
		if (d)
			closedir(d);
	}
	say("read %d files %s", n, when);
}

static void load(const char *want)
{
	FILE *f = fopen("/lh7n/modules.list", "r");
	char l[128], p[200];

	while (f && fgets(l, sizeof(l), f)) {
		int fd;

		l[strcspn(l, "\n")] = 0;
		if (strcmp(l, want))
			continue;
		snprintf(p, sizeof(p), "/lh7n/modules/%s", l);
		fd = open(p, O_RDONLY);
		if (syscall(SYS_finit_module, fd, "", 0)) {
			say("BAD module %s: %s", l, strerror(errno));
			bad++;
		}
		close(fd);
	}
	if (f)
		fclose(f);
}

/* The kernel has no devtmpfs: make the device files from sysfs */
static void node(const char *name, const char *sys)
{
	int maj, min;

	if (sscanf(get(sys), "%d:%d", &maj, &min) != 2 ||
	    (mknod(name, S_IFBLK | 0600, makedev(maj, min)) && errno != EEXIST)) {
		say("BAD device %s: %s", name, strerror(errno));
		bad++;
	}
}

static uint64_t mix(uint64_t x)
{
	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53ULL;
	return x ^ (x >> 33);
}

/* About half of a page can be compressed; some pages are one repeated value */
static uint64_t word(uint64_t seed, unsigned int i)
{
	return seed % 16 == 0 ? seed : i & 1 ? mix(seed + i) : seed;
}

static void fill(uint64_t *p, uint64_t seed)
{
	for (unsigned int i = 0; i < PG / 8; i++)
		p[i] = word(seed, i);
}

static int same(const uint64_t *p, uint64_t seed)
{
	for (unsigned int i = 0; i < PG / 8; i++)
		if (p[i] != word(seed, i))
			return 0;
	return 1;
}

static int kid(int id, int secs)
{
	unsigned long n = KID_MB * MB / PG, k, wrong = 0, rounds = 0;
	uint8_t *gen = calloc(n, 1);
	uint64_t r = id + 1;
	uint8_t *m = mmap(NULL, n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	time_t end;

	if (m == MAP_FAILED || !gen)
		return 2;
#define SEED(k) mix(((uint64_t)id << 48) | ((uint64_t)gen[k] << 40) | (k))
	for (k = 0; k < n; k++)
		fill((uint64_t *)(m + k * PG), SEED(k));
	end = time(NULL) + secs;
	/* Mostly runs of pages, some single ones; a part is written again */
	while (time(NULL) < end) {
		unsigned long at, len;

		r = mix(r + 0x9e3779b97f4a7c15ULL);
		at = r % n;
		len = (r >> 40) % 8 ? 1 : 256;
		for (k = at; k < at + len && k < n; k++) {
			wrong += !same((uint64_t *)(m + k * PG), SEED(k));
			if ((r >> 32) % 4 == 0) {
				gen[k]++;
				fill((uint64_t *)(m + k * PG), SEED(k));
			}
		}
		if ((r >> 20) % 512 == 0)
			madvise(m + at * PG, (len > n - at ? n - at : len) * PG, MADV_PAGEOUT);
		rounds++;
	}
	for (k = 0; k < n; k++)
		wrong += !same((uint64_t *)(m + k * PG), SEED(k));
	say("kid %d: rounds %lu, wrong pages %lu", id, rounds, wrong);
	return wrong ? 1 : 0;
}

static int run_kids(int secs, int step)
{
	pid_t pid[KIDS];
	char b[32];
	int i, st, r = 0;

	for (i = 0; i < KIDS; i++) {
		pid[i] = fork();
		if (!pid[i]) {
			snprintf(b, sizeof(b), "%d", getpid());
			put(i & 1 ? M "apps/b/cgroup.procs" : M "apps/a/cgroup.procs", b);
			_exit(kid(i, secs));
		}
	}
	for (i = 0; step && i < secs / step; i++) {
		sleep(step);
		put(M "apps/a/memory.force_shrink_anon", "1");
		put(M "apps/a/memory.force_swapout", "1");
		put(M "apps/b/memory.force_shrink_anon", "0");
		if (i % 3 == 2) {
			put(M "apps/b/memory.force_swapout", "1");
			put(M "apps/a/memory.force_swapin", "50");
		}
		if (i == 2)
			show(Z "hybridswap_meminfo");
		if (i % 4 == 3)
			read_all("under load");
	}
	for (i = 0; i < KIDS; i++) {
		waitpid(pid[i], &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) {
			say("BAD kid %d status 0x%x", i, st);
			r = 1;
		}
	}
	return r;
}

static void make_swap(const char *dev, unsigned long size)
{
	static char h[PG];
	uint32_t *w = (uint32_t *)(h + 1024);
	int fd = open(dev, O_RDWR);

	w[0] = 1;
	w[1] = size / PG - 1;
	memcpy(h + PG - 10, "SWAPSPACE2", 10);
	if (fd < 0 || write(fd, h, PG) != (ssize_t)PG || fsync(fd) || close(fd)) {
		say("BAD mkswap %s: %s", dev, strerror(errno));
		bad++;
	}
	if (swapon(dev, SWAP_FLAG_PREFER | 10)) {
		say("BAD swapon: %s", strerror(errno));
		bad++;
	}
}

static void end(void)
{
	say("finished, bad %d", bad);
	sync();
	sleep(1);
	reboot(RB_POWER_OFF);
}

/* Plain zram with OPlus' two compressors */
static void test_zstdn(void)
{
	static const char *algs[] = { "zstdn", "zstdn_o" };

	for (int i = 0; i < 2; i++) {
		put(Z "comp_algorithm", algs[i]);
		put(Z "disksize", "1400M");
		make_swap("/dev/zram0", 1400 * MB);
		bad += run_kids(20, 0);
		show(Z "comp_algorithm");
		show(Z "mm_stat");
		if (swapoff("/dev/zram0")) {
			say("BAD swapoff: %s", strerror(errno));
			bad++;
		}
		put(Z "reset", "1");
	}
}

int main(void)
{
	static const char *mods[] = { "zsmalloc.ko", "mtk_disp_notify.ko", "virtio_pci_legacy_dev.ko",
		"virtio_pci_modern_dev.ko", "virtio_pci.ko", "virtio_blk.ko", "oplus_zstdn.ko", "oplus_bsp_hybridswap_zram.ko" };
	unsigned int i;

	mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755); mkdir("/memcg", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
	put("/proc/sys/kernel/printk_devkmsg", "on\n");
	if (mount("none", "/memcg", "cgroup", 0, "memory")) {
		say("BAD memcg: %s", strerror(errno));
		bad++;
	}
	for (i = 0; i < sizeof(mods) / sizeof(mods[0]); i++)
		load(mods[i]);
	sleep(1);

	node("/dev/zram0", Z "dev");
	put("/proc/sys/vm/swappiness", "160");
	put("/proc/sys/vm/overcommit_memory", "1");
	/* Show where a process hangs, soon */
	put("/proc/sys/kernel/hung_task_timeout_secs", "30");
	put("/proc/sys/kernel/hung_task_all_cpu_backtrace", "1");
	mkdir(M "apps", 0755); mkdir(M "apps/a", 0755); mkdir(M "apps/b", 0755);
	/* The kernel hands "swaptest=zstdn" from its command line to init */
	if (getenv("swaptest")) {
		test_zstdn();
		end();
	}

	node("/dev/vda", "/sys/block/vda/dev");
	put(Z "comp_algorithm", "lz4");
	put(Z "disksize", "1400M");
	make_swap("/dev/zram0", 1400 * MB);

	read_all("before the setup");

	/* As in init.oplus.nandswap.sh, with limits that fit this small machine */
	put(M "apps/memory.name", "apps");
	put(M "apps/memory.app_score", "300");
	put(M "apps/a/memory.name", "a"); put(M "apps/a/memory.app_score", "300");
	put(M "apps/b/memory.name", "b"); put(M "apps/b/memory.app_score", "200");
	put(M "memory.swapd_memcgs_param", "3 0 99 0 0 0 100 399 60 50 0 400 499 50 0 0 ");
	put(M "memory.app_score", "400");
	put(M "memory.name", "root");
	put(M "memory.avail_buffers", "300 250 400 200");
	put(M "memory.zram_critical_threshold", "0");
	put(M "memory.swapd_max_reclaim_size", "50");
	put(M "memory.swapd_shrink_parameter", "1000 50");
	put(M "memory.max_skip_interval", "5000");
	put(M "memory.reclaim_exceed_sleep_ms", "50");
	put(M "memory.cpuload_threshold", "60");
	put(M "memory.max_reclaimin_size_mb", "30");
	put(M "memory.zram_wm_ratio", "80");
	put(M "memory.empty_round_skip_interval", "512");
	put(M "memory.empty_round_check_threshold", "20");
	put(Z "hybridswap_loglevel", "1");
	/* A missing device must do no harm */
	put(Z "hybridswap_loop_device", "/dev/missing");
	if (!put_fails(Z "hybridswap_enable", "1")) {
		say("BAD enabled without a device");
		bad++;
	}
	put(Z "hybridswap_loop_device", "/dev/vda");
	put(Z "hybridswap_enable", "1");
	put(Z "hybridswap_zram_increase", "0");
	say("setup done, bad %d", bad);
	show(Z "hybridswap_enable"); show(Z "hybridswap_core_enable");

	bad += run_kids(50, 5);
	show(Z "hybridswap_meminfo"); show(Z "hybridswap_stat_snap"); show(Z "mm_stat");
	show(M "memory.swapd_pid");
	say("phase 1 done, bad %d", bad);

	/* Swapd off and on again with memory in use, then the end of the swap */
	put(Z "hybridswap_enable", "0");
	bad += run_kids(15, 0);
	put(Z "hybridswap_enable", "1");
	bad += run_kids(20, 5);
	if (swapoff("/dev/zram0")) {
		say("BAD swapoff: %s", strerror(errno));
		bad++;
	}
	show("/proc/swaps");
	read_all("after the end");
	end();
	return 0;
}
