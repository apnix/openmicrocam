/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Character-device and sysfs-device registration helpers for mhal blocks.
 */
#ifndef MHAL_DEV_H
#define MHAL_DEV_H

#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/miscdevice.h>

struct class;
struct device;
struct file_operations;

/* Character or sysfs-only device under class "mstar" or a dedicated class. */
struct mhal_chr_dev {
	dev_t devt;
	unsigned int count;
	bool region_allocated;
	struct cdev cdev;
	bool cdev_added;
	struct class *cls;
	bool owns_class;
	struct device *dev;
};

struct mhal_chr_dev_cfg {
	const char *name;
	const char *region_name;
	const char *own_class_name;
	unsigned int count;
	dev_t fixed_devt;
	bool skip_region_alloc;
	const struct file_operations *fops;
	struct device *parent;
	void *drvdata;
};

int mhal_chr_dev_register(struct mhal_chr_dev *cd,
			  const struct mhal_chr_dev_cfg *cfg);
void mhal_chr_dev_unregister(struct mhal_chr_dev *cd);

/* Misc device (/dev/<name>) paired with an optional sysfs twin under "mstar". */
struct mhal_misc_dev {
	struct miscdevice misc;
	struct mhal_chr_dev twin;
	bool has_twin;
	bool registered;
};

int mhal_misc_dev_register(struct mhal_misc_dev *md,
			   const char *misc_name,
			   const struct file_operations *fops,
			   struct device *parent,
			   const char *sysfs_name,
			   bool alloc_sysfs_devt,
			   void *drvdata);
void mhal_misc_dev_unregister(struct mhal_misc_dev *md);

#endif /* MHAL_DEV_H */
