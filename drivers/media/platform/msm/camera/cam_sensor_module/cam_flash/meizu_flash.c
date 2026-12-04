// SPDX-License-Identifier: GPL-2.0
/*
 * Meizu flash glue for cam_flash (Meizu 16th / 16th Plus).
 *
 * - registry of external flash LED driver ops (flashlight_dev_register)
 * - camera flash path (prepare / torch / flash / off) through those ops
 * - /sys/class/meizu/flash/{flash_power,flash,flash_both}
 */

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/kernel.h>
#include <linux/meizu-sys.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#include "cam_flash_dev.h"
#include "meizu_flash.h"

static const struct meizu_flash_ops *meizu_flash_dev_ops[MEIZU_FLASH_MAX_DEV];
static DEFINE_MUTEX(meizu_flash_mutex);

/* LED enable GPIO is shared by both camera-flash nodes */
static int meizu_flash_power_cnt;

/* sysfs state */
static bool flash_state;
static bool flash_all_state;
static unsigned int flash_mask;

/* Current table (mA) indexed by the sysfs duty value */
static const unsigned int curr_table[] = {
	25, 50, 75, 100, 125, 150, 175, 200, 225, 250,
	275, 300, 325, 350, 375, 400, 425, 450, 475, 500,
	525, 550, 575, 600, 625, 650, 675, 700, 725, 750,
	775, 800, 825, 850, 875, 900, 925, 950, 975, 1050,
};

/* Above this current the LEDs have to run in flash mode */
#define MEIZU_FLASH_TORCH_MAX_MA	180

int flashlight_dev_register(unsigned int id, const struct meizu_flash_ops *ops)
{
	if (id >= MEIZU_FLASH_MAX_DEV)
		return -EINVAL;

	mutex_lock(&meizu_flash_mutex);
	meizu_flash_dev_ops[id] = ops;
	mutex_unlock(&meizu_flash_mutex);

	return 0;
}
EXPORT_SYMBOL(flashlight_dev_register);

int flashlight_dev_unregister(unsigned int id)
{
	if (id >= MEIZU_FLASH_MAX_DEV)
		return -EINVAL;

	mutex_lock(&meizu_flash_mutex);
	meizu_flash_dev_ops[id] = NULL;
	mutex_unlock(&meizu_flash_mutex);

	return 0;
}
EXPORT_SYMBOL(flashlight_dev_unregister);

const struct meizu_flash_ops *meizu_flash_get_ops(unsigned int id)
{
	const struct meizu_flash_ops *ops;

	if (id >= MEIZU_FLASH_MAX_DEV)
		return NULL;

	mutex_lock(&meizu_flash_mutex);
	ops = meizu_flash_dev_ops[id];
	mutex_unlock(&meizu_flash_mutex);

	return ops;
}

bool meizu_flash_available(void)
{
	unsigned int i;

	for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++)
		if (meizu_flash_get_ops(i))
			return true;

	return false;
}

static void meizu_flash_set_gpios(struct cam_flash_ctrl *fctrl, bool enable)
{
	struct cam_flash_private_soc *soc_private =
		(struct cam_flash_private_soc *)fctrl->soc_info.soc_private;
	struct cam_soc_gpio_data *gpio_conf;
	int i;

	if (!soc_private)
		return;

	gpio_conf = soc_private->gpio_data;
	if (!gpio_conf || gpio_conf->cam_gpio_common_tbl_size <= 0)
		return;

	for (i = 0; i < gpio_conf->cam_gpio_common_tbl_size; i++)
		gpio_set_value_cansleep(
			gpio_conf->cam_gpio_common_tbl[i].gpio, enable);
}

static int meizu_flash_power(struct cam_flash_ctrl *fctrl, bool enable)
{
	mutex_lock(&meizu_flash_mutex);
	if (enable) {
		if (meizu_flash_power_cnt++ == 0)
			meizu_flash_set_gpios(fctrl, true);
	} else if (meizu_flash_power_cnt > 0) {
		if (--meizu_flash_power_cnt == 0)
			meizu_flash_set_gpios(fctrl, false);
	}
	mutex_unlock(&meizu_flash_mutex);

	return 0;
}

int meizu_flash_prepare(struct cam_flash_ctrl *fctrl, bool enable)
{
	const struct meizu_flash_ops *ops;
	unsigned int i;
	int rc;

	if (enable && !fctrl->is_regulator_enabled) {
		meizu_flash_power(fctrl, true);
		for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
			ops = meizu_flash_get_ops(i);
			if (!ops || !ops->init)
				continue;
			rc = ops->init(i);
			if (rc < 0) {
				CAM_ERR(CAM_FLASH, "init flash dev %u failed: %d",
					i, rc);
				return -EINVAL;
			}
		}
		fctrl->is_regulator_enabled = true;
	} else if (!enable && fctrl->is_regulator_enabled) {
		for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
			ops = meizu_flash_get_ops(i);
			if (!ops || !ops->release)
				continue;
			rc = ops->release(i);
			if (rc < 0) {
				CAM_ERR(CAM_FLASH,
					"release flash dev %u failed: %d", i, rc);
				return -EINVAL;
			}
		}
		meizu_flash_power(fctrl, false);
		fctrl->is_regulator_enabled = false;
	}

	return 0;
}

