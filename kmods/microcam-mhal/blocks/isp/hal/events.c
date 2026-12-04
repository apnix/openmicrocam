/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Interrupt events to their listeners [R isp-1-hal.md §4.4]. The decode gives one bit per
 * event. Events with a driver callback go to the worker with the decode's event argument;
 * the others raise their ISRCB id at once, in the caller's interrupt.
 */
#include <linux/module.h>
#include "hal.h"

#define LOG_IRQ	0x2	/* isp_mid_log_mask bit for the interrupt messages */

/* event bit -> callback slot, in the order they are queued */
static const u8 ev_slot[][2] = {
	{ 0, 1 },	/* frame start */
	{ 1, 0 },	/* frame done */
	{ 2, 5 }, { 3, 6 },	/* raw / image store done */
	{ 5, 3 },	/* RDMA done */
	{ 6, 2 },
	{ 7, 4 },	/* WDMA 4:2:0 line hit */
};

/* event bit -> ISRCB id, in the order they are raised */
static const u8 ev_isrcb[][2] = {
	{ 8, 4 }, { 9, 5 }, { 10, 6 }, { 13, 7 },		/* WDMA 0–3 line hit */
	{ 20, 0x34 }, { 21, 0x35 }, { 22, 0x36 }, { 23, 0x37 },	/* sensor frame done */
	{ 11, 2 }, { 12, 3 },					/* WDMA 2, 3 done */
	{ 16, 0x28 }, { 17, 0x29 }, { 18, 0x2a }, { 19, 0x2b },	/* VIF WDMA done, pipes 4–7 */
	{ 24, 0x38 }, { 25, 0x39 }, { 26, 0x3a },		/* FIFO full P0–P2 */
};

static void ev_queue_failed(const struct isp_drv *drv, u32 slot)
{
	if (!drv->cb[slot].fn || !drv->cb[slot].data)
		return;
	if (isp_mid_log_mask() & LOG_IRQ)
		printk("isp: frame %s: worker queue full (cb %p, data %p)\n", slot ? "start" : "done", drv->cb[slot].fn, drv->cb[slot].data);
	if (!slot && (isp_mid_log_mask() & LOG_IRQ))
		printk("isp: worker pending %u, wakeups %u, runs %u, timeouts %u\n", IspDriverThreadWqStatusNumWorks(), IspDriverThreadWqStatusWorkCounter(), IspDriverThreadWqStatusFuncCounter(), IspDriverThreadWqStatusTimeoutCounter());
}

int isp_drv_handle_irq(struct isp_drv *drv)
{
	u32 event_arg = 0, ev, i;

	ev = isp_hal_dispatch_irqs(drv->hal, &event_arg);
	for (i = 0; i < ARRAY_SIZE(ev_slot); i++) {
		u32 slot = ev_slot[i][1];

		if (!(ev & BIT(ev_slot[i][0])))
			continue;
		if (isp_drv_queue_irq_work(drv->cb[slot].fn, drv->cb[slot].data, event_arg) < 0 &&
		    slot <= 1)
			ev_queue_failed(drv, slot);
	}
	for (i = 0; i < ARRAY_SIZE(ev_isrcb); i++)
		if (ev & BIT(ev_isrcb[i][0]))
			ISRCB_Proc(ev_isrcb[i][1]);
	return 0;
}

int DrvIsp_RegisterCallback(void *isp, u32 slot, isp_event_fn fn, void *data)
{
	struct isp_drv *drv = isp;

	drv->cb[slot].fn = fn;
	drv->cb[slot].data = data;
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RegisterCallback);
