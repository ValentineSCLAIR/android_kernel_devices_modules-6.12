// SPDX-License-Identifier: GPL-2.0
/*
 * AW36515 dual flash LED driver for the MediaTek flashlight core.
 *
 * Register values, current tables and channel layout follow the TECNO POVA 5
 * (LH7n) 5.10 driver:
 *   channel 0: front light, 2 levels
 *   channel 1: rear light, 30 levels, levels 0-6 are torch
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": %s: " fmt, __func__

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#include "flashlight-core.h"

#define AW36515_NAME			"flashlights-aw36515"

#define AW36515_REG_ENABLE		0x01
#define AW36515_REG_FLASH_LED1		0x03
#define AW36515_REG_FLASH_LED2		0x04
#define AW36515_REG_TORCH_LED1		0x05
#define AW36515_REG_TORCH_LED2		0x06
#define AW36515_REG_TIMING		0x08
#define AW36515_REG_FAULT1		0x0a
#define AW36515_REG_FAULT2		0x0b

#define AW36515_EN_LED1			0x01
#define AW36515_EN_LED2			0x02
#define AW36515_EN_TORCH		0x08
#define AW36515_EN_FLASH		0x0c

/* Chip-side flash time limit, 400 ms */
#define AW36515_TIMING_400MS		0x0f
#define AW36515_HW_TIMEOUT_MS		400
#define AW36515_SW_TIMEOUT_MS		100

#define AW36515_CH_FRONT		0
#define AW36515_CH_REAR			1
#define AW36515_CH_NUM			2

#define AW36515_REAR_LEVELS		30
#define AW36515_REAR_MAX_TORCH		6
#define AW36515_FRONT_LEVELS		2

/* Raw command the ROM's camera software uses to set a current in mA */
#define AW36515_IOC_SET_CURRENT		0x15
#define AW36515_TORCH_MAX_MA		500

static const int rear_current[AW36515_REAR_LEVELS] = {
	32, 97, 162, 227, 292, 357, 422, 487, 552, 617,
	682, 747, 812, 877, 942, 1007, 1072, 1137, 1202, 1267,
	1332, 1397, 1462, 1527, 1592, 1657, 1722, 1787, 1852, 1917
};

static const u8 rear_torch[AW36515_REAR_LEVELS] = {
	0x0f, 0x30, 0x52, 0x73, 0x94, 0xb5, 0xd6
};

static const u8 rear_flash[AW36515_REAR_LEVELS] = {
	0x03, 0x0b, 0x14, 0x1c, 0x24, 0x2d, 0x35, 0x3d, 0x45, 0x4e,
	0x56, 0x5e, 0x67, 0x6f, 0x77, 0x80, 0x88, 0x90, 0x99, 0xa1,
	0xa9, 0xb1, 0xba, 0xc2, 0xca, 0xd3, 0xdb, 0xe3, 0xec, 0xf4
};

static const int front_current[AW36515_FRONT_LEVELS] = { 200, 600 };
static const u8 front_torch[AW36515_FRONT_LEVELS] = { 0x7f, 0x7f };
static const u8 front_flash[AW36515_FRONT_LEVELS] = { 0x19, 0x4c };

/* Protects use_count and the chip's power state */
static DEFINE_MUTEX(aw36515_mutex);
/* Protects register access and enable_bits */
static DEFINE_MUTEX(aw36515_io_lock);

static struct i2c_client *aw36515_client;
static struct pinctrl *aw36515_pinctrl;
static struct pinctrl_state *aw36515_hwen_high;
static struct pinctrl_state *aw36515_hwen_low;

static struct work_struct aw36515_work[AW36515_CH_NUM];
static struct hrtimer aw36515_timer[AW36515_CH_NUM];
static unsigned int aw36515_timeout_ms[AW36515_CH_NUM];

static int use_count;
static u8 enable_bits;
static int level_front = -1;
static int level_rear = -1;
static bool decouple_mode;