int meizu_flash_fire(struct cam_flash_ctrl *fctrl, int mode)
{
	const struct meizu_flash_ops *ops;
	unsigned int i, num, current_ma;
	int rc;

	if (mode == MEIZU_FLASH_MODE_TORCH) {
		num = fctrl->torch_num_sources;
		current_ma = MEIZU_FLASH_TORCH_MA;
	} else {
		num = fctrl->flash_num_sources;
		current_ma = MEIZU_FLASH_FLASH_MA;
	}

	for (i = 0; i < num && i < MEIZU_FLASH_MAX_DEV; i++) {
		ops = meizu_flash_get_ops(i);
		if (!ops)
			continue;

		CAM_DBG(CAM_FLASH, "flash dev %u mode %d current %u",
			i, mode, current_ma);
		rc = ops->cfg_duty(i, mode, current_ma);
		if (rc < 0) {
			CAM_ERR(CAM_FLASH, "flash dev %u config duty failed: %d",
				i, rc);
			return -EINVAL;
		}
		rc = ops->enable(i, mode, MEIZU_FLASH_LED_ALL);
		if (rc < 0) {
			CAM_ERR(CAM_FLASH, "flash dev %u enable failed: %d",
				i, rc);
			return -EINVAL;
		}
	}

	return 0;
}

int meizu_flash_off(struct cam_flash_ctrl *fctrl)
{
	const struct meizu_flash_ops *ops;
	unsigned int i;
	int rc;

	for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
		ops = meizu_flash_get_ops(i);
		if (!ops)
			continue;
		rc = ops->disable(i, MEIZU_FLASH_LED_ALL);
		if (rc < 0) {
			CAM_ERR(CAM_FLASH, "flash dev %u disable failed: %d",
				i, rc);
			return -EINVAL;
		}
	}

	fctrl->flash_state = CAM_FLASH_STATE_START;
	return 0;
}

/* ---------------------------------------------------------------------- */
/* sysfs                                                                   */
/* ---------------------------------------------------------------------- */

static int meizu_flash_current_mode(unsigned int current_ma)
{
	return current_ma > MEIZU_FLASH_TORCH_MAX_MA ?
		MEIZU_FLASH_MODE_FLASH : MEIZU_FLASH_MODE_TORCH;
}

static ssize_t show_flash_power(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return 0;
}

static ssize_t store_flash_power(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct cam_flash_ctrl *fctrl = dev_get_drvdata(dev);
	int enable, rc;

	if (!fctrl)
		return -EINVAL;
	if (kstrtoint(buf, 0, &enable))
		return -EINVAL;

	mutex_lock(&fctrl->flash_mutex);
	rc = meizu_flash_prepare(fctrl, !!enable);
	mutex_unlock(&fctrl->flash_mutex);

	return rc ? -EINVAL : count;
}

static ssize_t show_flash(struct device *dev,
			  struct device_attribute *attr, char *buf)
{
	return 0;
}

/*
 * "enable mode led duty"
 *   enable: 0 = off one LED, 1 = on one LED, 2 = all LEDs on, 3 = all off
 *   led:    1-based LED number, three LEDs per driver
 *   duty:   index into curr_table
 */
