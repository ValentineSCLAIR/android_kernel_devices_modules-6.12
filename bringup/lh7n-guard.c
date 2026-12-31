// SPDX-License-Identifier: GPL-2.0
/*
 * Test only: refuses every write to the phone's own storage (UFS, so sd*; the
 * SD card is mmcblk* and belongs to the user), except to at most
 * three partitions that init names before Android starts ("major:minor" in the
 * parameter allow). "lock" ends that; nothing can be added afterwards.
 *
 * Marking the disks read-only is not enough: the kernel only warns when a
 * device-mapper device (Android's logical partitions and its encrypted /data)
 * writes to a read-only disk. This stops all of them where they reach the disk.
 */
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/string.h>

static unsigned long refused;
module_param(refused, ulong, 0444);

static dev_t allowed[3];
static unsigned int n_allowed;
static bool locked;

static int allow_set(const char *val, const struct kernel_param *kp)
{
	unsigned int ma, mi;

	if (locked)
		return -EPERM;
	if (sysfs_streq(val, "lock")) {
		locked = true;
		return 0;
	}
	if (n_allowed == ARRAY_SIZE(allowed) || sscanf(val, "%u:%u", &ma, &mi) != 2 || !ma)
		return -EINVAL;
	allowed[n_allowed] = MKDEV(ma, mi);
	/* check_bio() must see the number only after the device */
	smp_store_release(&n_allowed, n_allowed + 1);
	pr_info("LH7N: GUARD allows writes to %u:%u\n", ma, mi);
	return 0;
}

static const struct kernel_param_ops allow_ops = { .set = allow_set };
module_param_cb(allow, &allow_ops, NULL, 0200);

static void refuse(struct bio *bio)
{
	refused++;
	pr_warn_ratelimited("LH7N: GUARD refused op %u on %pg by %s\n",
			    bio_op(bio), bio->bi_bdev, current->comm);
	bio_io_error(bio);
}

/* void submit_bio_noacct(struct bio *bio) */
static int check_bio(struct kprobe *p, struct pt_regs *regs)
{
	struct bio *bio = (struct bio *)regs->regs[0];
	const char *name;
	unsigned int i;

	/* An empty write only flushes the disk's cache */
	if (!op_is_write(bio_op(bio)) || !bio->bi_iter.bi_size || !bio->bi_bdev)
		return 0;
	name = bio->bi_bdev->bd_disk->disk_name;
	if (strncmp(name, "sd", 2) && strncmp(name, "vd", 2))
		return 0;
	/* A partition, before its place on the disk is added; never a whole disk */
	for (i = smp_load_acquire(&n_allowed); i--;)
		if (bio->bi_bdev->bd_dev == allowed[i] && bdev_is_partition(bio->bi_bdev))
			return 0;
	/* Same argument and return address: refuse() runs instead */
	instruction_pointer_set(regs, (unsigned long)refuse);
	return 1;
}
NOKPROBE_SYMBOL(check_bio);

static struct kprobe probe = {
	.symbol_name = "submit_bio_noacct",
	.pre_handler = check_bio,
};

static int __init guard_init(void)
{
	return register_kprobe(&probe);
}
module_init(guard_init);

MODULE_DESCRIPTION("LH7n bring-up: refuse writes to the phone's storage");
MODULE_LICENSE("GPL");
