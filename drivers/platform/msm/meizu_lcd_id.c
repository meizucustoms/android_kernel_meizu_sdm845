// SPDX-License-Identifier: GPL-2.0
/*
 * Meizu display panel id, passed by the bootloader as dis_id=<hex> and
 * exposed as /proc/mz_info/lcd_id.
 *
 * The panel id selects the in-display fingerprint vendor in userspace:
 * Synaptics panels report 0x0/0x1, Goodix panels 0x10/0x11.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>

static u32 cs_lcd_id = 0xffffffff;

u32 cs_get_lcd_id(void)
{
	return cs_lcd_id;
}
EXPORT_SYMBOL(cs_get_lcd_id);

static int __init get_lcd_id(char *str)
{
	if (!strncmp(str, "NONE", 4))
		cs_lcd_id = 0xffffffff;
	else
		cs_lcd_id = simple_strtoul(str, NULL, 16);

	pr_info("lcd_id: 0x%x (%s)\n", cs_lcd_id,
		(cs_lcd_id & 1) ? "white" : "black");

	return 1;
}
__setup("dis_id=", get_lcd_id);

static int lcd_id_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "0x%06x\n", cs_lcd_id);
	return 0;
}

static int lcd_id_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, lcd_id_proc_show, NULL);
}

static const struct file_operations lcd_id_proc_fops = {
	.owner = THIS_MODULE,
	.open = lcd_id_proc_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init mz_info_init(void)
{
	struct proc_dir_entry *dir;

	dir = proc_mkdir("mz_info", NULL);
	if (!dir) {
		pr_err("MZ_INFO: Failed to create /proc/ entry\n");
		return -ENOMEM;
	}

	if (!proc_create("lcd_id", 0444, dir, &lcd_id_proc_fops)) {
		pr_err("MZ_INFO: Failed to create /proc/mz_info entry nodes\n");
		proc_remove(dir);
		return -ENOMEM;
	}

	return 0;
}
fs_initcall(mz_info_init);
