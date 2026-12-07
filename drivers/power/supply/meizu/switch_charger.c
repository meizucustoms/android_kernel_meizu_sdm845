// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project

#define pr_fmt(fmt) "mz_sw_chg: " fmt

#include <linux/alarmtimer.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/meizu-sys.h>
#include <linux/module.h>
#include <linux/msm_drm_notify.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pmic-voter.h>
#include <linux/power/meizu_charger.h>
#include <linux/power_supply.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/usb/usbpd.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define CHARGER_VERSION		"V1.0_20180712"
#define MZ_VOTER		"MZ_SWITCH_CHARGER_VOTER"

#define THREAD_INTERVAL_NS	(20ULL * NSEC_PER_SEC)
#define PD_RETRY_INTERVAL_NS	(1ULL * NSEC_PER_SEC)
#define FAST_SOC_MAX		89
#define FUSB_TRIGGER_MAX	2
#define RAISE_RETRIES		2
#define RECHARGE_COUNT		6

#define ICL_MIN_UA		100000
#define ICL_ADJUST_MIN_UA	500000
#define ICL_ADJUST_MAX_UA	3000000
#define ICL_ADJUST_STEP_UA	100000
#define ICL_DECREASE_UA		75000
#define DECREASE_WAIT_MS	500
#define DECREASE_TRIES		5
#define PD_SAFE_UV		5000000
#define PD_FAST_UV		9000000
#define PD_RETRIES		10

enum {
	CHG_TYPE_NULL,
	CHG_TYPE_NORMAL,
	CHG_TYPE_8V,
	CHG_TYPE_PE10,
	CHG_TYPE_PD,
};

static const char * const fast_charge_type_string[] = {
	"NULL", "NULL", "PE2.0", "PE1.0", "PD",
};

static const char * const type_text[] = {
	"Unknown", "Battery", "UPS", "Mains", "USB", "USB_DCP", "USB_CDP",
	"USB_ACA", "USB_HVDCP", "USB_HVDCP_3", "USB_PD", "Wireless",
	"USB_FLOAT", "BMS", "Parallel", "Main", "Wipower", "TYPEC",
	"TYPEC_UFP", "TYPEC_DFP",
};

static const int normal_voltage_table[] = {
	0, 4000000, 7000000, 8000000, 9000000,
};

struct charge_standard {
	int temp_min;
	int temp_max;
	int vbat_min;
	int vbat_max;
	int fcc;
	int icl;
	int fast;
	int icl_8v;
	int icl_pe10;
};

struct charge_spec {
	const char *name;
	const struct charge_standard *table;
	int count;
	const struct charge_standard *cur;
};

#ifdef CONFIG_MACH_MEIZU_M1892
#define NORMAL_FCC_UA		4080000
#else
#define NORMAL_FCC_UA		2850000
#endif

static const struct charge_standard normal_standard = {
	-1, -1, -1, -1, NORMAL_FCC_UA, 2000000, 1, 3000000, 2000000,
};

static const struct charge_standard usb_abnormal_stand = {
	-1, -1, -1, -1, 0, 0, 0, 0, 0,
};

static const struct charge_standard fast_usb_mode_stand = {
	-1, -1, -1, -1, 2000000, 900000, 0, 0, 0,
};

static const struct charge_standard usb_mode_stand = {
	-1, -1, -1, -1, 2000000, 500000, 0, 0, 0,
};

static const struct charge_standard disable_fastcharging_stand = {
	-1, -1, -1, -1, NORMAL_FCC_UA, 2000000, 0, 3000000, 2000000,
};

static const struct charge_standard float_charge_stand = {
	-1, -1, -1, -1, NORMAL_FCC_UA, 1200000, 1, 3000000, 2000000,
};

static const struct charge_standard default_battery_standard = {
	-1, -1, -1, -1, 500000, 500000, 0, 0, 0,
};

#ifdef CONFIG_MACH_MEIZU_M1892
static const struct charge_standard battery_standard[] = {
	{ -1, 10, -1, -1, 0, 2000000, 0, 0, 0 },
	{ 1, 160, -1, -1, 1020000, 2000000, 0, 0, 0 },
	{ 151, 430, -1, 4200000, 4080000, 2000000, 1, 3000000, 2000000 },
	{ 421, 449, -1, 4200000, 3400000, 2000000, 1, 3000000, 2000000 },
	{ 151, 449, 4190000, -1, 2380000, 2000000, 1, 3000000, 2000000 },
	{ 440, -1, -1, -1, 0, 2000000, 0, 0, 0 },
};

static const struct charge_standard board_standard[] = {
	{ -1, 50, -1, -1, 4080000, 2000000, 1, 3000000, 2000000 },
	{ 48, -1, -1, -1, 3060000, 2000000, 1, 3000000, 2000000 },
};
#define BATTERY_SPEC_NAME	"M1892_battery"
#define BOARD_SPEC_NAME		"m1892_board_spec"
#else
static const struct charge_standard battery_standard[] = {
	{ -1, 10, -1, -1, 0, 2000000, 0, 0, 0 },
	{ 1, 160, -1, -1, 855000, 2000000, 0, 0, 0 },
	{ 151, 449, -1, 4200000, 2850000, 2000000, 1, 3000000, 2000000 },
	{ 151, 449, 4190000, -1, 1425000, 2000000, 1, 3000000, 2000000 },
	{ 440, -1, -1, -1, 0, 2000000, 0, 0, 0 },
};

static const struct charge_standard board_standard[] = {
	{ -1, 50, -1, -1, 2850000, 2000000, 1, 3000000, 2000000 },
	{ 48, -1, -1, -1, 2280000, 2000000, 1, 3000000, 2000000 },
};
#define BATTERY_SPEC_NAME	"m1882_battery"
#define BOARD_SPEC_NAME		"m1882_board_spec"
#endif

