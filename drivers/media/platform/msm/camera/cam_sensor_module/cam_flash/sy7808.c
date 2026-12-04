// SPDX-License-Identifier: GPL-2.0
/*
 * Silergy SY7808 flash LED driver for the Meizu 16th / 16th Plus.
 *
 * Register map:
 *   0x01  enable: bit0/bit1 LED1/LED2, bits 3:2 mode (10 torch, 11 flash)
 *   0x03  LED1 flash current   0x04  LED2 flash current
 *   0x05  LED3 flash current, bit7 LED3 enable
 *   0x06..0x08  LED1..LED3 torch current
 *   0x0a  timing
 */

#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>

#include "meizu_flash.h"

#define SY7808_MAX_DEV		4

#define SY7808_REG_ENABLE	0x01
#define SY7808_REG_FLASH_LED1	0x03
#define SY7808_REG_FLASH_LED2	0x04
#define SY7808_REG_FLASH_LED3	0x05
#define SY7808_REG_TORCH_LED1	0x06
#define SY7808_REG_TORCH_LED2	0x07
#define SY7808_REG_TORCH_LED3	0x08
#define SY7808_REG_TIMING	0x0a

#define SY7808_MODE_TORCH	0x08
#define SY7808_MODE_FLASH	0x0c
#define SY7808_MODE_MASK	0x0c
#define SY7808_LED3_EN		BIT(7)

struct sy7808 {
	struct i2c_client *client;
	bool ready;
	unsigned int id;
	unsigned int mask;
	int mode;
	int refcnt;
};

static struct sy7808 sy7808_dev[SY7808_MAX_DEV];
static DEFINE_MUTEX(sy7808_mutex);

static u8 sy7808_read_reg(struct sy7808 *chip, u8 reg)
{
	int rc = i2c_smbus_read_byte_data(chip->client, reg);

	if (rc < 0) {
		pr_err("[ERROR]%s:read i2c reg fail, reg:0x%x, rc:%d.\n",
		       __func__, reg, rc);
		return 0;
	}

	return rc;
}

static int sy7808_write_reg(struct sy7808 *chip, u8 reg, u8 val)
{
	int rc = i2c_smbus_write_byte_data(chip->client, reg, val);

	if (rc < 0)
		pr_err("[ERROR]%s:write i2c reg fail, reg:0x%x, val:0x%x.\n",
		       __func__, reg, val);

	return rc;
}

static struct sy7808 *sy7808_get(unsigned int id, const char *func)
{
	if (id >= SY7808_MAX_DEV) {
		pr_err("[ERROR]%s:Invalid dev_id:%d.\n", func, id);
		return ERR_PTR(-EINVAL);
	}
	if (!sy7808_dev[id].ready) {
		pr_err("[ERROR]%s:Request device not ready:%d.\n", func, id);
		return ERR_PTR(-ENODEV);
	}

	return &sy7808_dev[id];
}

static int sy7808_init(unsigned int id)
{
	struct sy7808 *chip;
	int rc = 0;

	mutex_lock(&sy7808_mutex);
	chip = sy7808_get(id, __func__);
	if (IS_ERR(chip)) {
		mutex_unlock(&sy7808_mutex);
		return PTR_ERR(chip);
	}

	if (chip->refcnt++ == 0) {
		rc |= sy7808_write_reg(chip, SY7808_REG_ENABLE, 0);
		rc |= sy7808_write_reg(chip, SY7808_REG_TIMING, 0x0f);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED1, 0);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED2, 0);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED3, 0);
		rc |= sy7808_write_reg(chip, SY7808_REG_TORCH_LED1, 0);
		rc |= sy7808_write_reg(chip, SY7808_REG_TORCH_LED2, 0);
		rc |= sy7808_write_reg(chip, SY7808_REG_TORCH_LED3, 0);
	}
	mutex_unlock(&sy7808_mutex);

	if (rc < 0)
		pr_err("[ERROR]%s fail. return %d.\n", __func__, rc);

	return rc < 0 ? rc : 0;
}

