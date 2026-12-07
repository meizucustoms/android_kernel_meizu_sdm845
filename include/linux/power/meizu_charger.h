/* SPDX-License-Identifier: GPL-2.0 */
/* SPDX-FileCopyrightText: The LineageOS Project */

#ifndef __MEIZU_CHARGER_H
#define __MEIZU_CHARGER_H

#include <linux/notifier.h>

#ifdef CONFIG_MEIZU_SWITCH_CHARGER
void mz_charger_wakeup_notify(void);
#else
static inline void mz_charger_wakeup_notify(void)
{
}
#endif

#ifdef CONFIG_MEIZU_USB_THERMAL
int register_usb_cooling_listener(struct notifier_block *nb);
int unregister_usb_cooling_listener(struct notifier_block *nb);
#else
static inline int register_usb_cooling_listener(struct notifier_block *nb)
{
	return 0;
}

static inline int unregister_usb_cooling_listener(struct notifier_block *nb)
{
	return 0;
}
#endif

#endif
