// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: The LineageOS Project
/*
 * Meizu device node symlinks.
 */

#include <linux/device.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/meizu-sys.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>

#include "../base/base.h"

static struct class *meizu_class;
static DEFINE_MUTEX(meizu_sysfslink_lock);

/* kobject of the /sys/class/meizu directory itself */
static struct kobject *meizu_class_kobj(void)
{
	if (IS_ERR_OR_NULL(meizu_class) || !meizu_class->p)
		return NULL;
	return &meizu_class->p->subsys.kobj;
}

int meizu_sysfslink_register_name(struct device *dev, const char *name)
{
	struct kobject *kobj = meizu_class_kobj();
	int rc;

	if (!dev || !kobj)
		return -EINVAL;

	rc = sysfs_create_link(kobj, &dev->kobj, name ? name : dev_name(dev));
	if (rc < 0)
		pr_err("%s: sysfs_create_link failed: %d\n", __func__, rc);

	return rc;
}
EXPORT_SYMBOL(meizu_sysfslink_register_name);

int meizu_sysfslink_register(struct device *dev)
{
	return meizu_sysfslink_register_name(dev, NULL);
}
EXPORT_SYMBOL(meizu_sysfslink_register);

void meizu_sysfslink_unregister_name(const char *name)
{
	struct kobject *kobj = meizu_class_kobj();

	if (kobj && name)
		sysfs_remove_link(kobj, name);
}
EXPORT_SYMBOL(meizu_sysfslink_unregister_name);

void meizu_sysfslink_unregister(struct device *dev)
{
	if (dev)
		meizu_sysfslink_unregister_name(dev_name(dev));
}
EXPORT_SYMBOL(meizu_sysfslink_unregister);

struct kobject *meizu_sysfslink_get_kobj(const char *name)
{
	struct kobject *kobj = NULL, *parent;

	mutex_lock(&meizu_sysfslink_lock);
	parent = meizu_class_kobj();
	if (parent)
		kobj = kobject_create_and_add(name, parent);
	mutex_unlock(&meizu_sysfslink_lock);

	return kobj;
}
EXPORT_SYMBOL(meizu_sysfslink_get_kobj);

static int __init meizu_class_init(void)
{
	meizu_class = class_create(THIS_MODULE, "meizu");
	if (IS_ERR(meizu_class)) {
		pr_err("%s, create meizu_class failed.(err=%ld)\n", __func__,
		       PTR_ERR(meizu_class));
		return PTR_ERR(meizu_class);
	}

	return 0;
}
arch_initcall(meizu_class_init);
