/* SPDX-License-Identifier: GPL-2.0 */
/* SPDX-FileCopyrightText: The LineageOS Project */

#ifndef __OZ8806_H__
#define __OZ8806_H__

#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/types.h>

#define OZ8806_CHIP_ID			0x38

#define OZ8806_OP_IDREV			0x00
#define OZ8806_OP_VD23			0x03
#define OZ8806_OP_I2CCONFIG		0x04
#define OZ8806_OP_PEC_CTRL		0x08
#define OZ8806_PEC_EN			BIT(2)
#define OZ8806_OP_CTRL			0x09
#define OZ8806_SLEEP_MODE		BIT(6)
#define OZ8806_SLEEP_OCV_EN		BIT(5)
#define OZ8806_BI_STATUS		BIT(0)
#define OZ8806_OP_CELL_TEMP		0x0c
#define OZ8806_OP_CELL_VOLT		0x0e
#define OZ8806_OP_OCV_LOW		0x10
#define OZ8806_POWER_OCV_FLAG		BIT(0)
#define OZ8806_SLEEP_OCV_FLAG		BIT(1)
#define OZ8806_OP_CURRENT		0x12
#define OZ8806_OP_CAR			0x14
#define OZ8806_OP_BOARD_OFFSET		0x18
#define OZ8806_OP_ADC_CTRL		0x1a

#define OZ8806_TEMP_DATA_NUM		33
#define OZ8806_OCV_DATA_NUM		65
#define OZ8806_X_AXIS			86
#define OZ8806_Y_AXIS			10
#define OZ8806_Z_AXIS			9

enum oz8806_adapter {
	OZ8806_CHARGER_BATTERY = 0,
	OZ8806_CHARGER_USB = 1,
	OZ8806_CHARGER_AC = 4,
};

struct oz8806_point {
	int x;
	int y;
};

struct oz8806_config {
	int rsense;
	int temp_pull_up;
	int temp_ref_voltage;
	int car_lsb;
	int curr_lsb;
	int volt_lsb;
	int design_capacity;
	int charge_cv_voltage;
	int charge_end_current;
	int discharge_end_voltage;
	int board_offset;
};

struct oz8806_bmu_data {
	int battery_ok;
	int fRC;
	int fRSOC;
	int fVolt;
	int fCurr;
	int fPrevCurr;
	int fOCVVolt;
	int fCellTemp;
	int fRCPrev;
	int sCaMAH;
	int i2c_error_times;
	int chip_error;
};

struct oz8806_gas_gauge {
	int overflow_data;
	u8 discharge_end;
	u8 charge_end;
	u8 charge_fcc_update;
	u8 discharge_fcc_update;
	int sCtMAH;
	int fcc_data;
	int discharge_sCtMAH;
	u8 charge_strategy;
	int charge_sCaUAH;
	int charge_ratio;
	u8 charge_table_flag;
	int charge_end_current_th2;
	int charge_max_ratio;
	u8 discharge_strategy;
	int discharge_sCaUAH;
	int discharge_ratio;
	u8 discharge_table_flag;
	int discharge_current_th;
	unsigned int discharge_max_ratio;
	int dsg_end_voltage_hi;
	int dsg_end_voltage_th1;
	int dsg_end_voltage_th2;
	u8 dsg_count_2;
	u8 ocv_flag;
	int ri;
	int batt_ri;
	int line_impedance;
	int max_chg_reserve_percentage;
	int fix_chg_reserve_percentage;
	u8 fast_charge_step;
	int start_fast_charge_ratio;
	int max_charge_current_fix;
	u8 ext_temp_measure;
	u8 bmu_init_ok;
	u8 lower_capacity_reserve;
	u8 lower_capacity_soc_start;
	u8 percent_10_reserve;
};

extern const char *oz8806_table_version;
extern const struct oz8806_config oz8806_config_data;
extern const struct oz8806_point oz8806_cell_temp_data[OZ8806_TEMP_DATA_NUM];
extern const struct oz8806_point oz8806_ocv_data[OZ8806_OCV_DATA_NUM];
extern const int oz8806_x_axis[OZ8806_X_AXIS];
extern const int oz8806_y_axis[OZ8806_Y_AXIS];
extern const int oz8806_z_axis[OZ8806_Z_AXIS];
extern const int oz8806_rc_table[OZ8806_Y_AXIS * OZ8806_Z_AXIS][OZ8806_X_AXIS];

#endif
