// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project

#define pr_fmt(fmt) "ui_soc: %s: " fmt, __func__

#include <linux/alarmtimer.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/time.h>
#include <linux/workqueue.h>

#define UI_SOC_TEMP_OPEN		0x4fffffff
#define UI_SOC_SHUTDOWN_UV		3210000
#define UI_SOC_LOW_SOC_UV		3380000

struct ui_soc_status {
	int soc;
	int vbat;
	int ibat;
	int temp;
	int ui_soc;
};

struct socv_point {
	int soc;
	int vbat;
};

struct socv_list {
	const struct socv_point *tb;
	int temp_lo;
	int temp_hi;
	int count;
	int interval;
};

static const struct socv_point socv_tb_normal[] = {
	{ 2, 3500000 },
	{ 1, 3400000 },
	{ 0, 3300000 },
};

static const struct socv_point socv_tb_abnormal[] = {
	{ 5, 3600000 },
	{ 2, 3500000 },
	{ 1, 3400000 },
	{ 0, 3300000 },
};

static const struct socv_list socv_lists[] = {
	{ socv_tb_abnormal, UI_SOC_TEMP_OPEN, 20,
	  ARRAY_SIZE(socv_tb_abnormal), 4 },
	{ socv_tb_normal, 10, UI_SOC_TEMP_OPEN,
	  ARRAY_SIZE(socv_tb_normal), 10 },
};

static const struct socv_list default_socv_list = {
	socv_tb_normal, UI_SOC_TEMP_OPEN, UI_SOC_TEMP_OPEN,
	ARRAY_SIZE(socv_tb_normal), 10,
};

struct ui_soc_chip {
	struct device *dev;
	struct power_supply *bms_psy;
	struct power_supply *ui_psy;
	struct power_supply_desc ui_psy_desc;
	struct notifier_block nb;
	struct delayed_work poll_work;
	struct alarm wakeup_alarm;
	struct wakeup_source *ws;
	struct mutex poll_lock;
	struct mutex data_lock;

	struct mutex ui_lock;
	int ui_soc;
	bool update;
	bool sync;
	const struct socv_list *list;
	time64_t last;
	const struct ui_soc_status *cur;

	struct ui_soc_status status;
	int interval;
	bool cold;
	bool ready;
};

static enum power_supply_property ui_soc_props[] = {
	POWER_SUPPLY_PROP_CAPACITY,
};

static bool socv_list_match(const struct socv_list *list, int temp)
{
	return (list->temp_lo == UI_SOC_TEMP_OPEN || list->temp_lo < temp) &&
	       (list->temp_hi == UI_SOC_TEMP_OPEN || temp < list->temp_hi);
}

static int get_psy_int(struct power_supply *psy,
		       enum power_supply_property psp, int *val)
{
	union power_supply_propval pval = {0, };
	int rc;

	if (!psy)
		return -ENODEV;

	rc = power_supply_get_property(psy, psp, &pval);
	if (!rc)
		*val = pval.intval;

	return rc;
}

static int is_usb_plugged_in(void)
{
	struct power_supply *psy;
	int online = 0;

	psy = power_supply_get_by_name("usb");
	if (psy) {
		get_psy_int(psy, POWER_SUPPLY_PROP_ONLINE, &online);
		power_supply_put(psy);
		if (online)
			return online;
	}

	psy = power_supply_get_by_name("pc_port");
	if (psy) {
		get_psy_int(psy, POWER_SUPPLY_PROP_ONLINE, &online);
		power_supply_put(psy);
	}

	return online;
}

static int ui_get_chip_soc(struct ui_soc_chip *chip)
{
	if (chip->cur->soc)
		return chip->cur->soc;

	return chip->cur->vbat >= UI_SOC_LOW_SOC_UV ? 1 : 0;
}

static bool ui_is_charging(struct ui_soc_chip *chip)
{
	const struct ui_soc_status *st = chip->cur;

	if (st->ibat >= 50000)
		return true;
	if (!is_usb_plugged_in())
		return false;
	if (st->ibat < -10000)
		return st->ui_soc < st->soc;

	return true;
}

