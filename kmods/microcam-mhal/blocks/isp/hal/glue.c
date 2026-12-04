/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ISP's kernel side [R isp-1-hal.md §3.1, §3.2]: the platform driver "isp", its debug
 * device /dev/isp with the sysfs node isp0, the RIU window, and the module's init and exit.
 * The interrupt line is only looked up here; ispmid requests it.
 */
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <microcam_linux.h>
#include <mhal/clocks.h>
#include "hal.h"

#define LOG_INFO	0x1	/* isp_mid_log_mask bits */
#define LOG_ERR	0x2

#define RIU_BASE	0x1f000000
#define RIU_SIZE	0x400000
#define IRQ_OFF	BIT(15)		/* in isp_irq_line: isp_hal_irq_handler leaves the hardware alone */

struct class *msys_get_sysfs_class(void);

/* dbg's */
ssize_t isp_dbg_hw_write(struct file *file, const char __user *buf, size_t len, loff_t *pos);
long isp_dbg_hw_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
ssize_t isp_dbg_irqs_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t isp_dbg_hw_show(struct device *dev, struct device_attribute *attr, char *buf);

/* What the probe makes; drvdata of both the platform device and isp0. */
struct isp_node {
	struct miscdevice misc;
	struct device *isp0;
};

static struct {
	struct platform_device *pdev;
	void __iomem *riu;
	dev_t region, devt;
} glue;

struct platform_device *isp_pdev(void)
{
	return glue.pdev;
}

void *isp_hal_riu_base(void)
{
	if (!glue.riu)
		glue.riu = ioremap(RIU_BASE, RIU_SIZE);
	return glue.riu;
}

/* A register's CPU address as its offset in the RIU window. */
u32 isp_hal_riu_offset(const void *va)
{
	return (const u8 *)va - (const u8 *)glue.riu;
}

u32 DrvIsp_GetIrqNum(void)
{
	return isp_irq_line;
}
EXPORT_SYMBOL(DrvIsp_GetIrqNum);

/* The handler dbg's isp_isr command installs beside ispmid's. */
irqreturn_t isp_hal_irq_handler(int irq, void *dev_id)
{
	if (!isp_drv_current || (isp_irq_line & IRQ_OFF))
		return IRQ_NONE;
	return isp_drv_handle_irq(isp_drv_current) ? IRQ_NONE : IRQ_HANDLED;
}

/* /dev/isp: nothing on the camera opens it; write and ioctl are dbg's. */
/* isp.h's isp_open is the design's channel open; this one opens /dev/isp. */
static int isp_dev_open(struct inode *inode, struct file *file)
{
	file->private_data = platform_get_drvdata(glue.pdev);
	return 0;
}

static int isp_release(struct inode *inode, struct file *file)
{
	file->private_data = NULL;
	return 0;
}

static ssize_t isp_fread(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
	return 0;
}

static unsigned int isp_poll(struct file *file, struct poll_table_struct *wait)
{
	return 0;
}

static const struct file_operations isp_fops = {
	.open = isp_dev_open,
	.release = isp_release,
	.read = isp_fread,
	.write = isp_dbg_hw_write,
	.poll = isp_poll,
	.unlocked_ioctl = isp_dbg_hw_ioctl,
};

/* isp0's files: the clock rate in Hz (0 stops it) and the IP resets. */
static ssize_t isp_clk_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", isp_clock_read_rate());
}

static ssize_t isp_clk_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	/* on 4.9 the generator byte itself; where the generator is the clock framework's, the ISP's one hold of its
	 * node's clock */
	struct platform_device *pdev = mhal_clks_by_block() ? NULL : isp_pdev();
	u32 hz;

	if (!buf)
		return 0;
	hz = simple_strtoul(buf, NULL, 10);
	if (!hz) {
		isp_clock_disable(pdev);
		return count;
	}
	isp_clock_apply_rate(pdev, hz);
	isp_clock_stage_rate(hz);
	return count;
}

static ssize_t isp_reset_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "isp_reset flags: 1 all, 2 channel 1, 4 3DNR, 8 rotation\n");
}

static ssize_t isp_reset_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	isp_drv_reset_blocks(isp_drv_current, simple_strtoul(buf, NULL, 10));
	return count;
}

static DEVICE_ATTR(isp_ints, 0444, isp_dbg_irqs_show, NULL);
static DEVICE_ATTR(isp_info, 0444, isp_dbg_hw_show, NULL);
static DEVICE_ATTR(isp_clk, 0600, isp_clk_show, isp_clk_store);
static DEVICE_ATTR(isp_reset, 0600, isp_reset_show, isp_reset_store);