static ssize_t store_flash(struct device *dev,
			   struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct cam_flash_ctrl *fctrl = dev_get_drvdata(dev);
	const struct meizu_flash_ops *ops;
	int enable, mode, led, duty, id, rc = 0;
	unsigned int i, current_ma, bit;

	if (!fctrl)
		return -EINVAL;
	if (sscanf(buf, "%d %d %d %d", &enable, &mode, &led, &duty) != 4)
		return -EINVAL;

	pr_info("%s enter, enable:%d, mode:%d, led_id:%d, duty:%d.\n",
		__func__, enable, mode, led, duty);

	if (enable == 1 || enable == 2) {
		if (duty < 0 || duty >= ARRAY_SIZE(curr_table))
			return -EINVAL;
	}
	if (enable == 0 || enable == 1) {
		if (led < 1 || led > 3 * MEIZU_FLASH_MAX_DEV)
			return -EINVAL;
	}

	mutex_lock(&fctrl->flash_mutex);
	switch (enable) {
	case 3:
		if (!flash_state)
			break;
		for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
			ops = meizu_flash_get_ops(i);
			bit = (flash_mask >> (3 * i)) & MEIZU_FLASH_LED_ALL;
			if (ops && bit && ops->disable(i, bit) < 0) {
				rc = -EINVAL;
				goto out;
			}
			flash_mask &= ~(MEIZU_FLASH_LED_ALL << (3 * i));
		}
		rc = meizu_flash_prepare(fctrl, false);
		if (rc)
			goto out;
		flash_state = false;
		break;
	case 2:
		current_ma = curr_table[duty];
		mode = meizu_flash_current_mode(current_ma);
		if (!flash_state) {
			rc = meizu_flash_prepare(fctrl, true);
			if (rc)
				goto out;
		}
		for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
			ops = meizu_flash_get_ops(i);
			if (!ops)
				continue;
			flash_mask |= MEIZU_FLASH_LED_ALL << (3 * i);
			if (ops->cfg_duty(i, mode, current_ma) < 0 ||
			    ops->enable(i, mode, MEIZU_FLASH_LED_ALL) < 0) {
				rc = -EINVAL;
				goto out;
			}
		}
		flash_state = true;
		break;
	case 1:
		current_ma = curr_table[duty];
		mode = meizu_flash_current_mode(current_ma);
		id = (led - 1) / 3;
		bit = BIT(led - 1);
		if (!flash_mask && !flash_state) {
			rc = meizu_flash_prepare(fctrl, true);
			if (rc)
				goto out;
			flash_state = true;
		}
		ops = meizu_flash_get_ops(id);
		if (!ops)
			break;
		flash_mask |= bit;
		if (ops->cfg_duty(id, mode, current_ma) < 0 ||
		    ops->enable(id, mode, bit >> (3 * id)) < 0)
			rc = -EINVAL;
		break;
	case 0:
		id = (led - 1) / 3;
		bit = BIT(led - 1);
		ops = meizu_flash_get_ops(id);
		if (ops && ops->disable(id, bit >> (3 * id)) < 0) {
			rc = -EINVAL;
			goto out;
		}
		flash_mask &= ~bit;
		if (!flash_mask && flash_state) {
			rc = meizu_flash_prepare(fctrl, false);
			if (!rc)
				flash_state = false;
		}
		break;
	default:
		rc = -EINVAL;
		break;
	}
out:
	mutex_unlock(&fctrl->flash_mutex);

	return rc ? -EINVAL : count;
}

static ssize_t show_flash_all(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return 0;
}

/* <0: all LEDs off, otherwise index into curr_table for all LEDs */
static ssize_t store_flash_all(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct cam_flash_ctrl *fctrl = dev_get_drvdata(dev);
	const struct meizu_flash_ops *ops;
	unsigned int i, current_ma;
	int duty, mode, rc = 0;

	if (!fctrl)
		return -EINVAL;
	if (kstrtoint(buf, 0, &duty))
		return -EINVAL;
	if (duty >= (int)ARRAY_SIZE(curr_table))
		return -EINVAL;

	mutex_lock(&fctrl->flash_mutex);
	if (duty < 0) {
		for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
			ops = meizu_flash_get_ops(i);
			if (ops && ops->disable(i, MEIZU_FLASH_LED_ALL) < 0) {
				rc = -EINVAL;
				goto out;
			}
		}
		if (flash_all_state)
			rc = meizu_flash_prepare(fctrl, false);
		flash_all_state = false;
	} else {
		current_ma = curr_table[duty];
		mode = meizu_flash_current_mode(current_ma);
		if (!flash_all_state) {
			rc = meizu_flash_prepare(fctrl, true);
			if (rc)
				goto out;
		}
		for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
			ops = meizu_flash_get_ops(i);
			if (!ops)
				continue;
			if (ops->cfg_duty(i, mode, current_ma) < 0 ||
			    ops->enable(i, mode, MEIZU_FLASH_LED_ALL) < 0) {
				rc = -EINVAL;
				goto out;
			}
		}
		flash_all_state = true;
	}
out:
	mutex_unlock(&fctrl->flash_mutex);

	return rc ? -EINVAL : count;
}

static DEVICE_ATTR(flash_power, 0660, show_flash_power, store_flash_power);
static DEVICE_ATTR(flash, 0660, show_flash, store_flash);
static DEVICE_ATTR(flash_both, 0660, show_flash_all, store_flash_all);

void meizu_flash_sysfs_init(struct cam_flash_ctrl *fctrl)
{
	struct device *dev = &fctrl->pdev->dev;

	/* Only the main rear flash exposes the Meizu nodes */
	if (fctrl->soc_info.index != 0)
		return;

	if (device_create_file(dev, &dev_attr_flash_power) < 0)
		pr_err("%s: create flash_power failed\n", __func__);
	if (device_create_file(dev, &dev_attr_flash) < 0)
		pr_err("%s: create flash failed\n", __func__);
	if (device_create_file(dev, &dev_attr_flash_both) < 0)
		pr_err("%s: create flash_both failed\n", __func__);

	meizu_sysfslink_register_name(dev, "flash");
}

void meizu_flash_shutdown(struct cam_flash_ctrl *fctrl)
{
	const struct meizu_flash_ops *ops;
	unsigned int i;

	for (i = 0; i < MEIZU_FLASH_MAX_DEV; i++) {
		ops = meizu_flash_get_ops(i);
		if (ops && ops->shutdown)
			ops->shutdown(i);
	}

	if (meizu_flash_prepare(fctrl, false))
		CAM_ERR(CAM_FLASH, "power down flash failed");
}
