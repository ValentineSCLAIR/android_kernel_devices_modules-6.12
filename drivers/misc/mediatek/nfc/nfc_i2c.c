// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP PN557 NFC controller on the TECNO POVA 5 (LH7n), for Android's NXP HAL.
 *
 * The HAL opens /dev/pn553, moves NCI packets with read() and write() and
 * controls the power pins with ioctls. Follows NXP's nfc_i2c driver, which the
 * 5.10 kernel of this phone uses, without the parts for a secure element: the
 * phone has none.
 *
 * Copyright (c) 2013-2021 NXP
 * Copyright (c) 2015-2021, The Linux Foundation. All rights reserved.
 */
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/pm_wakeup.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define READ_MAX	258	/* NCI: 3 bytes header, 255 bytes payload */
#define WRITE_MAX	554	/* firmware download frames are longer */
#define WRITE_TRIES	3
#define PIN_WAIT_US	10000
#define RETRY_WAIT_US	1000
#define WAKE_MS		2000
#define READ_TIMEOUT_MS	1000

#define NFC_SET_PWR	_IOW(0xE9, 0x01, u32)
#define ESE_SET_PWR	_IOW(0xE9, 0x02, u32)
#define ESE_GET_PWR	_IOR(0xE9, 0x03, u32)
#define NFC_SET_RESET	_IOW(0xE9, 0x04, u32)

enum nfc_power {
	NFC_OFF = 0,
	NFC_ON = 1,
	NFC_DOWNLOAD_RESET = 2,	/* download pin high, then restart the chip */
	NFC_DOWNLOAD_HIGH = 4,
	NFC_RESET = 5,
	NFC_DOWNLOAD_LOW = 6,
	NFC_READ_TIMEOUT = 7,
	NFC_READ_FOREVER = 8,
};

struct nfc {
	struct i2c_client *client;
	struct miscdevice misc;
	struct gpio_desc *irq_pin, *ven, *dwl;
	int irq;
	wait_queue_head_t wq;
	struct mutex read_lock;		/* read_buf */
	struct mutex write_lock;	/* write_buf */
	struct mutex open_lock;		/* users and the power pins */
	spinlock_t irq_lock;		/* irq_on */
	bool irq_on, wake, timeout;
	int users;
	u8 read_buf[READ_MAX] ____cacheline_aligned;
	u8 write_buf[WRITE_MAX] ____cacheline_aligned;
};

static void nfc_irq_set(struct nfc *n, bool on)
{
	unsigned long flags;

	spin_lock_irqsave(&n->irq_lock, flags);
	if (n->irq_on != on) {
		n->irq_on = on;
		if (on)
			enable_irq(n->irq);
		else
			disable_irq_nosync(n->irq);
	}
	spin_unlock_irqrestore(&n->irq_lock, flags);
}

/* The pin stays high until the packet is read: off until the next read() */
static irqreturn_t nfc_irq(int irq, void *data)
{
	struct nfc *n = data;

	if (device_may_wakeup(&n->client->dev))
		pm_wakeup_event(&n->client->dev, WAKE_MS);
	nfc_irq_set(n, false);
	wake_up(&n->wq);
	return IRQ_HANDLED;
}

static void nfc_pin(struct gpio_desc *pin, int value)
{
	gpiod_set_raw_value_cansleep(pin, value);
	usleep_range(PIN_WAIT_US, PIN_WAIT_US + 100);
}

static void nfc_ven(struct nfc *n, int value)
{
	if (gpiod_get_raw_value_cansleep(n->ven) != value)
		nfc_pin(n->ven, value);
}

static void nfc_restart(struct nfc *n)
{
	nfc_irq_set(n, false);
	nfc_ven(n, 0);
	nfc_ven(n, 1);
	nfc_irq_set(n, true);
}

static int nfc_set_power(struct nfc *n, unsigned long mode)
{
	int ret = 0;

	mutex_lock(&n->open_lock);
	switch (mode) {
	case NFC_OFF:
		nfc_irq_set(n, false);
		nfc_pin(n->dwl, 0);
		nfc_ven(n, 0);
		wake_up(&n->wq);
		break;
	case NFC_ON:
		nfc_irq_set(n, true);
		nfc_pin(n->dwl, 0);
		nfc_ven(n, 1);
		break;
	case NFC_DOWNLOAD_RESET:
		nfc_irq_set(n, false);
		nfc_pin(n->dwl, 1);
		nfc_restart(n);
		break;
	case NFC_DOWNLOAD_HIGH:
		nfc_pin(n->dwl, 1);
		break;
	case NFC_RESET:
		nfc_restart(n);
		break;
	case NFC_DOWNLOAD_LOW:
		nfc_pin(n->dwl, 0);
		break;
	case NFC_READ_TIMEOUT:
	case NFC_READ_FOREVER:
		n->timeout = mode == NFC_READ_TIMEOUT;
		break;
	default:
		ret = -ENOIOCTLCMD;
	}
	mutex_unlock(&n->open_lock);
	return ret;
}

