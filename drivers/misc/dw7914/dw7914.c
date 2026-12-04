// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project
/*
 * Dongwoon DW7914 LRA haptic driver.
 */

#define pr_fmt(fmt) "dw7914: " fmt

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define DW7914_CHIP_ID			0x40

/* registers */
#define DW7914_REG_CHIP_ID		0x00
#define DW7914_REG_STATUS		0x01
#define DW7914_REG_INT_EN		0x03
#define DW7914_REG_TRIG_CTRL		0x04
#define DW7914_REG_06			0x06
#define DW7914_REG_VD_CLAMP		0x0a
#define DW7914_REG_MODE			0x0b
#define DW7914_REG_PLAYBACK		0x0c
#define DW7914_REG_WAVE_SEQ0		0x0f	/* 8 wave slots: 0x0f..0x16 */
#define DW7914_REG_WAVE_LOOP0		0x17	/* 5 loop regs:  0x17..0x1b */
#define DW7914_REG_1F			0x1f
#define DW7914_REG_22			0x22
#define DW7914_REG_MEM_DATA		0x46
#define DW7914_REG_FIFO_ADDR		0x49
#define DW7914_REG_A3			0xa3
#define DW7914_REG_AE			0xae
#define DW7914_REG_AF			0xaf

#define DW7914_MODE_RAM			BIT(0)

#define DW7914_WAVE_SLOTS		8
#define DW7914_LOOP_REGS		5

/* RAM waveform bank: dw_<freq>hz.bin, written in 1 KiB chunks */
#define DW7914_BANK_SIZE		0x3000
#define DW7914_BANK_CHUNK		0x400

#define DW7914_VD_CLAMP_MV		8520
#define DW7914_VD_CLAMP_STEP_MV		40
#define DW7914_MAX_DURATION_MS		20000

/* LRA resonance used without calibration data */
static unsigned int lra_freq = 170;
module_param(lra_freq, uint, 0444);
MODULE_PARM_DESC(lra_freq, "LRA resonance in Hz, selects dw_<freq>hz.bin (165-175)");

enum dw7914_effect {
	DW7914_EFFECT_TICK,
	DW7914_EFFECT_POP,
	DW7914_EFFECT_CLICK,
	DW7914_EFFECT_DOUBLE_CLICK,
	DW7914_EFFECT_HEAVY_CLICK,
	DW7914_EFFECT_MAX,
};

struct dw7914_seq {
	u8 wave[DW7914_WAVE_SLOTS];
	u8 loop[DW7914_LOOP_REGS];
};

/*
 * The RAM bank uses the same wave numbering as the aw869x one of the 16th,
 * so use the same presets.
 * Bit 7 in a wave slot is a delay of (n & 0x7f) * 10 ms.
 */
static const struct dw7914_seq dw7914_effects[DW7914_EFFECT_MAX] = {
	[DW7914_EFFECT_TICK]		= { { 0x0b } },
	[DW7914_EFFECT_POP]		= { { 0x0b } },
	[DW7914_EFFECT_CLICK]		= { { 0x0d } },
	[DW7914_EFFECT_DOUBLE_CLICK]	= { { 0x81, 0x03, 0x8b, 0x03 } },
	[DW7914_EFFECT_HEAVY_CLICK]	= { { 0x03 } },
};

/* Timed vibration: wave 19 looped until stopped */
static const struct dw7914_seq dw7914_timed = { { 0x13 }, { 0x0f } };

struct dw7914 {
	struct i2c_client *client;
	struct led_classdev cdev;
	struct mutex lock;		/* i2c access and playback state */
	struct work_struct play_work;
	struct delayed_work stop_work;
	struct delayed_work bank_work;
	int en_gpio;
	unsigned int duration;
	u8 gain;
	bool bank_loaded;
};

static int dw7914_write(struct dw7914 *dw, u8 reg, u8 val)
{
	int ret = i2c_smbus_write_byte_data(dw->client, reg, val);

	if (ret < 0)
		dev_err(&dw->client->dev, "write 0x%02x=0x%02x failed: %d\n",
			reg, val, ret);
	return ret;
}

