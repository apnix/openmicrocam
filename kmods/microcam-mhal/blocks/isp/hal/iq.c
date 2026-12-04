/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The IQ sub-blocks as hal sees them [R isp-1-hal.md §10]: their enables, the bypass that
 * turns them all off, the white-balance gains, the digital gain and the fixed defaults loaded
 * at init. A register r of the specification is element 2 * r of its bank.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include "hal.h"

#define RW(hal, slot, reg, value, mask) isp_hal_write_mask((hal)->bank[slot], 2 * (reg), value, mask)

/* An enable bit [0] of one block: its slot and register. */
struct iq_bit {
	u8 slot, reg;
};

/* ids with one enable bit; ids 0-3 and 6 write two; the others are not on this chip. */
static const struct iq_bit iq_enable_bit[] = {
	[4] = { ISP_SLOT_1319, 0x00 },	/* LSC */
	[7] = { ISP_SLOT_1316, 0x00 },	/* DPC */
	[8] = { ISP_SLOT_1317, 0x20 },	/* ANTICT / SpikeNR */
	[0x11] = { ISP_SLOT_1338, 0x00 },	/* CCM */
	[0x12] = { ISP_SLOT_1339, 0x10 },	/* R2Y */
	[0x16] = { ISP_SLOT_131D, 0x40 },	/* ALSC */
};
/* ids the hardware has no block for: accepted, nothing written. */
#define IQ_ABSENT (BIT(5) | BIT(9) | BIT(10) | BIT(11) | BIT(12) | BIT(13) | BIT(0x10) | BIT(0x15))

int isp_hal_enable_iq_block(struct isp_hal *hal, u32 id, u32 on)
{
	switch (id) {
	case 0:		/* OBC, both paths */
		RW(hal, ISP_SLOT_1312, 0x00, on, BIT(0));
		RW(hal, ISP_SLOT_1313, 0x00, on, BIT(0));
		return 0;
	case 1:
	case 2:
	case 3:		/* which path: 2 selects 1312's, 1 and 3 select 1313's */
		RW(hal, ISP_SLOT_1312, 0x20, id == 2 ? on : 0, BIT(0));
		RW(hal, ISP_SLOT_1313, 0x20, id == 2 ? 0 : on, BIT(0));
		return 0;
	case 6:		/* the statistics block, two enables */
		RW(hal, ISP_SLOT_131B, 0x00, on, BIT(0));
		RW(hal, ISP_SLOT_131B, 0x00, on, BIT(4));
		return 0;
	}
	if (id < 32 && (IQ_ABSENT & BIT(id)))
		return 0;
	if (id >= ARRAY_SIZE(iq_enable_bit) || !iq_enable_bit[id].slot)
		return -1;
	RW(hal, iq_enable_bit[id].slot, iq_enable_bit[id].reg, on, BIT(0));
	return 0;
}