static struct charge_spec battery_spec = {
	.name = BATTERY_SPEC_NAME,
	.table = battery_standard,
	.count = ARRAY_SIZE(battery_standard),
};

static struct charge_spec board_spec = {
	.name = BOARD_SPEC_NAME,
	.table = board_standard,
	.count = ARRAY_SIZE(board_standard),
};

static const int pe_plus_10_increase[][2] = {
	{ 100000, 100 }, { 500000, 100 }, { 100000, 100 }, { 500000, 100 },
	{ 100000, 100 }, { 500000, 300 }, { 100000, 100 }, { 500000, 300 },
	{ 100000, 100 }, { 500000, 300 }, { 100000, 100 }, { 500000, 500 },
	{ 100000, 100 }, { 500000, 500 },
};

static const int pattern_8v[] = { 0, 2, 2, 1, 2, 1, 3, 4 };

static const int pattern_8v_symbol[][2][2] = {
	{ { 100000, 100 }, { 100000, 0 } },
	{ { 500000, 100 }, { 100000, 50 } },
	{ { 500000, 50 }, { 100000, 100 } },
	{ { 500000, 150 }, { 100000, 0 } },
	{ { 100000, 50 }, { 500000, 1100 } },
};

struct charger_info {
	struct charge_spec	*battery_spec;
	struct charge_spec	*board_spec;
	int			batt_temp;
	int			vbat;
	int			soc;
	int			ibat;
	int			board_temp;
};

struct switch_charger {
	struct device		*dev;
	struct notifier_block	fb_nb;
	struct notifier_block	cooling_nb;
	struct notifier_block	wakeup_nb;
	struct notifier_block	psy_nb;

	int			cmd_discharging;
	int			usb_hot;
	int			screen_on;
	int			fast_usb_mode;
	int			pc_port_online;
	int			real_type;
	int			online;
	int			recharge_count;
	atomic_t		raise_retries;
	int			board_temp_override;

	const struct charge_standard *battery_std;
	const struct charge_standard *board_std;
	const struct charge_standard *usb_std;
	const struct charge_standard *screen_std;
	const struct charge_standard *soc_std;
	const struct charge_standard *mcharge_std;
	const struct charge_standard *float_std;
	struct charge_standard	adjust;
	const struct charge_standard *fusb_std;
	struct charge_standard	result;

	struct mutex		info_lock;
	struct charger_info	info;

	int			state;
	struct votable		*fcc_votable;
	struct votable		*usb_icl_votable;
	struct votable		*chg_disable_votable;
	struct votable		*usb_irq_disable_votable;
	struct power_supply	*main_psy;
	struct power_supply	*batt_psy;
	struct power_supply	*usb_psy;
	struct power_supply	*pc_port_psy;

	struct task_struct	*thread;
	struct delayed_work	status_change_work;
	struct wakeup_source	*ws;
	struct alarm		alarm;
	struct mutex		lock;
	struct completion	abort;
	wait_queue_head_t	wait;
	int			wake_flag;
	int			fusb_gpio;
	int			fusb_count;
	int			fusb_low;
	struct usbpd		*pd;
	int			pd_active;
	int			pd_retries;
	bool			pd_busy;
};

static RAW_NOTIFIER_HEAD(mz_charger_wakeup_chain);

static DEFINE_MUTEX(mcharge_mutex);
static int mcharge_enabled = 1;

static int is_mcharge_enable(void)
{
	int enabled;

	mutex_lock(&mcharge_mutex);
	enabled = mcharge_enabled;
	mutex_unlock(&mcharge_mutex);

	return enabled;
}

static void store_mcharge_status(int enabled)
{
	mutex_lock(&mcharge_mutex);
	mcharge_enabled = enabled;
	mutex_unlock(&mcharge_mutex);
}

void mz_charger_wakeup_notify(void)
{
	raw_notifier_call_chain(&mz_charger_wakeup_chain, 0, NULL);
}
EXPORT_SYMBOL(mz_charger_wakeup_notify);

static void switch_charger_wake_thread(struct switch_charger *chip)
{
	__pm_wakeup_event(chip->ws, 2000);
	chip->wake_flag = 1;
	wake_up(&chip->wait);
}

static int psy_get_int(struct power_supply *psy, enum power_supply_property psp,
		       int *val)
{
	union power_supply_propval pval = {0, };
	int rc;

	rc = power_supply_get_property(psy, psp, &pval);
	if (rc >= 0)
		*val = pval.intval;

	return rc;
}

static int power_supply_get_vbus_voltage(struct power_supply *usb_psy)
{
	union power_supply_propval val = {0, };
	int rc;

	rc = power_supply_get_property(usb_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW,
				       &val);
	if (rc < 0) {
		pr_err("Couldn't get POWER_SUPPLY_PROP_VOLTAGE_NOW rc=%d\n", rc);
		return rc;
	}

	return val.intval;
}

static int power_supply_aicl_enable(struct power_supply *usb_psy, int enable)
{
	union power_supply_propval val = { .intval = enable, };
	int rc;

	rc = power_supply_set_property(usb_psy, POWER_SUPPLY_PROP_AICL_ENABLE,
				       &val);
	if (rc < 0) {
		pr_err("Couldn't set POWER_SUPPLY_PROP_AICL_ENABLE rc=%d\n", rc);
		return rc;
	}

	return 0;
}

static int power_supply_set_dcp_mode(struct power_supply *usb_psy, int mode)
{
	union power_supply_propval val = { .intval = mode, };
	int rc;

	rc = power_supply_set_property(usb_psy, POWER_SUPPLY_PROP_DCP_MODE,
				       &val);
	if (rc < 0)
		pr_err("Couldn't set POWER_SUPPLY_PROP_DCP_MODE rc=%d\n", rc);

	return rc;
}

