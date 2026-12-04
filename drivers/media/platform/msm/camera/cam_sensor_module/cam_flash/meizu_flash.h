/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Meizu flash LED driver interface (Meizu 16th / 16th Plus).
 *
 * External flash drivers (SY7808) register a set of ops per LED driver id
 * (the cell-index of the chip). cam_flash then drives the LEDs through these
 * ops instead of the QPNP LED triggers.
 */
#ifndef _MEIZU_FLASH_H_
#define _MEIZU_FLASH_H_

#include <linux/errno.h>
#include <linux/types.h>

#define MEIZU_FLASH_MAX_DEV	3

#define MEIZU_FLASH_MODE_TORCH	2
#define MEIZU_FLASH_MODE_FLASH	3

/* All three LED outputs of a driver */
#define MEIZU_FLASH_LED_ALL	0x7

/* Fixed currents of the camera flash path */
#define MEIZU_FLASH_TORCH_MA	90
#define MEIZU_FLASH_FLASH_MA	900

struct meizu_flash_ops {
	int (*init)(unsigned int id);
	int (*reserved)(unsigned int id);
	int (*enable)(unsigned int id, int mode, unsigned int mask);
	int (*disable)(unsigned int id, unsigned int mask);
	int (*cfg_duty)(unsigned int id, int mode, unsigned int current_ma);
	int (*release)(unsigned int id);
	int (*shutdown)(unsigned int id);
};

struct cam_flash_ctrl;

#ifdef CONFIG_MACH_MEIZU_SDM845
int flashlight_dev_register(unsigned int id, const struct meizu_flash_ops *ops);
int flashlight_dev_unregister(unsigned int id);
const struct meizu_flash_ops *meizu_flash_get_ops(unsigned int id);
bool meizu_flash_available(void);

int meizu_flash_prepare(struct cam_flash_ctrl *fctrl, bool enable);
int meizu_flash_fire(struct cam_flash_ctrl *fctrl, int mode);
int meizu_flash_off(struct cam_flash_ctrl *fctrl);

void meizu_flash_sysfs_init(struct cam_flash_ctrl *fctrl);
void meizu_flash_shutdown(struct cam_flash_ctrl *fctrl);
#else
static inline bool meizu_flash_available(void)
{
	return false;
}
static inline int meizu_flash_prepare(struct cam_flash_ctrl *fctrl,
				      bool enable)
{
	return -ENODEV;
}
static inline int meizu_flash_fire(struct cam_flash_ctrl *fctrl, int mode)
{
	return -ENODEV;
}
static inline int meizu_flash_off(struct cam_flash_ctrl *fctrl)
{
	return -ENODEV;
}
static inline void meizu_flash_sysfs_init(struct cam_flash_ctrl *fctrl) { }
static inline void meizu_flash_shutdown(struct cam_flash_ctrl *fctrl) { }
#endif

#endif /* _MEIZU_FLASH_H_ */