static struct nfc *to_nfc(struct file *file)
{
	return container_of(file->private_data, struct nfc, misc);
}

static long nfc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct nfc *n = to_nfc(file);

	switch (cmd) {
	case NFC_SET_PWR:
		return nfc_set_power(n, arg);
	case ESE_GET_PWR:
		return gpiod_get_raw_value_cansleep(n->ven);
	case NFC_SET_RESET:
		return arg > 1 ? -EINVAL : 0; /* chooses a reset that only newer chips have */
	case ESE_SET_PWR:
		return -EOPNOTSUPP; /* no secure element */
	}
	return -ENOIOCTLCMD;
}

/* Until the chip has a packet (1), somebody turns it off or the time is over (0) */
static int nfc_wait_packet(struct nfc *n)
{
	long wait = n->timeout ? msecs_to_jiffies(READ_TIMEOUT_MS) : MAX_SCHEDULE_TIMEOUT;
	long ret;

	while (!gpiod_get_raw_value_cansleep(n->irq_pin)) {
		nfc_irq_set(n, true);
		ret = wait_event_interruptible_timeout(n->wq, !READ_ONCE(n->irq_on), wait);
		if (ret <= 0)
			return ret;
		if (gpiod_get_raw_value_cansleep(n->irq_pin))
			break;
		if (!gpiod_get_raw_value_cansleep(n->ven))
			return -EIO;
		usleep_range(100, 200);
	}
	nfc_irq_set(n, false);
	return 1;
}

static ssize_t nfc_read(struct file *file, char __user *to, size_t count, loff_t *pos)
{
	struct nfc *n = to_nfc(file);
	int ret;

	count = min_t(size_t, count, READ_MAX);
	if (!count)
		return 0;
	if (mutex_lock_interruptible(&n->read_lock))
		return -ERESTARTSYS;
	ret = file->f_flags & O_NONBLOCK ? 1 : nfc_wait_packet(n);
	if (ret > 0)
		ret = i2c_master_recv(n->client, n->read_buf, count);
	if (ret > 0 && copy_to_user(to, n->read_buf, ret))
		ret = -EFAULT;
	mutex_unlock(&n->read_lock);
	return ret;
}

static ssize_t nfc_write(struct file *file, const char __user *from, size_t count, loff_t *pos)
{
	struct nfc *n = to_nfc(file);
	int ret, i;

	if (!count || count > WRITE_MAX)
		return -EINVAL;
	if (mutex_lock_interruptible(&n->write_lock))
		return -ERESTARTSYS;
	if (copy_from_user(n->write_buf, from, count)) {
		ret = -EFAULT;
		goto out;
	}
	/* In standby the chip does not answer the first time, that wakes it up */
	for (i = 0; i < WRITE_TRIES; i++) {
		ret = i2c_master_send(n->client, n->write_buf, count);
		if (ret >= 0)
			break;
		usleep_range(RETRY_WAIT_US, RETRY_WAIT_US + 100);
	}
	if (ret >= 0 && ret != count)
		ret = -EIO;
out:
	mutex_unlock(&n->write_lock);
	return ret;
}

static int nfc_open(struct inode *inode, struct file *file)
{
	struct nfc *n = to_nfc(file);

	mutex_lock(&n->open_lock);
	if (!n->users++) {
		n->timeout = false;
		nfc_pin(n->dwl, 0);
		nfc_irq_set(n, true);
	}
	mutex_unlock(&n->open_lock);
	return stream_open(inode, file);
}

/* The HAL closes the device while another thread still waits in read() */
static int nfc_flush(struct file *file, fl_owner_t id)
{
	struct nfc *n = to_nfc(file);

	if (!gpiod_get_raw_value_cansleep(n->ven)) {
		nfc_irq_set(n, false);
		wake_up(&n->wq);
	}
	return 0;
}

static int nfc_release(struct inode *inode, struct file *file)
{
	struct nfc *n = to_nfc(file);

	mutex_lock(&n->open_lock);
	if (!--n->users) {
		nfc_irq_set(n, false);
		nfc_pin(n->dwl, 0);
	}
	mutex_unlock(&n->open_lock);
	return 0;
}