static int switch_charger_set_input_suspend(struct power_supply *batt_psy,
					    int suspend)
{
	union power_supply_propval val = {0, };
	int rc;

	if (!batt_psy)
		return -EINVAL;

	rc = power_supply_get_property(batt_psy,
				       POWER_SUPPLY_PROP_INPUT_SUSPEND, &val);
	if (rc < 0) {
		pr_err("Couldn't get input suspend rc=%d\n", rc);
		return rc;
	}

	if (val.intval == suspend)
		return 0;

	val.intval = !!suspend;
	rc = power_supply_set_property(batt_psy,
				       POWER_SUPPLY_PROP_INPUT_SUSPEND, &val);
	if (rc < 0) {
		pr_err("Couldn't set input suspend rc=%d\n", rc);
		return rc;
	}

	power_supply_changed(batt_psy);
	return 0;
}

static bool standard_match(const struct charge_standard *std, int temp,
			   int vbat)
{
	return (std->temp_min == -1 || std->temp_min < temp) &&
	       (std->temp_max == -1 || temp < std->temp_max) &&
	       (std->vbat_min == -1 || std->vbat_min < vbat) &&
	       (std->vbat_max == -1 || vbat < std->vbat_max);
}

static const struct charge_standard *find_commend_standard(
		struct charge_spec *spec, int temp, int vbat)
{
	int i;

	if (spec->cur && standard_match(spec->cur, temp, vbat))
		return spec->cur;

	for (i = 0; i < spec->count; i++) {
		if (standard_match(&spec->table[i], temp, vbat)) {
			spec->cur = &spec->table[i];
			return spec->cur;
		}
	}

	return &default_battery_standard;
}

static void merge_standard(struct charge_standard *result,
			   const struct charge_standard *std)
{
	if (!std)
		return;

	result->fcc = min(result->fcc, std->fcc);
	result->icl = min(result->icl, std->icl);
	result->icl_pe10 = min(result->icl_pe10, std->icl_pe10);
	result->icl_8v = min(result->icl_8v, std->icl_8v);
	result->fast = min(result->fast, std->fast);
}

static int wait_abort(struct switch_charger *chip, unsigned long timeout)
{
	reinit_completion(&chip->abort);
	return wait_for_completion_timeout(&chip->abort, timeout);
}

static void mtk_pe_plus_10_decrease_volt_signal(struct switch_charger *chip)
{
	int vbus, i;

	for (i = 0; i < DECREASE_TRIES; i++) {
		vote(chip->usb_icl_votable, MZ_VOTER, true, ICL_DECREASE_UA);
		wait_abort(chip, msecs_to_jiffies(DECREASE_WAIT_MS));
		vbus = power_supply_get_vbus_voltage(chip->usb_psy);
		if (vbus < 0 || vbus <= 6000000)
			break;
	}
}

static int mtk_pe_plus_10_increase_volt_signal(struct switch_charger *chip)
{
	int high_retries = 2, low_retries = 2;
	int vbus, i;

	while (true) {
		for (i = 0; i < ARRAY_SIZE(pe_plus_10_increase); i++) {
			vote(chip->usb_icl_votable, MZ_VOTER, true,
			     pe_plus_10_increase[i][0]);
			if (wait_abort(chip,
				msecs_to_jiffies(pe_plus_10_increase[i][1])) ||
			    !chip->online) {
				mtk_pe_plus_10_decrease_volt_signal(chip);
				return -EINVAL;
			}
		}

		vbus = power_supply_get_vbus_voltage(chip->usb_psy);
		if (vbus <= 8000000 && low_retries > 0) {
			low_retries--;
			continue;
		}

		if (vbus < 6000000 || vbus > 8000000 || high_retries < 1)
			return 0;
		high_retries--;
	}
}

static bool send_8v_pattern(struct switch_charger *chip)
{
	int i, step, sym;

	for (i = 0; i < ARRAY_SIZE(pattern_8v); i++) {
		sym = pattern_8v[i];
		for (step = 0; step < 2; step++) {
			vote(chip->usb_icl_votable, MZ_VOTER, true,
			     pattern_8v_symbol[sym][step][0]);
			if (wait_abort(chip, msecs_to_jiffies(
					pattern_8v_symbol[sym][step][1])) ||
			    !chip->online)
				return false;
		}
	}

	return true;
}

static void switch_charger_raise_voltage(struct switch_charger *chip,
					 int retries)
{
	union power_supply_propval val = { .intval = 10000000, };
	int vbus, tries, attempt, rc;

	vote_lock_effect(chip->usb_irq_disable_votable, MZ_VOTER);
	vote_lock_effect(chip->usb_icl_votable, MZ_VOTER);
	vote_lock_effect(chip->fcc_votable, MZ_VOTER);
	vote(chip->fcc_votable, MZ_VOTER, true, 2000000);
	vote(chip->usb_irq_disable_votable, MZ_VOTER, false, 0);
	vote(chip->usb_icl_votable, MZ_VOTER, true, 1000000);
	vote(chip->chg_disable_votable, MZ_VOTER, false, 0);
	power_supply_aicl_enable(chip->usb_psy, 0);

	rc = power_supply_set_property(chip->usb_psy,
				       POWER_SUPPLY_PROP_PD_VOLTAGE_MAX, &val);
	if (rc < 0)
		pr_err("Couldn't set POWER_SUPPLY_PROP_VOLTAGE_MAX value rc=%d\n",
		       rc);

	for (attempt = 0; attempt < retries; attempt++) {
		tries = 4;
		do {
			if (!send_8v_pattern(chip)) {
				msleep(100);
				vbus = power_supply_get_vbus_voltage(
							chip->usb_psy);
				if (vbus >= 7000000)
					chip->state = CHG_TYPE_8V;
				goto out;
			}
			vbus = power_supply_get_vbus_voltage(chip->usb_psy);
		} while (vbus <= 7000000 && --tries);

		pr_info("Increase Voltage with PE_PLUS 2.0\n");
		vbus = power_supply_get_vbus_voltage(chip->usb_psy);
		if (vbus >= 7000000) {
			chip->state = CHG_TYPE_8V;
			break;
		}

		if (mtk_pe_plus_10_increase_volt_signal(chip) < 0) {
			msleep(100);
			vbus = power_supply_get_vbus_voltage(chip->usb_psy);
			if (vbus >= 6000000)
				chip->state = CHG_TYPE_PE10;
			break;
		}

		vbus = power_supply_get_vbus_voltage(chip->usb_psy);
		if (vbus >= 6000000) {
			chip->state = CHG_TYPE_PE10;
			break;
		}

		atomic_dec(&chip->raise_retries);
	}

out:
	power_supply_aicl_enable(chip->usb_psy, 1);
	vote_unlock_effect(chip->usb_irq_disable_votable, MZ_VOTER);
	vote_unlock_effect(chip->usb_icl_votable, MZ_VOTER);
	vote_unlock_effect(chip->fcc_votable, MZ_VOTER);
	vote(chip->fcc_votable, MZ_VOTER, false, 0);
	vote(chip->usb_irq_disable_votable, MZ_VOTER, false, 0);
	vote(chip->usb_icl_votable, MZ_VOTER, false, 0);
}

