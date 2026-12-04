/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Interrupt-callback registry shared by capture blocks (ISP, VIF, ISPSCL, SNR).
 */
#ifndef MHAL_ISRCB_H
#define MHAL_ISRCB_H

#include <linux/types.h>

#define MHAL_ISRCB_MAX_ID	60U
#define MHAL_ISRCB_SLOTS	8U

typedef void (*mhal_isrcb_fn)(void *ctx);

/* Capture interrupt event IDs (mhal-core.md §3.4). */
enum mhal_irq_event {
	MHAL_IRQ_WDMA0_DONE		= 0x00, /* 0x00..0x03: VIF WDMA pipe 0..3 port 0 */
	MHAL_IRQ_ISP_WDMA0_HIT_LINE	= 0x04, /* 0x04..0x07: ISP WDMA 0..3 line-hit */
	MHAL_IRQ_VIF_CH0_FRAME_START	= 0x08, /* 0x08..0x17: VIF ch 0..15 frame start */
	MHAL_IRQ_VIF_CH0_FRAME_END	= 0x18, /* 0x18..0x27: VIF ch 0..15 frame end */
	MHAL_IRQ_WDMA4_DONE		= 0x28, /* 0x28..0x2b: VIF WDMA pipe 4..7 port 0 */
	MHAL_IRQ_WDMA0_P1_DONE		= 0x2c, /* 0x2c..0x33: VIF WDMA pipe 0..7 port 1 */
	MHAL_IRQ_ISP_WDMA4_HIT_LINE	= 0x34, /* 0x34..0x37: ISP WDMA 4..7 line-hit */
	MHAL_IRQ_ISP_PIPE0_FIFO_FULL	= 0x38, /* 0x38..0x3b: ISP pipe 0..3 FIFO full */
};

/* Internal mhal ABI entry points. */
int ISRCB_EarlyInit(void);
void *ISRCB_RegisterCallback(u32 id, mhal_isrcb_fn fn, void *ctx);
void ISRCB_UnRegisterCallback(void *handle);
void ISRCB_Proc(u32 id);

static inline int mhal_irq_cb_reset(void)
{
	return ISRCB_EarlyInit();
}

static inline void *mhal_irq_cb_register(u32 id, mhal_isrcb_fn fn, void *ctx)
{
	return ISRCB_RegisterCallback(id, fn, ctx);
}

static inline void mhal_irq_cb_unregister(void *handle)
{
	ISRCB_UnRegisterCallback(handle);
}

static inline void mhal_irq_cb_dispatch(u32 id)
{
	ISRCB_Proc(id);
}

#endif /* MHAL_ISRCB_H */
