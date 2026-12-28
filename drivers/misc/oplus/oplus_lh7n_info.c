// SPDX-License-Identifier: GPL-2.0-only
/*
 * The /proc files through which an OPlus ROM learns about the phone, for the
 * TECNO POVA 5 (LH7n): /proc/oplusVersion, /proc/devinfo, and the ones of the
 * stability services.
 *
 * On OPlus phones the stability files belong to watchdogs that write to
 * partitions, kill programs and restart the phone. Here they only keep what
 * the ROM writes.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include <soc/mediatek/dramc.h>

/* The ROM has ro.separate.soft=22823 and settings files with this number */
static char *project = "22823";
module_param(project, charp, 0444);
static char *pcb = "11";
module_param(pcb, charp, 0444);

struct info {
	const char *name;
	const char *text;
};

static const struct info version_files[] = {
	{ "oplusBootmode", "0" },
	{ "RFType", "0" },
	{ "modemType", "0" },
	{ "operatorName", "0" },
	{ "serialID", "0x0" },
	{ "engVersion", "0" },
	{ "isConfidential", "0" },
	{ "cdt", "1" },
};

static int text_show(struct seq_file *m, void *v)
{
	seq_puts(m, m->private);
	return 0;
}

#define DEVICE "Device version:\t\t%s\nDevice manufacture:\t\t%s\n"

/* Vendor, model and revision have a fixed width and are filled with spaces */
static int ufs_print(struct seq_file *m, bool revision)
{
	struct Scsi_Host *host = scsi_host_lookup(0);
	struct scsi_device *sdev;
	char vendor[9], text[17];

	if (!host)
		return -ENODEV;
	shost_for_each_device(sdev, host) {
		if (sdev->type != TYPE_DISK)
			continue;
		if (revision)
			snprintf(text, sizeof(text), "%.4s", sdev->rev);
		else
			snprintf(text, sizeof(text), "%.16s", sdev->model);
		snprintf(vendor, sizeof(vendor), "%.8s", sdev->vendor);
		seq_printf(m, DEVICE, strim(text), strim(vendor));
		scsi_device_put(sdev);
		break;
	}
	scsi_host_put(host);
	return 0;
}

static int ufs_show(struct seq_file *m, void *v)
{
	return ufs_print(m, false);
}

static int ufs_version_show(struct seq_file *m, void *v)
{
	return ufs_print(m, true);
}

static int ddr_show(struct seq_file *m, void *v)
{
	static const char * const names[] = {
		[TYPE_LPDDR4] = "LPDDR4", [TYPE_LPDDR4X] = "LPDDR4X", [TYPE_LPDDR4P] = "LPDDR4P",
		[TYPE_LPDDR5] = "LPDDR5", [TYPE_LPDDR5X] = "LPDDR5X",
	};
	unsigned int type = mtk_dramc_get_ddr_type();

	seq_printf(m, DEVICE, type < ARRAY_SIZE(names) && names[type] ? names[type] : "unknown",
		   "unknown");
	return 0;
}

static int lcd_show(struct seq_file *m, void *v)
{
	const char *name = "unknown";

	if (of_chosen)
		of_property_read_string(of_chosen, "touch,lcm_name", &name);
	seq_printf(m, DEVICE, name, name);
	return 0;
}

struct kept {
	const char *name;
	const char *first;
	struct mutex lock;
	char text[128];
};

static struct kept kept_files[] = {
	{ "theiaPwkReport", "" },
	{ "pwkMonitorParam", "" },
	{ "sau_pwknum", "0\n" },
	{ "shutdown_detect", "0\n" },
	{ "opbootfrom", "normal\n" },
	{ "phoenix", "" },
	{ "blackSwitch", "0\n" },
	{ "brightSwitch", "0\n" },
};

static int kept_show(struct seq_file *m, void *v)
{
	struct kept *k = m->private;

	mutex_lock(&k->lock);
	seq_puts(m, k->text);
	mutex_unlock(&k->lock);
	return 0;
}

static int kept_open(struct inode *inode, struct file *file)
{
	return single_open(file, kept_show, pde_data(inode));
}

static ssize_t kept_write(struct file *file, const char __user *buf, size_t len, loff_t *pos)
{
	struct kept *k = pde_data(file_inode(file));
	char text[sizeof(k->text)] = "";

	if (copy_from_user(text, buf, min(len, sizeof(text) - 1)))
		return -EFAULT;
	mutex_lock(&k->lock);
	strscpy(k->text, text, sizeof(k->text));
	mutex_unlock(&k->lock);
	return len;
}

static const struct proc_ops kept_ops = {
	.proc_open = kept_open,
	.proc_read = seq_read,
	.proc_write = kept_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static struct proc_dir_entry *version_dir, *devinfo_dir;

static int __init oplus_lh7n_info_init(void)
{
	int i;

	version_dir = proc_mkdir("oplusVersion", NULL);
	if (version_dir) {
		proc_create_single_data("prjName", 0444, version_dir, text_show, project);
		proc_create_single_data("prjVersion", 0444, version_dir, text_show, pcb);
		proc_create_single_data("pcbVersion", 0444, version_dir, text_show, pcb);
		for (i = 0; i < ARRAY_SIZE(version_files); i++)
			proc_create_single_data(version_files[i].name, 0444, version_dir,
						text_show, (void *)version_files[i].text);
	}

	devinfo_dir = proc_mkdir("devinfo", NULL);
	if (devinfo_dir) {
		proc_create_single("ufs", 0444, devinfo_dir, ufs_show);
		proc_create_single("ufs_version", 0444, devinfo_dir, ufs_version_show);
		proc_create_single_data("ufsplus_status", 0444, devinfo_dir, text_show,
					"HPB status: 0\nTW status: 0\n");
		proc_create_single("ddr", 0444, devinfo_dir, ddr_show);
		proc_create_single("lcd", 0444, devinfo_dir, lcd_show);
		proc_create_single_data("tp", 0444, devinfo_dir, text_show,
					"Device version:\t\tFT8726\nDevice manufacture:\t\tFocalTech\n");
	}

	/* Written by init, vold and system services, all with these IDs */
	for (i = 0; i < ARRAY_SIZE(kept_files); i++) {
		struct proc_dir_entry *e;

		mutex_init(&kept_files[i].lock);
		strscpy(kept_files[i].text, kept_files[i].first, sizeof(kept_files[i].text));
		e = proc_create_data(kept_files[i].name, 0664, NULL, &kept_ops, &kept_files[i]);
		if (e)
			proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	return 0;
}

static void __exit oplus_lh7n_info_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(kept_files); i++)
		remove_proc_entry(kept_files[i].name, NULL);
	proc_remove(devinfo_dir);
	proc_remove(version_dir);
}

module_init(oplus_lh7n_info_init);
module_exit(oplus_lh7n_info_exit);
MODULE_DESCRIPTION("OPlus device information files for the TECNO POVA 5");
MODULE_LICENSE("GPL");