static void switch_charger_adjust_icl(struct switch_charger *chip)
{
	int vbus, target, icl;

	vbus = power_supply_get_vbus_voltage(chip->usb_psy);
	target = normal_voltage_table[chip->state];

	if (chip->state == CHG_TYPE_8V)
		icl = chip->adjust.icl_8v;
	else if (chip->state == CHG_TYPE_PE10)
		icl = chip->adjust.icl_pe10;
	else
		return;

	if (vbus < target) {
		icl += vbus - target - ICL_ADJUST_STEP_UA;
	} else if (vbus >= target + 500000) {
		if (chip->result.fcc >= normal_standard.fcc)
			icl += ICL_ADJUST_STEP_UA;
	}

	icl = clamp(icl, ICL_ADJUST_MIN_UA, ICL_ADJUST_MAX_UA);
	pr_info("vbus:%d normal:%d security current:%d\n", vbus, target, icl);

	if (chip->state == CHG_TYPE_8V)
		chip->adjust.icl_8v = icl;
	else
		chip->adjust.icl_pe10 = icl;

	merge_standard(&chip->result, &chip->adjust);
}

static void switch_charger_update_info(struct switch_charger *chip)
{
	struct charger_info *info = &chip->info;
	int val = 0, rc;

	mutex_lock(&chip->info_lock);
	if (!info->battery_spec) {
		info->battery_spec = &battery_spec;
		info->board_spec = &board_spec;
	}

	psy_get_int(chip->batt_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &info->vbat);
	psy_get_int(chip->batt_psy, POWER_SUPPLY_PROP_CAPACITY, &info->soc);
	psy_get_int(chip->batt_psy, POWER_SUPPLY_PROP_TEMP, &info->batt_temp);
	psy_get_int(chip->batt_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &info->ibat);

	if (chip->board_temp_override) {
		info->board_temp = chip->board_temp_override;
	} else {
		rc = psy_get_int(chip->batt_psy, POWER_SUPPLY_PROP_SKIN_TEMP,
				 &val);
		if (rc < 0) {
			pr_err("power supply get property skin temp error\n");
			info->board_temp = 25;
		} else {
			info->board_temp = val / 10;
		}
	}
	mutex_unlock(&chip->info_lock);

	rc = psy_get_int(chip->pc_port_psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (rc)
		pr_err("Couldn't get pc_port online rc=%d\n", rc);
	else
		chip->pc_port_online = val;

	rc = psy_get_int(chip->usb_psy, POWER_SUPPLY_PROP_REAL_TYPE, &val);
	if (rc < 0)
		pr_err("Couldn't get POWER_SUPPLY_PROP_REAL_TYPE rc=%d\n", rc);
	else if (val >= 0)
		chip->real_type = val;
}

static void switch_charger_select_standards(struct switch_charger *chip)
{
	struct charger_info *info = &chip->info;

	chip->battery_std = find_commend_standard(info->battery_spec,
						  info->batt_temp, info->vbat);

	if (chip->usb_hot) {
		pr_info("%s: disable charging.\n", __func__);
		chip->usb_std = &usb_abnormal_stand;
	} else if (!chip->pc_port_online) {
		chip->usb_std = &normal_standard;
	} else if (chip->fast_usb_mode) {
		chip->usb_std = &fast_usb_mode_stand;
	} else {
		chip->usb_std = &usb_mode_stand;
	}

	chip->screen_std = &normal_standard;
	if (chip->screen_on) {
		pr_info("%s: disable fastcharging.\n", __func__);
		chip->screen_std = &disable_fastcharging_stand;
	}

	chip->soc_std = &normal_standard;
	if (info->soc > FAST_SOC_MAX) {
		pr_info("%s: disable fastcharging.\n", __func__);
		chip->soc_std = &disable_fastcharging_stand;
	}

	chip->mcharge_std = &normal_standard;
	if (!is_mcharge_enable()) {
		pr_info("%s: disable fastcharging.\n", __func__);
		chip->mcharge_std = &disable_fastcharging_stand;
	}

	chip->float_std = &normal_standard;
	if (chip->real_type == POWER_SUPPLY_TYPE_USB_FLOAT)
		chip->float_std = &float_charge_stand;

	chip->fusb_std = &normal_standard;
	if (chip->fusb_count > FUSB_TRIGGER_MAX) {
		pr_info("%s: Disable fastcharging.\n", __func__);
		chip->fusb_std = &disable_fastcharging_stand;
	}

	chip->board_std = find_commend_standard(info->board_spec,
						info->board_temp, info->vbat);

	chip->result = *chip->battery_std;
	merge_standard(&chip->result, chip->board_std);
	merge_standard(&chip->result, chip->usb_std);
	merge_standard(&chip->result, chip->screen_std);
	merge_standard(&chip->result, chip->soc_std);
	merge_standard(&chip->result, chip->mcharge_std);
	merge_standard(&chip->result, chip->float_std);
	merge_standard(&chip->result, chip->fusb_std);
}

static struct usbpd *switch_charger_get_usbpd(struct switch_charger *chip)
{
	struct usbpd *pd;

	if (chip->pd)
		return chip->pd;

	pd = devm_usbpd_get_by_phandle(chip->dev, "usbpd");
	if (IS_ERR_OR_NULL(pd))
		return NULL;

	chip->pd = pd;
	return pd;
}

static int switch_charger_pd_fast_charge(struct switch_charger *chip)
{
	struct usbpd *pd = switch_charger_get_usbpd(chip);
	int uv;

	power_supply_set_dcp_mode(chip->usb_psy, 0);
	if (!pd)
		return chip->result.icl;

	uv = usbpd_select_fixed_pdo(pd, chip->result.fast ?
				    PD_FAST_UV : PD_SAFE_UV);
	if (uv == -EBUSY && chip->pd_retries > 0) {
		chip->pd_retries--;
		chip->pd_busy = true;
	} else if (uv > 0) {
		chip->state = uv > PD_SAFE_UV ? CHG_TYPE_PD : CHG_TYPE_NORMAL;
	} else {
		pr_err("Couldn't select PD %duV rc=%d\n", chip->result.fast ?
		       PD_FAST_UV : PD_SAFE_UV, uv);
	}

	return chip->result.icl;
}

static int switch_charger_fast_charge(struct switch_charger *chip)
{
	int vbus, i;

	if (chip->real_type == POWER_SUPPLY_TYPE_USB_PD)
		return switch_charger_pd_fast_charge(chip);

	if (!chip->result.fast) {
		if (chip->state == CHG_TYPE_PE10) {
			mtk_pe_plus_10_decrease_volt_signal(chip);
		} else if (chip->state == CHG_TYPE_8V) {
			for (i = 0; i < DECREASE_TRIES; i++) {
				vote(chip->usb_icl_votable, MZ_VOTER, true,
				     ICL_DECREASE_UA);
				wait_abort(chip,
					   msecs_to_jiffies(DECREASE_WAIT_MS));
				vbus = power_supply_get_vbus_voltage(
							chip->usb_psy);
				if (vbus <= 6000000)
					break;
			}
		} else {
			goto normal;
		}

		chip->state = CHG_TYPE_NORMAL;
		vote(chip->usb_icl_votable, MZ_VOTER, false, 0);
		atomic_set(&chip->raise_retries, RAISE_RETRIES);
		goto normal;
	}

	switch_charger_adjust_icl(chip);

	vbus = power_supply_get_vbus_voltage(chip->usb_psy);
	pr_info("%s: call.\n", __func__);
	if (vbus < 6000000)
		switch_charger_raise_voltage(chip,
					     atomic_read(&chip->raise_retries));

	if (chip->state == CHG_TYPE_PE10) {
		power_supply_set_dcp_mode(chip->usb_psy, 1);
		return chip->result.icl_pe10;
	}

	if (chip->state == CHG_TYPE_8V) {
		power_supply_set_dcp_mode(chip->usb_psy, 2);
		return chip->result.icl_8v;
	}

normal:
	power_supply_set_dcp_mode(chip->usb_psy, 0);
	return chip->result.icl;
}

static void switch_charger_recharge(struct switch_charger *chip)
{
#ifdef CONFIG_MACH_MEIZU_M1892
	struct charger_info *info = &chip->info;

	if (info->ibat > 30000 || info->vbat < 4300000) {
		chip->recharge_count = RECHARGE_COUNT;
		return;
	}

	if (chip->recharge_count > 0)
		chip->recharge_count--;

	if (!chip->recharge_count && info->vbat <= 4360000) {
		vote(chip->chg_disable_votable, MZ_VOTER, true, 0);
		msleep(100);
		vote(chip->chg_disable_votable, MZ_VOTER, false, 0);
		chip->recharge_count = RECHARGE_COUNT;
		pr_info("%s: recharge\n", __func__);
	}
#endif
}

static void switch_charger_update(struct switch_charger *chip)
{
	struct charger_info *info = &chip->info;
	int icl, fcc, vbus, type;

	chip->pd_busy = false;
	switch_charger_update_info(chip);
	switch_charger_select_standards(chip);

	icl = switch_charger_fast_charge(chip);
	fcc = chip->result.fcc;
	icl = max(icl, ICL_MIN_UA);

	if (fcc < 1) {
		vote(chip->chg_disable_votable, MZ_VOTER, true, 0);
		vote(chip->fcc_votable, MZ_VOTER, true, 0);
	} else {
		vote(chip->chg_disable_votable, MZ_VOTER, false, 0);
		vote(chip->fcc_votable, MZ_VOTER, true, fcc);
	}
	vote(chip->usb_icl_votable, MZ_VOTER, true, icl);

	switch_charger_recharge(chip);

	vbus = power_supply_get_vbus_voltage(chip->usb_psy);
	pr_info("[mpower][charger]<is_screen_on=%d><board_temp=%ddegree><soc=%d%%><vbat=%duV>\n",
		chip->screen_on, info->board_temp, info->soc, info->vbat);

	type = chip->real_type;
	if (type < 0 || type >= ARRAY_SIZE(type_text))
		type = 0;
	pr_info("[mpower][charger]<vbus=%duV><battery_temp=%ddegree><is_supported_fastcharging=%d><chr_type=%s>\n",
		vbus, info->batt_temp / 10, is_mcharge_enable(),
		type_text[type]);

	pr_info("[mpower][charger]<protocol_type=%s><setting_charging_current=%dmA><setting_input_current=%dmA>\n",
		fast_charge_type_string[chip->state],
		get_effective_result(chip->fcc_votable) / 1000,
		get_effective_result(chip->usb_icl_votable) / 1000);

	alarm_start_relative(&chip->alarm, ns_to_ktime(chip->pd_busy ?
			     PD_RETRY_INTERVAL_NS : THREAD_INTERVAL_NS));
}

static void switch_charger_reset(struct switch_charger *chip, bool online)
{
	mutex_lock(&chip->lock);
	chip->adjust = normal_standard;
	chip->fusb_count = chip->fusb_low;
	chip->state = CHG_TYPE_NORMAL;
	atomic_set(&chip->raise_retries, online ? RAISE_RETRIES : 0);
	chip->recharge_count = RECHARGE_COUNT;
	chip->screen_on = 1;
	chip->pd_retries = PD_RETRIES;
	mutex_unlock(&chip->lock);

	vote(chip->usb_icl_votable, MZ_VOTER, true, 500000);
	power_supply_aicl_enable(chip->usb_psy, 1);
}

static void status_change_work(struct work_struct *work)
{
	struct switch_charger *chip = container_of(work, struct switch_charger,
						   status_change_work.work);
	int online = 0, pd_active = 0, rc;

	rc = psy_get_int(chip->usb_psy, POWER_SUPPLY_PROP_ONLINE, &online);
	if (rc)
		pr_err("Couldn't get usb online rc=%d\n", rc);

	if (!online) {
		rc = psy_get_int(chip->pc_port_psy, POWER_SUPPLY_PROP_ONLINE,
				 &online);
		if (rc)
			pr_err("Couldn't get pc_port online rc=%d\n", rc);
	} else {
		online = 1;
	}

	rc = psy_get_int(chip->usb_psy, POWER_SUPPLY_PROP_PD_ACTIVE,
			 &pd_active);
	if (!rc && pd_active != chip->pd_active) {
		chip->pd_active = pd_active;
		if (online && chip->online == online) {
			mutex_lock(&chip->lock);
			chip->pd_retries = PD_RETRIES;
			mutex_unlock(&chip->lock);
			switch_charger_wake_thread(chip);
		}
	}

	if (chip->online == online)
		return;
	chip->online = online;

	if (!online)
		complete_all(&chip->abort);

	switch_charger_reset(chip, online);
	pr_info("[mpower][charger]<%s>\n", online ? "plug_in" : "plug_out");
	switch_charger_wake_thread(chip);
}

static int switch_charger_find_psys(struct switch_charger *chip)
{
	chip->main_psy = power_supply_get_by_name("main");
	if (!chip->main_psy)
		return -EAGAIN;

	chip->batt_psy = power_supply_get_by_name("battery");
	if (!chip->batt_psy)
		goto put_main;

	chip->usb_psy = power_supply_get_by_name("usb");
	if (!chip->usb_psy)
		goto put_batt;

	chip->pc_port_psy = power_supply_get_by_name("pc_port");
	if (!chip->pc_port_psy)
		goto put_usb;

	return 0;

put_usb:
	power_supply_put(chip->usb_psy);
	chip->usb_psy = NULL;
put_batt:
	power_supply_put(chip->batt_psy);
	chip->batt_psy = NULL;
put_main:
	power_supply_put(chip->main_psy);
	chip->main_psy = NULL;
	return -EAGAIN;
}

static int switch_charger_notifier_call(struct notifier_block *nb,
					unsigned long event, void *data)
{
	struct switch_charger *chip = container_of(nb, struct switch_charger,
						   psy_nb);

	if (event == PSY_EVENT_PROP_CHANGED)
		schedule_delayed_work(&chip->status_change_work, 0);

	return NOTIFY_OK;
}

static int switch_charger_thread(void *data)
{
	struct switch_charger *chip = data;
	int rc;

	pr_info("%s: enter\n", __func__);

	while (!kthread_should_stop()) {
		if (!switch_charger_find_psys(chip)) {
			chip->psy_nb.notifier_call =
				switch_charger_notifier_call;
			rc = power_supply_reg_notifier(&chip->psy_nb);
			if (rc >= 0)
				break;

			pr_err("Couldn't register psy notifier rc=%d\n", rc);
			chip->psy_nb.notifier_call = NULL;
			power_supply_put(chip->pc_port_psy);
			power_supply_put(chip->usb_psy);
			power_supply_put(chip->batt_psy);
			power_supply_put(chip->main_psy);
			chip->pc_port_psy = NULL;
			chip->usb_psy = NULL;
			chip->batt_psy = NULL;
			chip->main_psy = NULL;
		}
		pr_info("%s: wait for power supply ready.\n", __func__);
		msleep(200);
	}

	if (kthread_should_stop())
		return 0;

	status_change_work(&chip->status_change_work.work);

	while (!kthread_should_stop()) {
		wait_event_interruptible(chip->wait, chip->wake_flag ||
					 kthread_should_stop());
		chip->wake_flag = 0;

		mutex_lock(&chip->lock);
		if (chip->online)
			switch_charger_update(chip);
		else
			alarm_cancel(&chip->alarm);
		mutex_unlock(&chip->lock);
	}

	return 0;
}

static enum alarmtimer_restart alarm_timer_func(struct alarm *alarm,
						ktime_t now)
{
	struct switch_charger *chip = container_of(alarm, struct switch_charger,
						   alarm);

	pr_debug("alarm triggered\n");
	switch_charger_wake_thread(chip);
	return ALARMTIMER_NORESTART;
}

static int mz_charger_wakeup_notify_handler(struct notifier_block *nb,
					    unsigned long event, void *data)
{
	struct switch_charger *chip = container_of(nb, struct switch_charger,
						   wakeup_nb);

	switch_charger_wake_thread(chip);
	return NOTIFY_OK;
}

static int mz_usb_thermal_notify(struct notifier_block *nb,
				 unsigned long event, void *data)
{
	struct switch_charger *chip = container_of(nb, struct switch_charger,
						   cooling_nb);

	pr_info("is_hot=%lu, temp=%ld\n", event, (long)data);
	chip->wake_flag = 1;
	chip->usb_hot = !!event;
	complete_all(&chip->abort);
	return NOTIFY_OK;
}

static int fb_event_notify(struct notifier_block *nb, unsigned long event,
			   void *data)
{
	struct switch_charger *chip = container_of(nb, struct switch_charger,
						   fb_nb);
	struct msm_drm_notifier *evdata = data;
	int blank;

	if (event != MSM_DRM_EVENT_BLANK || !evdata || !evdata->data)
		return NOTIFY_OK;

	blank = *(int *)evdata->data;
	if (blank == MSM_DRM_BLANK_UNBLANK) {
		pr_debug("%s on\n", __func__);
		if (chip->screen_on == 1)
			return NOTIFY_OK;
		chip->screen_on = 1;
		if (atomic_read(&chip->raise_retries))
			atomic_set(&chip->raise_retries, RAISE_RETRIES);
	} else if (blank == MSM_DRM_BLANK_POWERDOWN) {
		pr_debug("%s off\n", __func__);
		if (chip->screen_on == 0)
			return NOTIFY_OK;
		chip->screen_on = 0;
	} else {
		return NOTIFY_OK;
	}

	complete_all(&chip->abort);
	switch_charger_wake_thread(chip);
	return NOTIFY_OK;
}

static irqreturn_t fusb_irq_handler(int irq, void *data)
{
	struct switch_charger *chip = data;
	int low = !gpio_get_value(chip->fusb_gpio);

	pr_info("%s: fusb trigger.\n", __func__);
	if (low) {
		chip->fusb_count++;
		complete_all(&chip->abort);
		switch_charger_wake_thread(chip);
	}
	chip->fusb_low = low;

	return IRQ_HANDLED;
}

static ssize_t show_charger_version(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "%s\n", CHARGER_VERSION);
}
static DEVICE_ATTR(charger_version, 0444, show_charger_version, NULL);

