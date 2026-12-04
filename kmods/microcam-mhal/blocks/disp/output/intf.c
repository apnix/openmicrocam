/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* DISP output: the output interface of a device (§7.2, register bodies §8.2) and its output path (§10.2). */
#include <linux/string.h>
#include <mhal/pads.h>
#include "output.h"

/* the route of an interface: one masked write per register, sent in address order */
struct route {
	unsigned n;
	struct { u32 reg; u16 val, mask; } w[8];
};

static void put(struct route *r, u32 reg, u16 val, u16 mask)
{
	unsigned i;

	for (i = 0; i < r->n && r->w[i].reg <= reg; i++)
		if (r->w[i].reg == reg) {
			r->w[i].val = (r->w[i].val & ~mask) | (val & mask);
			r->w[i].mask |= mask;
			return;
		}
	memmove(&r->w[i + 1], &r->w[i], (r->n - i) * sizeof(r->w[0]));
	r->w[i].reg = reg;
	r->w[i].val = val & mask;
	r->w[i].mask = mask;
	r->n++;
}

static void put_bit(struct route *r, u32 reg, u16 b, bool on)
{
	put(r, reg, on ? b : 0, b);
}

/* which device feeds a shared output: 1150:21 bit 0 DAC, 1 HDMI, 2 LCD, 3 DSI, 4 CVBS */
enum { SRC_DAC = 0x01, SRC_HDMI = 0x02, SRC_LCD = 0x04, SRC_DSI = 0x08, SRC_CVBS = 0x10 };

static void source(struct route *r, u16 src, u8 dev)
{
	put(r, DISP_REG(B_TOP0, 0x21), dev ? src : 0, src);
}

/* the external H-sync enable of the device's timing generator */
static void ext_hs(struct route *r, u8 dev, bool on)
{
	put_bit(r, DISP_REG(OP2(dev), 0x10), 0x0004, on);
}

/* the DSI clock: on for a DSI here, or for the other device's DSI unless this is an LCD */
static void dsi_clock(struct route *r, u8 dev, bool on)
{
	put_bit(r, DISP_REG(B_TOP0, 0x25), 0x0010, on || out_path[!dev] == OUT_DSI);
}

static enum out_path vga(struct route *r, u8 dev, u32 intf)
{
	source(r, intf & IF_HDMI ? SRC_DAC | SRC_HDMI : SRC_DAC, dev);
	/* the DAC's FPLL delay, its reference and the external frame reset */
	put(r, DISP_REG(B_OP2_0, 0x10), (dev ? 0xb8 : 0x50) << 8 | 0x00d0, 0xffd0);
	put_bit(r, DISP_REG(B_DAC, 0x05), 0x0010, intf == IF_VGA);	/* the DAC's own synthesizer */
	dsi_clock(r, dev, false);
	ext_hs(r, dev, false);
	return intf == IF_VGA ? OUT_VGA : OUT_HDMI_VGA;
}

static enum out_path lcd(struct route *r, u8 dev, u32 intf)
{
	bool srgb = intf == IF_SRGB;

	source(r, SRC_LCD, dev);
	if (intf & (IF_BT656 | IF_BT601 | IF_SRGB))
		put(r, DISP_REG(TOP(dev), 0x20), srgb ? 2 : 1, 0x000f);	/* HDMI to ODCLK rate */
	put(r, DISP_REG(0x1161, 0x10), (dev ? (srgb ? 0xb4 : 0xb8) : (srgb ? 0x33 : 0x60)) << 8, 0xff00);
	put_bit(r, DISP_REG(B_TOP0, 0x25), 0x0010, false);
	ext_hs(r, dev, false);
	return OUT_LCD;
}

/* the MCU panel: its mode, then the MCU held in reset and the LCD pulsed, straight to the RIU */
static enum out_path mcu(struct route *r, u8 dev, u32 intf)
{
	disp_w16_raw(DISP_REG(B_LCD, 0x08), intf == IF_MCU ? 0 : 0x0200, 0x0201);
	disp_w8_raw(DISP_REG(TOP(dev), 0x00) + 1, 0x11, 0x11);
	disp_w8_raw(DISP_REG(B_LCDMISC, 0x00), 1, 1);
	disp_w8_raw(DISP_REG(B_LCDMISC, 0x00), 0, 1);
	source(r, SRC_LCD, dev);
	ext_hs(r, dev, false);
	return OUT_LCD;
}

int disp_out_intf(struct disp_dev *d)
{
	struct route r = { 0 };
	u8 dev = d->id;
	u32 intf = d->intf;
	enum out_path p = OUT_PLAIN;
	unsigned i;

	put(&r, DISP_REG(0x1161, 0x10), 0x00c0, 0x00c0);			/* the LCD FPLL reference */
	if (intf == IF_HDMI || intf == IF_CVBS) {
		source(&r, intf == IF_HDMI ? SRC_HDMI : SRC_CVBS, dev);
		dsi_clock(&r, dev, false);
		ext_hs(&r, dev, false);
		p = intf == IF_HDMI ? OUT_HDMI : OUT_CVBS;
	} else if (intf & IF_VGA) {
		p = vga(&r, dev, intf);
		if (!mhal_padmux_active())
			disp_w16_raw(DISP_REG(0x103C, 0x77), 0x0300, 0x0300);	/* VGA H / V sync pads */
	} else if (intf == IF_DSI) {
		source(&r, SRC_DSI, dev);
		put(&r, DISP_REG(B_TOP0, 0x24), 0x6140, 0xffff);
		dsi_clock(&r, dev, true);
		ext_hs(&r, dev, true);
		p = OUT_DSI;
	} else if (intf & (IF_TTL | IF_BT656 | IF_BT601 | IF_BT1120 | IF_SRGB)) {
		p = lcd(&r, dev, intf);
	} else if (intf & IF_MCU_ANY) {
		p = mcu(&r, dev, intf);
	} else {
		ext_hs(&r, dev, false);
	}
	for (i = 0; i < r.n; i++)
		disp_w16(disp_ch(dev), r.w[i].reg, r.w[i].val, r.w[i].mask);
	out_path[dev] = p;
	out_gp_apply();
	return DISP_OK;
}
