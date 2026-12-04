/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP output: a device's output timing (§7.3): the timing generator, the analog settings (tables.c, §7.4), the DAC FPLL
 * lock and the resets around them.
 */
#include <linux/kernel.h>
#include <microcam_linux.h>
#include "output.h"


#define T_PAL		0x00
#define T_NTSC		0x01

int out_timing_check(u32 intf, u32 id)
{
	if ((intf & (IF_HDMI | IF_VGA)) && !out_analog_has(id))
		return DISP_NOTSUP;
	if (intf == IF_CVBS && id != T_PAL && id != T_NTSC)
		return DISP_NOTSUP;
	return DISP_OK;
}

/* the DAC FPLL lock threshold by timing */
static u8 fpll_threshold(u32 id)
{
	switch (id) {
	case 0x0d: case 0x0e: return 8;
	case 0x07: case 0x08: case 0x11: case 0x20: case 0x21: return 3;
	case 0x12: case 0x13: case 0x14: case 0x15: return 2;
	default: return 1;
	}
}

static void w13(struct disp_ch *ch, u16 bank, u8 reg, u16 v)
{
	disp_w16(ch, DISP_REG(bank, reg), v, 0x1fff);
}

/* the timing generator, in the order of its OP2 registers 11..1A, 1D..20 */
struct tgen { u16 htt, vtt, hs_st, hs_end, vs_st, vs_end, hfde_st, hfde_end, vfde_st, vfde_end, hde_st, hde_end,
	      vde_st, vde_end; };

static void tgen_write(struct disp_ch *ch, u8 dev, const struct tgen *g)
{
	u16 b = OP2(dev);

	w13(ch, b, 0x11, g->htt);	w13(ch, b, 0x12, g->vtt);
	w13(ch, b, 0x13, g->hs_st);	w13(ch, b, 0x14, g->hs_end);
	w13(ch, b, 0x15, g->vs_st);	w13(ch, b, 0x16, g->vs_end);
	w13(ch, b, 0x17, g->hfde_st);	w13(ch, b, 0x18, g->hfde_end);
	w13(ch, b, 0x19, g->vfde_st);	w13(ch, b, 0x1A, g->vfde_end);
	w13(ch, b, 0x1D, g->hde_st);	w13(ch, b, 0x1E, g->hde_end);
	w13(ch, b, 0x1F, g->vde_st);	w13(ch, b, 0x20, g->vde_end);
}

/* pk_sram on device 1: its DE window (not FDE) starts 2 pixels / lines earlier, the ends with it */
static void tgen_from(const struct disp_timing *t, bool dsi, bool de_early, struct tgen *g)
{
	g->vs_st = (t->vst ? t->vst : t->vtot) - t->vsw - t->vbp;
	g->vs_end = g->vs_st + t->vsw - 1;
	g->vfde_st = g->vde_st = t->vst + dsi;
	g->vfde_end = g->vde_end = g->vde_st + t->vact - 1;
	g->vtt = t->vtot - 1;
	g->hs_st = (t->hst ? t->hst : t->htot) - t->hsw - t->hbp;
	g->hs_end = g->hs_st + t->hsw - 1;
	g->hfde_st = g->hde_st = dsi && t->hst > 58 ? t->hst - 58 : t->hst;
	g->hfde_end = g->hde_end = g->hde_st + t->hact - 1;
	g->htt = t->htot - 1;
	if (de_early) {
		g->vde_st -= 2;
		g->vde_end -= 2;
		g->hde_st -= 2;
		g->hde_end -= 2;
	}
}

static const struct tgen cvbs_tgen[2] = {
	[T_PAL] = { .htt = 0x35f, .vtt = 0x270, .hs_st = 0, .hs_end = 0x8f, .vs_st = 0, .vs_end = 0x30,
		    .hfde_st = 0x80, .hfde_end = 0x355, .vfde_st = 0x31, .vfde_end = 0x270, .hde_st = 0x83,
		    .hde_end = 0x352, .vde_st = 0x31, .vde_end = 0x270 },
	[T_NTSC] = { .htt = 0x359, .vtt = 0x20c, .hs_st = 0, .hs_end = 0x3d, .vs_st = 0, .vs_end = 0x2c,
		     .hfde_st = 0x7a, .hfde_end = 0x349, .vfde_st = 0x2d, .vfde_end = 0x20c, .hde_st = 0x7a,
		     .hde_end = 0x349, .vde_st = 0x2d, .vde_end = 0x20c },
};

/* the DAC's copy of the timing generator, in OP2 of device 0: its DE window is the frame's, also with pk_sram */
static void tgen_dac(struct disp_ch *ch, const struct tgen *g)
{
	w13(ch, B_OP2_0, 0x23, g->hs_st);	w13(ch, B_OP2_0, 0x24, g->hs_end);
	w13(ch, B_OP2_0, 0x27, g->hfde_st);	w13(ch, B_OP2_0, 0x28, g->hfde_end);
	w13(ch, B_OP2_0, 0x29, g->vfde_st);	w13(ch, B_OP2_0, 0x2A, g->vfde_end);
}

static void sw_reset(struct disp_ch *ch, u8 dev, bool on)
{
	disp_w16(ch, DISP_REG(TOP(dev), 0x00), on ? 0x0100 : 0, 0xff00);
}

static void cvbs_reset(struct disp_ch *ch, bool on)
{
	if (!on)
		disp_mark_delay(ch, 20);
	disp_w16(ch, DISP_REG(B_TVENC, 0x40), on, 0x0001);
}

