/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP dma: the write-back DMA (bank 1158, §14), private to the part.
 */
#ifndef DISP_DMA_PRIV_H
#define DISP_DMA_PRIV_H

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/printk.h>
#include "../disp.h"

#define WB(r)		DISP_REG(0x1158, r)
#define OP2(dev, r)	DISP_REG(0x1151 + 0x10 * (dev), r)
#define TOP(dev, r)	DISP_REG(0x1150 + 0x10 * (dev), r)

enum { WB_MODE_FRAME, WB_MODE_RING };		/* attr.out_mode */
enum { WB_TAP_FRONT, WB_TAP_BACK };		/* attr.in_type */
enum { WB_TO_IMI };				/* attr.out_access; other values: DRAM */
#define INTF_HDMI	0x1
#define INTF_CVBS	0x2
#define INTF_HDMI_VGA	0x5

/* an address in 16-byte units over a 16-bit and a 12-bit register */
static inline void wb_addr(struct disp_ch *c, u32 lo_reg, u64 addr)
{
	u32 units = (u32)(addr >> 4);

	disp_w16(c, lo_reg, units & 0xffff, 0xffff);
	disp_w16(c, lo_reg + 2, (units >> 16) & 0x0fff, 0x0fff);
}

static inline void wb_bit(struct disp_ch *c, u32 reg, u16 bit, bool on)
{
	disp_w16(c, reg, on ? bit : 0, bit);
}

/* the ring-mode mirror of an HDMI source onto a CVBS destination: the frame-lock PLL follows it */
bool wb_mirror(const struct disp_dma *m);
void wb_fpll_on(struct disp_ch *c, const struct disp_dma *m);
void wb_fpll_off(struct disp_ch *c);

#endif