static ssize_t show_vbus_voltage(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct switch_charger *chip = dev_get_drvdata(dev);

	return snprintf(buf, PAGE_SIZE, "%d\n",
			power_supply_get_vbus_voltage(chip->usb_psy));
}
static DEVICE_ATTR(vbus_voltage, 0444, show_vbus_voltage, NULL);

static ssize_t show_fast_usb_mode(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct switch_charger *chip = dev_get_drvdata(dev);

	return snprintf(buf, PAGE_SIZE, "%d\n", chip->fast_usb_mode);
}

static ssize_t store_fast_usb_mode(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct switch_charger *chip = dev_get_drvdata(dev);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	chip->fast_usb_mode = !!val;
	switch_charger_wake_thread(chip);
	return count;
}
static DEVICE_ATTR(fast_usb_mode, 0660, show_fast_usb_mode,
		   store_fast_usb_mode);

static ssize_t show_fastcharging(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "%d\n", is_mcharge_enable());
}

static ssize_t store_fastcharging(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct switch_charger *chip = dev_get_drvdata(dev);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	store_mcharge_status(!!val);
	switch_charger_wake_thread(chip);
	return count;
}
static DEVICE_ATTR(fastcharging, 0660, show_fastcharging,
		   store_fastcharging);

static ssize_t show_board_temp(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct switch_charger *chip = dev_get_drvdata(dev);
	int temp = chip->board_temp_override;
	int rc;

	if (!temp) {
		rc = psy_get_int(chip->batt_psy, POWER_SUPPLY_PROP_SKIN_TEMP,
				 &temp);
		if (rc < 0) {
			pr_err("power supply get property skin temp error\n");
			temp = 25;
		} else {
			temp /= 10;
		}
	}

	return snprintf(buf, PAGE_SIZE, "%d\n", temp);
}

