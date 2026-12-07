// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project

#define pr_fmt(fmt) "usb_thermal: " fmt

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/meizu-sys.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power/meizu_charger.h>
#include <linux/power_supply.h>
#include <linux/pm_wakeup.h>
#include <linux/qpnp/qpnp-adc.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define USB_HOT_TEMP		60
#define USB_COOL_TEMP		46
#define USB_TEMP_DEFAULT	250
#define USB_TEMP_MIN		(-400)
#define NTC_PULL_UP_OHM		100000
#define ADC_FULL_SCALE		0x4000

struct ntc_point {
	int temp;
	int res;
};

static const struct ntc_point temperature_table[] = {
	{ -40, 4397119 }, { -35, 3088598 }, { -30, 2197220 }, { -25, 1581880 },
	{ -20, 1151036 }, { -15, 846578 }, { -10, 628988 }, { -5, 471632 },
	{ 0, 357011 }, { 5, 272499 }, { 10, 209709 }, { 15, 162650 },
	{ 20, 127080 }, { 25, 100000 }, { 30, 79221 }, { 35, 63167 },
	{ 40, 50676 }, { 45, 40903 }, { 50, 33194 }, { 55, 27090 },
	{ 60, 22224 }, { 65, 18322 }, { 70, 15184 }, { 75, 12635 },
	{ 80, 10565 }, { 85, 8872 }, { 90, 7481 }, { 95, 6336 },
	{ 100, 5383 }, { 105, 4594 }, { 110, 3934 }, { 115, 3380 },
	{ 120, 2916 }, { 125, 252 },
};

struct usb_thermal {
	struct device		*dev;
	u32			channel;
	struct qpnp_vadc_chip	*vadc;
	struct mutex		lock;
	struct notifier_block	psy_nb;
	struct delayed_work	cooling_work;
	struct delayed_work	status_work;
	struct wakeup_source	*ws;
	int			hot_state;
	int			synced_state;
	int			usb_online;
	int			last_temp;
	int			is_hot;
	int			poll_jiffies;
	wait_queue_head_t	sync_wq;
	int			temp_from_user;
};

static RAW_NOTIFIER_HEAD(usb_cooling_chain);

int register_usb_cooling_listener(struct notifier_block *nb)
{
	return raw_notifier_chain_register(&usb_cooling_chain, nb);
}
EXPORT_SYMBOL(register_usb_cooling_listener);

int unregister_usb_cooling_listener(struct notifier_block *nb)
{
	return raw_notifier_chain_unregister(&usb_cooling_chain, nb);
}
EXPORT_SYMBOL(unregister_usb_cooling_listener);

static int is_usb_plugged_in(void)
{
	union power_supply_propval val = {0, };
	struct power_supply *psy;
	int rc;

	psy = power_supply_get_by_name("usb");
	if (psy) {
		rc = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE,
					       &val);
		if (rc)
			pr_err("Couldn't get usb online rc=%d\n", rc);
		power_supply_put(psy);
		if (val.intval)
			return val.intval;
	}

	psy = power_supply_get_by_name("pc_port");
	if (!psy)
		return 0;

	rc = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (rc)
		pr_err("Couldn't get pc_port online rc=%d\n", rc);
	power_supply_put(psy);

	return val.intval;
}

static int usb_ntc_temp(struct usb_thermal *ut)
{
	const struct ntc_point *lo, *hi;
	struct qpnp_vadc_result result;
	int res, temp, i, rc;

	if (IS_ERR_OR_NULL(ut->vadc)) {
		pr_err("%s: vadc is not ready\n", __func__);
		return USB_TEMP_DEFAULT;
	}

	rc = qpnp_vadc_read(ut->vadc, ut->channel, &result);
	if (rc) {
		pr_err("%s: Couldn't read channel %u rc=%d\n", __func__,
		       ut->channel, rc);
		return USB_TEMP_DEFAULT;
	}

	res = 0;
	if (ADC_FULL_SCALE - result.adc_code)
		res = result.adc_code * NTC_PULL_UP_OHM /
			(ADC_FULL_SCALE - result.adc_code);

	if (res >= temperature_table[0].res)
		return USB_TEMP_MIN;

	if (res <= temperature_table[ARRAY_SIZE(temperature_table) - 1].res)
		return USB_TEMP_DEFAULT;

	for (i = 1; i < ARRAY_SIZE(temperature_table) - 1; i++)
		if (res >= temperature_table[i].res)
			break;

	lo = &temperature_table[i - 1];
	hi = &temperature_table[i];
	temp = ((lo->res - res) * hi->temp + (res - hi->res) * lo->temp) /
		(lo->res - hi->res);
	temp *= 10;
	if (temp > 999)
		temp = USB_TEMP_DEFAULT;

	return temp;
}

