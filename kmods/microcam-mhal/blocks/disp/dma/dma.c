// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP dma: binding the write-back DMA between two devices, its frame-write set-up, its buffers, and device attach
 * (§14). Every setting goes through the DMA's own channel, open while the DMA exists. The DMA's clock fields are
 * immediate writes to 1137:25.
 */
#include <linux/bug.h>
#include <linux/kernel.h>
#include "dma.h"

#define CLK_GP25	DISP_REG(0x1137, 0x25)

enum { CLK_FPLL_SRC = 0, CLK_FPLL_DST = 4, CLK_WB = 8 };	/* field shifts in 1137:25 */

int disp_dma_create(u32 id)
{
	return disp_ch_open_dma(id);
}

/* a clock field of 1137:25: the source select in bits 3:2, the gate (1 = off) in bit 0 */
static u16 wb_clk(unsigned shift, bool on, u8 sel)
{
	return (u16)((sel << 2 | !on) << shift);
}

/* attr, buffer and unbind need both ends bound */
static bool wb_bound(const struct disp_dma *m)
{
	if (m->src_dev >= 0 && m->dst_dev >= 0)
		return true;
	pr_err("disp: dma: not bound\n");
	return false;
}

int disp_dma_bind(const struct disp_dma *m)
{
	struct disp_ch *c = disp_ch_of_dma(0);

	disp_w16_raw(CLK_GP25, wb_clk(CLK_FPLL_SRC, true, m->src_dev) | wb_clk(CLK_FPLL_DST, true, m->dst_dev) |
		     wb_clk(CLK_WB, true, m->src_dev), 0x0fff);
	disp_w16(c, TOP(m->src_dev, 0x02), BIT(2), 0xffff);	/* the source's write-done flag, write-1-clear */
	/* the video-path FPLL follows the source (1150:21 bit 9 on, bit 8 = device 1), with its reference and delay */
	disp_w16(c, TOP(0, 0x21), BIT(9) | (m->src_dev ? BIT(8) : 0), BIT(9) | BIT(8));
	disp_w16(c, OP2(0, 0x2B), 3, 0x0003);
	disp_w16(c, OP2(0, 0x2C), 0x10, 0x1fff);
	disp_w16(c, WB(0x01), BIT(14), BIT(14));		/* double-buffered frame write */
	return DISP_OK;
}

int disp_dma_unbind(const struct disp_dma *m)
{
	struct disp_ch *c = disp_ch_of_dma(0);

	if (!wb_bound(m))
		return DISP_CFGERR;
	disp_w16(c, WB(0x01), 0, BIT(15) | BIT(14));		/* frame write off */
	disp_w16_raw(CLK_GP25, wb_clk(CLK_FPLL_DST, false, 0) | wb_clk(CLK_WB, false, 0), 0x0ff0);
	disp_w16(c, TOP(0, 0x21), 0, BIT(9) | BIT(8));
	if (wb_mirror(m))
		wb_fpll_off(c);
	return DISP_OK;
}

/* ---- the frame-write set-up ---- */

struct wb_format { u32 pixfmt; u16 r02, r03; u8 burst; };

static const struct wb_format wb_formats[] = {
	{ 0, 0x0380, 0x0000, 0x7e },
	{ 1, 0x4300, 0xa100, 0x7e },
	{ 2, 0x4300, 0x8900, 0x7e },
	{ 3, 0x4300, 0x9e00, 0x7e },
	{ 10, 0x0020, 0x0000, 0x30 },
};
static const struct wb_format wb_format_other = { 0, 0, 0, 0x30 };

static const struct wb_format *wb_format(u32 pixfmt)
{
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(wb_formats); i++)
		if (wb_formats[i].pixfmt == pixfmt)
			return &wb_formats[i];
	return &wb_format_other;
}

/* a scaling step in 1/4096 of the input with its enable (bit 15); 0 when the sizes match */
static u16 wb_step(u16 in, u16 out)
{
	if (in == out)
		return 0;
	return BIT(15) | (in ? (u16)(((u32)out * 4096 / in + 1) & 0x1fff) : 1);
}

