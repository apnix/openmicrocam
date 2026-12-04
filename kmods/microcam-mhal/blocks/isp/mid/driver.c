/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * mid's device: the platform driver "sstar-ispmid", its misc node /dev/ispmid (the debug
 * interface of dbg) and the sysfs node ispmid0 under the msys class with the info, the SCL
 * switch and the IQ root path. Bringing mid up and down belongs here too.
 */
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kdev_t.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <microcam_linux.h>
#include <mhal/core.h>
#include "mid.h"

/* The misc node and the class device made with it. */
struct mid_node {
	struct miscdevice misc;
	struct device *sysfs;
};

static dev_t mid_region;
static dev_t mid_devt;

static int isp_mid_dev_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int isp_mid_dev_release(struct inode *inode, struct file *file)
{
	return 0;
}

static ssize_t isp_mid_dev_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
	return 0;
}

static const struct file_operations mid_fops = {
	.open = isp_mid_dev_open,
	.release = isp_mid_dev_release,
	.read = isp_mid_dev_read,
	.write = isp_dbg_channel_write,
	.unlocked_ioctl = isp_dbg_channel_ioctl,
};

static ssize_t isp_mid_show_info(struct device *dev, struct device_attribute *attr, char *buf)
{
	return isp_dbg_report_channel(NULL, buf, PAGE_SIZE);
}

static DEVICE_ATTR(ispmid_info, 0444, isp_mid_show_info, NULL);
static DEVICE_ATTR(ispmid_sclen, 0600, isp_mid_show_scaler_enable, isp_mid_store_scaler_enable);
static DEVICE_ATTR(isproot, 0600, isp_mid_show_iq_directory, isp_mid_store_iq_directory);

static int isp_mid_create_attrs(struct device *dev)
{
	if (!dev)
		return -EINVAL;
	device_create_file(dev, &dev_attr_ispmid_info);
	device_create_file(dev, &dev_attr_ispmid_sclen);
	return device_create_file(dev, &dev_attr_isproot);
}

static int isp_mid_probe(struct platform_device *pdev)
{
	struct mid_node *node = kzalloc(sizeof(*node), GFP_KERNEL);
	struct device *dev;

	if (!node)
		return -ENOMEM;
	platform_set_drvdata(pdev, node);
	mid_log(1, "ispmid: SCL to TTL %u\n", mhal_param_ispsclttl);
	isp_mid_set_scaler_ttl(mhal_param_ispsclttl);

	/* The class device ispmid0 with its files, linked from the platform device. */
	if (alloc_chrdev_region(&mid_region, 0, 1, "ispmid0") < 0)
		mid_log(2, "ispmid: no device number\n");
	mid_devt = MKDEV(MAJOR(mid_region), 0);
	dev = device_create(msys_get_sysfs_class(), NULL, mid_devt, NULL, "ispmid0");
	if (!IS_ERR_OR_NULL(dev)) {
		node->sysfs = dev;
		dev_set_drvdata(dev, node);
		isp_mid_create_attrs(dev);
		if (sysfs_create_link(&pdev->dev.kobj, &dev->kobj, "ispmid0"))
			mid_log(2, "ispmid: no ispmid0 link\n");
	}

	/* The misc node /dev/ispmid, and beside it the debug nodes of stats and dbg. */
	node->misc.minor = MISC_DYNAMIC_MINOR;
	node->misc.name = "ispmid";
	node->misc.fops = &mid_fops;
	node->misc.parent = &pdev->dev;
	misc_register(&node->misc);
	isp_stats_add_event_device();
	isp_dbg_add_node();
	return 0;
}

static platform_remove_t isp_mid_remove(struct platform_device *pdev)
{
	struct mid_node *node = platform_get_drvdata(pdev);

	misc_deregister(&node->misc);
	if (node->sysfs)
		sysfs_remove_link(&pdev->dev.kobj, "ispmid0");
	device_destroy(msys_get_sysfs_class(), mid_devt);
	unregister_chrdev_region(mid_devt, 1);
	kfree(node);
	return PLATFORM_REMOVED;
}

static int isp_mid_suspend(struct platform_device *pdev, pm_message_t state)
{
	return pdev ? 0 : -EINVAL;
}

static int isp_mid_resume(struct platform_device *pdev)
{
	return pdev ? 0 : -EINVAL;
}

static const struct of_device_id mid_of_match[] = {
	{ .compatible = "sstar,ispmid" },
	{ }
};

static struct platform_driver mid_driver = {
	.probe = isp_mid_probe,
	.remove = isp_mid_remove,
	.suspend = isp_mid_suspend,
	.resume = isp_mid_resume,
	.driver = {
		.name = "sstar-ispmid",
		.of_match_table = mid_of_match,
	},
};

/*
 * mid's state from zero and its process lock (on); the ISP with callback slots 2 to 6 cleared
 * and powered off; what the IQ needs of the chip; the memory ops of the direct-memory set, every
 * channel's next nCtrlFlag 0x7f, the frame ring and the sensor worker.
 */
static void isp_mid_init_state(void)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	void *isp;
	unsigned int i;

	memset(mid, 0, sizeof(*mid));
	mutex_init(&mid->process_lock.lock);
	isp_mid_lock_on = 1;
	isp = DrvIsp_GetHandle();
	for (i = 2; i <= 6; i++)
		DrvIsp_RegisterCallback(isp, i, NULL, NULL);
	DrvIsp_PowerOff(isp, 0);

	mc_dram_info(&isp_mid_chip.dram);
	isp_mid_chip.id = mc_chip_id();
	isp_mid_chip.revision = mc_chip_revision();
	isp_mid_chip.resolution = DrvIsp_ReadResolutionId();
	mid_log(8, "isp: DRAM %u bytes, type %u, bus %u\n", isp_mid_chip.dram.size,
		isp_mid_chip.dram.type, isp_mid_chip.dram.bus);
	mid_log(8, "isp: chip %#x revision %#x\n", isp_mid_chip.id, isp_mid_chip.revision);
	mid_log(8, "isp: resolution id %#x\n", isp_mid_chip.resolution);

	mid->memory = (struct isp_mem_ops){
		.alloc = isp_mid_alloc_memory,
		.free = isp_mid_free_memory,
		.map = isp_mid_map_memory,
		.unmap = isp_mid_unmap_memory,
		.flush = isp_mid_flush_cache,
	};
	for (i = 0; i < ARRAY_SIZE(mid->channel); i++)
		mid->ctrl_next[i] = 0x7f;
	mid->frame_ring = isp_fmode_ring_init(0x50, 0x100);
	isp_frame_start_work_thread(mid->sensor_worker);
}

/* What isp_mid_init_state built, released in reverse; the process lock goes last. */
static void isp_mid_free(void)
{
	isp_frame_stop_work_thread(g_tIspMidHandler.sensor_worker);
	isp_fmode_ring_free(g_tIspMidHandler.frame_ring);
	mutex_destroy(&g_tIspMidHandler.process_lock.lock);
	isp_mid_lock_on = 0;
}

/* mhal's init of mid: its state, the default IQ root path, then the driver. */
int __init isp_mid_driver_start(void)
{
	int rc;

	mid_log(1, "isp mid: driver init\n");
	isp_mid_init_state();
	strcpy(isp_root_path, "/config/iqfile");
	rc = platform_driver_register(&mid_driver);
	if (rc)
		mid_log(2, "isp mid: driver not registered: %d\n", rc);
	return rc;
}

void __exit isp_mid_driver_stop(void)
{
	isp_mid_free();
	platform_driver_unregister(&mid_driver);
	mid_log(1, "isp mid: driver exit\n");
}
