// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The SCL block's place in mhal's start: the "mscl" character device and its sysfs files, the device-tree node
 * "sigmastar,vpe" and the scaler's four interrupt lines.
 * Specification: mhal-core.md §3.2 step 7, §3.3, §4.2, §7; mhal-scl-jpe-cmdq.md §3.16.
 */
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_irq.h>

#include "scl.h"

u32 scl_irq_ids[SCL_TOPS];
struct device_node *scl_np;

static int scl_users;
static dev_t scl_devt;
static struct cdev scl_cdev;
static struct device *scl_dev;
/* /dev/mscl has no operations: everything goes through mhal's exports and the sysfs files. */
static const struct file_operations scl_fops;

static void scl_read_irq_lines(void)
{
	int i;

	for (i = 0; i < SCL_TOPS; i++) {
		scl_irq_ids[i] = of_irq_to_resource(scl_np, i, NULL);
		if (!scl_irq_ids[i])
			pr_err("scl: no interrupt %d in the device tree\n", i);
	}
}

int _DrvSclVpeModuleInit(void)
{
	struct class *cls;

	if (scl_users++)
		return 0;
	alloc_chrdev_region(&scl_devt, 0, 1, "mscl");
	cdev_init(&scl_cdev, &scl_fops);
	if (cdev_add(&scl_cdev, scl_devt, 1))
		pr_err("scl: cdev_add failed\n");
	if (!scl_dev) {
		cls = msys_get_sysfs_class();
		scl_dev = device_create(cls, NULL, scl_devt, NULL, "mscl");
		if (!IS_ERR_OR_NULL(scl_dev))
			scl_sysfs_create(scl_dev);
	}
	scl_np = of_find_compatible_node(NULL, NULL, "sigmastar,vpe");
	if (!scl_np) {
		pr_err("scl: no sigmastar,vpe node\n");
		scl_read_irq_lines();
		return -EINVAL;
	}
	scl_read_irq_lines();
	return 0;
}

/* The device and its files stay (mhal-core.md §3.3): only the number region is given back. */
void _DrvSclVpeModuleDeInit(void)
{
	if (scl_users)
		scl_users--;
	if (scl_users)
		return;
	unregister_chrdev_region(scl_devt, 1);
}
