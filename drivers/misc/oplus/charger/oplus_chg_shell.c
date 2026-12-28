// SPDX-License-Identifier: GPL-2.0-only
/*
 * /sys/class/oplus_chg for the realme UI system, on top of the phone's own
 * battery and charger drivers. File names and units follow OPlus's charger
 * driver. Read only: it does not control charging, and files whose value this
 * phone cannot measure (battery health, authentication) are left out.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/sysfs.h>

static struct class *chg_class;
static struct device *ac_dev, *usb_dev, *battery_dev;

static int chg_get(const char *name, enum power_supply_property prop, int *out)
{
	union power_supply_propval val = { };
	struct power_supply *psy = power_supply_get_by_name(name);
	int ret;

	if (!psy)
		return -ENODEV;
	ret = power_supply_get_property(psy, prop, &val);
	power_supply_put(psy);
	if (!ret)
		*out = val.intval;
	return ret;
}

static ssize_t chg_show(char *buf, const char *name,
			enum power_supply_property prop, int div)
{
	int val, ret = chg_get(name, prop, &val);

	return ret ? ret : sysfs_emit(buf, "%d\n", val / div);
}

#define CHG_ATTR(_file, _psy, _prop, _div) \
static ssize_t _file##_show(struct device *dev, struct device_attribute *attr, \
			    char *buf) \
{ \
	return chg_show(buf, _psy, POWER_SUPPLY_PROP_##_prop, _div); \
} \
static DEVICE_ATTR_RO(_file)

/* No OPlus fast charging protocol exists on this phone. */
#define CHG_ZERO(_file) \
static ssize_t _file##_show(struct device *dev, struct device_attribute *attr, \
			    char *buf) \
{ \
	return sysfs_emit(buf, "0\n"); \
} \
static DEVICE_ATTR_RO(_file)

/* 1 on a wall charger, 0 on a computer or without a cable */
static ssize_t online_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	int online, type;

	if (chg_get("charger", POWER_SUPPLY_PROP_ONLINE, &online) ||
	    chg_get("charger", POWER_SUPPLY_PROP_USB_TYPE, &type))
		online = 0;

	return sysfs_emit(buf, "%d\n", online &&
			  type != POWER_SUPPLY_USB_TYPE_UNKNOWN &&
			  type != POWER_SUPPLY_USB_TYPE_SDP &&
			  type != POWER_SUPPLY_USB_TYPE_CDP);
}
static DEVICE_ATTR_RO(online);

static ssize_t type_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "Mains\n");
}
static DEVICE_ATTR_RO(type);

static struct attribute *ac_attrs[] = {
	&dev_attr_online.attr,
	&dev_attr_type.attr,
	NULL
};
ATTRIBUTE_GROUPS(ac);

CHG_ZERO(fast_chg_type);

static struct attribute *usb_attrs[] = {
	&dev_attr_fast_chg_type.attr,
	NULL
};
ATTRIBUTE_GROUPS(usb);

/* The battery driver counts in uAh, OPlus in mAh; temperature is 0.1 C in both. */
CHG_ATTR(battery_cc, "battery", CYCLE_COUNT, 1);
CHG_ATTR(battery_fcc, "battery", CHARGE_FULL, 1000);
CHG_ATTR(battery_rm, "battery", CHARGE_COUNTER, 1000);
CHG_ATTR(design_capacity, "battery", CHARGE_FULL_DESIGN, 1000);
CHG_ATTR(chip_soc, "battery", CAPACITY, 1);
CHG_ATTR(batt_temp, "battery", TEMP, 1);
CHG_ZERO(fast_charge);
CHG_ZERO(voocchg_ing);
CHG_ZERO(ppschg_ing);

static struct attribute *battery_attrs[] = {
	&dev_attr_battery_cc.attr,
	&dev_attr_battery_fcc.attr,
	&dev_attr_battery_rm.attr,
	&dev_attr_design_capacity.attr,
	&dev_attr_chip_soc.attr,
	&dev_attr_batt_temp.attr,
	&dev_attr_fast_charge.attr,
	&dev_attr_voocchg_ing.attr,
	&dev_attr_ppschg_ing.attr,
	NULL
};
ATTRIBUTE_GROUPS(battery);

static void chg_remove(void)
{
	if (!IS_ERR_OR_NULL(battery_dev))
		device_unregister(battery_dev);
	if (!IS_ERR_OR_NULL(usb_dev))
		device_unregister(usb_dev);
	if (!IS_ERR_OR_NULL(ac_dev))
		device_unregister(ac_dev);
	class_destroy(chg_class);
}

static int __init chg_shell_init(void)
{
	chg_class = class_create("oplus_chg");
	if (IS_ERR(chg_class))
		return PTR_ERR(chg_class);

	ac_dev = device_create_with_groups(chg_class, NULL, 0, NULL, ac_groups, "ac");
	usb_dev = device_create_with_groups(chg_class, NULL, 0, NULL, usb_groups, "usb");
	battery_dev = device_create_with_groups(chg_class, NULL, 0, NULL,
						battery_groups, "battery");
	if (IS_ERR(ac_dev) || IS_ERR(usb_dev) || IS_ERR(battery_dev)) {
		chg_remove();
		return -ENOMEM;
	}
	return 0;
}

static void __exit chg_shell_exit(void)
{
	chg_remove();
}

module_init(chg_shell_init);
module_exit(chg_shell_exit);
MODULE_DESCRIPTION("OPlus charger files on top of the LH7n battery driver");
MODULE_LICENSE("GPL");
