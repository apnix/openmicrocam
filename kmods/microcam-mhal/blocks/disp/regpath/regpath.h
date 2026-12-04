/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP regpath, private: one channel per CMDQ id (0 device 0, 1 device 1, 2 the write-back DMA) and the register
 * shadow they share. Specification: docs/firmware/components/mhal-disp.md §5.
 */
#ifndef DISP_REGPATH_H
#define DISP_REGPATH_H

#include <linux/mutex.h>
#include <linux/printk.h>
#include "../disp.h"

#define RP_CHANNELS	3
#define RP_QUEUE	0x380		/* batched writes per channel */
#define RP_MARKS	0x20		/* delay / wait / poll marks per channel */

/* regpath's lines in the kernel log: a refusal, and the dbgmg 0x200 trace of the shadow */
#define rp_err(fmt, ...)	pr_err("disp: regpath: " fmt "\n", ##__VA_ARGS__)
#define rp_trace(fmt, ...)	printk(KERN_DEBUG "disp: regpath: " fmt "\n", ##__VA_ARGS__)

enum rp_mark_kind { RP_DELAY, RP_FRAME, RP_POLL };

struct rp_mark {		/* something the engine does before queue entry `before` */
	u32 before;
	enum rp_mark_kind kind;
	u32 time;		/* a delay's units, a poll's limit in ns */
	u32 reg;		/* a poll's register, value, mask and sense */
	u16 val, mask;
	bool eq;
};

struct disp_ch {
	u16 flips, waitdones, syncs;	/* first: the test reads them here */
	bool sync_on;
	u8 id;
	bool open;
	bool cmdq;			/* access mode; outlives close, CMDQ from load */
	bool overflow;
	struct cq_iface *cq;
	struct mutex lock;		/* the queue and its marks */
	u32 nq, nmarks;
	struct cq_reg_masked q[RP_QUEUE];
	struct rp_mark marks[RP_MARKS];
};

extern struct disp_ch rp_ch[RP_CHANNELS];

/* shadow.c */
void rp_shadow_fill(void);
void rp_shadow_note16(u32 reg, u16 val, u16 mask);
void rp_shadow_note8(u32 reg, u8 val, u8 mask);

/* queue.c */
void rp_queue_add(struct disp_ch *ch, u32 reg, u16 val, u16 mask);
void rp_queue_discard(struct disp_ch *ch);
void rp_riu16(u32 reg, u16 val, u16 mask);
void rp_riu8(u32 reg, u8 val, u8 mask);

#endif