static int ui_soc_update(struct ui_soc_chip *chip)
{
	const struct socv_list *list;
	time64_t now = ktime_get_real_seconds();
	int charging = ui_is_charging(chip);
	int soc = ui_get_chip_soc(chip);
	int temp = chip->cur->temp;
	int vbat, cap, i;

	mutex_lock(&chip->ui_lock);

	list = chip->list;
	if (!list || !socv_list_match(list, temp)) {
		list = &default_socv_list;
		for (i = 0; i < ARRAY_SIZE(socv_lists); i++) {
			if (socv_list_match(&socv_lists[i], temp)) {
				list = &socv_lists[i];
				break;
			}
		}
		chip->list = list;
	}

	vbat = chip->cur->vbat;
	if (vbat <= UI_SOC_SHUTDOWN_UV) {
		chip->ui_soc = 0;
		mutex_unlock(&chip->ui_lock);
		return 0;
	}

	cap = soc;
	if (list->count > 0 && vbat <= list->tb[0].vbat) {
		for (i = 0; i < list->count; i++) {
			cap = list->tb[i].soc;
			if (i == list->count - 1 || vbat > list->tb[i + 1].vbat)
				break;
		}
	}
	if (cap < soc)
		soc = cap;

	if (chip->ui_soc == -1) {
		chip->ui_soc = chip->cur->soc;
		goto out;
	}

	if (!chip->update || abs(now - chip->last) <= list->interval)
		goto out;

	if (soc < chip->ui_soc) {
		if (!charging || chip->sync) {
			chip->ui_soc--;
			chip->update = false;
			chip->last = now;
		}
	} else if (chip->ui_soc < soc) {
		if (charging || chip->sync) {
			chip->ui_soc++;
			chip->update = false;
			chip->last = now;
		}
	}
	if (chip->sync && soc == chip->ui_soc)
		chip->sync = false;

out:
	i = chip->ui_soc;
	mutex_unlock(&chip->ui_lock);

	return i;
}

static void ui_soc_restart_bms(struct ui_soc_chip *chip)
{
	union power_supply_propval val = { .intval = 1, };
	int rc;

	rc = power_supply_set_property(chip->bms_psy,
				       POWER_SUPPLY_PROP_RESTART, &val);
	if (rc < 0)
		pr_err("couldn't restart the fuel gauge: %d\n", rc);
}

static void bms_poll(struct work_struct *work)
{
	struct ui_soc_chip *chip = container_of(work, struct ui_soc_chip,
						poll_work.work);
	struct ui_soc_status st;
	int ui_soc, val;

	mutex_lock(&chip->data_lock);
	st = chip->status;
	mutex_unlock(&chip->data_lock);

	mutex_lock(&chip->poll_lock);
	__pm_wakeup_event(chip->ws, 1000);

	if (!get_psy_int(chip->bms_psy, POWER_SUPPLY_PROP_TEMP, &val))
		st.temp = val;
	if (!get_psy_int(chip->bms_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val))
		st.vbat = val;
	if (!get_psy_int(chip->bms_psy, POWER_SUPPLY_PROP_CAPACITY, &val))
		st.soc = val;
	if (!get_psy_int(chip->bms_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &val))
		st.ibat = -val;

	/*
	 * The PMI fuel gauge reports 50 % until its first SoC estimate. Taking
	 * that as the start value left ui_soc at 50 % for the whole discharge,
	 * since ui_soc only moves towards a higher SoC while charging.
	 */
	if (!get_psy_int(chip->bms_psy, POWER_SUPPLY_PROP_SOC_REPORTING_READY,
			 &val) && !val) {
		pr_debug("fuel gauge not ready\n");
		goto out;
	}

	if ((unsigned int)st.soc > 100 || !st.vbat) {
		pr_debug("fuel gauge not ready\n");
		goto out;
	}

	mutex_lock(&chip->ui_lock);
	chip->update = true;
	chip->cur = &st;
	mutex_unlock(&chip->ui_lock);

	ui_soc = ui_soc_update(chip);
	st.ui_soc = ui_soc;

	mutex_lock(&chip->data_lock);
	if (!memcmp(&chip->status, &st, sizeof(st))) {
		mutex_unlock(&chip->data_lock);
	} else {
		mutex_unlock(&chip->data_lock);
		if (!ui_soc)
			msleep(3000);
		mutex_lock(&chip->data_lock);
		chip->status = st;
		chip->ready = true;
		mutex_unlock(&chip->data_lock);
		power_supply_changed(chip->ui_psy);
	}

	if (st.temp < 1) {
		chip->cold = true;
	} else if (st.temp > 149 && chip->cold) {
		chip->cold = false;
		pr_info("battery warmed up, restarting the fuel gauge\n");
		ui_soc_restart_bms(chip);
		msleep(3000);
	}

	pr_info("[mpower][fuelgauge]<ui_soc=%d%%><soc=%d%%><battery_temp=%d.%ddegree><vbat=%duV><ibat=%duA>\n",
		ui_soc, st.soc, st.temp / 10, abs(st.temp % 10), st.vbat,
		st.ibat);

out:
	__pm_relax(chip->ws);
	mutex_unlock(&chip->poll_lock);

	mutex_lock(&chip->data_lock);
	st = chip->status;
	val = chip->ready;
	mutex_unlock(&chip->data_lock);

	if (!val)
		chip->interval = 1;
	else if (st.soc < 2)
		chip->interval = 2;
	else if (st.soc < 10 || is_usb_plugged_in() || st.vbat <= 3600000 ||
		 st.temp < 1)
		chip->interval = 10;
	else if (st.ibat < -999999)
		chip->interval = 20;
	else
		chip->interval = 120;

	queue_delayed_work(system_wq, &chip->poll_work,
			   msecs_to_jiffies(chip->interval * 1000));
}

