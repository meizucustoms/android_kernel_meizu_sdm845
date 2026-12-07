// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project

#define pr_fmt(fmt) "oz8806: %s: " fmt, __func__

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/time.h>
#include <linux/workqueue.h>

#include "oz8806.h"

#define OZ8806_RETRY			8
#define OZ8806_FULL_RETRY		4
#define OZ8806_VOLT_MAX			5117
#define OZ8806_DEFAULT_TEMP		25
#define OZ8806_ERROR_TEMP		27
#define OZ8806_MAX_SUSPEND_CONSUME	12
#define OZ8806_MAX_SUSPEND_CHARGE	500

#define ABS(a, b)	((a) > (b) ? (a) - (b) : (b) - (a))

struct oz8806_data {
	struct power_supply *bat;
	struct i2c_client *client;
	struct delayed_work work;
	struct notifier_block pm_nb;
	spinlock_t work_lock;
	bool suspended;
	unsigned int interval;
	bool chip_ok;
	bool bmu_started;

	int soc;
	int volt;
	int curr;
	int temp;
	int capacity;
	int fcc;
	int discharge_current_th;
	u8 charge_end;
};

static DEFINE_MUTEX(update_mutex);
static struct oz8806_data *the_oz8806;

static struct oz8806_bmu_data bmu_data;
static struct oz8806_gas_gauge gas_gauge_data;
static struct oz8806_bmu_data *batt_info;
static struct oz8806_gas_gauge *gas_gauge;
static const struct oz8806_config *config = &oz8806_config_data;
static struct i2c_client *bmu_client;

static u8 adapter_status;
static bool bmu_init_done;
static bool oz8806_debug;
static unsigned long wkup_jiffies;

static const u8 oz8806_cell_num = 1;
static const bool bmulib_100p_coarse = true;
static const bool bmulib_temp_restore = true;

static int one_percent_rc;
static bool charge_end_flag;
static bool discharge_end_flag;
static bool power_on_flag;
static bool wait_ocv_flag;
static bool sleep_ocv_flag;
static int calculate_soc;
static int calculate_mah;
static u8 file_not_ok_cap = 15;
static u8 wait_times;
static u8 calculate_times;
static int fRSOC_PRE;
static u8 car_error_times;
static int car_error;
static bool car_resumed;
static int cap_to_be_restored;
static unsigned long time_sec;
static unsigned long previous_loop_timex;

static void oz8806_bmu_charge_end_process(void);
static void oz8806_bmu_discharge_end_process(void);
static unsigned long oz8806_get_boot_up_time(void);
static unsigned long oz8806_get_power_on_time(void);
static int oz8806_get_adapter_status(void);
static int oz8806_wakeup_full_power(void);
static bool oz8806_check_charger_full(void);