static ssize_t store_board_temp(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct switch_charger *chip = dev_get_drvdata(dev);

	if (kstrtoint(buf, 0, &chip->board_temp_override))
		return -EINVAL;

	switch_charger_wake_thread(chip);
	return count;
}
static DEVICE_ATTR(board_temp, 0664, show_board_temp, store_board_temp);

static ssize_t show_cmd_discharging(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct switch_charger *chip = dev_get_drvdata(dev);

	return snprintf(buf, PAGE_SIZE, "%d\n", chip->cmd_discharging);
}

static ssize_t store_cmd_discharging(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct switch_charger *chip = dev_get_drvdata(dev);
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	chip->cmd_discharging = !!val;
	switch_charger_set_input_suspend(chip->batt_psy, chip->cmd_discharging);
	return count;
}
static DEVICE_ATTR(cmd_discharging, 0660, show_cmd_discharging,
		   store_cmd_discharging);

static struct attribute *switch_charger_attributes[] = {
	&dev_attr_cmd_discharging.attr,
	&dev_attr_fastcharging.attr,
	&dev_attr_fast_usb_mode.attr,
	&dev_attr_board_temp.attr,
	&dev_attr_vbus_voltage.attr,
	&dev_attr_charger_version.attr,
	NULL,
};