int disp_dma_attr(const struct disp_dma *m)
{
	const MHAL_DISP_DmaAttrConfig_t *a = &m->attr;
	const struct wb_format *f = wb_format(a->out_pixfmt);
	struct disp_ch *c = disp_ch_of_dma(0);
	bool ring = a->out_mode != WB_MODE_FRAME, back = a->in_type == WB_TAP_BACK;
	u16 luma = f->burst << 8 | f->burst;
	u16 frame[8] = { 0 };	/* 1158:78..7F, the CVBS reader's frame: H0, H0 buffer, V0, …, V1 buffer */
	unsigned i;

	if (!wb_bound(m))
		return DISP_CFGERR;
	if (a->out_mode == WB_MODE_RING) {
		frame[0] = frame[4] = frame[7] = a->out_w / 16;
		frame[2] = a->out_h;
		/* the 4:2:0 formats (11, 13) take half the lines in the second field */
		frame[6] = a->out_pixfmt == 11 || a->out_pixfmt == 13 ? a->out_h / 2 : a->out_h;
	}

	/* the devices: the tap the DMA reads, and the destination's frame reset following the ring (not on CVBS) */
	disp_w16(c, TOP(0, 0x21), (u16)((back + 2 * m->src_dev) << 6), 0x00c0);
	if (disp_devs[m->dst_dev].intf != INTF_CVBS)
		disp_w16(c, OP2(m->dst_dev, 0x10), ring, BIT(0));

	/* the write-back bank in register order: format, output size, request lengths (chroma at 0x22), the ring,
	 * the colour conversion, the scaler, the CVBS reader's routing and its frame */
	disp_w16(c, WB(0x02), f->r02, 0x43f8);
	disp_w16(c, WB(0x03), f->r03, 0xffff);
	disp_w16(c, WB(0x04), a->out_w, 0xffff);
	disp_w16(c, WB(0x05), a->out_h, 0xffff);
	disp_w16(c, WB(0x21), luma, 0xffff);
	disp_w16(c, WB(0x22), 0x1818, 0xffff);
	disp_w16(c, WB(0x23), luma, 0xffff);
	disp_w16(c, WB(0x24), f->burst, 0x00ff);
	disp_w16(c, WB(0x37), 0, 0x0700);
	disp_w16(c, WB(0x42), ring ? 2 : 0, 0x0003);
	disp_w16(c, WB(0x5F), back, BIT(0));			/* RGB → YUV on the back tap */
	disp_w16(c, WB(0x60), wb_step(a->in_w, a->out_w), 0x9fff);
	disp_w16(c, WB(0x61), wb_step(a->in_h, a->out_h), 0x9fff);
	disp_w16(c, WB(0x62), a->in_w, 0xffff);
	disp_w16(c, WB(0x63), a->in_h, 0xffff);
	disp_w16(c, WB(0x64), a->out_w, 0xffff);
	disp_w16(c, WB(0x65), a->out_h, 0xffff);
	/* the ring on and its offsets (bits 0, 3), the destination device (bit 1), the target IMI (bit 2) */
	disp_w16(c, WB(0x6F), (ring ? BIT(3) | BIT(0) : 0) | (a->out_access == WB_TO_IMI ? BIT(2) : 0) |
		 (m->dst_dev ? BIT(1) : 0), 0x000f);
	for (i = 0; i < 8; i++)
		disp_w16(c, WB(0x78 + i), frame[i], 0xffff);

	if (wb_mirror(m))
		wb_fpll_on(c, m);
	return DISP_OK;
}

/* ---- buffers ---- */

int disp_dma_buffer(const struct disp_dma *m)
{
	const MHAL_DISP_DmaBufferAttrConfig_t *b = &m->buf;
	struct disp_ch *c = disp_ch_of_dma(0);
	bool ring = m->attr.out_mode == WB_MODE_RING;
	u16 slot = m->attr.out_mode != WB_MODE_FRAME ? b->frame_idx & 3 : 0;	/* four address slots */
	u32 start[2] = { 0 }, end[2] = { 0 }, last[2] = { 0 };	/* the ring per plane, in 16-byte units */
	unsigned p;

	if (!wb_bound(m))
		return DISP_CFGERR;
	if (disp_dbgmg & BIT(1))
		printk(KERN_DEBUG "disp dma buffer: %s, planes %llx / %llx / %llx by %u / %u / %u, ring of %u lines from %u, "
		       "slot %u\n", b->enable ? "on" : "off", b->phy[0], b->phy[1], b->phy[2], b->stride[0], b->stride[1],
		       b->stride[2], b->ring_height, b->ring_start, b->frame_idx);
	if (ring) {			/* the chroma plane holds half the lines; a ring of none ends at the top */
		for (p = 0; p < 2; p++) {
			start[p] = b->stride[p] * b->ring_start >> 4;
			end[p] = b->stride[p] * (p ? b->ring_height >> 1 : b->ring_height) >> 4;
			last[p] = end[p] - 1;
		}
	}

	for (p = 0; p < 3; p++) {	/* each plane in frame slot 0 and in the ring's own */
		wb_addr(c, WB(0x08 + 8 * p), b->phy[p]);
		if (slot)
			wb_addr(c, WB(0x08 + 8 * p + 2 * slot), b->phy[p]);
	}
	disp_w16(c, WB(0x30), b->stride[0], 0xffff);
	disp_w16(c, WB(0x31), b->stride[1], 0xffff);
	wb_bit(c, WB(0x32), BIT(0), true);
	for (p = 0; p < 2; p++) {	/* the ring's first and last unit, luma at 0x43, chroma at 0x47 */
		wb_addr(c, WB(0x43 + 4 * p), (u64)start[p] << 4);
		wb_addr(c, WB(0x45 + 4 * p), (u64)last[p] << 4);
	}
	/* the CVBS reader's view of the same buffer: its planes and their ring ends */
	wb_addr(c, WB(0x70), b->phy[0]);
	wb_addr(c, WB(0x72), b->phy[1]);
	wb_addr(c, WB(0x74), (u64)end[0] << 4);
	wb_addr(c, WB(0x76), (u64)end[1] << 4);
	wb_bit(c, WB(0x01), BIT(15), b->enable);		/* the frame write, last */
	return DISP_OK;
}

int disp_dma_destroy(void)
{
	disp_w16_raw(CLK_GP25, wb_clk(CLK_WB, false, 0), 0x0f00);
	disp_ch_close_dma(0);
	return DISP_OK;
}

/* DeviceAttach is accepted and does nothing; DeviceDetach is refused */
int disp_dma_attach(u8 src_dev, u8 dst_dev, bool on)
{
	return on ? DISP_OK : DISP_NOTSUP;
}
