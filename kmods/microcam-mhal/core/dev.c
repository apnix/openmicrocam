// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Character-device and sysfs-device lifecycle helpers shared by mhal blocks.
 * Specification: docs/firmware/components/mhal-core.md §4.
 */
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <microcam_linux.h>

#include <mhal/core.h>
#include <mhal/dev.h>

static int dev_acquire_range(struct mhal_chr_dev *cd,
			     const struct mhal_chr_dev_cfg *cfg)
{
	const char *label = cfg->region_name ? cfg->region_name : cfg->name;
	int rc;

	cd->count = cfg->count ? cfg->count : 1;
	if (cfg->skip_region_alloc) {
		cd->devt = 0;
		return 0;
	}
	if (cfg->fixed_devt) {
		cd->devt = cfg->fixed_devt;
		return 0;
	}

	rc = alloc_chrdev_region(&cd->devt, 0, cd->count, label);
	if (rc)
		return rc;
	cd->region_allocated = true;
	return 0;
}

static int dev_resolve_class(struct mhal_chr_dev *cd,
			     const struct mhal_chr_dev_cfg *cfg)
{
	if (!cfg->own_class_name) {
		cd->cls = msys_get_sysfs_class();
		return 0;
	}
	cd->cls = class_create(cfg->own_class_name);
	if (IS_ERR(cd->cls)) {
		int rc = PTR_ERR(cd->cls);

		cd->cls = NULL;
		return rc;
	}
	cd->owns_class = true;
	return 0;
}

static int dev_attach_cdev(struct mhal_chr_dev *cd,
			   const struct file_operations *fops)
{
	int rc;

	if (!fops)
		return 0;
	cdev_init(&cd->cdev, fops);
	cd->cdev.owner = THIS_MODULE;
	rc = cdev_add(&cd->cdev, cd->devt, cd->count);
	if (rc)
		return rc;
	cd->cdev_added = true;
	return 0;
}

int mhal_chr_dev_register(struct mhal_chr_dev *cd,
			  const struct mhal_chr_dev_cfg *cfg)
{
	int rc;

	if (!cd || !cfg || !cfg->name)
		return -EINVAL;

	memset(cd, 0, sizeof(*cd));

	rc = dev_resolve_class(cd, cfg);
	if (rc)
		return rc;

	rc = dev_acquire_range(cd, cfg);
	if (rc)
		goto unwind;

	rc = dev_attach_cdev(cd, cfg->fops);
	if (rc)
		goto unwind;

	cd->dev = device_create(cd->cls, cfg->parent, cd->devt, cfg->drvdata,
				"%s", cfg->name);
	if (IS_ERR(cd->dev)) {
		rc = PTR_ERR(cd->dev);
		cd->dev = NULL;
		goto unwind;
	}
	return 0;

unwind:
	mhal_chr_dev_unregister(cd);
	return rc;
}

void mhal_chr_dev_unregister(struct mhal_chr_dev *cd)
{
	if (!cd)
		return;

	if (cd->dev) {
		device_destroy(cd->cls, cd->devt);
		cd->dev = NULL;
	}
	if (cd->cdev_added) {
		cdev_del(&cd->cdev);
		cd->cdev_added = false;
	}
	if (cd->region_allocated) {
		unregister_chrdev_region(cd->devt, cd->count);
		cd->region_allocated = false;
		cd->devt = 0;
	}
	if (cd->owns_class && cd->cls) {
		class_destroy(cd->cls);
		cd->owns_class = false;
	}
	cd->cls = NULL;
}

int mhal_misc_dev_register(struct mhal_misc_dev *md,
			   const char *misc_name,
			   const struct file_operations *fops,
			   struct device *parent,
			   const char *sysfs_name,
			   bool alloc_sysfs_devt,
			   void *drvdata)
{
	int rc;

	if (!md || !misc_name || !fops)
		return -EINVAL;

	memset(md, 0, sizeof(*md));

	if (sysfs_name) {
		struct mhal_chr_dev_cfg twin_cfg = {
			.name = sysfs_name,
			.skip_region_alloc = !alloc_sysfs_devt,
			.parent = parent,
			.drvdata = drvdata,
		};

		rc = mhal_chr_dev_register(&md->twin, &twin_cfg);
		if (rc)
			return rc;
		md->has_twin = true;
	}

	md->misc.minor = MISC_DYNAMIC_MINOR;
	md->misc.name = misc_name;
	md->misc.fops = fops;
	md->misc.parent = parent;

	rc = misc_register(&md->misc);
	if (rc) {
		mhal_misc_dev_unregister(md);
		return rc;
	}
	md->registered = true;
	return 0;
}

void mhal_misc_dev_unregister(struct mhal_misc_dev *md)
{
	if (!md)
		return;

	if (md->registered) {
		misc_deregister(&md->misc);
		md->registered = false;
	}
	if (md->has_twin) {
		mhal_chr_dev_unregister(&md->twin);
		md->has_twin = false;
	}
}