static int usb_thermal_get_temp(struct usb_thermal *ut)
{
	int temp = usb_ntc_temp(ut);

	return ut->temp_from_user ? ut->temp_from_user : temp / 10;
}

static void usb_cooling_handler(struct work_struct *work)
{
	struct usb_thermal *ut = container_of(work, struct usb_thermal,
					      cooling_work.work);
	int online, temp, last_temp;

	online = is_usb_plugged_in();
	temp = usb_thermal_get_temp(ut);
	last_temp = ut->last_temp;

	mutex_lock(&ut->lock);
	if (temp >= USB_HOT_TEMP) {
		if (!ut->is_hot) {
			ut->hot_state = 1;
			raw_notifier_call_chain(&usb_cooling_chain, 1,
						(void *)(long)temp);
			wake_up(&ut->sync_wq);
		}
		ut->is_hot = 1;
	} else if (temp < USB_COOL_TEMP) {
		if (ut->is_hot) {
			ut->hot_state = 0;
			raw_notifier_call_chain(&usb_cooling_chain, 0,
						(void *)(long)temp);
			wake_up(&ut->sync_wq);
		}
		ut->is_hot = 0;
	}

	if (!online && !ut->is_hot)
		__pm_relax(ut->ws);
	else
		schedule_delayed_work(&ut->cooling_work, ut->poll_jiffies);
	mutex_unlock(&ut->lock);

	if (last_temp != temp) {
		pr_info("[mpower][usb_thermal]<temp=%ddegree><is_disable_charge=%d>\n",
			temp, ut->is_hot);
		ut->last_temp = temp;
	}
}

static void status_change_work(struct work_struct *work)
{
	struct usb_thermal *ut = container_of(work, struct usb_thermal,
					      status_work.work);
	int online;

	mutex_lock(&ut->lock);
	online = is_usb_plugged_in();
	if (ut->usb_online != online) {
		ut->usb_online = online;
		if (online) {
			__pm_stay_awake(ut->ws);
			schedule_delayed_work(&ut->cooling_work,
					      ut->poll_jiffies);
		}
	}
	mutex_unlock(&ut->lock);
}

static int charger_notifier_call(struct notifier_block *nb,
				 unsigned long event, void *data)
{
	struct usb_thermal *ut = container_of(nb, struct usb_thermal, psy_nb);

	if (event == PSY_EVENT_PROP_CHANGED)
		schedule_delayed_work(&ut->status_work, 0);

	return NOTIFY_OK;
}

static ssize_t temp_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct usb_thermal *ut = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", usb_thermal_get_temp(ut));
}
static DEVICE_ATTR(temp, 0444, temp_show, NULL);

static ssize_t sync_temp_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct usb_thermal *ut = dev_get_drvdata(dev);
	int state, temp;

	while (ut->hot_state == ut->synced_state) {
		if (wait_event_interruptible(ut->sync_wq,
				ut->hot_state != ut->synced_state))
			break;
	}

	state = ut->hot_state;
	ut->synced_state = state;

	temp = state ? 61 : 44;
	if (ut->temp_from_user)
		temp = ut->temp_from_user;

	return scnprintf(buf, PAGE_SIZE, "%d\n", temp);
}
static DEVICE_ATTR(sync_temp, 0440, sync_temp_show, NULL);