static int dw7914_read(struct dw7914 *dw, u8 reg)
{
	int ret = i2c_smbus_read_byte_data(dw->client, reg);

	if (ret < 0)
		dev_err(&dw->client->dev, "read 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int dw7914_update_bits(struct dw7914 *dw, u8 reg, u8 mask, u8 val)
{
	int ret = dw7914_read(dw, reg);

	if (ret < 0)
		return ret;
	return dw7914_write(dw, reg, (ret & ~mask) | (val & mask));
}

static int dw7914_raw_write(struct dw7914 *dw, const u8 *buf, u16 len)
{
	struct i2c_msg msg = {
		.addr = dw->client->addr,
		.flags = 0,
		.len = len,
		.buf = (u8 *)buf,
	};
	int ret = i2c_transfer(dw->client->adapter, &msg, 1);

	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
}

static void dw7914_fifo_size_set(struct dw7914 *dw)
{
	const u8 buf[] = { DW7914_REG_FIFO_ADDR, 0x2f, 0xfc };

	if (dw7914_raw_write(dw, buf, sizeof(buf)))
		dev_err(&dw->client->dev, "failed to set fifo size\n");
}

static void dw7914_vd_clamp_set(struct dw7914 *dw, unsigned int mv)
{
	dw7914_write(dw, DW7914_REG_VD_CLAMP, mv / DW7914_VD_CLAMP_STEP_MV);
}

static void dw7914_apply_gain(struct dw7914 *dw)
{
	unsigned int mv = DW7914_VD_CLAMP_MV * dw->gain / 0xff;

	dw7914_vd_clamp_set(dw, max(mv, (unsigned int)DW7914_VD_CLAMP_STEP_MV));
}

/* caller holds dw->lock */
static void dw7914_stop(struct dw7914 *dw)
{
	dw7914_write(dw, DW7914_REG_PLAYBACK, 0);
}

/* caller holds dw->lock */
static void dw7914_play_seq(struct dw7914 *dw, const struct dw7914_seq *seq,
			    bool effect)
{
	int i;

	dw7914_stop(dw);
	dw7914_update_bits(dw, DW7914_REG_MODE, DW7914_MODE_RAM, DW7914_MODE_RAM);
	/* written before effect ids, not before timed vibration */
	if (effect)
		dw7914_write(dw, DW7914_REG_TRIG_CTRL, 1);

	for (i = 0; i < DW7914_WAVE_SLOTS; i++)
		dw7914_write(dw, DW7914_REG_WAVE_SEQ0 + i, seq->wave[i]);
	for (i = 0; i < DW7914_LOOP_REGS; i++)
		dw7914_write(dw, DW7914_REG_WAVE_LOOP0 + i, seq->loop[i]);

	dw7914_write(dw, DW7914_REG_PLAYBACK, 1);
}

static void dw7914_bank_work(struct work_struct *work)
{
	struct dw7914 *dw = container_of(to_delayed_work(work), struct dw7914,
					 bank_work);
	const struct firmware *fw;
	char name[16];
	u8 *buf;
	int addr, ret;

	snprintf(name, sizeof(name), "dw_%uhz.bin", lra_freq);
	ret = request_firmware(&fw, name, &dw->client->dev);
	if (ret) {
		dev_err(&dw->client->dev, "failed to load %s: %d\n", name, ret);
		return;
	}

	if (fw->size < DW7914_BANK_SIZE) {
		dev_err(&dw->client->dev, "%s is too short (%zu)\n", name, fw->size);
		goto out;
	}

	buf = kmalloc(DW7914_BANK_CHUNK + 3, GFP_KERNEL);
	if (!buf)
		goto out;

	mutex_lock(&dw->lock);
	ret = dw7914_write(dw, DW7914_REG_MODE, DW7914_MODE_RAM);
	for (addr = 0; !ret && addr < DW7914_BANK_SIZE; addr += DW7914_BANK_CHUNK) {
		buf[0] = DW7914_REG_MEM_DATA;
		buf[1] = addr >> 8;
		buf[2] = addr & 0xff;
		memcpy(buf + 3, fw->data + addr, DW7914_BANK_CHUNK);
		ret = dw7914_raw_write(dw, buf, DW7914_BANK_CHUNK + 3);
	}
	dw->bank_loaded = !ret;
	mutex_unlock(&dw->lock);

	kfree(buf);
	if (ret)
		dev_err(&dw->client->dev, "failed to write %s: %d\n", name, ret);
	else
		dev_info(&dw->client->dev, "loaded %s\n", name);
out:
	release_firmware(fw);
}

static void dw7914_play_work(struct work_struct *work)
{
	struct dw7914 *dw = container_of(work, struct dw7914, play_work);

	mutex_lock(&dw->lock);
	if (dw->duration) {
		dw7914_play_seq(dw, &dw7914_timed, false);
		schedule_delayed_work(&dw->stop_work,
				      msecs_to_jiffies(dw->duration));
	}
	mutex_unlock(&dw->lock);
}

static void dw7914_stop_work(struct work_struct *work)
{
	struct dw7914 *dw = container_of(to_delayed_work(work), struct dw7914,
					 stop_work);

	mutex_lock(&dw->lock);
	dw->duration = 0;
	dw7914_stop(dw);
	mutex_unlock(&dw->lock);
}

static void dw7914_cancel(struct dw7914 *dw)
{
	cancel_work_sync(&dw->play_work);
	cancel_delayed_work_sync(&dw->stop_work);

	mutex_lock(&dw->lock);
	dw->duration = 0;
	dw7914_stop(dw);
	mutex_unlock(&dw->lock);
}

static struct dw7914 *cdev_to_dw7914(struct device *dev)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);

	return container_of(cdev, struct dw7914, cdev);
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct dw7914 *dw = cdev_to_dw7914(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", dw->duration);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct dw7914 *dw = cdev_to_dw7914(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;

	dw7914_cancel(dw);
	if (!val)
		return count;

	mutex_lock(&dw->lock);
	dw->duration = min_t(unsigned int, val, DW7914_MAX_DURATION_MS);
	mutex_unlock(&dw->lock);
	schedule_work(&dw->play_work);

	return count;
}

static ssize_t effect_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", DW7914_EFFECT_MAX - 1);
}

