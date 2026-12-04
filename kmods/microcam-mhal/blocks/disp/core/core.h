/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP core, inside the part: the objects behind the handles and the helpers its two files share.
 *
 * A handle is the address of core's own object for it: a device's model entry (disp_devs[]), a layer, a port, the
 * DMA's model (disp_dma0). Neither mi_disp nor fbdev reads inside it: every handle they hold is only stored, tested
 * against NULL and passed back.
 */
#ifndef DISP_CORE_H
#define DISP_CORE_H

#include <linux/printk.h>
#include "../disp.h"

#define DISP_TIMINGS	0x27		/* InitPanelConfig takes at most this many entries */
#define DISP_TIMING_USER 0x26

struct core_port {
	bool used;
};

struct core_layer {
	bool used;
	u8 id;
	s8 dev;				/* bound device, -1 none */
	struct core_port port[DISP_PORTS];
};

extern struct core_layer core_layer[DISP_LAYERS];

/* a refusal in the kernel log, under the name of the export that made it */
#define core_err(fn, fmt, ...)	pr_err("disp: %s: " fmt "\n", fn, ##__VA_ARGS__)

static inline bool core_ok(int verdict)		/* a part's verdict that the export reports as success */
{
	return verdict == DISP_OK;
}

struct disp_dev *core_dev_of(void *ctx);	/* NULL unless ctx is an open device's handle */
struct core_layer *core_layer_of(void *ctx);
bool core_port_of(void *ctx, struct disp_port_ref *ref);
bool core_is_dma(void *ctx);
struct disp_ch *core_ch_of(void *ctx);		/* the channel a handle's registers go through */

int core_timing_from_table(u32 id, struct disp_timing *t);
int core_timing_user(const MHAL_DISP_SyncInfo_t *s, struct disp_timing *t);

#endif