static int ui_soc_get_property(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct ui_soc_chip *chip = power_supply_get_drvdata(psy);

	if (psp != POWER_SUPPLY_PROP_CAPACITY)
		return power_supply_get_property(chip->bms_psy, psp, val);

	mutex_lock(&chip->data_lock);
	val->intval = chip->ready ? chip->status.ui_soc : -1;
	mutex_unlock(&chip->data_lock);

	return 0;
}

static int ui_soc_notifier_call(struct notifier_block *nb, unsigned long ev,
				void *v)
{
	struct ui_soc_chip *chip = container_of(nb, struct ui_soc_chip, nb);
	struct power_supply *psy = v;

	if (ev == PSY_EVENT_PROP_CHANGED && !strcmp(psy->desc->name, "bms")) {
		pm_wakeup_event(chip->dev, 20);
		mod_delayed_work(system_wq, &chip->poll_work, 0);
	}

	return NOTIFY_OK;
}

static enum alarmtimer_restart ui_soc_wakeup_func(struct alarm *alarm,
						  ktime_t now)
{
	struct ui_soc_chip *chip = container_of(alarm, struct ui_soc_chip,
						wakeup_alarm);

	pm_wakeup_event(chip->dev, 100);
	mod_delayed_work(system_wq, &chip->poll_work, 0);

	return ALARMTIMER_NORESTART;
}