static ssize_t effect_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct dw7914 *dw = cdev_to_dw7914(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val >= DW7914_EFFECT_MAX)
		return -EINVAL;

	dw7914_cancel(dw);

	mutex_lock(&dw->lock);
	dw7914_play_seq(dw, &dw7914_effects[val], true);
	mutex_unlock(&dw->lock);

	return count;
}

static ssize_t gain_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct dw7914 *dw = cdev_to_dw7914(dev);

	return scnprintf(buf, PAGE_SIZE, "0x%02x\n", dw->gain);
}

static ssize_t gain_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct dw7914 *dw = cdev_to_dw7914(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val > 0xff)
		return -EINVAL;

	mutex_lock(&dw->lock);
	dw->gain = val;
	dw7914_apply_gain(dw);
	mutex_unlock(&dw->lock);

	return count;
}

static DEVICE_ATTR_RW(enable);
static DEVICE_ATTR_RW(effect);
static DEVICE_ATTR_RW(gain);

static struct attribute *dw7914_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_effect.attr,
	&dev_attr_gain.attr,
	NULL,
};

static const struct attribute_group dw7914_attr_group = {
	.attrs = dw7914_attrs,
};

static int dw7914_brightness_set(struct led_classdev *cdev,
				 enum led_brightness level)
{
	struct dw7914 *dw = container_of(cdev, struct dw7914, cdev);

	/* durations come through "enable"; only honour switching off here */
	if (level == LED_OFF)
		dw7914_cancel(dw);
	return 0;
}

static int dw7914_hw_init(struct dw7914 *dw)
{
	int id;

	id = dw7914_read(dw, DW7914_REG_CHIP_ID);
	if (id < 0)
		return id;
	if (id != DW7914_CHIP_ID) {
		dev_err(&dw->client->dev, "unknown chip id 0x%02x\n", id);
		return -ENODEV;
	}

	dw7914_write(dw, DW7914_REG_AF, 0x97);
	dw7914_write(dw, DW7914_REG_A3, 0x10);
	dw7914_write(dw, DW7914_REG_AE, 0x79);
	dw7914_fifo_size_set(dw);

	dw7914_write(dw, DW7914_REG_INT_EN, 0x2f);
	dw7914_write(dw, DW7914_REG_1F, 0x03);
	dw7914_write(dw, DW7914_REG_22, 0x05);
	dw7914_write(dw, DW7914_REG_06, 0x00);
	dw7914_vd_clamp_set(dw, DW7914_VD_CLAMP_MV);
	dw7914_fifo_size_set(dw);

	return 0;
}