static int aw36515_read(u8 reg)
{
	int ret;

	if (!aw36515_client)
		return -ENODEV;

	ret = i2c_smbus_read_byte_data(aw36515_client, reg);
	if (ret < 0)
		pr_err_ratelimited("read 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int aw36515_write(u8 reg, u8 val)
{
	int ret;

	if (!aw36515_client)
		return -ENODEV;

	ret = i2c_smbus_write_byte_data(aw36515_client, reg, val);
	if (ret < 0)
		pr_err_ratelimited("write 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int aw36515_clamp_level(int channel, int level)
{
	int levels = channel == AW36515_CH_FRONT ?
		AW36515_FRONT_LEVELS : AW36515_REAR_LEVELS;

	return clamp(level, 0, levels - 1);
}

static int aw36515_enable(int channel)
{
	int ret, val;
	u8 bits;

	if (channel == AW36515_CH_FRONT)
		bits = AW36515_EN_LED1 | (level_front > 0 ?
			AW36515_EN_FLASH : AW36515_EN_TORCH);
	else
		bits = AW36515_EN_LED2 | (level_rear > AW36515_REAR_MAX_TORCH ?
			AW36515_EN_FLASH : AW36515_EN_TORCH);

	mutex_lock(&aw36515_io_lock);
	val = aw36515_read(AW36515_REG_ENABLE);
	if (val < 0) {
		ret = val;
	} else {
		enable_bits |= bits;
		ret = aw36515_write(AW36515_REG_ENABLE, val | enable_bits);
	}
	mutex_unlock(&aw36515_io_lock);

	return ret < 0 ? ret : 0;
}

static int aw36515_disable(int channel)
{
	u8 own = channel == AW36515_CH_FRONT ? AW36515_EN_LED1 : AW36515_EN_LED2;
	u8 other = own ^ (AW36515_EN_LED1 | AW36515_EN_LED2);
	int ret;

	mutex_lock(&aw36515_io_lock);
	enable_bits &= ~own;
	if (!(enable_bits & other))
		enable_bits &= ~AW36515_EN_FLASH;
	/* The light that stays on goes back to torch mode */
	ret = aw36515_write(AW36515_REG_ENABLE,
			    enable_bits & (other | AW36515_EN_TORCH));
	mutex_unlock(&aw36515_io_lock);

	return ret < 0 ? ret : 0;
}

static int aw36515_set_level(int channel, int level)
{
	int ret, err;

	level = aw36515_clamp_level(channel, level);

	mutex_lock(&aw36515_io_lock);
	if (channel == AW36515_CH_FRONT) {
		level_front = level;
		ret = aw36515_write(AW36515_REG_TORCH_LED1, front_torch[level]);
		err = aw36515_write(AW36515_REG_FLASH_LED1, front_flash[level]);
	} else {
		level_rear = level;
		ret = aw36515_write(AW36515_REG_TORCH_LED2, rear_torch[level]);
		err = aw36515_write(AW36515_REG_FLASH_LED2, rear_flash[level]);
	}
	mutex_unlock(&aw36515_io_lock);

	return ret < 0 ? ret : min(err, 0);
}

/* Same conversion as the 5.10 driver, limited to the 7 bits it uses */
static int aw36515_set_current(int channel, int ma)
{
	bool flash = ma > AW36515_TORCH_MAX_MA;
	int ret;
	u8 val;

	ma = clamp(ma, 0, rear_current[AW36515_REAR_LEVELS - 1]);
	if (flash)
		val = min((ma * 100 - 391) / 783, 0x7f);
	else if (ma >= 10)
		val = min((ma * 100 - 98) / 196, 0x7f);
	else
		val = 0;

	mutex_lock(&aw36515_io_lock);
	if (channel == AW36515_CH_FRONT) {
		level_front = flash ? 1 : -1;
		ret = aw36515_write(flash ? AW36515_REG_FLASH_LED1 :
				    AW36515_REG_TORCH_LED1, val);
	} else {
		level_rear = flash ? AW36515_REAR_MAX_TORCH + 1 : -1;
		ret = aw36515_write(flash ? AW36515_REG_FLASH_LED2 :
				    AW36515_REG_TORCH_LED2, val);
	}
	mutex_unlock(&aw36515_io_lock);

	return ret < 0 ? ret : 0;
}

static int aw36515_init(void)
{
	int ret, err;

	pinctrl_select_state(aw36515_pinctrl, aw36515_hwen_high);
	msleep(5);

	mutex_lock(&aw36515_io_lock);
	ret = aw36515_write(AW36515_REG_ENABLE, 0);
	enable_bits = 0;
	err = aw36515_write(AW36515_REG_TIMING, AW36515_TIMING_400MS);
	mutex_unlock(&aw36515_io_lock);
	decouple_mode = false;

	return ret < 0 ? ret : min(err, 0);
}

static void aw36515_uninit(void)
{
	int i;

	for (i = 0; i < AW36515_CH_NUM; i++) {
		hrtimer_cancel(&aw36515_timer[i]);
		aw36515_disable(i);
	}
	level_front = -1;
	level_rear = -1;
	decouple_mode = false;
	pinctrl_select_state(aw36515_pinctrl, aw36515_hwen_low);
}

static void aw36515_work_front(struct work_struct *work)
{
	aw36515_disable(AW36515_CH_FRONT);
}

static void aw36515_work_rear(struct work_struct *work)
{
	aw36515_disable(AW36515_CH_REAR);
}

static enum hrtimer_restart aw36515_timer_func(struct hrtimer *timer)
{
	schedule_work(&aw36515_work[timer - aw36515_timer]);
	return HRTIMER_NORESTART;
}

static int aw36515_operate(int channel, int on)
{
	int ret;

	if (decouple_mode)
		aw36515_timeout_ms[!channel] = 0;

	if (on == 1) {
		if (aw36515_timeout_ms[channel])
			hrtimer_start(&aw36515_timer[channel],
				      ms_to_ktime(aw36515_timeout_ms[channel]),
				      HRTIMER_MODE_REL);
		return aw36515_enable(channel);
	}

	ret = aw36515_disable(channel);
	decouple_mode = false;
	hrtimer_cancel(&aw36515_timer[channel]);
	return ret;
}

static int aw36515_ioctl(unsigned int cmd, unsigned long arg)
{
	struct flashlight_dev_arg *fl_arg = (struct flashlight_dev_arg *)arg;
	int channel = fl_arg->channel;
	int level;

	if (channel < 0 || channel >= AW36515_CH_NUM) {
		pr_err("bad channel %d\n", channel);
		return -EINVAL;
	}

	switch (cmd) {
	case FLASH_IOC_SET_TIME_OUT_TIME_MS:
		aw36515_timeout_ms[channel] = fl_arg->arg;
		break;
	case FLASH_IOC_SET_DUTY:
		aw36515_set_level(channel, fl_arg->arg);
		break;
	case FLASH_IOC_SET_SCENARIO:
		decouple_mode = fl_arg->arg & FLASHLIGHT_SCENARIO_DECOUPLE_MASK;
		break;
	case FLASH_IOC_SET_ONOFF:
		aw36515_operate(channel, fl_arg->arg);
		break;
	case FLASH_IOC_GET_DUTY_NUMBER:
		fl_arg->arg = AW36515_REAR_LEVELS;
		break;
	case FLASH_IOC_GET_MAX_TORCH_DUTY:
		fl_arg->arg = AW36515_REAR_MAX_TORCH;
		break;
	case FLASH_IOC_GET_DUTY_CURRENT:
		level = aw36515_clamp_level(channel, fl_arg->arg);
		fl_arg->arg = channel == AW36515_CH_FRONT ?
			front_current[level] : rear_current[level];
		break;
	case FLASH_IOC_GET_HW_TIMEOUT:
		fl_arg->arg = AW36515_HW_TIMEOUT_MS;
		break;
	case FLASH_IOC_GET_HW_FAULT:
		mutex_lock(&aw36515_io_lock);
		fl_arg->arg = aw36515_read(AW36515_REG_FAULT1);
		mutex_unlock(&aw36515_io_lock);
		break;
	case FLASH_IOC_GET_HW_FAULT2:
		mutex_lock(&aw36515_io_lock);
		fl_arg->arg = aw36515_read(AW36515_REG_FAULT2);
		mutex_unlock(&aw36515_io_lock);
		break;
	case AW36515_IOC_SET_CURRENT:
		aw36515_set_current(channel, fl_arg->arg);
		break;
	default:
		pr_info("no such command: channel %d, nr %d, arg %d\n",
			channel, _IOC_NR(cmd), (int)fl_arg->arg);
		return -ENOTTY;
	}

	return 0;
}

static int aw36515_open(void)
{
	return 0;
}

static int aw36515_release(void)
{
	return 0;
}

static int aw36515_set_driver(int set)
{
	int ret = 0;

	mutex_lock(&aw36515_mutex);
	if (set) {
		if (!use_count)
			ret = aw36515_init();
		use_count++;
	} else if (use_count > 0) {
		use_count--;
		if (!use_count)
			aw36515_uninit();
	}
	mutex_unlock(&aw36515_mutex);

	return ret;
}

static ssize_t aw36515_strobe_store(struct flashlight_arg arg)
{
	if (arg.channel < 0 || arg.channel >= AW36515_CH_NUM)
		return -EINVAL;

	aw36515_set_driver(1);
	aw36515_set_level(arg.channel, arg.level);
	aw36515_timeout_ms[arg.channel] = 0;
	aw36515_enable(arg.channel);
	msleep(arg.dur);
	aw36515_disable(arg.channel);
	aw36515_set_driver(0);

	return 0;
}

static struct flashlight_operations aw36515_ops = {
	aw36515_open,
	aw36515_release,
	aw36515_ioctl,
	aw36515_strobe_store,
	aw36515_set_driver
};

static int aw36515_i2c_probe(struct i2c_client *client)
{
	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_BYTE_DATA))
		return -ENODEV;

	aw36515_client = client;
	return 0;
}

static void aw36515_i2c_remove(struct i2c_client *client)
{
	aw36515_client = NULL;
}

static const struct i2c_device_id aw36515_i2c_id[] = {
	{ AW36515_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw36515_i2c_id);

static const struct of_device_id aw36515_i2c_of_match[] = {
	{ .compatible = "mediatek,strobe_main" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw36515_i2c_of_match);

static struct i2c_driver aw36515_i2c_driver = {
	.driver = {
		.name = AW36515_NAME,
		.of_match_table = aw36515_i2c_of_match,
	},
	.probe = aw36515_i2c_probe,
	.remove = aw36515_i2c_remove,
	.id_table = aw36515_i2c_id,
};

static int aw36515_probe(struct platform_device *pdev)
{
	int i, ret;

	aw36515_pinctrl = devm_pinctrl_get(&pdev->dev);
	if (IS_ERR(aw36515_pinctrl))
		return dev_err_probe(&pdev->dev, PTR_ERR(aw36515_pinctrl),
				     "no pinctrl\n");

	aw36515_hwen_high = pinctrl_lookup_state(aw36515_pinctrl,
						 "aw36515hwen_high");
	aw36515_hwen_low = pinctrl_lookup_state(aw36515_pinctrl,
						"aw36515hwen_low");
	if (IS_ERR(aw36515_hwen_high) || IS_ERR(aw36515_hwen_low)) {
		dev_err(&pdev->dev, "enable pin states missing\n");
		return -EINVAL;
	}

	INIT_WORK(&aw36515_work[AW36515_CH_FRONT], aw36515_work_front);
	INIT_WORK(&aw36515_work[AW36515_CH_REAR], aw36515_work_rear);
	for (i = 0; i < AW36515_CH_NUM; i++) {
		hrtimer_init(&aw36515_timer[i], CLOCK_MONOTONIC,
			     HRTIMER_MODE_REL);
		aw36515_timer[i].function = aw36515_timer_func;
		aw36515_timeout_ms[i] = AW36515_SW_TIMEOUT_MS;
	}

	ret = i2c_add_driver(&aw36515_i2c_driver);
	if (ret)
		return ret;

	if (flashlight_dev_register(AW36515_NAME, &aw36515_ops)) {
		i2c_del_driver(&aw36515_i2c_driver);
		return -EFAULT;
	}

	dev_info(&pdev->dev, "ready\n");
	return 0;
}

static void aw36515_remove(struct platform_device *pdev)
{
	int i;

	flashlight_dev_unregister(AW36515_NAME);
	for (i = 0; i < AW36515_CH_NUM; i++) {
		hrtimer_cancel(&aw36515_timer[i]);
		flush_work(&aw36515_work[i]);
	}
	i2c_del_driver(&aw36515_i2c_driver);
}

static const struct of_device_id aw36515_of_match[] = {
	{ .compatible = "mediatek,flashlights_aw36515" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw36515_of_match);

static struct platform_driver aw36515_platform_driver = {
	.probe = aw36515_probe,
	.remove = aw36515_remove,
	.driver = {
		.name = AW36515_NAME,
		.of_match_table = aw36515_of_match,
	},
};
module_platform_driver(aw36515_platform_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("AW36515 flash LED driver");