static ssize_t temp_from_user_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct usb_thermal *ut = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%d\n", ut->temp_from_user);
}

static ssize_t temp_from_user_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct usb_thermal *ut = dev_get_drvdata(dev);

	if (kstrtoint(buf, 0, &ut->temp_from_user))
		return -EINVAL;

	return count;
}
static DEVICE_ATTR(temp_from_user, 0660, temp_from_user_show,
		   temp_from_user_store);

static struct attribute *usb_thermal_attributes[] = {
	&dev_attr_sync_temp.attr,
	&dev_attr_temp.attr,
	&dev_attr_temp_from_user.attr,
	NULL,
};

static const struct attribute_group usb_thermal_attr_group = {
	.attrs = usb_thermal_attributes,
};

static int usb_thermal_probe(struct platform_device *pdev)
{
	struct usb_thermal *ut;
	int rc;

	ut = devm_kzalloc(&pdev->dev, sizeof(*ut), GFP_KERNEL);
	if (!ut)
		return -ENOMEM;

	ut->dev = &pdev->dev;
	ut->poll_jiffies = 50;
	init_waitqueue_head(&ut->sync_wq);
	mutex_init(&ut->lock);
	INIT_DELAYED_WORK(&ut->cooling_work, usb_cooling_handler);
	INIT_DELAYED_WORK(&ut->status_work, status_change_work);
	platform_set_drvdata(pdev, ut);

	rc = of_property_read_u32(pdev->dev.of_node, "qcom,channel-num",
				  &ut->channel);
	if (rc < 0)
		return rc;

	if (ut->channel >= 0xffff) {
		pr_err("%s: invalid qcom,channel-num=%u specified\n", __func__,
		       ut->channel);
		return -EINVAL;
	}

	ut->vadc = qpnp_get_vadc(&pdev->dev, "temp_typec");
	if (IS_ERR(ut->vadc)) {
		rc = PTR_ERR(ut->vadc);
		if (rc != -EPROBE_DEFER)
			pr_err("Couldn't get vadc rc=%d\n", rc);
		return rc;
	}

	ut->ws = wakeup_source_register("mz-usb-awake");
	if (!ut->ws)
		return -ENOMEM;

	rc = sysfs_create_group(&pdev->dev.kobj, &usb_thermal_attr_group);
	if (rc)
		pr_err("Couldn't create sysfs group rc=%d\n", rc);
	else
		meizu_sysfslink_register_name(&pdev->dev, "usb_thermal");

	ut->psy_nb.notifier_call = charger_notifier_call;
	rc = power_supply_reg_notifier(&ut->psy_nb);
	if (rc < 0) {
		pr_err("Couldn't register psy notifier rc=%d\n", rc);
		meizu_sysfslink_unregister_name("usb_thermal");
		sysfs_remove_group(&pdev->dev.kobj, &usb_thermal_attr_group);
		wakeup_source_unregister(ut->ws);
		return rc;
	}

	status_change_work(&ut->status_work.work);

	return 0;
}

static int usb_thermal_remove(struct platform_device *pdev)
{
	struct usb_thermal *ut = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&ut->psy_nb);
	cancel_delayed_work_sync(&ut->status_work);
	cancel_delayed_work_sync(&ut->cooling_work);
	meizu_sysfslink_unregister_name("usb_thermal");
	sysfs_remove_group(&pdev->dev.kobj, &usb_thermal_attr_group);
	wakeup_source_unregister(ut->ws);

	return 0;
}

static const struct of_device_id usb_thermal_of_match[] = {
	{ .compatible = "meizu,usb-thermal", },
	{ },
};

static struct platform_driver usb_thermal_driver = {
	.driver = {
		.name = "usb_thermal",
		.of_match_table = usb_thermal_of_match,
	},
	.probe = usb_thermal_probe,
	.remove = usb_thermal_remove,
};
module_platform_driver(usb_thermal_driver);

MODULE_DESCRIPTION("Meizu USB connector thermal monitor");
MODULE_LICENSE("GPL v2");
