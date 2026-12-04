// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project
/*
 * Meizu touchscreen gesture hub.
 */

#define pr_fmt(fmt) "mz_gesture: " fmt

#include <linux/bitops.h>
#include <linux/input/mz_gesture.h>
#include <linux/kernel.h>
#include <linux/meizu-sys.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

/* Gesture key code -> bit in gesture_control */
static const struct {
	unsigned int code;
	unsigned int bit;
} mz_gs_map[] = {
	{ MZ_GS_SWIPE_X_LEFT,	0 },
	{ MZ_GS_SWIPE_X_RIGHT,	1 },
	{ MZ_GS_SWIPE_Y_UP,	2 },
	{ MZ_GS_SWIPE_Y_DOWN,	3 },
	{ MZ_GS_DOUBLE_TAP,	4 },
	{ MZ_GS_ONCE_TAP,	5 },
	{ MZ_GS_FOD,		6 },
	{ MZ_GS_UNICODE_E,	7 },
	{ MZ_GS_UNICODE_C,	8 },
	{ MZ_GS_UNICODE_W,	9 },
	{ MZ_GS_UNICODE_M,	10 },
	{ MZ_GS_UNICODE_O,	11 },
	{ MZ_GS_UNICODE_S,	12 },
	{ MZ_GS_UNICODE_V_UP,	13 },
	{ MZ_GS_UNICODE_Z,	14 },
};

#define MZ_GS_BIT_DOUBLE_TAP	4

static struct {
	struct mutex lock;
	struct platform_device *pdev;
	u32 mask;
	unsigned int last;
	bool fod;
} mz_gs = {
	.lock = __MUTEX_INITIALIZER(mz_gs.lock),
};

static int mz_gs_bit(unsigned int code)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mz_gs_map); i++)
		if (mz_gs_map[i].code == code)
			return mz_gs_map[i].bit;

	return -EINVAL;
}

static void mz_gs_notify(const char *attr)
{
	if (mz_gs.pdev)
		sysfs_notify(&mz_gs.pdev->dev.kobj, NULL, attr);
}

bool mz_gesture_report(struct input_dev *input, unsigned int code)
{
	int bit = mz_gs_bit(code);
	bool report;
	u32 mask;

	mutex_lock(&mz_gs.lock);
	mask = mz_gs.mask;
	report = bit >= 0 && (mask & BIT(bit));
	mz_gs.last = report ? code : 0;
	mutex_unlock(&mz_gs.lock);

	if (!report) {
		pr_info("ignore gesture 0x%x [mask 0x%08x]\n", code, mask);
		return false;
	}

	pr_info("report gesture 0x%x\n", code);
	input_report_key(input, code, 1);
	input_sync(input);
	input_report_key(input, code, 0);
	input_sync(input);
	mz_gs_notify("gesture_data");

	return true;
}
EXPORT_SYMBOL(mz_gesture_report);

void mz_gesture_fod_report(struct input_dev *input, bool pressed)
{
	bool changed;

	input_report_key(input, MZ_GS_FOD, pressed);
	input_sync(input);

	mutex_lock(&mz_gs.lock);
	changed = mz_gs.fod != pressed;
	mz_gs.fod = pressed;
	mutex_unlock(&mz_gs.lock);

	if (changed) {
		pr_info("fod %s\n", pressed ? "down" : "up");
		mz_gs_notify("fod_status");
	}
}
EXPORT_SYMBOL(mz_gesture_fod_report);

void mz_gesture_set_capabilities(struct input_dev *input)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mz_gs_map); i++)
		input_set_capability(input, EV_KEY, mz_gs_map[i].code);
}
EXPORT_SYMBOL(mz_gesture_set_capabilities);

static ssize_t gesture_control_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	ssize_t ret;

	mutex_lock(&mz_gs.lock);
	ret = scnprintf(buf, PAGE_SIZE, "%x\n", mz_gs.mask);
	mutex_unlock(&mz_gs.lock);

	return ret;
}

static ssize_t gesture_control_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	u32 mask;
	int ret;

	ret = kstrtou32(buf, 16, &mask);
	if (ret)
		return ret;

	mutex_lock(&mz_gs.lock);
	/* Bit 31 is the "enable" flag of the userspace interface. */
	mz_gs.mask = mask & ~BIT(31);
	mutex_unlock(&mz_gs.lock);

	return count;
}
static DEVICE_ATTR_RW(gesture_control);

static ssize_t double_tap_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 !!(mz_gs.mask & BIT(MZ_GS_BIT_DOUBLE_TAP)));
}

static ssize_t double_tap_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	bool enable;
	int ret;

	ret = strtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&mz_gs.lock);
	if (enable)
		mz_gs.mask |= BIT(MZ_GS_BIT_DOUBLE_TAP);
	else
		mz_gs.mask &= ~BIT(MZ_GS_BIT_DOUBLE_TAP);
	mutex_unlock(&mz_gs.lock);

	return count;
}
static DEVICE_ATTR_RW(double_tap);

static ssize_t gesture_data_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	ssize_t ret;

	mutex_lock(&mz_gs.lock);
	ret = scnprintf(buf, PAGE_SIZE, "%u\n", mz_gs.last);
	mz_gs.last = 0;
	mutex_unlock(&mz_gs.lock);

	return ret;
}
static DEVICE_ATTR_RO(gesture_data);

static ssize_t fod_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", mz_gs.fod);
}
static DEVICE_ATTR_RO(fod_status);

static struct attribute *mz_gs_attrs[] = {
	&dev_attr_gesture_control.attr,
	&dev_attr_double_tap.attr,
	&dev_attr_gesture_data.attr,
	&dev_attr_fod_status.attr,
	NULL,
};

static const struct attribute_group mz_gs_group = {
	.attrs = mz_gs_attrs,
};

static int __init mz_gesture_init(void)
{
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_register_simple("mx-gs", -1, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	ret = sysfs_create_group(&pdev->dev.kobj, &mz_gs_group);
	if (ret) {
		pr_err("failed to create sysfs group: %d\n", ret);
		platform_device_unregister(pdev);
		return ret;
	}

	meizu_sysfslink_register_name(&pdev->dev, "tp");
	mz_gs.pdev = pdev;

	return 0;
}
late_initcall(mz_gesture_init);

MODULE_LICENSE("GPL v2");
