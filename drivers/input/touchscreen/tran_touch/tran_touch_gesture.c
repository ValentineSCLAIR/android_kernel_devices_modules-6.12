// SPDX-License-Identifier: GPL-2.0
/*
 * Transsion touch panel gesture subsystem (X6837 / MT6789)
 */

#include <linux/device.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#include "tran_touch_core.h"

#define KEY_GESTURE_F13		183 /* 0xb7 */
#define KEY_GESTURE_SINGLE_TAP	190 /* 0xbe */
#define KEY_GESTURE_FOD		195 /* 0xc3 */

/* Gesture numbers of the OPlus touch interface */
enum oplus_gesture {
	OPLUS_DOU_TAP = 1,
	OPLUS_UP_VEE = 2,
	OPLUS_LEFT_VEE = 4,	/* > (it opens to the left), next track */
	OPLUS_RIGHT_VEE = 5,	/* <, previous track */
	OPLUS_CIRCLE = 6,
	OPLUS_DOU_SWIP = 7,	/* two fingers down, play or pause */
	OPLUS_LEFT2RIGHT_SWIP = 8,
	OPLUS_RIGHT2LEFT_SWIP = 9,
	OPLUS_UP2DOWN_SWIP = 10,
	OPLUS_DOWN2UP_SWIP = 11,
	OPLUS_M = 12,
	OPLUS_W = 13,
	OPLUS_S = 18,
};

#define OPLUS_POINTS	6

/* /proc/touchpanel, used by the realme UI system for screen-off gestures */
static struct {
	struct proc_dir_entry *dir;
	struct input_dev *idev;
	int enabled;
	u32 mask;
	int type;
	int x[OPLUS_POINTS], y[OPLUS_POINTS];
} oplus_ges = { .mask = ~0U };

struct tran_gesture_data_buf {
	u8 header[10];
	u8 data[4];
	u8 extra[335];
};

static struct mutex gesture_data_mutex;
static struct tran_gesture_data_buf gesture_data;
static int gesturedouble_enabled;
static int gesture_status;
static int gesturemusic_enabled;
static int gesturechar_enabled;
static int gestureclick_enabled;
static u8 g_gtp_gesture;

struct tran_gesture_map gesture_maps[17] = {
	{ { 'a', 'l' }, 0, 0, 0xff, { 0 }, TRAN_GESTURE_CHAR_ALL },
	{ { 'c', 'c' }, 0, 0, 0xcc, { 0 }, TRAN_GESTURE_DOUBLE },
	{ { 'a', 'a' }, 0, 0, 0xaa, { 0 }, TRAN_GESTURE_MUSIC },
	{ { 'b', 'b' }, 0, 0, 0xbb, { 0 }, TRAN_GESTURE_MUSIC },
	{ { 'a', 'b' }, 0, 0, 0xab, { 0 }, TRAN_GESTURE_MUSIC },
	{ { 'b', 'a' }, 0, 0, 0xba, { 0 }, TRAN_GESTURE_MUSIC },
	{ { '5', 'e' }, 0, 0, '^',  { 0 }, TRAN_GESTURE_CLICK },
	{ { '3', 'e' }, 0, 0, '>',  { 0 }, TRAN_GESTURE_CLICK },
	{ { 'f', 'p' }, 0, 0, 0xbe, { 0 }, TRAN_GESTURE_CLICK },
	{ { 'w', '0' }, 0, 0, 'w',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 'o', '0' }, 0, 0, 'o',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 'm', '0' }, 0, 0, 'm',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 'e', '0' }, 0, 0, 'e',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 'c', '0' }, 0, 0, 'c',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 'z', '0' }, 0, 0, 'z',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 's', '0' }, 0, 0, 's',  { 0 }, TRAN_GESTURE_CHAR },
	{ { 'v', '0' }, 0, 0, 'v',  { 0 }, TRAN_GESTURE_CHAR },
};

int is_all_dead(u8 *data, int len)
{
	int i;
	u8 sum = 0;

	for (i = 0; i < len; i++)
		sum |= data[i];

	return (sum == 0) ? 1 : 0;
}

