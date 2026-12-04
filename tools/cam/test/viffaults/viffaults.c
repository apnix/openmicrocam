// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * viffaults: two cases of the VIF module that no user call can bring about, for vifcalls (vifcompare.py). Its answer is
 * the parameter `result` (/sys/module/viffaults/parameters/result); unload it after.
 *   event=<dev>   a frame-start callback registered on the device through the exported MI_VIF_CallBackTask_Register,
 *                 as kernel code does, for half a second, then unregistered: «counted» when it ran (either module).
 *   stitch=<dev>  the device of a second stitched group, enabled: which functions mhal holds as its frame-start and
 *                 FIFO-full callbacks, and whether one frame start through mhal's slot counts on the device (ours alone:
 *                 it reads ours's symbols and state layout, vif.h).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/delay.h>
#include "vif.h"

void __memzero(void *p, __kernel_size_t n)
{
	(memset)(p, 0, n);
}

static int event = -1, stitch = -1;
static char result[120] = "nothing asked";
module_param(event, int, 0444);
module_param(stitch, int, 0444);
module_param_string(result, result, sizeof(result), 0444);

static atomic_t starts;

static void counted(u64 data)
{
	atomic_inc(&starts);
}

static void events(u32 dev)
{
	int (*reg)(u32, struct u_callback *) = (void *)kallsyms_lookup_name("MI_VIF_CallBackTask_Register");
	int (*unreg)(u32, struct u_callback *) = (void *)kallsyms_lookup_name("MI_VIF_CallBackTask_UnRegister");
	struct u_callback c = { .mode = 0, .irq = EV_START, .fn = counted };
	int r, u;

	if (!reg || !unreg) {
		strcpy(result, "no MI_VIF_CallBackTask_Register");
		return;
	}
	r = reg(dev, &c);
	msleep(500);
	u = unreg(dev, &c);
	snprintf(result, sizeof(result), "register %08x unregister %08x frame starts %s", r, u,
		 atomic_read(&starts) ? "counted" : "none");
}

/* mhal's per-channel callbacks (mhal-vif.md §8): four functions, then 0x100 further their four private words */
enum { SLOT_START = 0, SLOT_FIFO = 3 };

static void stitched(u32 dev)
{
	void **cb = (void **)kallsyms_lookup_name("vif_drv_ctx");
	void *on_start = (void *)kallsyms_lookup_name("microcam_vif:on_start");
	void *on_fifo = (void *)kallsyms_lookup_name("microcam_vif:on_fifo_full");
	void (*start)(u32, u32, void *, void *);
	struct vif_dev *d;
	u32 before;

	if (!cb || !on_start || !on_fifo) {
		strcpy(result, "symbols not found");
		return;
	}
	cb += dev * 4;
	start = cb[SLOT_START];
	d = cb[0x100 / 4 + SLOT_START];
	if (start != on_start || !d) {
		snprintf(result, sizeof(result), "start %s fifo %s", start == on_fifo ? "on_fifo_full" : start ? "other" : "none",
			 cb[SLOT_FIFO] == on_fifo ? "on_fifo_full" : cb[SLOT_FIFO] == on_start ? "on_start" : "other");
		return;
	}
	before = d->starts;
	start(dev, EV_START, NULL, d);
	snprintf(result, sizeof(result), "start on_start fifo %s, its device's frame starts +%u",
		 cb[SLOT_FIFO] == on_fifo ? "on_fifo_full" : cb[SLOT_FIFO] == on_start ? "on_start" : "other",
		 d->starts - before);
}

static int __init viffaults_init(void)
{
	if (event >= 0)
		events(event);
	if (stitch >= 0)
		stitched(stitch);
	return 0;
}

static void __exit viffaults_exit(void)
{
}

module_init(viffaults_init);
module_exit(viffaults_exit);
MODULE_LICENSE("GPL");
