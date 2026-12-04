/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP output: a device's life cycle, enable, colours (§6.1, §6.2), its internal config (§6.3) and the VGA DAC
 * trim (§12.6).
 */
#include <linux/kernel.h>
#include "output.h"

static struct disp_ch *ch_of(const struct disp_dev *d)
{
	return disp_ch(d->id);
}

/* OP2 colour pairs: {G << 8 | B} then R */
static void colour(struct disp_ch *ch, u8 dev, u8 reg, u8 r, u8 g, u8 b)
{
	disp_w16(ch, DISP_REG(OP2(dev), reg), (u16)g << 8 | b, 0xffff);
	disp_w16(ch, DISP_REG(OP2(dev), reg + 1), r, 0x00ff);
}

static void trim_factory(void);

void disp_out_dev_open(struct disp_dev *d)
{
	struct disp_ch *ch = ch_of(d);

	out_path[d->id] = OUT_NONE;
	disp_w16_now(DISP_REG(TOP(d->id), 0x07), 1, 1);		/* MACE takes the MOP output */
	disp_w16_now(DISP_REG(B_DAC, 0x00), 0, 0xffff);		/* the DAC stays down until VGA */
	disp_w16_now(DISP_REG(B_DAC, 0x1F), 0, 0xffff);
	disp_w16_now(DISP_REG(B_DAC, 0x36), 0, 0xffff);
	disp_w16(ch, DISP_REG(TOP(d->id), 0x00), 0, 0xff00);		/* out of reset */
	disp_kick(ch);
	colour(ch, d->id, 0x1B, 0x80, 0, 0x80);				/* frame */
	colour(ch, d->id, 0x21, 0x80, 0, 0x80);				/* display window */
	trim_factory();
}

int disp_out_dev_close(struct disp_dev *d)
{
	out_path[d->id] = OUT_NONE;
	disp_w16_raw(DISP_REG(TOP(d->id), 0x00), 0x0100, 0x0100);
	disp_w16_raw(DISP_REG(B_LCDMISC, 0x00), 1, 1);
	disp_w16_raw(DISP_REG(B_LCDMISC, 0x00), 0, 1);
	return DISP_OK;
}

int disp_out_enable(struct disp_dev *d, bool on)
{
	disp_w16(ch_of(d), DISP_REG(OP2(d->id), 0x22), on ? 0 : 0x8000, 0x8000);	/* forced window colour */
	return DISP_OK;
}

int disp_out_bgcolor(struct disp_dev *d, u32 bgr)
{
	colour(ch_of(d), d->id, 0x1B, bgr & 0xff, bgr >> 8 & 0xff, bgr >> 16 & 0xff);
	return DISP_OK;
}

/* ---- internal config (§6.3) ---- */
enum { CFG_PAT = 3, CFG_MOP, CFG_DISP, CFG_DAC, CFG_HDMITX, CFG_LCD, CFG_DACAFF, CFG_DACSYN, CFG_FPLL };
static u8 lock_saved[DISP_DEVS] = { 0xff, 0xff };

/* the DAC-AFF / DAC-SYN / FPLL resets hold the frame-lock flag down while any of them is asked for */
static void lock_monitor(u8 dev)
{
	const MHAL_DISP_DeviceConfig_t *c = &disp_cfg[dev];
	u16 bit = out_lock_bit(dev);

	if (c->rst_dac_aff || c->rst_dac_syn || c->rst_fpll) {
		if (lock_saved[dev] == 0xff)
			lock_saved[dev] = disp_r16(FRAMELOCK) & bit;
		disp_w16_raw(FRAMELOCK, 0, bit);
	} else if (lock_saved[dev] != 0xff) {
		disp_w16_raw(FRAMELOCK, lock_saved[dev], bit);
	}
}

static void bit_raw(u16 bank, u8 reg, u16 bit, bool on)
{
	disp_w16_raw(DISP_REG(bank, reg), on ? bit : 0, bit);
}

int disp_out_cfg(u8 dev, u32 set)
{
	const MHAL_DISP_DeviceConfig_t *c = &disp_cfg[dev];

	if (set & BIT(CFG_PAT))
		disp_w16_raw(DISP_REG(TOP(dev), 0x07), c->pattern ? 0xe : 1, 0xf);
	if (set & BIT(CFG_MOP))
		disp_mop_hold(disp_ch(dev), dev, c->rst_mop);
	if (set & BIT(CFG_DISP))
		bit_raw(TOP(dev), 0x00, 0x0100, c->rst_disp);
	if (set & BIT(CFG_DAC))
		bit_raw(B_TOP0, 0x30, 0x0001, c->rst_dac);
	if (set & BIT(CFG_HDMITX))
		bit_raw(0x1459, 0x00, 0x0002, c->rst_hdmitx);
	if (set & BIT(CFG_LCD))
		bit_raw(B_LCD, 0x00, 0x0001, c->rst_lcd);
	if (set & (BIT(CFG_DACAFF) | BIT(CFG_DACSYN) | BIT(CFG_FPLL)))
		lock_monitor(dev);
	if (set & BIT(CFG_DACAFF))
		bit_raw(B_TOP0, 0x30, 0x0002, c->rst_dac_aff);
	if (set & BIT(CFG_DACSYN))
		bit_raw(B_DAC, 0x01, 0x0001, c->rst_dac_syn);
	if (set & BIT(CFG_FPLL))
		bit_raw(B_TOP0, 0x15, 0x0080, c->rst_fpll);
	return DISP_OK;
}

/*
 * ---- the VGA DAC trim (§12.6): 7 bits per channel, bit 6 set for a value below 0 that holds -1 - value. The drive
 * tuning moves the factory trim and is kept; the VGA param moves what the drive tuning kept (0 before it). ----
 */
static u16 trim_fac[3], trim_drv[3];		/* 145B:1A, 1B, 1C: B, G, R */

/* the factory trim, read from the DAC until it holds a B or G */
static void trim_factory(void)
{
	unsigned i;

	if (trim_fac[0] || trim_fac[1])
		return;
	for (i = 0; i < 3; i++)
		trim_fac[i] = disp_r16(DISP_REG(B_DAC, 0x1A + i)) & 0x7f;
}

static u16 trim_add(u16 t, int delta)
{
	int v = (t & 0x40 ? -1 - (int)(t & 0x3f) : (int)t) + delta;

	v = clamp(v, -0x40, 0x3f);
	return v < 0 ? 0x40 | (-1 - v) : v;
}

static void trim_write(const u16 *base, int delta, u16 *kept)
{
	unsigned i;

	for (i = 0; i < 3; i++) {
		u16 t = trim_add(base[i], delta);

		if (kept)
			kept[i] = t;
		disp_w16_raw(DISP_REG(B_DAC, 0x1A + i), t, 0x7f);
	}
}

void disp_out_dac_trim(int delta)
{
	trim_write(trim_drv, delta, NULL);
}

void out_drive_tune(int delta)
{
	trim_factory();
	trim_write(trim_fac, delta, trim_drv);
}