void gesture_clear_data(void)
{
	mutex_lock(&gesture_data_mutex);
	memset(gesture_data.data, 0, sizeof(gesture_data.data));
	mutex_unlock(&gesture_data_mutex);
}

/* Called by the chip driver before it reports a gesture. */
void tran_gesture_set_points(const u16 *x, const u16 *y, int num)
{
	int i, n;

	mutex_lock(&gesture_data_mutex);
	memset(oplus_ges.x, 0, sizeof(oplus_ges.x));
	memset(oplus_ges.y, 0, sizeof(oplus_ges.y));
	if (num > 0) {
		/* start, end, then up to four points between them */
		oplus_ges.x[0] = x[0];
		oplus_ges.y[0] = y[0];
		oplus_ges.x[1] = x[num - 1];
		oplus_ges.y[1] = y[num - 1];
		n = min(num - 2, OPLUS_POINTS - 2);
		for (i = 0; i < n; i++) {
			oplus_ges.x[i + 2] = x[i + 1];
			oplus_ges.y[i + 2] = y[i + 1];
		}
	}
	mutex_unlock(&gesture_data_mutex);
}
EXPORT_SYMBOL_GPL(tran_gesture_set_points);

static int oplus_gesture_type(u8 code)
{
	switch (code) {
	case 0xcc:
		return OPLUS_DOU_TAP;
	case 'v':
		return OPLUS_UP_VEE;
	case 'o':
		return OPLUS_CIRCLE;
	case 0xaa:
		return OPLUS_LEFT2RIGHT_SWIP;
	case 0xbb:
		return OPLUS_RIGHT2LEFT_SWIP;
	case 0xab:
		return OPLUS_UP2DOWN_SWIP;
	case 0xba:
		return OPLUS_DOWN2UP_SWIP;
	case 'm':
		return OPLUS_M;
	case 'w':
		return OPLUS_W;
	case 's':
		return OPLUS_S;
	default:
		return 0;
	}
}

/*
 * This panel has no codes for the music gestures. It reads < as the letter c
 * and > as z. One-finger swipes do the same, and the one down takes the place
 * of the two-finger swipe, unless the swipe has a function of its own.
 */
static int oplus_music_type(u8 code)
{
	switch (code) {
	case 'c':
	case 0xbb:
		return OPLUS_RIGHT_VEE;
	case 'z':
	case 0xaa:
		return OPLUS_LEFT_VEE;
	case 0xab:
		return OPLUS_DOU_SWIP;
	default:
		return 0;
	}
}

static bool oplus_gesture_report(u8 code)
{
	struct input_dev *idev = oplus_ges.idev;
	int type = oplus_gesture_type(code);

	/* The ROM's key layout wakes the phone on F13, sent for the older switch */
	if (type == OPLUS_DOU_TAP && gesturedouble_enabled)
		return false;

	if (!type || !(READ_ONCE(oplus_ges.mask) & BIT(type)))
		type = oplus_music_type(code);

	if (!idev || !READ_ONCE(oplus_ges.enabled) || !type ||
	    !(READ_ONCE(oplus_ges.mask) & BIT(type)))
		return false;

	mutex_lock(&gesture_data_mutex);
	oplus_ges.type = type;
	mutex_unlock(&gesture_data_mutex);

	input_report_key(idev, KEY_F4, 1);
	input_sync(idev);
	input_report_key(idev, KEY_F4, 0);
	input_sync(idev);
	tran_info("gesture %d\n", type);
	return true;
}

static int oplus_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(oplus_ges.enabled));
	return 0;
}

static ssize_t oplus_enable_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	int val, ret;

	ret = kstrtoint_from_user(buf, count, 0, &val);
	if (ret)
		return ret;
	/* 0: off, 1: on, 2: off while the proximity sensor is covered */
	if (val < 0 || val > 2)
		return -EINVAL;
	WRITE_ONCE(oplus_ges.enabled, val == 1);
	return count;
}

static int oplus_mask_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%x\n", READ_ONCE(oplus_ges.mask));
	return 0;
}