static void dsi_aff_reset(struct disp_ch *ch, u8 dev, bool on)
{
	disp_w16(ch, DISP_REG(TOP(dev), 0x24), on ? 0x1000 : 0, 0x1000);
}

static void dac_pll_down(struct disp_ch *ch, bool on)
{
	disp_w16(ch, DISP_REG(B_DAC, 0x36), on, 0x0fff);
	disp_mark_delay(ch, 20);
}

static void fpll(struct disp_ch *ch, u16 bits, bool on)
{
	disp_w16(ch, DISP_REG(B_TOP0, 0x15), on ? bits : 0, bits);	/* bit 0 enable, bit 7 reset */
}

/* §7.3 step 5 for HDMI with VGA: restart the DAC FPLL and wait for its lock */
static void fpll_relock(struct disp_ch *ch, u8 dev)
{
	sw_reset(ch, dev, false);
	fpll(ch, 0x0080, true);
	disp_w16(ch, DISP_REG(B_DAC, 0x01), 0x0003, 0x0003);
	disp_frames(ch, 5);
	disp_w16(ch, DISP_REG(B_DAC, 0x01), 0, 0x0003);
	fpll(ch, 0x0080, false);
	fpll(ch, 0x0001, true);
	disp_mark_delay(ch, 200);
	disp_mark_poll(ch, DISP_REG(B_TOP0, 0x17), 0x8000, 0x8000, 2000000000, true);
}

/* CVBS: the encoder's own generator and tables, written while the device and the encoder are held in reset */
static void cvbs_timing(struct disp_ch *ch, u8 dev, u32 id)
{
	sw_reset(ch, dev, true);
	cvbs_reset(ch, false);
	tgen_write(ch, dev, &cvbs_tgen[id]);
	out_cvbs(ch, id == T_NTSC);
	sw_reset(ch, dev, false);
	cvbs_reset(ch, true);
}

static void dsi_timing(struct disp_ch *ch, u8 dev, const struct disp_timing *t, bool de_early)
{
	struct tgen g;

	sw_reset(ch, dev, true);
	dsi_aff_reset(ch, dev, true);
	tgen_from(t, true, de_early, &g);
	tgen_write(ch, dev, &g);
	dsi_aff_reset(ch, dev, false);
	sw_reset(ch, dev, false);
}

/* HDMI and VGA: the timing's analog settings, then the DAC FPLL brought up (§7.3, §7.4) */
static void analog(struct disp_ch *ch, u32 intf, u32 id)
{
	disp_w16(ch, DISP_REG(B_TOP0, 0x1B), fpll_threshold(id) << 8 | 0x00ff, 0xffff);	/* FPLL threshold, gain */
	out_synth(ch, DISP_REG(B_TOP0, 0x10), id);
	if (intf == IF_VGA)
		out_synth(ch, DISP_REG(B_DAC, 0x0E), id);
	if (intf & IF_HDMI)
		out_hdmi_tx(ch, id);
	if (intf & IF_VGA) {
		out_vga_dac(ch, id);
		dac_pll_down(ch, false);
	}
}

int disp_out_timing(struct disp_dev *d, bool pk_sram)
{
	struct disp_ch *ch = disp_ch(d->id);
	const struct disp_timing *t = &d->t;
	u8 dev = d->id;
	u32 intf = d->intf;
	bool hdmi_vga = intf == IF_HDMI_VGA, has_vga = intf & IF_VGA;
	struct tgen g;

	disp_w16(ch, FRAMELOCK, 0, out_lock_bit(dev));
	if (intf == IF_CVBS) {
		cvbs_timing(ch, dev, t->id);
		return DISP_OK;
	}
	if (intf == IF_DSI) {
		dsi_timing(ch, dev, t, pk_sram && dev == 1);
		return DISP_OK;
	}
	if (hdmi_vga) {
		fpll(ch, 0x0001, false);
		sw_reset(ch, dev, true);
		dac_pll_down(ch, true);
	}
	tgen_from(t, false, pk_sram && dev == 1, &g);
	tgen_write(ch, dev, &g);
	if (has_vga)
		tgen_dac(ch, &g);
	if (intf & (IF_HDMI | IF_VGA))
		analog(ch, intf, t->id);
	if (intf == IF_TTL) {
		u16 b = dev ? B_TOP0 : B_LCDMISC;					/* LCD AFF reset pulse */

		disp_w16(ch, DISP_REG(b, 0x30), 0x0002, 0x0002);
		disp_mark_delay(ch, 10);
		disp_w16(ch, DISP_REG(b, 0x30), 0, 0x0002);
	}
	if (has_vga && dev == 1 && mc_chip_revision() == 1)
		sw_reset(ch, 0, false);
	if (hdmi_vga)
		fpll_relock(ch, dev);
	else if (intf == IF_VGA)
		disp_mark_delay(ch, 200);
	if (has_vga) {
		disp_w16(ch, DISP_REG(B_TOP0, 0x30), 0x000e, 0x000e);			/* DAC AFF reset pulse */
		disp_frames(ch, 2);
		disp_w16(ch, DISP_REG(B_TOP0, 0x30), 0, 0x000e);
	}
	if (hdmi_vga) {
		disp_w16(ch, DISP_REG(B_TOP0, 0x17), 0x4000, 0xffff);			/* clear the unlock flag */
		disp_w16(ch, FRAMELOCK, out_lock_bit(dev), out_lock_bit(dev));		/* arms the monitor */
	}
	return DISP_OK;
}