/* Every IQ enable, cleared in this order. */
static const struct { u8 slot, reg; u16 mask; } iq_bypass[] = {
	{ ISP_SLOT_1311, 0x00, BIT(0) },	{ ISP_SLOT_1326, 0x00, BIT(0) },
	{ ISP_SLOT_1328, 0x20, GENMASK(6, 0) },	{ ISP_SLOT_1328, 0x20, GENMASK(14, 8) },
	{ ISP_SLOT_1312, 0x50, BIT(0) },	{ ISP_SLOT_1312, 0x00, BIT(0) },
	{ ISP_SLOT_1313, 0x00, BIT(0) },	{ ISP_SLOT_1319, 0x00, BIT(0) },
	{ ISP_SLOT_131D, 0x40, BIT(0) },	{ ISP_SLOT_1316, 0x00, BIT(0) },
	{ ISP_SLOT_1317, 0x00, BIT(0) },	{ ISP_SLOT_1322, 0x00, BIT(0) },
	{ ISP_SLOT_1317, 0x20, BIT(0) },	{ ISP_SLOT_1316, 0x6a, BIT(0) },
	{ ISP_SLOT_1325, 0x00, BIT(4) },	{ ISP_SLOT_1338, 0x00, BIT(0) },
	{ ISP_SLOT_1338, 0x20, BIT(0) },	{ ISP_SLOT_1339, 0x00, BIT(0) },
	{ ISP_SLOT_133D, 0x00, BIT(0) },	{ ISP_SLOT_133A, 0x72, BIT(0) },
	{ ISP_SLOT_133A, 0x00, BIT(0) },	{ ISP_SLOT_133A, 0x01, BIT(0) },
	{ ISP_SLOT_1327, 0x00, BIT(0) },	{ ISP_SLOT_1330, 0x12, GENMASK(8, 0) },
	{ ISP_SLOT_1330, 0x13, GENMASK(8, 0) },	{ ISP_SLOT_1330, 0x00, BIT(1) },
	{ ISP_SLOT_1330, 0x00, BIT(3) },	{ ISP_SLOT_1330, 0x00, BIT(6) },
	{ ISP_SLOT_1330, 0x00, BIT(2) },	{ ISP_SLOT_133D, 0x1b, GENMASK(7, 0) },
	{ ISP_SLOT_133D, 0x1d, BIT(0) },	{ ISP_SLOT_133E, 0x20, BIT(0) },
	{ ISP_SLOT_133E, 0x20, GENMASK(3, 2) },	{ ISP_SLOT_133E, 0x00, BIT(0) },
	{ ISP_SLOT_133E, 0x40, BIT(0) },	{ ISP_SLOT_133E, 0x60, BIT(0) },
	{ ISP_SLOT_133E, 0x68, BIT(0) },	{ ISP_SLOT_1333, 0x60, BIT(1) },
};

int isp_hal_bypass_iq(struct isp_hal *hal)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(iq_bypass); i++)
		RW(hal, iq_bypass[i].slot, iq_bypass[i].reg, 0, iq_bypass[i].mask);
	return 0;
}

void DrvIsp_ApplyIspBypassMode(void *isp)
{
	isp_hal_bypass_iq(((struct isp_drv *)isp)->hal);
}
EXPORT_SYMBOL(DrvIsp_ApplyIspBypassMode);

/*
 * White balance. 1312 has two sets of gains, at 1312.30 and 1312.40: the set the selector
 * names takes the values. In unity mode it gets 1.0 (0x400) and the purple-fringe copy in 1327
 * too, and the real gains go to the HDR block instead.
 */
#define WB_UNITY	0x400

/* The channels' gain registers from a set's base, in the order of cfg->ch[]. */
static const u8 wb_gain_reg[4] = { 0x01, 0x04, 0x0a, 0x07 };
/* The order of the channels in the 1327 and 131E copies. */
static const u8 wb_copy_ch[4] = { 0, 1, 3, 2 };

static u32 clamp_to(s32 value, s32 top)
{
	return value > top ? top : value;
}

int isp_hal_set_white_balance(struct isp_hal *hal, const struct isp_wbg_cfg *cfg)
{
	u8 base = cfg->select ? 0x30 : 0x40;
	u32 i, ch;

	RW(hal, ISP_SLOT_1312, 0x30, cfg->select, BIT(0));
	RW(hal, ISP_SLOT_1312, 0x40, !cfg->select, BIT(0));
	RW(hal, ISP_SLOT_1312, base, cfg->mode, BIT(1));
	for (ch = 0; ch < 4; ch++) {
		RW(hal, ISP_SLOT_1312, base + wb_gain_reg[ch],
		   cfg->unity ? WB_UNITY : clamp_to(cfg->ch[ch].gain, 0x1fff), GENMASK(12, 0));
		RW(hal, ISP_SLOT_1312, base + wb_gain_reg[ch] + 1,
		   cfg->unity ? 0 : clamp_to(cfg->ch[ch].offset, 0x7ff), 0xffff);
	}

	/* 1327.08-.0B: the gains; .0C-.0F: 2^22 / gain. */
	for (i = 0; i < 4; i++)
		RW(hal, ISP_SLOT_1327, 0x08 + i,
		   cfg->unity ? WB_UNITY : clamp_to(cfg->ch[wb_copy_ch[i]].gain, 0x1fff),
		   GENMASK(12, 0));
	for (i = 0; i < 4; i++)
		RW(hal, ISP_SLOT_1327, 0x0c + i,
		   cfg->unity ? 0x1000 : clamp_to(0x400000 / cfg->ch[wb_copy_ch[i]].gain, 0x1fff),
		   GENMASK(12, 0));
	if (!cfg->unity)
		return 0;

	/* 131E.66-.69 and .6F-.72: the gains for the HDR fusion. */
	for (i = 0; i < 8; i++)
		RW(hal, ISP_SLOT_131E, (i < 4 ? 0x66 : 0x6b) + i,
		   clamp_to(cfg->ch[wb_copy_ch[i % 4]].gain, 0x3fff), GENMASK(13, 0));
	return 0;
}