static ssize_t oplus_mask_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	int val, ret;

	ret = kstrtoint_from_user(buf, count, 10, &val);
	if (ret)
		return ret;
	WRITE_ONCE(oplus_ges.mask, val);
	return count;
}

static int oplus_coordinate_show(struct seq_file *m, void *v)
{
	int i;

	mutex_lock(&gesture_data_mutex);
	seq_printf(m, "%u", oplus_ges.type);
	for (i = 0; i < OPLUS_POINTS; i++)
		seq_printf(m, ",%d:%d", oplus_ges.x[i], oplus_ges.y[i]);
	/* clockwise, panel */
	seq_puts(m, ",1,0\n");
	mutex_unlock(&gesture_data_mutex);
	return 0;
}

static int oplus_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_enable_show, NULL);
}

static int oplus_mask_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_mask_show, NULL);
}

static int oplus_coordinate_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_coordinate_show, NULL);
}

static const struct proc_ops oplus_enable_ops = {
	.proc_open = oplus_enable_open,
	.proc_read = seq_read,
	.proc_write = oplus_enable_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops oplus_mask_ops = {
	.proc_open = oplus_mask_open,
	.proc_read = seq_read,
	.proc_write = oplus_mask_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops oplus_coordinate_ops = {
	.proc_open = oplus_coordinate_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/*
 * The ROM's key layout for the touchscreen has no F4. A device of its own gets
 * the generic layout, which does.
 */
static void oplus_gesture_input_init(struct device *parent)
{
	struct input_dev *idev = input_allocate_device();

	if (!idev)
		return;
	idev->name = "oplus-gesture";
	idev->id.bustype = BUS_VIRTUAL;
	idev->dev.parent = parent;
	input_set_capability(idev, EV_KEY, KEY_F4);
	if (input_register_device(idev)) {
		tran_err("cannot register the gesture input device\n");
		input_free_device(idev);
		return;
	}
	oplus_ges.idev = idev;
}

static void oplus_gesture_init(struct device *parent)
{
	oplus_gesture_input_init(parent);
	oplus_ges.dir = proc_mkdir("touchpanel", NULL);
	if (!oplus_ges.dir ||
	    !proc_create("double_tap_enable", 0666, oplus_ges.dir, &oplus_enable_ops) ||
	    !proc_create("double_tap_enable_indep", 0666, oplus_ges.dir, &oplus_mask_ops) ||
	    !proc_create("coordinate", 0444, oplus_ges.dir, &oplus_coordinate_ops))
		tran_err("cannot create /proc/touchpanel\n");
}

void gesture_deinit_node(void)
{
	proc_remove(oplus_ges.dir);
	if (oplus_ges.idev)
		input_unregister_device(oplus_ges.idev);
	oplus_ges.idev = NULL;
	remove_proc_entry("gesture_state", NULL);
	remove_proc_entry("gesture_function", NULL);
}

static int GestureHandle(void)
{
	struct tran_ts_controller *ctrl = g_tran_ts.controller;
	struct input_dev *idev;
	u8 code;
	int i;

	if (!ctrl || !ctrl->input_dev) {
		tran_err("not find input_dev!\n");
		return -1;
	}

	idev = ctrl->input_dev;
	code = g_gtp_gesture;

	if (code == 0xbe && gestureclick_enabled) {
		tran_info("Single finger down\n");
		input_report_key(idev, KEY_GESTURE_SINGLE_TAP, 1);
		input_sync(idev);
		input_report_key(idev, KEY_GESTURE_SINGLE_TAP, 0);
		input_sync(idev);
		return 2;
	}

	if (code == 0x46 || code == 0x55) {
		if (code == 0x46 && g_tran_ts.fod_down == 0) {
			tran_info("gesture FOD key finger down\n");
			input_report_key(idev, KEY_GESTURE_FOD, 1);
			input_sync(idev);
			g_tran_ts.fod_down = 1;
			return 0;
		}
		if (code == 0x55 && g_tran_ts.fod_down == 1) {
			tran_info("gesture FOD key finger up\n");
			input_report_key(idev, KEY_GESTURE_FOD, 0);
			input_sync(idev);
			g_tran_ts.fod_down = 0;
			return 0;
		}
		return 0;
	}

	if (oplus_gesture_report(code))
		return 0;

	for (i = 0; i < ARRAY_SIZE(gesture_maps); i++) {
		if (gesture_maps[i].code == code) {
			if (gesture_maps[i].type == TRAN_GESTURE_CHAR &&
			    gesturechar_enabled != 1)
				break;
			if (!gesture_maps[i].enabled)
				break;

			gesture_data.data[0] = code;
			gesture_data.data[1] = 0;
			gesture_data.data[2] = 0;
			gesture_data.data[3] = 0;

			input_report_key(idev, KEY_GESTURE_F13, 1);
			input_sync(idev);
			input_report_key(idev, KEY_GESTURE_F13, 0);
			input_sync(idev);

			tran_info("[GESTURE]gesture report KEY_F13 done !\n");
			return 0;
		}
	}

	tran_info("[GESTURE]Sorry, this gesture has been disabled.\n");
	return 1;
}

static int GestureIdTranslate(int raw_id)
{
	struct tran_ts_controller *ctrl = g_tran_ts.controller;
	const struct tran_gesture_chip_map *maps;
	int i = 0;

	if (!ctrl || !ctrl->gesture_maps) {
		g_gtp_gesture = 0xff;
		return -1;
	}

	maps = ctrl->gesture_maps;
	while (maps[i].tran_id != 0) {
		if (maps[i].chip_id == (u8)raw_id) {
			g_gtp_gesture = maps[i].tran_id;
			if (g_gtp_gesture != 0x46)
				tran_info("[GESTURE]g_gtp_gesture=0x%x\n",
					  g_gtp_gesture);
			return GestureHandle();
		}
		i++;
	}

	g_gtp_gesture = 0xff;
	return -1;
}

static int SetDozeStatus(void)
{
	if (gesturedouble_enabled || gesturechar_enabled ||
	    gesturemusic_enabled || gestureclick_enabled ||
	    READ_ONCE(oplus_ges.enabled))
		gesture_status = 1;
	else
		gesture_status = 0;

	return gesture_status;
}

static int gesture_switch_status(int type)
{
	switch (type) {
	case TRAN_GESTURE_DOUBLE:
		return gesturedouble_enabled;
	case TRAN_GESTURE_MUSIC:
		return gesturemusic_enabled;
	case TRAN_GESTURE_CHAR_ALL:
		return gesturechar_enabled;
	case TRAN_GESTURE_CLICK:
		return gestureclick_enabled;
	default:
		return 0;
	}
}

static ssize_t show_gesture_test(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%d\n", gesture_status);
}

static ssize_t store_gesture_test(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	if (buf[0] == '1') {
		gesturedouble_enabled = 1;
		tran_info("[GESTURE]gesture test on\n");
	} else if (buf[0] == '0') {
		gesturedouble_enabled = 0;
		tran_info("[GESTURE]gesture test off\n");
	}

	return count;
}

static DEVICE_ATTR(gesture_test, 0664, show_gesture_test, store_gesture_test);

static struct attribute *gesture_attributes[] = {
	&dev_attr_gesture_test.attr,
	NULL,
};

static struct attribute_group gesture_attribute_group = {
	.attrs = gesture_attributes,
};

static ssize_t gesture_status_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	char *kbuf;
	char *p;
	int i;
	ssize_t len;
	unsigned long ret;

	kbuf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	p = kbuf;
	for (i = 0; i < ARRAY_SIZE(gesture_maps); i++) {
		p += sprintf(p, "%c%c : %d\n",
			     gesture_maps[i].name[0],
			     gesture_maps[i].name[1],
			     gesture_maps[i].enabled);
	}

	len = p - kbuf;
	if (*ppos >= len) {
		kfree(kbuf);
		return 0;
	}

	ret = copy_to_user(buf, kbuf, len);
	*ppos += len;
	kfree(kbuf);

	return ret ? (ssize_t)ret : len;
}

static ssize_t gesture_status_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	return 0;
}

static const struct proc_ops gesture_state_ops = {
	.proc_read = gesture_status_read,
	.proc_write = gesture_status_write,
};

static ssize_t gesture_data_read(struct file *file, char __user *buf,
				 size_t count, loff_t *ppos)
{
	char *kbuf;
	u8 ges;
	char ch;
	ssize_t len;
	unsigned long ret;

	kbuf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	ges = gesture_data.data[0];
	ch = (ges == 0xcc) ? 'f' : (char)ges;
	len = sprintf(kbuf, "%c\n", ch);

	if (*ppos >= len) {
		kfree(kbuf);
		return 0;
	}

	ret = copy_to_user(buf, kbuf, len);
	*ppos += len;
	tran_info("CTP gesture ret:%d ppos:%d ges:%x char:%c\n",
		  (int)ret, (int)*ppos, gesture_data.data[0], kbuf[0]);
	kfree(kbuf);

	return ret ? (ssize_t)ret : len;
}

static ssize_t gesture_data_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	char cmd[4] = "000";
	int enable;
	struct tran_gesture_map *matched = NULL;
	int i;

	if (copy_from_user(cmd, buf, 3)) {
		tran_err(" copy_from_user failed.\n");
		return -1;
	}

	if (cmd[2] == '1')
		enable = 1;
	else if (cmd[2] == '2')
		enable = 0;
	else
		enable = 2;

	for (i = 0; i < ARRAY_SIZE(gesture_maps); i++) {
		if (strncmp(cmd, gesture_maps[i].name, 2) == 0)
			matched = &gesture_maps[i];
	}

	if (!matched || enable == 2 || matched->code == 0) {
		tran_err(" bad command format 0:%c 1:%c 2:%c!!!\n",
			 cmd[0], cmd[1], cmd[2]);
		return -1;
	}

	tran_info("gesture_data_write code1[%x] enable[%d]\n",
		  matched->code, enable);

	switch (matched->type) {
	case TRAN_GESTURE_DOUBLE:
		gesturedouble_enabled = enable;
		break;
	case TRAN_GESTURE_MUSIC:
		gesturemusic_enabled = enable;
		break;
	case TRAN_GESTURE_CHAR_ALL:
		gesturechar_enabled = enable;
		break;
	case TRAN_GESTURE_CLICK:
		gestureclick_enabled = enable;
		break;
	default:
		break;
	}

	matched->enabled = (enable != 0) ? 1 : 0;
	return count;
}