static int sy7808_flash_enable(unsigned int id, int mode, unsigned int mask)
{
	struct sy7808 *chip;
	u8 val;
	int rc = 0;

	mutex_lock(&sy7808_mutex);
	chip = sy7808_get(id, __func__);
	if (IS_ERR(chip)) {
		mutex_unlock(&sy7808_mutex);
		return PTR_ERR(chip);
	}

	val = sy7808_read_reg(chip, SY7808_REG_ENABLE);
	val |= (mode == MEIZU_FLASH_MODE_TORCH) ?
		SY7808_MODE_TORCH : SY7808_MODE_FLASH;

	if (mask & 0x3) {
		val |= mask & 0x3;
		rc = sy7808_write_reg(chip, SY7808_REG_ENABLE, val);
	}
	if (mask & 0x4) {
		u8 led3;

		rc |= sy7808_write_reg(chip, SY7808_REG_ENABLE, val);
		led3 = sy7808_read_reg(chip, SY7808_REG_FLASH_LED3);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED3,
				       led3 | SY7808_LED3_EN);
	}

	chip->mode = mode;
	chip->mask |= mask;
	mutex_unlock(&sy7808_mutex);

	if (rc < 0)
		pr_err("[ERROR]%s fail. return %d.\n", __func__, rc);

	return rc < 0 ? rc : 0;
}

static int sy7808_flash_disable(unsigned int id, unsigned int mask)
{
	struct sy7808 *chip;
	u8 val;
	int rc = 0;

	mutex_lock(&sy7808_mutex);
	chip = sy7808_get(id, __func__);
	if (IS_ERR(chip)) {
		mutex_unlock(&sy7808_mutex);
		return PTR_ERR(chip);
	}

	chip->mask &= ~mask;

	val = sy7808_read_reg(chip, SY7808_REG_ENABLE);
	if (mask & 0x3)
		rc = sy7808_write_reg(chip, SY7808_REG_ENABLE,
				      val & ~(mask & 0x3));
	if (mask & 0x4) {
		u8 led3 = sy7808_read_reg(chip, SY7808_REG_FLASH_LED3);

		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED3,
				       led3 & ~SY7808_LED3_EN);
	}
	if (!(chip->mask & MEIZU_FLASH_LED_ALL)) {
		val = sy7808_read_reg(chip, SY7808_REG_ENABLE);
		rc |= sy7808_write_reg(chip, SY7808_REG_ENABLE,
				       val & ~SY7808_MODE_MASK);
	}
	mutex_unlock(&sy7808_mutex);

	if (rc < 0)
		pr_err("[ERROR]%s fail. return %d.\n", __func__, rc);

	return rc < 0 ? rc : 0;
}

static int sy7808_cfg_duty(unsigned int id, int mode, unsigned int current_ma)
{
	struct sy7808 *chip;
	int code, rc = 0;

	mutex_lock(&sy7808_mutex);
	chip = sy7808_get(id, __func__);
	if (IS_ERR(chip)) {
		mutex_unlock(&sy7808_mutex);
		return PTR_ERR(chip);
	}

	switch (mode) {
	case MEIZU_FLASH_MODE_TORCH:
		/* 4.2 mA per step */
		code = clamp_t(int, (int)(current_ma * 10 / 42) - 1, 0, 0x47);
		rc |= sy7808_write_reg(chip, SY7808_REG_TORCH_LED1, code);
		rc |= sy7808_write_reg(chip, SY7808_REG_TORCH_LED2, code);
		rc |= sy7808_write_reg(chip, SY7808_REG_TORCH_LED3, code);
		break;
	case MEIZU_FLASH_MODE_FLASH:
		/* 35.175 mA per step on LED1/LED2 */
		code = clamp_t(int, (int)(current_ma * 1000 / 35175) - 1,
			       0, 0x1d);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED1, code);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED2, code);
		/* 17.58 mA per step on LED3 */
		code = clamp_t(int, (int)(current_ma * 100 / 1758) - 1,
			       0, 0x3b);
		rc |= sy7808_write_reg(chip, SY7808_REG_FLASH_LED3, code);
		break;
	default:
		pr_err("[ERROR]%s fail. invalid flash mode:%d.\n",
		       __func__, mode);
		break;
	}
	mutex_unlock(&sy7808_mutex);

	if (rc < 0)
		pr_err("[ERROR]%s fail. return %d.\n", __func__, rc);

	return rc < 0 ? rc : 0;
}

