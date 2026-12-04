/* SPDX-License-Identifier: GPL-2.0 */
/* SPDX-FileCopyrightText: The LineageOS Project */
/*
 * Meizu touchscreen gesture hub.
 */
#ifndef _LINUX_INPUT_MZ_GESTURE_H
#define _LINUX_INPUT_MZ_GESTURE_H

#include <linux/input.h>
#include <linux/types.h>

/* Key codes reported by the Meizu touch drivers. */
#define MZ_GS_DOUBLE_TAP	0x270
#define MZ_GS_ONCE_TAP		0x271
#define MZ_GS_FOD		0x272	/* finger on the under-display sensor */

#define MZ_GS_SWIPE_X_LEFT	0x280
#define MZ_GS_SWIPE_X_RIGHT	0x281
#define MZ_GS_SWIPE_Y_UP	0x282
#define MZ_GS_SWIPE_Y_DOWN	0x283

#define MZ_GS_UNICODE_E		0x290
#define MZ_GS_UNICODE_C		0x291
#define MZ_GS_UNICODE_W		0x292
#define MZ_GS_UNICODE_M		0x293
#define MZ_GS_UNICODE_O		0x294
#define MZ_GS_UNICODE_S		0x295
#define MZ_GS_UNICODE_V_UP	0x296
#define MZ_GS_UNICODE_V_DOWN	0x297
#define MZ_GS_UNICODE_V_L	0x298
#define MZ_GS_UNICODE_V_R	0x299
#define MZ_GS_UNICODE_Z		0x29a

#ifdef CONFIG_TOUCHSCREEN_MZ_GESTURE
bool mz_gesture_report(struct input_dev *input, unsigned int code);
void mz_gesture_fod_report(struct input_dev *input, bool pressed);
void mz_gesture_set_capabilities(struct input_dev *input);
#else
static inline bool mz_gesture_report(struct input_dev *input,
				     unsigned int code)
{
	return false;
}
static inline void mz_gesture_fod_report(struct input_dev *input,
					 bool pressed)
{
}
static inline void mz_gesture_set_capabilities(struct input_dev *input)
{
}
#endif

#endif /* _LINUX_INPUT_MZ_GESTURE_H */
