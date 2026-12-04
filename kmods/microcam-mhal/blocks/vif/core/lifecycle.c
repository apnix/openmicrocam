/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/rcupdate.h>
#include <microcam_linux.h>

#include <mhal/dev.h>
#include <mhal/dt.h>
#include "capture.h"

/* Registration and teardown: mhal-vif.md §2.1. */
static struct mhal_misc_dev vif_device;
static unsigned int capture_irq;
static const struct cpumask capture_cpu = { .bits = { BIT(1) } };
static bool probed_before;
bool vif_live;

static ssize_t show_capture_irqs(struct device *dev, struct device_attribute *attr, char *buf)
{
	return vif_dbg_ints(buf);
}

static ssize_t show_capture_info(struct device *dev, struct device_attribute *attr, char *buf)
{
	return vif_dbg_info(buf);
}

static DEVICE_ATTR(vif_ints, 0444, show_capture_irqs, NULL);
static DEVICE_ATTR(vif_info, 0444, show_capture_info, NULL);

static int register_surface(void)
{
	struct device *twin;
	int ret;

	ret = mhal_misc_dev_register(&vif_device, "vif", &vif_dbg_fops,
				     NULL, "vif0", true, NULL);
	if (ret)
		return ret;
	twin = vif_device.twin.dev;
	ret = device_create_file(twin, &dev_attr_vif_ints);
	if (ret)
		goto close_devices;
	ret = device_create_file(twin, &dev_attr_vif_info);
	if (!ret)
		return 0;

	device_remove_file(twin, &dev_attr_vif_ints);
close_devices:
	mhal_misc_dev_unregister(&vif_device);
	return ret;
}

static void unregister_surface(void)
{
	device_remove_file(vif_device.twin.dev, &dev_attr_vif_info);
	device_remove_file(vif_device.twin.dev, &dev_attr_vif_ints);
	mhal_misc_dev_unregister(&vif_device);
}

static void detach_irq(void)
{
	irq_set_affinity_hint(capture_irq, NULL);
	free_irq(capture_irq, &vif_device);
	irq_dispose_mapping(capture_irq);
	capture_irq = 0;
}

/*
 * The interrupt is requested last, when every source is masked and the rings stand: the handler never meets a
 * half-built block.
 */
static int probe_vif(void)
{
	struct device_node *node;
	u32 ch;
	int ret;

	vif_check_abi();
	node = mhal_dt_find("sstar,vif");
	if (!node)
		return -ENODEV;
	vif_model_init(!probed_before);
	vif_bus_dt(node);
	capture_irq = mhal_dt_irq(node, 0);
	of_node_put(node);
	if (!capture_irq) {
		vif_bus_put_pads();
		return -ENODEV;
	}

	vif_reset_events();
	vif_reset_masks();
	vif_frame_rings_init();
	vif_block_irqs();
	for (ch = 0; ch < VIF_CHNS; ch++)
		DrvVif_InputMask(ch, 1, 0);	/* user 0 holds every input masked until it unmasks it */
	ret = vif_frame_wdma_open();
	if (ret)
		goto release_rings;
	ret = register_surface();
	if (ret)
		goto close_wdma;
	ret = request_threaded_irq(capture_irq, vif_handle_irq, NULL, 0, "vif interrupt", &vif_device);
	if (ret)
		goto release_surface;
	irq_set_affinity_hint(capture_irq, &capture_cpu);
	probed_before = true;
	smp_store_release(&vif_live, true);
	return 0;

release_surface:
	unregister_surface();
close_wdma:
	vif_frame_wdma_close();
release_rings:
	vif_frame_rings_release();
	irq_dispose_mapping(capture_irq);
	capture_irq = 0;
	vif_bus_put_pads();
	return ret;
}

int DrvVif_Init(void)
{
	int ret = 0;

	mutex_lock(&vif_config_lock);
	if (!vif_live)
		ret = probe_vif();
	mutex_unlock(&vif_config_lock);
	return ret;
}
EXPORT_SYMBOL(DrvVif_Init);

int DrvVif_Deinit(void)
{
	u32 pipe, ch;

	mutex_lock(&vif_config_lock);
	if (!vif_live)
		goto out;

	WRITE_ONCE(vif_live, false);
	for (pipe = 0; pipe < VIF_PIPES; pipe++) {
		u32 port;

		for (port = 0; port < VIF_PORTS; port++)
			WRITE_ONCE(vif.pipe[pipe].port_on[port], 0);
	}
	vif_block_irqs();
	for (ch = 0; ch < VIF_CHNS; ch++)
		vif_ch_irq_clear(ch, 0xf);
	vif_stop_events();
	detach_irq();

	/* FIFO-full producers enter the registry in hard IRQ. */
	synchronize_rcu();
	unregister_surface();
	vif_frame_wdma_close();
	vif_frame_rings_release();
	vif_reset_masks();
	vif_bus_put_pads();
out:
	mutex_unlock(&vif_config_lock);
	return 0;
}
EXPORT_SYMBOL(DrvVif_Deinit);