#define bmu_dbg(fmt, ...)					\
do {								\
	if (oz8806_debug)					\
		pr_info(fmt, ##__VA_ARGS__);			\
	else							\
		pr_debug(fmt, ##__VA_ARGS__);			\
} while (0)

static int full_charge_data(void)
{
	int one = gas_gauge->fcc_data / 100;

	return gas_gauge->fcc_data + one - 1 + (one - 1) * bmulib_100p_coarse;
}

static unsigned long oz8806_system_time(void)
{
	return div_u64(ktime_get_boot_ns(), NSEC_PER_SEC);
}

static int afe_register_read_byte(u8 index, u8 *dat)
{
	int ret, i;

	for (i = 0; i < OZ8806_RETRY; i++) {
		ret = i2c_smbus_read_byte_data(bmu_client, index);
		if (ret >= 0) {
			*dat = ret;
			return ret;
		}
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_register_write_byte(u8 index, u8 dat)
{
	int ret, i;

	for (i = 0; i < OZ8806_RETRY; i++) {
		ret = i2c_smbus_write_byte_data(bmu_client, index, dat);
		if (ret >= 0)
			return ret;
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_register_read_word(u8 index, u16 *dat)
{
	int ret, i;

	for (i = 0; i < OZ8806_RETRY; i++) {
		ret = i2c_smbus_read_word_data(bmu_client, index);
		if (ret >= 0) {
			*dat = ret;
			return ret;
		}
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int oz8806_write_word(u8 index, u16 data)
{
	return i2c_smbus_write_word_data(bmu_client, index, data);
}

static int oz8806_raw_to_mv(int raw)
{
	return ((s16)raw / 16) * config->volt_lsb / 100;
}

static int afe_read_cell_volt(int *voltage)
{
	int ret, volt, retry, inner;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		for (inner = 3; inner > 0; inner--) {
			ret = i2c_smbus_read_word_data(bmu_client,
						       OZ8806_OP_CELL_VOLT);
			if (ret < 0)
				break;

			volt = oz8806_raw_to_mv(ret);
			if ((unsigned int)volt > OZ8806_VOLT_MAX) {
				pr_err("voltage %d out of range, 0x%x\n",
				       volt, ret);
				ret = -1;
				break;
			}
			if (volt >= 2000 || !gas_gauge->bmu_init_ok ||
			    inner == 1) {
				*voltage = volt;
				return ret;
			}
			msleep(5);
		}
		msleep(5);
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_read_ocv_volt(int *voltage)
{
	int ret, volt, retry;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		ret = i2c_smbus_read_word_data(bmu_client, OZ8806_OP_OCV_LOW);
		if (ret < 0)
			continue;

		volt = oz8806_raw_to_mv(ret);
		if ((unsigned int)volt <= OZ8806_VOLT_MAX) {
			*voltage = volt;
			return ret;
		}
		pr_err("voltage %d out of range, 0x%x\n", volt, ret);
		ret = -1;
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_read_current(int *dat)
{
	int ret, retry;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		ret = i2c_smbus_read_word_data(bmu_client, OZ8806_OP_CURRENT);
		if (ret >= 0) {
			*dat = (s16)ret * config->curr_lsb / config->rsense /
				100 / 4;
			return ret;
		}
		msleep(5);
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_read_current_ua(int *dat)
{
	int ret;

	ret = i2c_smbus_read_word_data(bmu_client, OZ8806_OP_CURRENT);
	if (ret < 0)
		return ret;

	*dat = (s16)ret * config->curr_lsb * 10 / (config->rsense * 4);
	return 0;
}

static int afe_read_car(int *dat)
{
	int ret, retry;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		ret = i2c_smbus_read_word_data(bmu_client, OZ8806_OP_CAR);
		if (ret >= 0) {
			*dat = (s16)((s16)ret * config->car_lsb /
				     config->rsense);
			return ret;
		}
		msleep(5);
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_write_car(int dat)
{
	int ret, retry;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		ret = oz8806_write_word(OZ8806_OP_CAR,
					dat * config->rsense / config->car_lsb);
		if (ret >= 0)
			return ret;
		msleep(5);
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_read_board_offset(int *dat)
{
	int ret, retry, raw;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		ret = i2c_smbus_read_word_data(bmu_client,
					       OZ8806_OP_BOARD_OFFSET);
		if (ret >= 0) {
			raw = (s16)ret & 0x7ff;
			if (raw & 0x400)
				raw |= ~0x3ff;
			*dat = (s16)(raw * 78 / (config->rsense * 10));
			return ret;
		}
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static int afe_write_board_offset(int dat)
{
	int ret, retry, raw, min;

	for (retry = 0; retry < OZ8806_RETRY; retry++) {
		if (dat > 0) {
			raw = dat * config->rsense * 10 / 78;
			if (raw > 0x3ff)
				raw = 0x3ff;
		} else if (dat == 0) {
			raw = 0;
		} else {
			min = -0x13800 / (config->rsense * 10);
			if (dat < min)
				dat = min;
			raw = ((config->rsense * dat * 10) / 78 & 0x3ff) | 0x400;
		}
		ret = oz8806_write_word(OZ8806_OP_BOARD_OFFSET, raw);
		if (ret >= 0)
			return ret;
	}
	batt_info->i2c_error_times++;
	bmu_dbg("i2c error %d\n", ret);

	return ret;
}

static void oz8806_wake_ctrl(void)
{
	afe_register_write_byte(OZ8806_OP_CTRL,
				oz8806_cell_num > 1 ? 0x2c : 0x20);
}

static int oz8806_one_latitude_table(int number,
				     const struct oz8806_point *data, int value)
{
	int i, dx;

	if (number <= 0 || value < data[0].x)
		return data[0].y;

	for (i = 0; i < number; i++) {
		if (data[i].x == value)
			return data[i].y;
		if (data[i].x > value)
			break;
	}
	if (i == number)
		return data[number - 1].y;

	dx = data[i].x - data[i - 1].x;
	return (value - data[i - 1].x) * (data[i].y - data[i - 1].y) /
		(dx ? dx : 1) + data[i - 1].y;
}

static int oz8806_axis_index(const int *axis, int num, int value)
{
	int i;

	for (i = 1; i < num; i++)
		if (axis[i - 1] <= value && value < axis[i])
			break;

	return i < num ? i : num - 1;
}

static int oz8806_clamp_axis(const int *axis, int num, int value)
{
	if (value < axis[0])
		return axis[0];
	if (value >= axis[num - 1])
		return axis[num - 1];
	return value;
}

static u8 oz8806_lookup_rc_table(int volt, int curr, int temp, int *cal)
{
	const int *rc = &oz8806_rc_table[0][0];
	const int *x = oz8806_x_axis, *y = oz8806_y_axis, *z = oz8806_z_axis;
	const int xn = OZ8806_X_AXIS, yn = OZ8806_Y_AXIS, zn = OZ8806_Z_AXIS;
	int xi, yi, zi;
	s64 dx, dy, dz, xr, r00, r01, r10, r11, a, b, d;

	volt = oz8806_clamp_axis(x, xn, volt);
	curr = oz8806_clamp_axis(y, yn, curr);
	temp = oz8806_clamp_axis(z, zn, temp);

	xi = oz8806_axis_index(x, xn, volt);
	yi = oz8806_axis_index(y, yn, curr);
	zi = oz8806_axis_index(z, zn, temp);

	dx = x[xi] - x[xi - 1];
	dy = y[yi] - y[yi - 1];
	dz = z[zi] - z[zi - 1];
	if (!dx || !dy || !dz) {
		bmu_dbg("bad axis %d %d %d\n", xi, yi, zi);
		return 1;
	}

#define RC(xx, yy, zz)	rc[(xx) + ((yy) + (zz) * yn) * xn]
	xr = (s64)(volt - x[xi - 1]) * 100;
	xr = div64_s64(xr, dx);
	r00 = (s64)RC(xi - 1, yi - 1, zi - 1) * 100 +
	      xr * (RC(xi, yi - 1, zi - 1) - RC(xi - 1, yi - 1, zi - 1));
	r01 = (s64)RC(xi - 1, yi - 1, zi) * 100 +
	      xr * (RC(xi, yi - 1, zi) - RC(xi - 1, yi - 1, zi));
	r10 = (s64)RC(xi - 1, yi, zi - 1) * 100 +
	      xr * (RC(xi, yi, zi - 1) - RC(xi - 1, yi, zi - 1));
	r11 = (s64)RC(xi - 1, yi, zi) * 100 +
	      xr * (RC(xi, yi, zi) - RC(xi - 1, yi, zi));
#undef RC

	a = r00 + div64_s64((s64)(curr - y[yi - 1]) * (r10 - r00), dy);
	b = r01 + div64_s64((s64)(curr - y[yi - 1]) * (r11 - r01), dy);
	d = div64_s64((s64)(temp - z[zi - 1]) * (b - a), dz);
	*cal = div64_s64(a + d, 100);

	return 0;
}

static int calculate_soc_result(void)
{
	int curr = batt_info->fCurr;
	int infVolt, infCal = 0, end = 0, rc = 0, soc = 0;

	if (curr < 0) {
		infVolt = batt_info->fVolt - curr * gas_gauge->ri / 1000;
		bmu_dbg("infVolt %d curr %d\n", infVolt, curr);
		if (!oz8806_lookup_rc_table(infVolt, -curr,
					    batt_info->fCellTemp * 10,
					    &infCal)) {
			oz8806_lookup_rc_table(config->discharge_end_voltage,
					       -curr,
					       batt_info->fCellTemp * 10,
					       &end);
			rc = (infCal - end) * config->design_capacity / 10000 +
				one_percent_rc + 1;
			if (rc < 1)
				rc = one_percent_rc - 1;
			soc = config->design_capacity ?
				rc * 100 / config->design_capacity : 0;
		}
	} else {
		infVolt = batt_info->fVolt -
			curr * (gas_gauge->ri + 100) / 1000;
		soc = oz8806_one_latitude_table(OZ8806_OCV_DATA_NUM,
						oz8806_ocv_data, infVolt);
		rc = soc * config->design_capacity / 100;
		if (rc < 1)
			rc = one_percent_rc - 1;
	}
	bmu_dbg("rc %d soc %d\n", rc, soc);

	return soc;
}

static u8 pec_calculate(u8 crc, u8 data)
{
	u8 bit;

	for (bit = 0x80; bit; bit >>= 1) {
		crc = crc & 0x80 ? (crc << 1) ^ 0x07 : crc << 1;
		if (data & bit)
			crc ^= 0x07;
	}

	return crc;
}

static void check_oz8806_status(void)
{
	u8 data, ctrl;
	u16 addr;
	int ret, i;

	for (addr = 0x2f; addr > 0x27; addr--) {
		bmu_client->addr = addr;
		if (i2c_smbus_read_byte_data(bmu_client,
					     OZ8806_OP_I2CCONFIG) >= 0)
			break;
		pr_err("no chip at 0x%x\n", addr);
	}
	if (addr == 0x27)
		goto fail;

	ret = afe_register_read_byte(OZ8806_OP_PEC_CTRL, &data);
	if (ret >= 0 && (data & OZ8806_PEC_EN)) {
		data &= ~OZ8806_PEC_EN;
		ctrl = pec_calculate(0, addr << 1);
		ctrl = pec_calculate(ctrl, OZ8806_OP_PEC_CTRL);
		ctrl = pec_calculate(ctrl, data);
		i2c_smbus_write_word_data(bmu_client, OZ8806_OP_PEC_CTRL,
					  data | ctrl << 8);
	}

	if (oz8806_wakeup_full_power() < 0)
		goto fail;

	oz8806_wake_ctrl();
	msleep(10);
	i2c_smbus_write_byte_data(bmu_client, OZ8806_OP_ADC_CTRL, 2);
	msleep(10);
	for (i = 0; i < 11; i++) {
		bmu_client->addr = 0x2f;
		ret = i2c_smbus_read_byte_data(bmu_client, OZ8806_OP_ADC_CTRL);
		msleep(10);
		if (ret >= 0 && !(ret & BIT(2)))
			return;
		msleep(10);
	}
	pr_err("ADC not ready\n");
	return;

fail:
	batt_info->chip_error = 1;
	bmu_client->addr = 0x2f;
	pr_err("chip not found\n");
}

static void trim_bmu_VD23(void)
{
	u16 value = 0;
	u8 data, temp = 0;
	int ret = -1, i;

	for (i = 0; i < 3 && ret < 0; i++)
		ret = afe_register_read_word(OZ8806_OP_VD23, &value);
	if (ret < 0)
		return;

	data = ((value >> 8) & 0x01) | ((value >> 6) & 0x02);

	ret = -1;
	for (i = 0; i < 3 && ret < 0; i++)
		ret = afe_register_read_byte(OZ8806_OP_PEC_CTRL, &temp);
	if (ret < 0)
		return;

	temp &= ~0x03;
	temp |= data == 0x02 ? 0x03 : data;
	ret = -1;
	for (i = 0; i < 3 && ret < 0; i++)
		ret = afe_register_write_byte(OZ8806_OP_PEC_CTRL, temp);
}

static void check_shutdown_voltage(void)
{
	int soc;

	afe_read_cell_volt(&batt_info->fVolt);
	if (!sleep_ocv_flag)
		return;

	soc = oz8806_one_latitude_table(OZ8806_OCV_DATA_NUM, oz8806_ocv_data,
					batt_info->fOCVVolt);
	bmu_dbg("sleep ocv soc %d\n", soc);
	if (soc < calculate_soc)
		soc = calculate_soc;

	if (batt_info->fRSOC - soc > 20 ||
	    (soc < 6 &&
	     batt_info->fVolt < config->discharge_end_voltage - 50)) {
		if (soc < 0)
			soc = 0;
		batt_info->fRSOC = soc;
		batt_info->sCaMAH = soc * gas_gauge->fcc_data / 100;
		batt_info->fRC = batt_info->sCaMAH;
		if (batt_info->fRC > gas_gauge->overflow_data - 20)
			batt_info->fRC = gas_gauge->overflow_data - 20;
		afe_write_car(batt_info->fRC);
		batt_info->fRCPrev = batt_info->fRC;
		gas_gauge->sCtMAH = batt_info->sCaMAH;
		gas_gauge->discharge_sCtMAH =
			gas_gauge->fcc_data > batt_info->sCaMAH ?
			gas_gauge->fcc_data - batt_info->sCaMAH : 0;
	}
}

static void wait_ocv_flag_fun(void)
{
	u16 value = 0;
	u8 data;
	int ret = -1, i, volt;

	if (oz8806_get_boot_up_time() < 2000)
		msleep(2000 - oz8806_get_boot_up_time());

	wait_ocv_flag = true;
	for (i = 0; i < 3; i++) {
		ret = afe_register_read_word(OZ8806_OP_OCV_LOW, &value);
		if (ret < 0)
			continue;
		if (!(value & (OZ8806_POWER_OCV_FLAG | OZ8806_SLEEP_OCV_FLAG))) {
			if (oz8806_get_boot_up_time() < 2250)
				msleep(2250 - oz8806_get_boot_up_time());
		} else if (oz8806_get_power_on_time() < 2250) {
			msleep(2250 - oz8806_get_power_on_time());
		}
		break;
	}

	afe_read_cell_volt(&batt_info->fVolt);
	afe_read_current(&batt_info->fCurr);
	afe_read_car(&batt_info->fRC);
	batt_info->fRSOC = config->design_capacity ?
		batt_info->fRC * 100 / config->design_capacity : 0;
	bmu_dbg("volt %d curr %d car %d flag 0x%x temp %d\n",
		batt_info->fVolt, batt_info->fCurr, batt_info->fRC, value,
		batt_info->fCellTemp);

	if (ret < 0) {
		pr_err("couldn't read the OCV flags\n");
	} else if (value & OZ8806_POWER_OCV_FLAG) {
		power_on_flag = true;
		afe_read_ocv_volt(&batt_info->fOCVVolt);
		afe_read_cell_volt(&batt_info->fVolt);
		if (oz8806_cell_num > 1)
			batt_info->fOCVVolt = batt_info->fVolt;
		if (batt_info->fOCVVolt > config->charge_cv_voltage + 70) {
			afe_read_cell_volt(&batt_info->fVolt);
			batt_info->fOCVVolt = batt_info->fVolt;
		}
		afe_read_current(&batt_info->fCurr);

		volt = batt_info->fOCVVolt;
		if (batt_info->fCurr > 50)
			volt -= 100;
		batt_info->fRSOC = oz8806_one_latitude_table(
				OZ8806_OCV_DATA_NUM, oz8806_ocv_data, volt);
		if ((unsigned int)batt_info->fRSOC > 100)
			batt_info->fRSOC = 50;
		pr_info("power on OCV %d soc %d\n", batt_info->fOCVVolt,
			batt_info->fRSOC);

		batt_info->fRC = batt_info->fRSOC * config->design_capacity /
			100;
		afe_read_current(&batt_info->fCurr);
		if (batt_info->fRC >= gas_gauge->overflow_data - 10) {
			batt_info->fRC = gas_gauge->overflow_data -
				gas_gauge->overflow_data / 100;
			batt_info->fRCPrev = batt_info->fRC;
		}
		afe_write_car(batt_info->fRC);
		batt_info->fRCPrev = batt_info->fRC;
		gas_gauge->fcc_data = config->design_capacity;
		batt_info->sCaMAH = batt_info->fRSOC *
			config->design_capacity / 100;
		gas_gauge->sCtMAH = batt_info->sCaMAH;
		gas_gauge->discharge_sCtMAH = config->design_capacity -
			batt_info->sCaMAH;
	} else if (value & OZ8806_SLEEP_OCV_FLAG) {
		afe_read_ocv_volt(&batt_info->fOCVVolt);
		sleep_ocv_flag = true;
		pr_info("sleep OCV %d\n", batt_info->fOCVVolt);
	}

	afe_register_read_byte(OZ8806_OP_IDREV, &data);
	afe_register_read_byte(OZ8806_OP_CTRL, &data);
}

static int pick_capacity_from_car(int store_rc)
{
	int file_soc;

	file_soc = gas_gauge->fcc_data ?
		store_rc * 100 / gas_gauge->fcc_data : 0;

	if (power_on_flag) {
		gas_gauge->ocv_flag = 1;
		bmu_dbg("car soc %d vi soc %d ocv soc %d\n", file_soc,
			calculate_soc, batt_info->fRSOC);
		if (file_soc > 90 && batt_info->fRSOC > 90)
			return store_rc;
		if (batt_info->fCurr >= 0)
			return ABS(calculate_soc, file_soc) > 30 ?
				calculate_mah : store_rc;
		if (ABS(calculate_soc, file_soc) > 20 ||
		    (file_soc <= 5 &&
		     batt_info->fVolt < config->discharge_end_voltage - 50))
			return calculate_mah;
		return store_rc;
	}

	gas_gauge->ocv_flag = 0;
	afe_read_car(&batt_info->fRC);
	bmu_dbg("car %d now %d\n", store_rc, batt_info->fRC);
	if ((batt_info->fCurr > 0 && batt_info->fRC <= 2) ||
	    (batt_info->fCurr <= 0 && batt_info->fRC <= 0)) {
		if (ABS(calculate_soc, file_soc) > 30 ||
		    (file_soc <= 5 &&
		     batt_info->fVolt < config->discharge_end_voltage - 50))
			return calculate_mah;
		return store_rc;
	}
	if (ABS(batt_info->fRC, store_rc) > one_percent_rc)
		return batt_info->fRC;

	return store_rc;
}

static int pick_capacity_without_car(void)
{
	int rc, design = config->design_capacity;

	if (power_on_flag)
		return calculate_mah;

	afe_read_car(&batt_info->fRC);
	rc = batt_info->fRC;
	bmu_dbg("car %d vi %d\n", rc, calculate_mah);

	if ((batt_info->fCurr > 0 && rc > 2) ||
	    (batt_info->fCurr <= 0 && rc > 0)) {
		if (rc < one_percent_rc)
			file_not_ok_cap = 30;
		if (ABS(rc, calculate_mah) > file_not_ok_cap * design / 100)
			return calculate_mah;
		return rc;
	}

	if (bmulib_temp_restore && rc <= -(design * 9 / 100) &&
	    rc >= -design) {
		if (batt_info->fCellTemp < -5) {
			cap_to_be_restored = rc;
			rc = one_percent_rc - 1;
		} else if (calculate_soc >= 10 &&
			   (-rc < design * 10 / 100 ||
			    -rc >= design * 11 / 100)) {
			rc = min(-rc, calculate_mah);
		} else {
			rc = one_percent_rc + 5;
		}
		batt_info->fRC = rc;
		bmu_dbg("restored %d\n", rc);
		return rc;
	}

	pr_err("first power on without the OCV flag: car %d vi %d\n",
	       rc, calculate_mah);

	return calculate_mah;
}

static void bmu_wait_ready(void)
{
	u8 ctrl = 0;
	u16 value = 0;
	int ret;

	bmu_dbg("wait times %d\n", wait_times++);
	oz8806_wakeup_full_power();

	ret = afe_register_read_byte(OZ8806_OP_CTRL, &ctrl);
	batt_info->battery_ok = ctrl & OZ8806_BI_STATUS;
	if (ret < 0 || (ctrl & OZ8806_SLEEP_MODE))
		oz8806_wake_ctrl();

	ret = afe_register_read_word(OZ8806_OP_OCV_LOW, &value);
	if (ret >= 0 && (value & OZ8806_POWER_OCV_FLAG)) {
		pr_info("read flag too late\n");
		wait_ocv_flag_fun();
	}

	if (oz8806_get_power_on_time() < 2250)
		msleep(2250 - oz8806_get_power_on_time());

	afe_read_cell_volt(&batt_info->fVolt);
	afe_read_current(&batt_info->fCurr);
	afe_read_car(&batt_info->fRC);

	calculate_soc = calculate_soc_result();
	calculate_times++;
	calculate_mah = calculate_soc * config->design_capacity / 100;

	if (oz8806_get_boot_up_time() < 5000) {
		bmu_dbg("wait for the ADC\n");
		return;
	}

	gas_gauge->fcc_data = config->design_capacity;
	if (batt_info->fRC < 6 || power_on_flag)
		batt_info->sCaMAH = pick_capacity_without_car();
	else
		batt_info->sCaMAH = pick_capacity_from_car(batt_info->fRC);

	if (batt_info->sCaMAH <= 0) {
		afe_read_cell_volt(&batt_info->fVolt);
		batt_info->fRSOC = calculate_soc;
		if ((unsigned int)batt_info->fRSOC > 100)
			batt_info->fRSOC = 50;
		batt_info->fRC = batt_info->fRSOC * config->design_capacity /
			100;
		if (batt_info->fRC >= gas_gauge->overflow_data - 10) {
			batt_info->fRC = gas_gauge->overflow_data -
				gas_gauge->overflow_data / 100;
			batt_info->fRCPrev = batt_info->fRC;
		}
		afe_write_car(batt_info->fRC);
		batt_info->fRCPrev = batt_info->fRC;
		batt_info->sCaMAH = batt_info->fRC;
	}
	if (batt_info->sCaMAH > full_charge_data())
		batt_info->sCaMAH = full_charge_data();

	batt_info->fRSOC = gas_gauge->fcc_data ?
		batt_info->sCaMAH * 100 / gas_gauge->fcc_data : 0;
	batt_info->fRC = batt_info->sCaMAH;
	if (batt_info->fRC >= gas_gauge->overflow_data - 10) {
		batt_info->fRC = gas_gauge->overflow_data -
			gas_gauge->overflow_data / 100;
		batt_info->fRCPrev = batt_info->fRC;
	}
	pr_info("volt %d soc %d capacity %d fcc %d car %d curr %d\n",
		batt_info->fVolt * oz8806_cell_num, batt_info->fRSOC,
		batt_info->sCaMAH, gas_gauge->fcc_data, batt_info->fRC,
		batt_info->fCurr);

	afe_write_car(batt_info->fRC);
	batt_info->fRCPrev = batt_info->fRC;
	gas_gauge->sCtMAH = batt_info->sCaMAH;
	gas_gauge->discharge_sCtMAH =
		gas_gauge->fcc_data > batt_info->sCaMAH ?
		gas_gauge->fcc_data - batt_info->sCaMAH : 0;

	if (batt_info->fRSOC <= 0) {
		gas_gauge->discharge_end = 1;
		batt_info->fRSOC = 0;
		gas_gauge->sCtMAH = 0;
		gas_gauge->ocv_flag = 0;
	}
	if (batt_info->fRSOC >= 100) {
		gas_gauge->charge_end = 1;
		charge_end_flag = true;
		batt_info->fRSOC = 100;
		gas_gauge->discharge_sCtMAH = 0;
		gas_gauge->discharge_fcc_update = 1;
		gas_gauge->ocv_flag = 0;
	}

	if (sleep_ocv_flag)
		check_shutdown_voltage();

	fRSOC_PRE = batt_info->fRSOC;
	gas_gauge->bmu_init_ok = 1;
}

static void check_board_offset(void)
{
	int data = 0;

	afe_read_board_offset(&data);
	if (config->board_offset && config->board_offset != data) {
		afe_write_board_offset(config->board_offset);
		return;
	}

	afe_read_board_offset(&data);
	if (data > 10 || data <= 0)
		afe_write_board_offset(7);
	afe_read_board_offset(&data);
	bmu_dbg("board offset %d mA\n", data);
}

static void update_rsoc(void)
{
	batt_info->fRSOC = gas_gauge->fcc_data ?
		batt_info->sCaMAH * 100 / gas_gauge->fcc_data : 0;
}

static void charge_process(void)
{
	int ri = gas_gauge->batt_ri + gas_gauge->line_impedance;
	int delta = (s16)(batt_info->fRC - batt_info->fRCPrev);
	int cv = config->charge_cv_voltage;
	int curr, infVolt, infVolt2, infCal = 0, end = 0, reserve = 0;
	int reserve_volt, estimate, to_full, ratio;

	if (batt_info->fRSOC >= 100)
		return;

	bmu_dbg("chg capacity %d\n", delta);

	if (gas_gauge->charge_table_flag) {
		if (delta < 1)
			return;
		goto add_with_ratio;
	}

	curr = batt_info->fCurr;
	infVolt = batt_info->fVolt - ri * curr / 1000;
	curr = oz8806_clamp_axis(oz8806_y_axis, OZ8806_Y_AXIS, curr);
	if (curr > gas_gauge->max_charge_current_fix)
		curr = gas_gauge->max_charge_current_fix;
	infVolt2 = infVolt - ri * curr / 1000;
	if (infVolt2 < oz8806_x_axis[0]) {
		curr /= 2;
		bmu_dbg("lower current %d %d\n", infVolt, curr);
		infVolt2 = infVolt - ri * curr / 1000;
	}

	if (!oz8806_lookup_rc_table(infVolt2, curr,
				    batt_info->fCellTemp * 10, &infCal)) {
		oz8806_lookup_rc_table(config->discharge_end_voltage, curr,
				       batt_info->fCellTemp * 10, &end);
		reserve_volt = cv - ri * config->charge_end_current / 1000 -
			ri * oz8806_y_axis[0] / 1000;
		oz8806_lookup_rc_table(reserve_volt, oz8806_y_axis[0],
				       batt_info->fCellTemp * 10, &reserve);
		reserve = 10000 - reserve;
		if (reserve < 0)
			reserve = 0;
		if (reserve > gas_gauge->max_chg_reserve_percentage)
			reserve = gas_gauge->max_chg_reserve_percentage;
		if (infCal < end)
			end = infCal;

		estimate = infCal - end + reserve +
			gas_gauge->fix_chg_reserve_percentage;
		if (estimate < 0)
			estimate = 0;
		to_full = gas_gauge->fcc_data -
			gas_gauge->fcc_data * estimate / 10000;
		bmu_dbg("cal %d end %d reserve %d to full %d\n", infCal, end,
			reserve, to_full);

		if (to_full < 1 || gas_gauge->fcc_data <= batt_info->sCaMAH) {
			ratio = 0;
		} else {
			ratio = (gas_gauge->fcc_data - batt_info->sCaMAH) *
				1000 / to_full;
		}
		gas_gauge->charge_ratio = ratio;

		if (batt_info->fCurr < gas_gauge->fast_charge_step *
				       config->charge_end_current &&
		    batt_info->fVolt >= cv - 30 && delta < 1 &&
		    batt_info->fCurr > gas_gauge->discharge_current_th &&
		    ratio > gas_gauge->start_fast_charge_ratio) {
			delta = 1;
			bmu_dbg("fast charge\n");
		}
	} else {
		ratio = gas_gauge->charge_ratio;
	}
	bmu_dbg("chg ratio %d\n", ratio);

	if (ratio)
		gas_gauge->charge_table_flag = 1;
	if (ratio > gas_gauge->charge_max_ratio)
		gas_gauge->charge_ratio = gas_gauge->charge_max_ratio;

	if (gas_gauge->charge_strategy != 1)
		gas_gauge->charge_table_flag = 0;
	if (delta < 1)
		return;
	if (!gas_gauge->charge_table_flag) {
		batt_info->sCaMAH += delta;
		goto update;
	}

add_with_ratio:
	gas_gauge->charge_sCaUAH += delta * gas_gauge->charge_ratio;
	batt_info->sCaMAH += gas_gauge->charge_sCaUAH / 1000;
	gas_gauge->charge_table_flag = 0;
	gas_gauge->charge_sCaUAH %= 1000;

update:
	update_rsoc();
	bmu_dbg("chg capacity %d soc %d\n", batt_info->sCaMAH,
		batt_info->fRSOC);
	if (batt_info->fRSOC < 100)
		return;

	if (!gas_gauge->ocv_flag ||
	    batt_info->fCurr < gas_gauge->charge_end_current_th2) {
		pr_info("charge end\n");
		gas_gauge->charge_end = 1;
	} else {
		batt_info->fRSOC = 99;
		batt_info->sCaMAH = gas_gauge->fcc_data - 1;
	}
}

static void discharge_ratio_update(int voltage_end)
{
	int infCal = 0, end = 0, volt_delta;

	if (oz8806_lookup_rc_table(batt_info->fVolt -
				   batt_info->fCurr * gas_gauge->ri / 1000,
				   -batt_info->fCurr,
				   batt_info->fCellTemp * 10, &infCal))
		return;

	oz8806_lookup_rc_table(voltage_end, -batt_info->fCurr,
			       batt_info->fCellTemp * 10, &end);
	infCal = config->design_capacity * (infCal - end) / 10000 +
		one_percent_rc + 1;
	if (batt_info->fRSOC > gas_gauge->lower_capacity_soc_start)
		infCal += (gas_gauge->lower_capacity_reserve +
			   ((10000 - end) * config->design_capacity / 10000 +
			    one_percent_rc) *
			   gas_gauge->lower_capacity_reserve) / 100;

	if ((unsigned int)(batt_info->fRSOC - 11) < 20 && infCal > 0 &&
	    gas_gauge->percent_10_reserve)
		infCal -= gas_gauge->percent_10_reserve * infCal / 100;

	if (infCal > 0) {
		gas_gauge->discharge_ratio = batt_info->sCaMAH * 1000 / infCal;
	} else {
		volt_delta = voltage_end - batt_info->fVolt;
		gas_gauge->discharge_ratio = volt_delta < 11 ? 1000 :
			volt_delta * 1000 / 10;
	}
	bmu_dbg("target %d ratio %d\n", infCal, gas_gauge->discharge_ratio);

	gas_gauge->discharge_table_flag = gas_gauge->discharge_strategy == 1;
	if ((unsigned int)gas_gauge->discharge_ratio >
	    gas_gauge->discharge_max_ratio)
		gas_gauge->discharge_ratio = gas_gauge->discharge_max_ratio;
}

static void discharge_process(void)
{
	int voltage_end = config->discharge_end_voltage;
	int temp = batt_info->fCellTemp;
	int delta, reduce;

	if (batt_info->fRSOC < 100)
		gas_gauge->charge_end = 0;

	if (temp < -10)
		voltage_end = 3800;
	else if (temp < 5)
		voltage_end = 3700;
	else if (temp < 10)
		voltage_end = 3500;

	if (gas_gauge->discharge_end)
		return;

	if (temp <= -6 && batt_info->fVolt <= 3800 &&
	    batt_info->fCurr <= -11 && batt_info->fRSOC >= 2) {
		batt_info->fRSOC--;
		batt_info->sCaMAH = batt_info->fRSOC * one_percent_rc;
		bmu_dbg("low temperature step\n");
		return;
	}

	if (!gas_gauge->discharge_table_flag &&
	    batt_info->fVolt < config->charge_cv_voltage - 100)
		discharge_ratio_update(voltage_end);

	delta = (s16)(batt_info->fRCPrev - batt_info->fRC);
	if (delta < 1) {
		if (temp >= 0 || batt_info->fVolt >= 4000 ||
		    (unsigned int)(batt_info->fCurr + 299) >= 249)
			return;
		delta = 1;
	}
	bmu_dbg("dsg capacity %d\n", delta);

	if (!gas_gauge->discharge_table_flag) {
		batt_info->sCaMAH -= delta;
	} else {
		gas_gauge->discharge_sCaUAH += delta *
			gas_gauge->discharge_ratio;
		reduce = (s16)(gas_gauge->discharge_sCaUAH / 1000);
		if (gas_gauge->discharge_ratio < 1)
			batt_info->sCaMAH -= gas_gauge->fcc_data / 100;
		else
			batt_info->sCaMAH -= reduce;
		gas_gauge->discharge_table_flag = 0;
		gas_gauge->discharge_sCaUAH -= reduce * 1000;
	}

	update_rsoc();
	bmu_dbg("dsg capacity %d soc %d\n", batt_info->sCaMAH,
		batt_info->fRSOC);
	if (batt_info->fRSOC < 1) {
		gas_gauge->discharge_end = 1;
		pr_info("discharge end\n");
	}
}

static void oz8806_bmu_charge_end_process(void)
{
	gas_gauge->fcc_data = config->design_capacity;
	batt_info->sCaMAH = full_charge_data();
	afe_write_car(batt_info->sCaMAH);
	pr_info("end charge\n");
	power_on_flag = false;
	charge_end_flag = true;
	batt_info->fRSOC = 100;
	gas_gauge->charge_end = 1;
	gas_gauge->charge_fcc_update = 1;
	gas_gauge->discharge_fcc_update = 1;
	gas_gauge->discharge_sCtMAH = 0;
}

static void oz8806_bmu_discharge_end_process(void)
{
	gas_gauge->fcc_data = config->design_capacity;
	batt_info->sCaMAH = config->design_capacity / 100 - 1;
	afe_write_car(batt_info->sCaMAH);
	batt_info->fRCPrev = batt_info->sCaMAH;
	pr_info("end discharge\n");
	batt_info->fRSOC = 0;
	gas_gauge->discharge_end = 1;
	gas_gauge->discharge_fcc_update = 1;
	gas_gauge->charge_fcc_update = 1;
	gas_gauge->sCtMAH = 0;
}

static void oz8806_over_flow_prevent(void)
{
	int ret, data = 0;

	if (batt_info->fRSOC > 0 && gas_gauge->discharge_end)
		gas_gauge->discharge_end = 0;
	if (batt_info->fRSOC < 100 && gas_gauge->charge_end)
		gas_gauge->charge_end = 0;

	if (batt_info->fRC < 0) {
		if (batt_info->fVolt >= config->charge_cv_voltage - 200)
			batt_info->fRC = gas_gauge->fcc_data - 1;
		else if (batt_info->fRSOC > 0)
			batt_info->fRC = batt_info->fRSOC *
				gas_gauge->fcc_data / 100 - 1;
		else
			batt_info->fRC = batt_info->sCaMAH;
		afe_write_car(batt_info->fRC);
		batt_info->fRCPrev = batt_info->fRC;
	}

	ret = afe_read_car(&data);
	if (ret < 0)
		return;

	if (data < 5 || data > (config->car_lsb << 15) / config->rsense - 5) {
		afe_write_car(batt_info->sCaMAH);
		batt_info->fRCPrev = batt_info->sCaMAH;
		batt_info->fRC = batt_info->sCaMAH;
		bmu_dbg("car out of range %d\n", data);
	}

	if (ABS(batt_info->sCaMAH, data) > one_percent_rc &&
	    batt_info->sCaMAH < gas_gauge->overflow_data &&
	    batt_info->sCaMAH > 0) {
		afe_write_car(batt_info->sCaMAH);
		batt_info->fRCPrev = batt_info->sCaMAH;
		batt_info->fRC = batt_info->sCaMAH;
		bmu_dbg("write car %d\n", batt_info->sCaMAH);
	}

	if (batt_info->fRC > full_charge_data()) {
		pr_info("more fRC %d\n", batt_info->fRC);
		batt_info->fRC = full_charge_data();
		batt_info->fRCPrev = batt_info->fRC;
		afe_write_car(batt_info->fRC);
	}
}

static void oz8806_bmu_polling_loop(void)
{
	int ret, data = 0;
	u8 ctrl = 0;

	if (!gas_gauge->bmu_init_ok) {
		if (!wait_ocv_flag)
			wait_ocv_flag_fun();
		else
			bmu_wait_ready();
		if (gas_gauge->bmu_init_ok)
			check_board_offset();
		return;
	}

	batt_info->fRCPrev = batt_info->fRC;
	afe_read_cell_volt(&batt_info->fVolt);
	afe_read_current(&batt_info->fCurr);

	ret = afe_read_car(&data);
	if (oz8806_debug) {
		if (!data)
			car_error++;
		bmu_dbg("car %d errors %d\n", data, car_error);
	}
	if (ret >= 0 && data > 0) {
		/*
		 * A long suspend can move the CAR by more than 10 % of the
		 * design capacity; bmu_wake_up_chip() has validated it already.
		 */
		if (car_resumed || ABS(batt_info->fRCPrev, data) <
		    10 * config->design_capacity / 100) {
			batt_info->fRC = data;
			car_error_times = 0;
		} else if (++car_error_times > 3) {
			pr_err("car error times %d\n", car_error_times);
			car_error_times = 0;
			afe_write_car(batt_info->sCaMAH);
			batt_info->fRCPrev = batt_info->sCaMAH;
			batt_info->fRC = batt_info->sCaMAH;
		}
	}
	car_resumed = false;
	bmu_dbg("first capacity %d car %d prev %d curr %d volt %d\n",
		batt_info->sCaMAH, batt_info->fRC, batt_info->fRCPrev,
		batt_info->fCurr, batt_info->fVolt * oz8806_cell_num);

	if (batt_info->fVolt < config->discharge_end_voltage &&
	    batt_info->fCurr > 0) {
		pr_info("low voltage %d charge current %d\n",
			batt_info->fVolt, batt_info->fCurr);
		if (batt_info->fRC > batt_info->fRCPrev) {
			batt_info->fRC = batt_info->fRCPrev;
			afe_write_car(batt_info->fRC);
		}
	}

	gas_gauge->sCtMAH += batt_info->fRC - batt_info->fRCPrev;
	gas_gauge->discharge_sCtMAH += batt_info->fRCPrev - batt_info->fRC;
	if (gas_gauge->sCtMAH < 0)
		gas_gauge->sCtMAH = 0;
	if (gas_gauge->discharge_sCtMAH < 0)
		gas_gauge->discharge_sCtMAH = 0;

	if (!oz8806_check_charger_full() &&
	    (oz8806_get_adapter_status() == OZ8806_CHARGER_BATTERY ||
	     batt_info->fCurr <= gas_gauge->discharge_current_th)) {
		discharge_process();
	} else {
		gas_gauge->discharge_end = 0;
		if (!gas_gauge->charge_end)
			charge_process();
	}
	bmu_dbg("second capacity %d car %d prev %d curr %d volt %d\n",
		batt_info->sCaMAH, batt_info->fRC, batt_info->fRCPrev,
		batt_info->fCurr, batt_info->fVolt * oz8806_cell_num);

	if (gas_gauge->charge_end) {
		if (!charge_end_flag) {
			pr_info("enter charge end\n");
			charge_end_flag = true;
			oz8806_bmu_charge_end_process();
		}
	} else {
		charge_end_flag = false;
	}

	if (gas_gauge->discharge_end) {
		if (!discharge_end_flag) {
			discharge_end_flag = true;
			oz8806_bmu_discharge_end_process();
		}
	} else {
		discharge_end_flag = false;
	}

	oz8806_over_flow_prevent();

	if (bmulib_temp_restore && batt_info->fCellTemp > 9 &&
	    batt_info->fRSOC > 9)
		cap_to_be_restored = -(batt_info->fRSOC *
				       config->design_capacity / 100);

	previous_loop_timex = time_sec;
	time_sec = oz8806_system_time();
	bmu_dbg("%s ok %d volt %d curr %d temp %d soc %d capacity %d chg %d dsg %d fcc %d car %d i2c errors %d end %d/%d adapter %d\n",
		oz8806_table_version, batt_info->battery_ok,
		batt_info->fVolt * oz8806_cell_num, batt_info->fCurr,
		batt_info->fCellTemp, batt_info->fRSOC, batt_info->sCaMAH,
		gas_gauge->sCtMAH, gas_gauge->discharge_sCtMAH,
		gas_gauge->fcc_data, batt_info->fRC,
		batt_info->i2c_error_times, gas_gauge->charge_end,
		gas_gauge->discharge_end, oz8806_get_adapter_status());

	if (batt_info->sCaMAH > full_charge_data()) {
		pr_err("capacity %d too big\n", batt_info->sCaMAH);
		batt_info->sCaMAH = full_charge_data();
	}
	if (batt_info->sCaMAH < gas_gauge->fcc_data / 100 - 1)
		batt_info->sCaMAH = gas_gauge->fcc_data / 100 - 1;

	gas_gauge->fcc_data = config->design_capacity;

	if (fRSOC_PRE != batt_info->fRSOC) {
		fRSOC_PRE = batt_info->fRSOC;
		return;
	}

	ret = afe_register_read_byte(OZ8806_OP_CTRL, &ctrl);
	batt_info->battery_ok = ret < 0 ? 0 : ctrl & OZ8806_BI_STATUS;
	if (ret < 0 || (ctrl & OZ8806_SLEEP_MODE)) {
		bmu_dbg("ctrl ret %d value 0x%x\n", ret, ctrl);
		oz8806_wake_ctrl();
	}

	ret = afe_read_board_offset(&data);
	if (ret >= 0) {
		if (!config->board_offset) {
			if (data > 10 || data <= 0) {
				pr_err("board offset error %d\n", data);
				afe_write_board_offset(7);
			}
		} else if (ABS(data, config->board_offset) > 3) {
			afe_write_board_offset(config->board_offset);
			pr_err("board offset error %d\n", data);
		}
	}

	if (!batt_info->i2c_error_times) {
		batt_info->chip_error = 0;
	} else {
		check_oz8806_status();
		trim_bmu_VD23();
		batt_info->i2c_error_times = 0;
	}
}

static void oz8806_bmu_wake_up_chip(void)
{
	bool discharging;
	int sleep_time, car = 0, value, ret, i;
	u8 ctrl = 0;

	discharging = oz8806_get_adapter_status() == OZ8806_CHARGER_BATTERY ||
		batt_info->fCurr <= gas_gauge->discharge_current_th;

	time_sec = oz8806_system_time();
	sleep_time = time_sec - previous_loop_timex;
	bmu_dbg("sleep time %d s\n", sleep_time);

	oz8806_wakeup_full_power();
	ret = afe_register_read_byte(OZ8806_OP_CTRL, &ctrl);
	if (ret < 0 || (ctrl & OZ8806_SLEEP_MODE))
		oz8806_wake_ctrl();

	if (batt_info->fRSOC >= 100) {
		batt_info->fRSOC = 100;
		if (batt_info->sCaMAH > full_charge_data()) {
			pr_info("capacity %d too big\n", batt_info->sCaMAH);
			batt_info->sCaMAH = full_charge_data();
		}
	}

	afe_read_current(&batt_info->fCurr);
	afe_read_cell_volt(&batt_info->fVolt);
	bmu_dbg("capacity %d car %d curr %d volt %d chg %d\n",
		batt_info->sCaMAH, batt_info->fRC, batt_info->fCurr,
		batt_info->fVolt * oz8806_cell_num, gas_gauge->sCtMAH);

	for (i = 0; i < 3; i++) {
		ret = afe_read_car(&car);
		if (ret < 0)
			continue;
		if (car && (discharging || car >= 0))
			break;
		car_error++;
		bmu_dbg("car %d errors %d\n", car, car_error);
	}

	if (sleep_time < 0)
		sleep_time = 60;
	sleep_time *= discharging ? -OZ8806_MAX_SUSPEND_CONSUME :
		OZ8806_MAX_SUSPEND_CHARGE;

	value = car - batt_info->fRC;
	if (ABS(car, batt_info->fRC) > 10 * config->design_capacity / 100 &&
	    value * 1000 - sleep_time < 0) {
		pr_info("car %d corrected by %d\n", car, sleep_time / 1000);
		car = sleep_time / 1000 + batt_info->fRC;
		afe_write_car(car);
	}
	bmu_dbg("car prev %d now %d\n", batt_info->fRC, car);

	if (car <= 0) {
		gas_gauge->charge_fcc_update = 0;
		gas_gauge->discharge_fcc_update = 0;

		if (car < 0) {
			if (batt_info->fVolt >= config->charge_cv_voltage - 50)
				car = gas_gauge->fcc_data - 1;
			else if (batt_info->fRSOC > 0)
				car = batt_info->fRSOC * gas_gauge->fcc_data /
					100 - 1;
			else
				car = batt_info->sCaMAH;
			afe_write_car(car);
			batt_info->fRC = car;
			batt_info->fRCPrev = car;
		}

		if (discharging) {
			check_shutdown_voltage();
			value = calculate_soc_result();
			if (value < batt_info->fRSOC) {
				batt_info->fRSOC = value;
				batt_info->sCaMAH = value *
					gas_gauge->fcc_data / 100;
				batt_info->fRC = batt_info->sCaMAH;
				batt_info->fRCPrev = batt_info->fRC;
				afe_write_car(batt_info->fRC);
			}

			if (batt_info->fRSOC > 0)
				return;

			if (batt_info->fVolt > config->discharge_end_voltage) {
				batt_info->fRSOC = 1;
				batt_info->sCaMAH = gas_gauge->fcc_data / 100;
				gas_gauge->discharge_end = 0;
				return;
			}
			oz8806_bmu_discharge_end_process();
			return;
		}
	}

	if (discharging && car > batt_info->fRC) {
		pr_info("car went up while discharging\n");
		car = batt_info->fRC * 2 - car;
		afe_write_car(car);
	} else if (!discharging && car < batt_info->fRC) {
		pr_info("car went down while charging\n");
		car = batt_info->fRC * 2 - car;
		afe_write_car(car);
	}
	bmu_dbg("wakeup car %d\n", car);
	car_resumed = true;
}

static void oz8806_bmu_power_down_chip(void)
{
	int fRC;

	afe_read_cell_volt(&batt_info->fVolt);
	afe_read_current(&batt_info->fCurr);
	afe_read_car(&batt_info->fRC);

	if (batt_info->sCaMAH < gas_gauge->overflow_data &&
	    batt_info->sCaMAH > 0) {
		afe_write_car(batt_info->sCaMAH);
		batt_info->fRCPrev = batt_info->sCaMAH;
		batt_info->fRC = batt_info->sCaMAH;
	}

	fRC = full_charge_data();
	if (batt_info->fRC > fRC) {
		batt_info->fRC = fRC;
		batt_info->fRCPrev = fRC;
		afe_write_car(fRC);
	}

	if (bmulib_temp_restore && !batt_info->fRSOC &&
	    batt_info->fCellTemp < -5) {
		bmu_dbg("restore %d\n", cap_to_be_restored);
		afe_write_car(cap_to_be_restored);
	}

	afe_register_write_byte(OZ8806_OP_CTRL,
				oz8806_cell_num > 1 ? 0x6c : 0x60);

	pr_info("power down: volt %d soc %d capacity %d car %d curr %d\n",
		batt_info->fVolt * oz8806_cell_num, batt_info->fRSOC,
		batt_info->sCaMAH, batt_info->fRC, batt_info->fCurr);
}

static int oz8806_bmu_init(struct i2c_client *client)
{
	int data = 0;
	u16 word;
	u8 ctrl = 0;

	bmu_client = client;
	memset(&bmu_data, 0, sizeof(bmu_data));
	memset(&gas_gauge_data, 0, sizeof(gas_gauge_data));
	batt_info = &bmu_data;
	gas_gauge = &gas_gauge_data;

	batt_info->battery_ok = 1;

	gas_gauge->overflow_data = 0x28000 / config->rsense;
	/*
	 * The charge table strategy scales the counted charge so that the SoC
	 * reaches 100 % together with the charger. It estimates the remaining
	 * charge from the voltage under charge with batt_ri = 60 mOhm, while
	 * the cell measures ~160-220 mOhm, so it ran up to 1.6x ahead of the
	 * coulomb counter and the SoC was ~25 % too high after a charge. Count
	 * the real charge instead; the charge end process still sets 100 %.
	 */
	gas_gauge->charge_strategy = 0;
	gas_gauge->charge_end_current_th2 = config->charge_end_current + 2;
	gas_gauge->charge_max_ratio = 3500;
	gas_gauge->discharge_strategy = 1;
	gas_gauge->discharge_current_th = -10;
	gas_gauge->discharge_max_ratio = 20000;
	gas_gauge->dsg_end_voltage_hi = 50;
	gas_gauge->dsg_end_voltage_th1 = 100;
	gas_gauge->dsg_end_voltage_th2 = 300;
	gas_gauge->max_chg_reserve_percentage = 1000;
	gas_gauge->fast_charge_step = 2;
	gas_gauge->start_fast_charge_ratio = 1500;
	gas_gauge->max_charge_current_fix = 2000;
	gas_gauge->lower_capacity_soc_start = 30;
	gas_gauge->fcc_data = config->design_capacity;
	gas_gauge->ri = 2;
	gas_gauge->batt_ri = 60;
	gas_gauge->percent_10_reserve = 30;
	gas_gauge->ext_temp_measure = 1;

	power_on_flag = false;
	one_percent_rc = config->design_capacity / 100;
	pr_info("table %s\n", oz8806_table_version);

	check_oz8806_status();
	trim_bmu_VD23();

	if (oz8806_get_boot_up_time() < 625) {
		msleep(625 - oz8806_get_boot_up_time());
		afe_register_read_word(OZ8806_OP_BOARD_OFFSET, &word);
	}

	if (afe_read_board_offset(&data) >= 0) {
		if (config->board_offset)
			afe_write_board_offset(config->board_offset);
		else if (data - 1U >= 10)
			afe_write_board_offset(7);
	}

	oz8806_wake_ctrl();
	if (afe_register_read_byte(OZ8806_OP_CTRL, &ctrl) < 0 ||
	    (ctrl & OZ8806_SLEEP_MODE))
		oz8806_wake_ctrl();

	return 0;
}

static unsigned long oz8806_get_boot_up_time(void)
{
	return div_u64(sched_clock(), NSEC_PER_MSEC);
}

static unsigned long oz8806_get_power_on_time(void)
{
	return jiffies_to_msecs(jiffies - wkup_jiffies);
}

static int oz8806_get_adapter_status(void)
{
	return adapter_status;
}

static int oz8806_read_byte(struct i2c_client *client, u8 index, u8 *dat)
{
	int ret, i;

	for (i = 0; i < OZ8806_FULL_RETRY; i++) {
		ret = i2c_smbus_read_byte_data(client, index);
		if (ret >= 0) {
			*dat = ret;
			return ret;
		}
		pr_err("read 0x%02x failed: %d, retry %d\n", index, ret, i);
	}

	return ret;
}

static int oz8806_write_byte(struct i2c_client *client, u8 index, u8 dat)
{
	int ret, i;

	for (i = 0; i < OZ8806_FULL_RETRY; i++) {
		ret = i2c_smbus_write_byte_data(client, index, dat);
		if (ret >= 0)
			return ret;
		pr_err("write 0x%02x failed: %d, retry %d\n", index, ret, i);
	}

	return ret;
}

static void oz8806_reset_wkuptime(void)
{
	unsigned long boot = oz8806_get_boot_up_time();

	wkup_jiffies = jiffies;
	if (boot < 2000)
		wkup_jiffies += msecs_to_jiffies(2000 - boot);
}

static int __oz8806_wakeup_full_power(struct oz8806_data *data)
{
	u8 ctrl = 0;
	int ret;

	ret = oz8806_read_byte(data->client, OZ8806_OP_CTRL, &ctrl);
	if (ret < 0 || !(ctrl & OZ8806_SLEEP_MODE))
		return ret;

	ret = oz8806_read_byte(data->client, OZ8806_OP_CTRL, &ctrl);
	if (ret >= 0 && (ctrl & OZ8806_SLEEP_MODE))
		oz8806_write_byte(data->client, OZ8806_OP_CTRL,
				  ctrl & ~OZ8806_SLEEP_MODE);

	ret = oz8806_read_byte(data->client, OZ8806_OP_CTRL, &ctrl);
	if (ret >= 0 && !(ctrl & OZ8806_SLEEP_MODE)) {
		oz8806_reset_wkuptime();
		pr_info("woke up to full power\n");
	} else {
		pr_err("couldn't wake up to full power\n");
	}

	return ret;
}

static int oz8806_wakeup_full_power(void)
{
	if (!the_oz8806)
		return -EINVAL;

	return __oz8806_wakeup_full_power(the_oz8806);
}

static void oz8806_system_charge_discharge_status(void)
{
	union power_supply_propval val = {0, };
	struct power_supply *psy;
	u8 status = OZ8806_CHARGER_BATTERY;

	psy = power_supply_get_by_name("pc_port");
	if (psy && !power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE,
					      &val) && val.intval) {
		status = OZ8806_CHARGER_USB;
	} else {
		struct power_supply *usb = power_supply_get_by_name("usb");

		if (usb && !power_supply_get_property(usb,
				POWER_SUPPLY_PROP_PRESENT, &val) &&
		    val.intval)
			status = OZ8806_CHARGER_AC;
		if (usb)
			power_supply_put(usb);
	}
	if (psy)
		power_supply_put(psy);

	adapter_status = status;
}

static bool oz8806_check_charger_full(void)
{
	union power_supply_propval val = {0, };
	struct power_supply *psy;
	int ret;

	if (the_oz8806 && the_oz8806->curr * 1000 >= 300000)
		return false;

	psy = power_supply_get_by_name("term");
	if (psy) {
		ret = power_supply_get_property(psy,
				POWER_SUPPLY_PROP_CAPACITY, &val);
		power_supply_put(psy);
		if (!ret && val.intval == 100) {
			psy = power_supply_get_by_name("usb");
			if (psy) {
				ret = power_supply_get_property(psy,
						POWER_SUPPLY_PROP_PRESENT,
						&val);
				power_supply_put(psy);
				if (!ret && val.intval) {
					bmu_dbg("full by the PMI gauge\n");
					return true;
				}
			}
		}
	}

	psy = power_supply_get_by_name("battery");
	if (!psy)
		return false;

	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_REAL_STATUS,
					&val);
	power_supply_put(psy);
	if (ret < 0)
		return false;

	return val.intval == POWER_SUPPLY_STATUS_FULL;
}

static int oz8806_read_incell_temp(struct oz8806_data *data, int *temp)
{
	const struct oz8806_point *t = oz8806_cell_temp_data;
	int ret = -EIO, retry, i, volt = 0, vbat, r, dx;

	for (retry = 0; retry < 5; retry++) {
		for (i = 0; i < OZ8806_FULL_RETRY; i++) {
			ret = i2c_smbus_read_word_data(data->client,
						       OZ8806_OP_CELL_TEMP);
			if (ret >= 0)
				break;
		}
		if (ret >= 0) {
			volt = oz8806_raw_to_mv(ret);
			if ((unsigned int)volt <= OZ8806_VOLT_MAX)
				break;
			pr_err("temperature voltage %d out of range\n", volt);
			ret = -EINVAL;
		}
		msleep(5);
	}
	if (ret < 0) {
		pr_err("couldn't read the temperature: %d\n", ret);
		return ret;
	}

	vbat = batt_info ? batt_info->fVolt : 0;
	if (volt <= 0 || volt >= config->temp_ref_voltage ||
	    vbat - 1U >= 5000) {
		*temp = OZ8806_DEFAULT_TEMP;
		return ret;
	}

	r = vbat != volt ? volt * config->temp_pull_up / (vbat - volt) : 0;
	for (i = 0; i < OZ8806_TEMP_DATA_NUM; i++) {
		if (r == t[i].x) {
			*temp = t[i].y;
			return ret;
		}
		if (r < t[i].x)
			break;
	}
	if (i == OZ8806_TEMP_DATA_NUM) {
		*temp = t[OZ8806_TEMP_DATA_NUM - 1].y;
		return ret;
	}
	if (!i) {
		*temp = t[0].y;
		return ret;
	}

	dx = t[i].x - t[i - 1].x;
	*temp = t[i - 1].y + (r - t[i - 1].x) * (t[i].y - t[i - 1].y) /
		(dx ? dx : 1);

	return ret;
}

static int oz8806_update_batt_info(struct oz8806_data *data)
{
	int temp;

	if (!batt_info || !gas_gauge || batt_info->chip_error) {
		data->soc = 21;
		data->capacity = 768;
		data->volt = 4000;
		data->curr = -500;
		data->temp = OZ8806_ERROR_TEMP;
		return -EINVAL;
	}

	data->soc = min(batt_info->fRSOC, 100);
	data->volt = batt_info->fVolt;
	data->curr = batt_info->fCurr;
	data->capacity = batt_info->sCaMAH;
	data->charge_end = gas_gauge->charge_end;
	bmu_init_done = gas_gauge->bmu_init_ok;

	if (oz8806_read_incell_temp(data, &temp) < 0)
		temp = OZ8806_ERROR_TEMP;
	batt_info->fCellTemp = temp;
	data->temp = temp;

	return 0;
}

static bool full_by_time;
static unsigned long full_start;
static bool full_99_pending;
static unsigned long full_99_start;
static unsigned long step_start;
static int step_soc;

static void oz8806_reset_full_state(void)
{
	full_by_time = false;
	full_start = 0;
	full_99_start = 0;
	full_99_pending = false;
}

static void oz8806_charge_full_policy(struct oz8806_data *data, int prev_soc)
{
	int curr = batt_info->fCurr, target = 0;

	if (oz8806_check_charger_full()) {
		full_by_time = true;
		pr_info("charger reports full\n");
	} else if (curr >= -10 && curr <= config->charge_end_current) {
		if (adapter_status == OZ8806_CHARGER_USB)
			target = 100;
		else if (adapter_status == OZ8806_CHARGER_AC)
			target = config->charge_end_current;

		if (curr < target &&
		    batt_info->fVolt >= config->charge_cv_voltage - 50 &&
		    !gas_gauge->charge_end) {
			if (!full_start)
				full_start = jiffies;
			full_by_time = jiffies_to_msecs(jiffies - full_start) >=
				180000;
		} else {
			full_start = 0;
			full_by_time = false;
		}
	} else {
		oz8806_reset_full_state();
		step_start = 0;
		return;
	}

	if (batt_info->fRSOC == 99 && curr > target) {
		if (!full_99_pending) {
			full_99_start = jiffies;
			full_99_pending = true;
		} else if (jiffies_to_msecs(jiffies - full_99_start) >
			   600000) {
			full_99_pending = false;
			full_by_time = true;
			pr_info("stuck at 99%%\n");
		}
	} else if (batt_info->fRSOC != 99 || curr < target) {
		full_99_pending = false;
	}

	if (!full_by_time) {
		step_start = 0;
		return;
	}
	if (gas_gauge->charge_end) {
		full_by_time = false;
		step_start = 0;
		return;
	}
	if (batt_info->fRSOC > 99) {
		gas_gauge->charge_end = 1;
		oz8806_bmu_charge_end_process();
		full_by_time = false;
		step_start = 0;
		return;
	}

	if (batt_info->fRSOC <= prev_soc) {
		if (!step_start || batt_info->fRSOC != step_soc) {
			step_start = jiffies;
			step_soc = batt_info->fRSOC;
		}
		if (jiffies_to_msecs(jiffies - step_start) >= 30000) {
			step_start = 0;
			batt_info->fRSOC++;
			batt_info->sCaMAH = batt_info->fRSOC * data->fcc / 100 +
				1;
		}
	}
	step_soc = batt_info->fRSOC;
	if (step_soc > 100) {
		step_soc = 100;
		batt_info->fRSOC = 100;
		batt_info->sCaMAH = data->fcc + 1;
	}
}

static void oz8806_battery_work(struct work_struct *work)
{
	struct oz8806_data *data = container_of(work, struct oz8806_data,
						work.work);
	int prev_soc, temp, soc;

	oz8806_system_charge_discharge_status();
	prev_soc = data->soc;

	mutex_lock(&update_mutex);
	if (!data->bmu_started) {
		oz8806_bmu_init(data->client);
		data->fcc = gas_gauge->fcc_data;
		data->discharge_current_th = gas_gauge->discharge_current_th;
		oz8806_bmu_polling_loop();
		data->bmu_started = true;
	}

	if (oz8806_read_incell_temp(data, &temp) < 0)
		temp = OZ8806_ERROR_TEMP;
	batt_info->fCellTemp = temp;

	oz8806_bmu_polling_loop();

	if (adapter_status != OZ8806_CHARGER_BATTERY) {
		oz8806_charge_full_policy(data, prev_soc);
	} else {
		oz8806_reset_full_state();
		step_start = 0;
		soc = batt_info->fRSOC;
		if (batt_info->fVolt < config->discharge_end_voltage - 50 &&
		    soc > 1) {
			batt_info->fRSOC = soc - 1;
			batt_info->sCaMAH = soc * data->fcc / 100 - 1;
		}
	}

	if (batt_info->fVolt < config->discharge_end_voltage - 100) {
		batt_info->fRSOC = 0;
		batt_info->sCaMAH = data->fcc / 100 - 1;
		oz8806_bmu_discharge_end_process();
	} else if (batt_info->fCellTemp > -16 && !batt_info->fRSOC) {
		batt_info->fRSOC = 1;
		batt_info->sCaMAH = data->fcc / 100;
	}

	oz8806_update_batt_info(data);
	mutex_unlock(&update_mutex);

	if (adapter_status == OZ8806_CHARGER_BATTERY)
		pm_relax(&data->client->dev);
	else
		pm_stay_awake(&data->client->dev);

	pr_info("[mpower][fuelgauge]<soc=%d%%><volt=%dmV><curr=%dmA><temp=%d><capacity=%d><fcc=%d><adapter=%d>\n",
		data->soc, data->volt, data->curr, data->temp, data->capacity,
		gas_gauge->fcc_data, adapter_status);

	if (data->soc != prev_soc)
		power_supply_changed(data->bat);

	data->interval = bmu_init_done ? 10000 : 2000;
	spin_lock(&data->work_lock);
	if (!data->suspended)
		queue_delayed_work(system_wq, &data->work,
				   msecs_to_jiffies(data->interval));
	spin_unlock(&data->work_lock);
}

static enum power_supply_property oz8806_battery_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_DEBUG_BATTERY,
};

static int oz8806_battery_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct oz8806_data *data = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = data->volt * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (bmu_init_done && !afe_read_current_ua(&val->intval))
			val->intval = -val->intval;
		else
			val->intval = -data->curr * 1000;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = bmu_init_done ? data->soc : -1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = data->temp * 10;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = data->fcc * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		mutex_lock(&update_mutex);
		val->intval = gas_gauge ? gas_gauge->fcc_data * 1000 :
			data->fcc * 1000;
		mutex_unlock(&update_mutex);
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		val->intval = data->capacity * 1000;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "SUNWODA-ATL";
		break;
	case POWER_SUPPLY_PROP_DEBUG_BATTERY:
		val->intval = 0;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static void oz8806_external_power_changed(struct power_supply *psy)
{
	struct oz8806_data *data = power_supply_get_drvdata(psy);

	spin_lock(&data->work_lock);
	if (!data->suspended)
		mod_delayed_work(system_wq, &data->work, 0);
	spin_unlock(&data->work_lock);
}

static const struct power_supply_desc oz8806_psy_desc = {
	.name = "bms",
	.type = POWER_SUPPLY_TYPE_BMS,
	.properties = oz8806_battery_props,
	.num_properties = ARRAY_SIZE(oz8806_battery_props),
	.get_property = oz8806_battery_get_property,
	.external_power_changed = oz8806_external_power_changed,
};

static ssize_t debug_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", oz8806_debug);
}

static ssize_t debug_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	int val;

	if (kstrtoint(buf, 10, &val) || val < 0 || val > 1)
		return -EINVAL;

	oz8806_debug = val;

	return count;
}
static DEVICE_ATTR_RW(debug);

static ssize_t registers_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct i2c_client *client = to_i2c_client(dev);
	static const u8 regs[] = { 0x00, 0x04 };
	ssize_t len = 0;
	u8 val = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		oz8806_read_byte(client, regs[i], &val);
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "[0x%.2x] = 0x%.2x\n", regs[i], val);
	}
	for (i = 0x08; i < 0x1a; i++) {
		oz8806_read_byte(client, i, &val);
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "[0x%.2x] = 0x%.2x\n", i, val);
	}

	return len;
}

static ssize_t registers_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct i2c_client *client = to_i2c_client(dev);
	char tmp[3] = { 0, };
	unsigned long reg, val;

	if (strlen(buf) < 5)
		return -EINVAL;

	memcpy(tmp, buf, 2);
	if (kstrtoul(tmp, 16, &reg))
		return -EINVAL;
	if (!(reg == 0x08 || reg == 0x09 || reg == 0x14 || reg == 0x15 ||
	      reg == 0x18 || reg == 0x19)) {
		pr_err("register 0x%02lx is not writable\n", reg);
		return count;
	}

	memcpy(tmp, buf + 2, 2);
	if (kstrtoul(tmp, 16, &val))
		return -EINVAL;

	oz8806_write_byte(client, reg, val);
	pr_info("wrote 0x%02lx to 0x%02lx\n", val, reg);

	return count;
}
static DEVICE_ATTR_RW(registers);

static struct attribute *oz8806_attributes[] = {
	&dev_attr_debug.attr,
	&dev_attr_registers.attr,
	NULL,
};

static const struct attribute_group oz8806_attribute_group = {
	.attrs = oz8806_attributes,
};

static int oz8806_suspend_notifier(struct notifier_block *nb,
				   unsigned long event, void *dummy)
{
	struct oz8806_data *data = container_of(nb, struct oz8806_data, pm_nb);

	switch (event) {
	case PM_SUSPEND_PREPARE:
		spin_lock(&data->work_lock);
		data->suspended = true;
		spin_unlock(&data->work_lock);
		cancel_delayed_work_sync(&data->work);
		oz8806_system_charge_discharge_status();
		return NOTIFY_OK;
	case PM_POST_SUSPEND:
		oz8806_system_charge_discharge_status();
		mutex_lock(&update_mutex);
		if (data->bmu_started) {
			if (adapter_status == OZ8806_CHARGER_BATTERY)
				oz8806_bmu_wake_up_chip();
			oz8806_update_batt_info(data);
		}
		mutex_unlock(&update_mutex);

		spin_lock(&data->work_lock);
		data->suspended = false;
		queue_delayed_work(system_wq, &data->work, 0);
		spin_unlock(&data->work_lock);

		if (data->bmu_started &&
		    adapter_status == OZ8806_CHARGER_BATTERY &&
		    data->discharge_current_th <= data->curr) {
			batt_info->fCurr = -20;
			data->curr = -20;
		}
		return NOTIFY_OK;
	default:
		return NOTIFY_DONE;
	}
}

static int oz8806_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct power_supply_config psy_cfg = {};
	struct oz8806_data *data;
	u8 chip_id = 0;
	int ret;

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	i2c_set_clientdata(client, data);
	data->client = client;
	data->interval = 10000;

	oz8806_read_byte(client, OZ8806_OP_IDREV, &chip_id);
	if (chip_id != OZ8806_CHIP_ID) {
		msleep(5000);
		oz8806_read_byte(client, OZ8806_OP_IDREV, &chip_id);
		if (chip_id != OZ8806_CHIP_ID) {
			dev_err(&client->dev, "unknown chip id 0x%02x\n",
				chip_id);
			return -ENODEV;
		}
	}
	data->chip_ok = true;

	data->soc = -1;
	data->volt = 4000;
	data->curr = -500;
	data->temp = OZ8806_ERROR_TEMP;
	data->fcc = oz8806_config_data.design_capacity;
	data->capacity = 768;
	data->discharge_current_th = -10;

	spin_lock_init(&data->work_lock);
	INIT_DELAYED_WORK(&data->work, oz8806_battery_work);
	the_oz8806 = data;

	oz8806_reset_wkuptime();
	__oz8806_wakeup_full_power(data);

	psy_cfg.drv_data = data;
	psy_cfg.of_node = client->dev.of_node;
	data->bat = power_supply_register(&client->dev, &oz8806_psy_desc,
					  &psy_cfg);
	if (IS_ERR(data->bat)) {
		ret = PTR_ERR(data->bat);
		dev_err(&client->dev, "couldn't register the psy: %d\n", ret);
		goto err;
	}

	ret = sysfs_create_group(&client->dev.kobj, &oz8806_attribute_group);
	if (ret) {
		dev_err(&client->dev, "couldn't create sysfs: %d\n", ret);
		goto err_psy;
	}

	data->pm_nb.notifier_call = oz8806_suspend_notifier;
	ret = register_pm_notifier(&data->pm_nb);
	if (ret) {
		dev_err(&client->dev, "couldn't register pm notifier: %d\n",
			ret);
		goto err_sysfs;
	}

	device_init_wakeup(&client->dev, true);
	queue_delayed_work(system_wq, &data->work, 0);

	return 0;

err_sysfs:
	sysfs_remove_group(&client->dev.kobj, &oz8806_attribute_group);
err_psy:
	power_supply_unregister(data->bat);
err:
	the_oz8806 = NULL;
	return ret;
}

static void oz8806_power_down(struct oz8806_data *data)
{
	cancel_delayed_work_sync(&data->work);
	mutex_lock(&update_mutex);
	if (data->bmu_started) {
		oz8806_bmu_power_down_chip();
		oz8806_update_batt_info(data);
	}
	mutex_unlock(&update_mutex);
	device_init_wakeup(&data->client->dev, false);
}

static int oz8806_remove(struct i2c_client *client)
{
	struct oz8806_data *data = i2c_get_clientdata(client);

	if (!data->chip_ok)
		return 0;

	unregister_pm_notifier(&data->pm_nb);
	sysfs_remove_group(&client->dev.kobj, &oz8806_attribute_group);
	power_supply_unregister(data->bat);
	oz8806_power_down(data);
	the_oz8806 = NULL;

	return 0;
}

static void oz8806_shutdown(struct i2c_client *client)
{
	struct oz8806_data *data = i2c_get_clientdata(client);

	if (data && data->chip_ok)
		oz8806_power_down(data);
}

static const struct of_device_id oz8806_of_match[] = {
	{ .compatible = "o2micro,oz8806" },
	{ }
};
MODULE_DEVICE_TABLE(of, oz8806_of_match);

static const struct i2c_device_id oz8806_id[] = {
	{ "oz8806", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, oz8806_id);

static struct i2c_driver oz8806_driver = {
	.driver = {
		.name = "oz8806",
		.of_match_table = oz8806_of_match,
	},
	.probe = oz8806_probe,
	.remove = oz8806_remove,
	.shutdown = oz8806_shutdown,
	.id_table = oz8806_id,
};
module_i2c_driver(oz8806_driver);

MODULE_DESCRIPTION("O2Micro OZ8806 fuel gauge driver");
MODULE_LICENSE("GPL v2");