static void sy7808_power_off(struct sy7808 *chip)
{
	sy7808_write_reg(chip, SY7808_REG_FLASH_LED3, 0);
	sy7808_write_reg(chip, SY7808_REG_ENABLE, 0);
}

static int sy7808_release(unsigned int id)
{
	struct sy7808 *chip;

	mutex_lock(&sy7808_mutex);
	chip = sy7808_get(id, __func__);
	if (IS_ERR(chip)) {
		mutex_unlock(&sy7808_mutex);
		return PTR_ERR(chip);
	}

	if (--chip->refcnt == 0) {
		sy7808_power_off(chip);
		chip->mode = 0;
		chip->mask = 0;
	} else if (chip->refcnt < 0) {
		chip->refcnt = 0;
	}
	mutex_unlock(&sy7808_mutex);

	return 0;
}

static int sy7808_shutdown(unsigned int id)
{
	if (id >= SY7808_MAX_DEV) {
		pr_err("[ERROR]%s:Invalid dev_id:%d.\n", __func__, id);
		return -EINVAL;
	}

	mutex_lock(&sy7808_mutex);
	if (sy7808_dev[id].ready)
		sy7808_power_off(&sy7808_dev[id]);
	mutex_unlock(&sy7808_mutex);

	return 0;
}

static const struct meizu_flash_ops sy7808_func_ops = {
	.init = sy7808_init,
	.enable = sy7808_flash_enable,
	.disable = sy7808_flash_disable,
	.cfg_duty = sy7808_cfg_duty,
	.release = sy7808_release,
	.shutdown = sy7808_shutdown,
};

static int sy7808_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct sy7808 *chip;
	u32 index;
	int rc;

	rc = of_property_read_u32(client->dev.of_node, "cell-index", &index);
	if (rc < 0) {
		dev_err(&client->dev, "failed to read cell-index: %d\n", rc);
		return rc;
	}
	if (index >= SY7808_MAX_DEV) {
		dev_err(&client->dev, "invalid cell-index %u\n", index);
		return -EINVAL;
	}

	mutex_lock(&sy7808_mutex);
	chip = &sy7808_dev[index];
	memset(chip, 0, sizeof(*chip));
	chip->client = client;
	chip->id = index;
	chip->ready = true;
	i2c_set_clientdata(client, chip);
	mutex_unlock(&sy7808_mutex);

	flashlight_dev_register(index, &sy7808_func_ops);
	dev_info(&client->dev, "sy7808 flash driver %u registered\n", index);

	return 0;
}

static int sy7808_remove(struct i2c_client *client)
{
	struct sy7808 *chip = i2c_get_clientdata(client);

	flashlight_dev_unregister(chip->id);
	mutex_lock(&sy7808_mutex);
	chip->ready = false;
	mutex_unlock(&sy7808_mutex);

	return 0;
}

static const struct i2c_device_id sy7808_id[] = {
	{ "sy7808", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sy7808_id);

static const struct of_device_id sy7808_of_match[] = {
	{ .compatible = "si,sy7808" },
	{ }
};
MODULE_DEVICE_TABLE(of, sy7808_of_match);

static struct i2c_driver sy7808_i2c_driver = {
	.driver = {
		.name = "sy7808",
		.of_match_table = sy7808_of_match,
	},
	.id_table = sy7808_id,
	.probe = sy7808_probe,
	.remove = sy7808_remove,
};
module_i2c_driver(sy7808_i2c_driver);

MODULE_DESCRIPTION("SY7808 flash LED driver for Meizu 16th");
MODULE_LICENSE("GPL v2");