static const struct attribute_group switch_charger_attr_group = {
	.attrs = switch_charger_attributes,
};

static int switch_charger_find_votables(struct switch_charger *chip)
{
	chip->chg_disable_votable = find_votable("CHG_DISABLE");
	if (!chip->chg_disable_votable) {
		pr_err("Couldn't find CHG_DISABLE votable\n");
		return -EPROBE_DEFER;
	}

	chip->fcc_votable = find_votable("FCC");
	if (!chip->fcc_votable) {
		pr_err("Couldn't find FCC votable\n");
		return -EPROBE_DEFER;
	}

	chip->usb_icl_votable = find_votable("USB_ICL");
	if (!chip->usb_icl_votable) {
		pr_err("Couldn't find USB_ICL votable\n");
		return -EPROBE_DEFER;
	}

	chip->usb_irq_disable_votable = find_votable("USB_IRQ_DISABLE");
	if (!chip->usb_irq_disable_votable) {
		pr_err("Couldn't find USB_IRQ_DISABLE votable\n");
		return -EPROBE_DEFER;
	}

	return 0;
}

static void switch_charger_init_fusb(struct switch_charger *chip)
{
	struct device_node *node = chip->dev->of_node;
	struct pinctrl *pinctrl;
	struct pinctrl_state *state;
	int irq, rc;

	irq = of_irq_get_byname(node, "fusb_irq");
	if (irq < 0) {
		pr_info("Couldn't get %s irq\n", "fusb_irq");
		return;
	}

	chip->fusb_gpio = of_get_named_gpio(node, "fusb_irq-gpio", 0);
	if (!gpio_is_valid(chip->fusb_gpio)) {
		pr_err("Couldn't get fusb_irq-gpio rc=%d\n", chip->fusb_gpio);
		return;
	}

	pinctrl = devm_pinctrl_get(chip->dev);
	if (IS_ERR_OR_NULL(pinctrl)) {
		pr_err("Couldn't get %s pinctrl rc=%ld\n", "fusb_irq",
		       PTR_ERR(pinctrl));
		return;
	}

	state = pinctrl_lookup_state(pinctrl, "default");
	if (IS_ERR_OR_NULL(state)) {
		pr_err("Couldn't find the default pinctrl state\n");
		goto put;
	}

	rc = pinctrl_select_state(pinctrl, state);
	if (rc < 0) {
		pr_err("Couldn't select the default pinctrl state rc=%d\n", rc);
		goto put;
	}

	rc = devm_request_threaded_irq(chip->dev, irq, NULL, fusb_irq_handler,
				       IRQF_TRIGGER_RISING |
				       IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
				       "fusb_irq_rising", chip);
	if (rc < 0) {
		pr_err("Couldn't request fusb irq %d rc=%d\n", irq, rc);
		goto put;
	}

	chip->fusb_low = !gpio_get_value(chip->fusb_gpio);
	chip->fusb_count = chip->fusb_low;
put:
	devm_pinctrl_put(pinctrl);
}