static int ui_soc_probe(struct platform_device *pdev)
{
	struct power_supply_config psy_cfg = {};
	struct ui_soc_chip *chip;
	int rc;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->bms_psy = power_supply_get_by_name("bms");
	if (!chip->bms_psy)
		return -EPROBE_DEFER;

	chip->ws = wakeup_source_register("ui-soc-ws");
	if (!chip->ws) {
		power_supply_put(chip->bms_psy);
		return -ENOMEM;
	}

	mutex_init(&chip->poll_lock);
	mutex_init(&chip->data_lock);
	mutex_init(&chip->ui_lock);
	INIT_DELAYED_WORK(&chip->poll_work, bms_poll);
	alarm_init(&chip->wakeup_alarm, ALARM_BOOTTIME, ui_soc_wakeup_func);

	chip->status.soc = 21;
	chip->status.vbat = 4200000;
	chip->status.ui_soc = 21;
	chip->ui_soc = -1;
	chip->last = ktime_get_real_seconds();
	platform_set_drvdata(pdev, chip);

	chip->ui_psy_desc.name = "ui_soc";
	chip->ui_psy_desc.type = POWER_SUPPLY_TYPE_BMS;
	chip->ui_psy_desc.properties = ui_soc_props;
	chip->ui_psy_desc.num_properties = ARRAY_SIZE(ui_soc_props);
	chip->ui_psy_desc.get_property = ui_soc_get_property;
	psy_cfg.drv_data = chip;
	psy_cfg.of_node = pdev->dev.of_node;
	chip->ui_psy = devm_power_supply_register(&pdev->dev,
						  &chip->ui_psy_desc, &psy_cfg);
	if (IS_ERR(chip->ui_psy)) {
		rc = PTR_ERR(chip->ui_psy);
		dev_err(&pdev->dev, "couldn't register the psy: %d\n", rc);
		goto err;
	}

	chip->nb.notifier_call = ui_soc_notifier_call;
	rc = power_supply_reg_notifier(&chip->nb);
	if (rc < 0) {
		dev_err(&pdev->dev, "couldn't register notifier: %d\n", rc);
		goto err;
	}

	device_init_wakeup(&pdev->dev, true);
	queue_delayed_work(system_wq, &chip->poll_work, 0);

	return 0;

err:
	wakeup_source_unregister(chip->ws);
	power_supply_put(chip->bms_psy);
	return rc;
}

static int ui_soc_remove(struct platform_device *pdev)
{
	struct ui_soc_chip *chip = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&chip->nb);
	alarm_cancel(&chip->wakeup_alarm);
	cancel_delayed_work_sync(&chip->poll_work);
	wakeup_source_unregister(chip->ws);
	power_supply_put(chip->bms_psy);

	return 0;
}

static int ui_soc_suspend(struct device *dev)
{
	struct ui_soc_chip *chip = dev_get_drvdata(dev);
	struct ui_soc_status st;
	int ibat = 0, mode = 0, interval, discharge, factor;
	struct power_supply *usb;

	mutex_lock(&chip->data_lock);
	st = chip->status;
	mutex_unlock(&chip->data_lock);

	if (!get_psy_int(chip->bms_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &ibat))
		ibat = -ibat;

	if (st.temp < 1) {
		interval = 60;
	} else {
		discharge = -100000 - ibat;
		if (discharge > 20000) {
			if (discharge <= 500000)
				factor = 108000000;
			else if (discharge <= 1000000)
				factor = 90000000;
			else if (discharge <= 2000000)
				factor = 72000000;
			else
				factor = 54000000;
			interval = max(factor / discharge, 20);
		} else {
			interval = 5400;
		}
	}

	usb = power_supply_get_by_name("usb");
	if (usb) {
		get_psy_int(usb, POWER_SUPPLY_PROP_TYPEC_MODE, &mode);
		power_supply_put(usb);
	}
	if (mode - 1U < 5 && interval > 60)
		interval = 60;
	if (st.soc != st.ui_soc && interval > 30)
		interval = 30;

	pr_debug("ibat %d, wake up in %d s\n", ibat, interval);
	alarm_start_relative(&chip->wakeup_alarm, ktime_set(interval, 0));

	return 0;
}

static int ui_soc_resume(struct device *dev)
{
	struct ui_soc_chip *chip = dev_get_drvdata(dev);

	mod_delayed_work(system_wq, &chip->poll_work, 0);

	return 0;
}

static const struct dev_pm_ops ui_soc_pm_ops = {
	.suspend = ui_soc_suspend,
	.resume = ui_soc_resume,
};

static const struct of_device_id ui_soc_match[] = {
	{ .compatible = "meizu,ui-soc-psy" },
	{ }
};
MODULE_DEVICE_TABLE(of, ui_soc_match);

static struct platform_driver ui_soc_driver = {
	.driver = {
		.name = "ui-soc-psy",
		.of_match_table = ui_soc_match,
		.pm = &ui_soc_pm_ops,
	},
	.probe = ui_soc_probe,
	.remove = ui_soc_remove,
};
module_platform_driver(ui_soc_driver);

MODULE_DESCRIPTION("Meizu UI state of charge");
MODULE_LICENSE("GPL v2");
