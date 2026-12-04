/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Meizu /sys/class/meizu helpers.
 */
#ifndef __LINUX_MEIZU_SYS_H
#define __LINUX_MEIZU_SYS_H

#include <linux/device.h>
#include <linux/kobject.h>

#ifdef CONFIG_MEIZU_CLASS
int meizu_sysfslink_register(struct device *dev);
int meizu_sysfslink_register_name(struct device *dev, const char *name);
void meizu_sysfslink_unregister(struct device *dev);
void meizu_sysfslink_unregister_name(const char *name);
struct kobject *meizu_sysfslink_get_kobj(const char *name);
#else
static inline int meizu_sysfslink_register(struct device *dev)
{
	return 0;
}
static inline int meizu_sysfslink_register_name(struct device *dev,
						const char *name)
{
	return 0;
}
static inline void meizu_sysfslink_unregister(struct device *dev) { }
static inline void meizu_sysfslink_unregister_name(const char *name) { }
static inline struct kobject *meizu_sysfslink_get_kobj(const char *name)
{
	return NULL;
}
#endif

#endif /* __LINUX_MEIZU_SYS_H */