static int switch_charger_probe(struct platform_device *pdev)
{
	struct switch_charger *chip;
	int rc;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	mutex_init(&chip->lock);
	mutex_init(&chip->info_lock);
	init_waitqueue_head(&chip->wait);
	init_completion(&chip->abort);
	INIT_DELAYED_WORK(&chip->status_change_work, status_change_work);
	alarm_init(&chip->alarm, ALARM_BOOTTIME, alarm_timer_func);
	chip->adjust = normal_standard;
	chip->screen_on = 1;
	chip->state = CHG_TYPE_NORMAL;
	chip->recharge_count = RECHARGE_COUNT;
	chip->fusb_gpio = -EINVAL;
	platform_set_drvdata(pdev, chip);

	rc = switch_charger_find_votables(chip);
	if (rc < 0)
		return rc;

	chip->ws = wakeup_source_register("mz-chg-ws");
	if (!chip->ws)
		return -ENOMEM;

	vote(chip->usb_irq_disable_votable, MZ_VOTER, false, 0);
	vote(chip->usb_icl_votable, MZ_VOTER, true, 2000000);

	switch_charger_init_fusb(chip);

	chip->thread = kthread_run(switch_charger_thread, chip, "mz_sw_chg");
	if (IS_ERR(chip->thread)) {
		rc = PTR_ERR(chip->thread);
		pr_err("Couldn't create charger thread rc=%d\n", rc);
		goto unvote;
	}

	chip->fb_nb.notifier_call = fb_event_notify;
	msm_drm_register_client(&chip->fb_nb);
	chip->cooling_nb.notifier_call = mz_usb_thermal_notify;
	register_usb_cooling_listener(&chip->cooling_nb);
	chip->wakeup_nb.notifier_call = mz_charger_wakeup_notify_handler;
	raw_notifier_chain_register(&mz_charger_wakeup_chain,
				    &chip->wakeup_nb);

	rc = sysfs_create_group(&pdev->dev.kobj, &switch_charger_attr_group);
	if (rc < 0)
		pr_err("Couldn't create sysfs group rc=%d\n", rc);

	rc = meizu_sysfslink_register_name(&pdev->dev, "charger");
	if (rc < 0)
		pr_err("Couldn't create the charger link rc=%d\n", rc);

	return 0;

unvote:
	vote(chip->usb_icl_votable, MZ_VOTER, false, 0);
	wakeup_source_unregister(chip->ws);
	return rc;
}

static int switch_charger_remove(struct platform_device *pdev)
{
	struct switch_charger *chip = platform_get_drvdata(pdev);

	if (chip->psy_nb.notifier_call)
		power_supply_unreg_notifier(&chip->psy_nb);
	msm_drm_unregister_client(&chip->fb_nb);
	unregister_usb_cooling_listener(&chip->cooling_nb);
	raw_notifier_chain_unregister(&mz_charger_wakeup_chain,
				      &chip->wakeup_nb);
	alarm_cancel(&chip->alarm);
	kthread_stop(chip->thread);
	cancel_delayed_work_sync(&chip->status_change_work);
	meizu_sysfslink_unregister_name("charger");
	sysfs_remove_group(&pdev->dev.kobj, &switch_charger_attr_group);
	wakeup_source_unregister(chip->ws);

	return 0;
}

static const struct of_device_id switch_charger_of_match[] = {
	{ .compatible = "meizu,switch_charger", },
	{ },
};

static struct platform_driver switch_charger_driver = {
	.driver = {
		.name = "switch_charger",
		.of_match_table = switch_charger_of_match,
	},
	.probe = switch_charger_probe,
	.remove = switch_charger_remove,
};
module_platform_driver(switch_charger_driver);

MODULE_DESCRIPTION("Meizu switch charger");
MODULE_LICENSE("GPL v2");