/* The isp_ints counters start from 0 with the files. */
static int isp_hal_create_attrs(struct device *dev)
{
	struct isp_irq_info *info = &isp_irq_state;

	if (!dev)
		return -EINVAL;
	memset(info->count, 0, sizeof(info->count) + sizeof(info->frames));
	device_create_file(dev, &dev_attr_isp_ints);
	device_create_file(dev, &dev_attr_isp_info);
	device_create_file(dev, &dev_attr_isp_clk);
	return device_create_file(dev, &dev_attr_isp_reset);
}

/* isp_info goes with device_destroy. */
static void isp_hal_remove_attrs(struct device *dev)
{
	device_remove_file(dev, &dev_attr_isp_ints);
	device_remove_file(dev, &dev_attr_isp_clk);
	device_remove_file(dev, &dev_attr_isp_reset);
}

static int isp_probe(struct platform_device *pdev)
{
	struct isp_node *node = kzalloc(sizeof(*node), GFP_KERNEL);

	if (!node) {
		if (isp_mid_log_mask() & LOG_ERR)
			printk("isp: no memory for the device\n");
		return -ENOENT;
	}
	glue.pdev = pdev;
	node->misc.minor = MISC_DYNAMIC_MINOR;
	node->misc.name = "isp";
	node->misc.fops = &isp_fops;
	node->misc.parent = &pdev->dev;
	misc_register(&node->misc);
	if (alloc_chrdev_region(&glue.region, 0, 1, "isp0") < 0 && (isp_mid_log_mask() & LOG_ERR))
		printk("isp: no device number for isp0\n");
	glue.devt = MKDEV(MAJOR(glue.region), 0);
	node->isp0 = device_create(msys_get_sysfs_class(), NULL, glue.devt, NULL, "isp0");
	/* The link is made in the directory of the platform device's parent, where the stock one is (isp-1-hal.md §3.1). */
	if (sysfs_create_link(&pdev->dev.parent->kobj, &node->isp0->kobj, "isp0") &&
	    (isp_mid_log_mask() & LOG_ERR))
		printk("isp: no isp0 link\n");
	platform_set_drvdata(pdev, node);
	dev_set_drvdata(node->isp0, node);

	/*
	 * The clock before the first register write. Index 1 always: the device tree's
	 * clock-frequency-index and the parameter lose.
	 */
	mhal_param_isp_clk_idx = 1;
	isp_clock_probe();
	isp_drv_current = isp_drv_acquire();
	isp_irq_line = irq_of_parse_and_map(pdev->dev.of_node, 0);
	if (isp_mid_log_mask() & LOG_INFO)
		printk("isp: interrupt %u\n", isp_irq_line);
	isp_hal_create_attrs(node->isp0);
	return 0;
}

static platform_remove_t isp_remove(struct platform_device *pdev)
{
	struct isp_node *node = platform_get_drvdata(pdev);

	if (isp_drv_current) {
		isp_drv_release(isp_drv_current);
		isp_drv_current = NULL;
		if (isp_mid_log_mask() & LOG_INFO)
			printk("isp: closed\n");
	}
	isp_clock_remove();
	isp_hal_remove_attrs(node->isp0);
	misc_deregister(&node->misc);
	device_destroy(msys_get_sysfs_class(), glue.devt);
	unregister_chrdev_region(glue.devt, 1);
	kfree(node);
	return PLATFORM_REMOVED;
}

static int isp_suspend(struct platform_device *pdev, pm_message_t state)
{
	if (!pdev)
		return -EINVAL;
	DrvIsp_DeinitSwIfWdma(isp_drv_current);
	isp_clock_suspend();
	return 0;
}

static int isp_resume(struct platform_device *pdev)
{
	if (!pdev)
		return -EINVAL;
	isp_clock_resume();
	DrvIsp_InitSwIfWdma(isp_drv_current);
	return 0;
}

static const struct of_device_id isp_of_match[] = {
	{ .compatible = "isp" },
	{ }
};

static struct platform_driver isp_driver = {
	.probe = isp_probe,
	.remove = isp_remove,
	.suspend = isp_suspend,
	.resume = isp_resume,
	.driver = {
		.name = "isp",
		.of_match_table = isp_of_match,
	},
};

/* Step 8 of mhal's init: the driver thread first, then the driver. */
int isp_hal_driver_start(void)
{
	int rc;

	isp_abi_check();
	isp_hal_abi_check();
	isp_3a_abi_check();
	iq_abi_check();
	if (isp_mid_log_mask() & LOG_INFO)
		printk("isp: driver init\n");
	IspDriverEarlyInit();
	rc = platform_driver_register(&isp_driver);
	if (rc && (isp_mid_log_mask() & LOG_ERR))
		printk("isp: driver not registered: %d\n", rc);
	return rc;
}

void isp_hal_driver_stop(void)
{
	platform_driver_unregister(&isp_driver);
	IspDriverFinalRelease();
	if (isp_mid_log_mask() & LOG_INFO)
		printk("isp: driver exit\n");
}
