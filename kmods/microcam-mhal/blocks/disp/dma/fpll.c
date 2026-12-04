// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP dma: the frame-lock PLL that keeps a CVBS destination in step with an HDMI source while the DMA mirrors it in
 * ring mode (§14): the loop's gain, threshold and limit, the HDMI synthesizer value for the source's timing and the TV
 * encoder's fixed one, then the loop started and the wait for its lock; at unbind the loop is stopped and the TV encoder
 * given back.
 */
#include "dma.h"

#define TVENC_SYNTH_SEL	DISP_REG(0x1037, 0x4C)

/* the HDMI synthesizer per HAL timing id (0 = no mirror for that timing) */
static u32 wb_hdmi_synth(u32 timing)
{
	switch (timing) {
	case 0x07: case 0x0b:	return 0x2e8ba2;	/* 720P50, 1080P50 */
	case 0x08: case 0x0c:	return 0x2e978d;	/* 720P60, 1080P60 */
	case 0x0d: case 0x0e:	return 0x400000;	/* 576P50, 480P60 */
	case 0x11:		return 0x3539ce;	/* 1024x768 */
	case 0x12:		return 0x200ae3;	/* 1280x1024 */
	case 0x13:		return 0x2851cd;	/* 1366x768 */
	case 0x14:		return 0x206c16;	/* 1440x900 */
	case 0x15:		return 0x294cb5;	/* 1280x800 */
	case 0x16:		return 0x17a2e8;	/* 1680x1050 */
	case 0x18:		return 0x2ab596;	/* 1600x1200 */
	}
	return 0;
}

bool wb_mirror(const struct disp_dma *m)
{
	return m->attr.out_mode == WB_MODE_RING && disp_devs[m->dst_dev].intf == INTF_CVBS &&
	       (disp_devs[m->src_dev].intf & INTF_HDMI);
}

/* a 24-bit synthesizer value over a device top's 10 and 11 */
static void synth24(struct disp_ch *c, u8 dev, u32 v)
{
	disp_w16(c, TOP(dev, 0x10), v & 0xffff, 0xffff);
	disp_w16(c, TOP(dev, 0x11), (v >> 16) & 0xff, 0x00ff);
}

void wb_fpll_on(struct disp_ch *c, const struct disp_dma *m)
{
	const struct disp_dev *src = &disp_devs[m->src_dev];
	u32 hdmi = wb_hdmi_synth(src->t.id);

	if (!hdmi)
		return;
	/* the loop, stopped: gain 0x88 and threshold 0x90, the absolute limit 0x10000 */
	disp_w16(c, TOP(1, 0x1B), 0x9088, 0xffff);
	disp_w16(c, TOP(1, 0x1C), 0x0000, 0xffff);
	disp_w16(c, TOP(1, 0x1D), 0x0001, 0xffff);
	/* the two synthesizers, and the TV encoder's PLL taking its own */
	synth24(c, 0, hdmi);
	synth24(c, 1, 0x400000);
	disp_w16(c, TVENC_SYNTH_SEL, 1, 0x0001);
	/* out of reset, then the loop on; its lock, a frame, then the destination top's flags cleared */
	disp_w16(c, TOP(1, 0x15), 0, BIT(7));
	disp_w16(c, TOP(1, 0x15), 0x3, 0x0003);
	disp_mark_poll(c, TOP(1, 0x17), 0x8000, 0x8000, 2000000000u, true);
	disp_mark_frame(c);
	disp_w16(c, TOP(1, 0x40), 0xffff, 0xffff);
	if (src->intf == INTF_HDMI_VGA) {		/* DAC-AFF reset pulse */
		wb_bit(c, TOP(0, 0x30), BIT(0), true);
		disp_mark_delay(c, 10);
		wb_bit(c, TOP(0, 0x30), BIT(0), false);
	}
}

void wb_fpll_off(struct disp_ch *c)
{
	disp_w16(c, TOP(1, 0x15), BIT(7), BIT(7) | 0x0003);	/* the loop off and in reset */
	disp_w16(c, TVENC_SYNTH_SEL, 0, 0x0001);
	synth24(c, 1, 0);
}