/*
 * The frame's white balance and digital gains. "on" reaches no register: the gain's enable
 * is gain != 0 [R isp-1-hal.md §10.2].
 */
u32 DrvIsp_ApplyDGain(void *isp, u16 *wbg, int on, u32 gain, u32 gain_p1, u32 gain_post)
{
	struct isp_hal *hal = ((struct isp_drv *)isp)->hal;

	isp_hal_set_white_balance(hal, (const struct isp_wbg_cfg *)wbg);
	isp_stats_hw_set_ae_digital_gain(hal, on != 0, on, gain != 0, gain);
	isp_stats_hw_set_ae_digital_gain_p1(hal, 1, gain_p1);
	isp_stats_hw_set_ae_post_gain(hal, 1, gain_post);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ApplyDGain);

/*
 * The coefficients ALSC interpolates its gain grid with [R values, isp-1-hal.md §10.3]: per
 * phase four signed bytes, tap 0 in the low byte, the taps adding up to 256.
 */
static const u32 alsc_kernel[130] = {
	0xfd369736, 0xfd369736, 0xfd379735, 0xfd379735, 0xfd389734, 0xfd389734, 0xfd399733, 0xfd399733,
	0xfd3a9732, 0xfd3a9732, 0xfd3b9731, 0xfd3b9731, 0xfd3c9730, 0xfc3d9730, 0xfc3e972f, 0xfc3e972f,
	0xfc3f972e, 0xfc3f972e, 0xfd3f972d, 0xfd3f972d, 0xfd3f972d, 0xfd40972c, 0xfd40972c, 0xfd42962b,
	0xfd42962b, 0xfd43962a, 0xfd43962a, 0xfd449629, 0xfd449629, 0xfd459628, 0xfd459628, 0xfd459628,
	0xfd469627, 0xfd479527, 0xfd489526, 0xfd489526, 0xfd499525, 0xfd499525, 0xfd499525, 0xfd4a9524,
	0xfd4b9424, 0xfd4c9423, 0xfd4c9423, 0xfd4d9422, 0xfd4d9422, 0xfd4d9422, 0xfd4f9321, 0xfd4f9321,
	0xfd509320, 0xfd509320, 0xfd509320, 0xfd51931f, 0xfd52921f, 0xfe52921e, 0xfe52921e, 0xfe52921e,
	0xfe53921d, 0xfe54911d, 0xfe55911c, 0xfe55911c, 0xfe55911c, 0xfe57901b, 0xfe57901b, 0xfe57901b,
	0xfe58901a, 0xfe598f1a, 0xfe5a8f19, 0xfe5a8f19, 0xfe5a8f19, 0xff5b8e18, 0xff5b8e18, 0xff5b8e18,
	0xff5c8e17, 0xff5d8d17, 0xff5d8d17, 0xff5e8d16, 0xff5f8c16, 0xff5f8c16, 0x005f8c15, 0x00608b15,
	0x00608b15, 0x00618b14, 0x00618b14, 0x00628a14, 0x00638a13, 0x00638a13, 0x00648913, 0x01648912,
	0x01648912, 0x01658812, 0x01668811, 0x01668811, 0x01678711, 0x01688710, 0x01688710, 0x02688610,
	0x02688610, 0x026a850f, 0x026a850f, 0x026a850f, 0x026c840e, 0x026c840e, 0x026c840e, 0x026d830e,
	0x036d830d, 0x036e820d, 0x036e820d, 0x036f820c, 0x046f810c, 0x046f810c, 0x0470800c, 0x0471800b,
	0x0471800b, 0x04727f0b, 0x04727f0b, 0x06727e0a, 0x05737e0a, 0x05747d0a, 0x05747d0a, 0x06747d09,
	0x06757c09, 0x06757c09, 0x06767b09, 0x07767b08, 0x07777a08, 0x07777a08, 0x07777a08, 0x07787908,
	0x07787908, 0x00000000,
};