static const struct file_operations nfc_fops = {
	.owner = THIS_MODULE,
	.read = nfc_read,
	.write = nfc_write,
	.open = nfc_open,
	.flush = nfc_flush,
	.release = nfc_release,
	.unlocked_ioctl = nfc_ioctl,
	.compat_ioctl = nfc_ioctl, /* the argument is a number, not a pointer */
};

/* "nxp,pn544-irq" and so on: no -gpios at the end, so devm_gpiod_get() can't find them */
static struct gpio_desc *nfc_get_pin(struct device *dev, const char *name, unsigned long flags)
{
	int pin = of_get_named_gpio(dev->of_node, name, 0), ret;

	if (pin < 0)
		return ERR_PTR(dev_err_probe(dev, pin, "no %s\n", name));
	ret = devm_gpio_request_one(dev, pin, flags, name);
	if (ret)
		return ERR_PTR(dev_err_probe(dev, ret, "%s is in use\n", name));
	return gpio_to_desc(pin);
}

static int nfc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct nfc *n;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;
	n = devm_kzalloc(dev, sizeof(*n), GFP_KERNEL);
	if (!n)
		return -ENOMEM;
	n->client = client;
	init_waitqueue_head(&n->wq);
	mutex_init(&n->read_lock);
	mutex_init(&n->write_lock);
	mutex_init(&n->open_lock);
	spin_lock_init(&n->irq_lock);
	i2c_set_clientdata(client, n);

	n->ven = nfc_get_pin(dev, "nxp,pn544-ven", GPIOF_OUT_INIT_LOW);
	if (IS_ERR(n->ven))
		return PTR_ERR(n->ven);
	n->irq_pin = nfc_get_pin(dev, "nxp,pn544-irq", GPIOF_IN);
	if (IS_ERR(n->irq_pin))
		return PTR_ERR(n->irq_pin);
	n->dwl = nfc_get_pin(dev, "nxp,pn544-fw-dwnld", GPIOF_OUT_INIT_LOW);
	if (IS_ERR(n->dwl))
		return PTR_ERR(n->dwl);

	n->irq = gpiod_to_irq(n->irq_pin);
	if (n->irq < 0)
		return n->irq;
	ret = devm_request_irq(dev, n->irq, nfc_irq, IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN, "nfc_i2c", n);
	if (ret)
		return dev_err_probe(dev, ret, "no interrupt\n");
	client->irq = n->irq;

	/* As the 5.10 driver: on from here, the HAL restarts the chip anyway */
	nfc_ven(n, 1);
	nfc_ven(n, 0);
	nfc_ven(n, 1);
	device_init_wakeup(dev, true);

	n->misc.minor = MISC_DYNAMIC_MINOR;
	n->misc.name = "pn553";
	n->misc.fops = &nfc_fops;
	n->misc.parent = dev;
	ret = misc_register(&n->misc);
	if (ret) {
		device_init_wakeup(dev, false);
		nfc_ven(n, 0);
		return ret;
	}
	dev_info(dev, "ready, interrupt %d\n", n->irq);
	return 0;
}

static void nfc_remove(struct i2c_client *client)
{
	struct nfc *n = i2c_get_clientdata(client);

	misc_deregister(&n->misc);
	device_init_wakeup(&client->dev, false);
	nfc_irq_set(n, false);
	nfc_ven(n, 0);
}

static int nfc_suspend(struct device *dev)
{
	struct nfc *n = dev_get_drvdata(dev);

	if (device_may_wakeup(dev) && n->irq_on)
		n->wake = !enable_irq_wake(n->irq);
	return 0;
}

static int nfc_resume(struct device *dev)
{
	struct nfc *n = dev_get_drvdata(dev);

	if (n->wake)
		disable_irq_wake(n->irq);
	n->wake = false;
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nfc_pm, nfc_suspend, nfc_resume);

static const struct of_device_id nfc_of_match[] = {
	{ .compatible = "nxp,pn544" },
	{ }
};
MODULE_DEVICE_TABLE(of, nfc_of_match);

static const struct i2c_device_id nfc_id[] = {
	{ "pn544" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, nfc_id);

static struct i2c_driver nfc_driver = {
	.driver = {
		.name = "nfc_i2c",
		.of_match_table = nfc_of_match,
		.pm = pm_sleep_ptr(&nfc_pm),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = nfc_probe,
	.remove = nfc_remove,
	.id_table = nfc_id,
};
module_i2c_driver(nfc_driver);

MODULE_DESCRIPTION("NXP PN557 NFC controller for the NXP HAL");
MODULE_LICENSE("GPL");