static const struct proc_ops gesture_node_ops = {
	.proc_read = gesture_data_read,
	.proc_write = gesture_data_write,
};

void gesture_init(struct tran_ts_core *ts)
{
	struct proc_dir_entry *entry;
	int ret;

	tran_func_in();

	mutex_init(&gesture_data_mutex);
	memset(&gesture_data, 0, sizeof(gesture_data));

	oplus_gesture_init(&ts->pdev->dev);

	ts->tpd_ops->gesture_id_translate = GestureIdTranslate;
	ts->tpd_ops->get_gesture_status = SetDozeStatus;
	ts->tpd_ops->gesture_switch_status = gesture_switch_status;

	entry = proc_create("gesture_function", 0666, NULL, &gesture_node_ops);
	if (!entry) {
		tran_err("[GESTURE]Couldn't create proc entry[GESTURE_NODE]!\n");
		return;
	}

	entry = proc_create("gesture_state", 0666, NULL, &gesture_state_ops);
	if (!entry) {
		tran_err("[GESTURE]Couldn't create proc entry[gesture_state]!\n");
		return;
	}

	ret = sysfs_create_group(&ts->pdev->dev.kobj, &gesture_attribute_group);
	if (ret) {
		tran_err("sysfs_create_group() gesture failed!!\n");
		sysfs_remove_group(&ts->pdev->dev.kobj, &gesture_attribute_group);
		return;
	}

	tran_info("sysfs_create_group() gesture succeeded!!\n");
	tran_func_out();
}