static int dw7914_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct pinctrl *pinctrl;
	struct dw7914 *dw;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -ENODEV;

	dw = devm_kzalloc(dev, sizeof(*dw), GFP_KERNEL);
	if (!dw)
		return -ENOMEM;

	dw->client = client;
	dw->gain = 0xff;
	mutex_init(&dw->lock);
	INIT_WORK(&dw->play_work, dw7914_play_work);
	INIT_DELAYED_WORK(&dw->stop_work, dw7914_stop_work);
	INIT_DELAYED_WORK(&dw->bank_work, dw7914_bank_work);
	i2c_set_clientdata(client, dw);

	pinctrl = devm_pinctrl_get_select_default(dev);
	if (IS_ERR(pinctrl))
		dev_warn(dev, "no default pinctrl state\n");

	dw->en_gpio = of_get_named_gpio(dev->of_node, "dw7914,en-gpio", 0);
	if (!gpio_is_valid(dw->en_gpio)) {
		dev_err(dev, "no enable gpio\n");
		return -EINVAL;
	}

	ret = devm_gpio_request_one(dev, dw->en_gpio, GPIOF_OUT_INIT_LOW,
				    "dw7914_en");
	if (ret) {
		dev_err(dev, "failed to request enable gpio: %d\n", ret);
		return ret;
	}
	msleep(20);
	gpio_set_value(dw->en_gpio, 1);
	msleep(10);

	ret = dw7914_hw_init(dw);
	if (ret)
		goto err_disable;

	dw->cdev.name = "vibrator";
	dw->cdev.max_brightness = LED_FULL;
	dw->cdev.brightness_set_blocking = dw7914_brightness_set;
	ret = devm_led_classdev_register(dev, &dw->cdev);
	if (ret) {
		dev_err(dev, "failed to register led device: %d\n", ret);
		goto err_disable;
	}

	ret = sysfs_create_group(&dw->cdev.dev->kobj, &dw7914_attr_group);
	if (ret) {
		dev_err(dev, "failed to create sysfs nodes: %d\n", ret);
		goto err_disable;
	}

	/* give the firmware loader time to come up */
	schedule_delayed_work(&dw->bank_work, msecs_to_jiffies(5000));

	dev_info(dev, "DW7914 ready\n");
	return 0;

err_disable:
	gpio_set_value(dw->en_gpio, 0);
	return ret;
}

static int dw7914_remove(struct i2c_client *client)
{
	struct dw7914 *dw = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&dw->bank_work);
	dw7914_cancel(dw);
	sysfs_remove_group(&dw->cdev.dev->kobj, &dw7914_attr_group);
	gpio_set_value(dw->en_gpio, 0);

	return 0;
}

static void dw7914_shutdown(struct i2c_client *client)
{
	struct dw7914 *dw = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&dw->bank_work);
	dw7914_cancel(dw);
}

static int __maybe_unused dw7914_suspend(struct device *dev)
{
	struct dw7914 *dw = dev_get_drvdata(dev);

	dw7914_cancel(dw);
	return 0;
}

static SIMPLE_DEV_PM_OPS(dw7914_pm_ops, dw7914_suspend, NULL);

static const struct i2c_device_id dw7914_id[] = {
	{ "dw7914", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, dw7914_id);

static const struct of_device_id dw7914_of_match[] = {
	{ .compatible = "meizu,dw7914" },
	{ }
};
MODULE_DEVICE_TABLE(of, dw7914_of_match);

static struct i2c_driver dw7914_driver = {
	.driver = {
		.name = "dw7914",
		.of_match_table = dw7914_of_match,
		.pm = &dw7914_pm_ops,
	},
	.probe = dw7914_probe,
	.remove = dw7914_remove,
	.shutdown = dw7914_shutdown,
	.id_table = dw7914_id,
};
module_i2c_driver(dw7914_driver);

MODULE_DESCRIPTION("Dongwoon DW7914 haptic driver");
MODULE_LICENSE("GPL v2");