/* RGB to YUV: on, its stage enables, the BT.601 matrix (13-bit, 1/1024) and the output mode. */
static const struct { u8 reg; u16 mask, value; } r2y_default[] = {
	{ 0x10, BIT(0), 1 },
	{ 0x11, BIT(0), 0 }, { 0x11, BIT(4), 0 }, { 0x11, BIT(8), 0 },
	{ 0x12, BIT(0), 0 }, { 0x12, BIT(4), 0 }, { 0x12, BIT(8), 0 },
	{ 0x13, BIT(0), 1 }, { 0x13, BIT(4), 1 },
	{ 0x14, BIT(0), 0 }, { 0x14, BIT(4), 0 }, { 0x14, BIT(8), 0 },
	{ 0x15, 0x1fff, 0x0200 }, { 0x16, 0x1fff, 0x1e53 }, { 0x17, 0x1fff, 0x1fad },
	{ 0x18, 0x1fff, 0x0132 }, { 0x19, 0x1fff, 0x0259 }, { 0x1a, 0x1fff, 0x0075 },
	{ 0x1b, 0x1fff, 0x1f53 }, { 0x1c, 0x1fff, 0x1ead }, { 0x1d, 0x1fff, 0x0200 },
	{ 0x20, GENMASK(2, 0), 4 },
};

/* A direct read-modify-write of one byte of a register, past any writer. */
static void byte_rmw(u16 *bank, u32 reg, u32 high, u8 clear, u8 set)
{
	volatile u8 *b = (volatile u8 *)&bank[2 * reg] + high;

	*b = (*b & ~clear) | set;
}

int isp_hal_init_iq(struct isp_hal *hal)
{
	u16 *alsc = hal->bank[ISP_SLOT_131D];
	u32 pass, i;

	/* Four passes, two per value of 131D.47[8]; [7:0] indexes the phase, [9] stores it. */
	for (pass = 0; pass < 4; pass++) {
		byte_rmw(alsc, 0x47, 1, BIT(0), pass & 1);
		for (i = 0; i < ARRAY_SIZE(alsc_kernel); i++) {
			RW(hal, ISP_SLOT_131D, 0x46, alsc_kernel[i] >> 16, 0xffff);
			RW(hal, ISP_SLOT_131D, 0x45, alsc_kernel[i] & 0xffff, 0xffff);
			RW(hal, ISP_SLOT_131D, 0x47, i, GENMASK(7, 0));
			RW(hal, ISP_SLOT_131D, 0x47, 1, BIT(9));
		}
		if (pass & 1)
			RW(hal, ISP_SLOT_131D, 0x47, 0, BIT(10));
	}
	for (i = 0; i < ARRAY_SIZE(r2y_default); i++)
		RW(hal, ISP_SLOT_1339, r2y_default[i].reg, r2y_default[i].value, r2y_default[i].mask);
	byte_rmw(hal->bank[ISP_SLOT_1325], 0x00, 0, 0, BIT(0));	/* demosaic on */
	byte_rmw(hal->bank[ISP_SLOT_133E], 0x68, 0, 0, BIT(1));
	byte_rmw(hal->bank[ISP_SLOT_131B], 0x18, 0, BIT(0), 0);
	return 0;
}
