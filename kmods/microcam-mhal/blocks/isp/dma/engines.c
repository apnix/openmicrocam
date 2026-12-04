/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * 3DNR, IMI, rotation, motion, noise estimate and the WDR helpers [R isp-1-hal.md §7.6, §8].
 * 1328 is the 3DNR core, 132B its addresses, 132C its read and 132D its write geometry,
 * 1326 the Bayer 2DNR switched with it.
 */
#include <linux/module.h>
#include "dma.h"

#define LOG_INFO 0x1
#define LOG_ERR 0x2

#define DNR(hal)	((hal)->bank[ISP_SLOT_1328])
#define BNR(hal)	((hal)->bank[ISP_SLOT_1326])
#define ENG(hal)	((hal)->bank[DMA_SLOT_ENGINES])

/* ---- 3DNR ---- */

int dnr_arrangement(struct isp_hal *hal, u32 mode)
{
	dma_set(DNR(hal), 0x05, mode != 0, 0x2);
	dma_set(DNR(hal), 0x05, mode == 0, 0x1);
	return 0;
}

/* Words per line of the reference frame: 8 pixels per 16 bytes compressed, else 5 per 8. */
static u32 dnr_ref_line(u32 width, u32 compression)
{
	return compression == 2 ? (width + 7) >> 3 : (width + 4) / 5;
}

/* Words per line of the history frame, from the width its down-sample mode keeps. */
static u32 dnr_hist_line(u32 width, u32 mode)
{
	switch (mode) {
	case 1: width = (width >> 1) + 1; break;
	case 2: width = (u16)(((s32)(width + 2) >> 2) + 1); break;
	case 3: width = (u16)(((s32)(width + 6) >> 3) + 1); break;
	}
	return (width + 31) >> 5;
}

static void dnr_read_geometry(struct isp_hal *hal, u32 width, u32 height, u32 compression,
			      u32 mode, const u8 *tuning)
{
	u16 *rd = hal->bank[DMA_SLOT_132C];
	u32 ref = dnr_ref_line(width, compression), hist = dnr_hist_line(width, mode);

	/* The tuning, then the reference frame (half the lines) and the history frame. */
	dma_set(rd, 0x54, (u8)(tuning[1] - 2), 0xff);
	dma_set(rd, 0x55, tuning[0], 0xff);
	dma_set(rd, 0x52, dma_min(ref, 0x1fff), 0x1fff);
	dma_set(rd, 0x56, dma_min(ref, 0x7ff), 0x7ff);
	dma_set(rd, 0x51, (u16)dma_smin((height >> 1) - 1, 0x1fff), 0x1fff);
	dma_set(rd, 0x62, hist, 0x1fff);
	dma_set(rd, 0x66, dma_min(hist, 0x7ff), 0x7ff);
	dma_set(rd, 0x61, (u16)dma_smin(height - 1, 0x1fff), 0x1fff);
}

static void dnr_write_geometry(struct isp_hal *hal, u32 width, u32 compression, u32 mode,
			       const u8 *tuning)
{
	u16 *wr = hal->bank[DMA_SLOT_132D];
	u32 ref = dnr_ref_line(width, compression), hist = dnr_hist_line(width, mode);

	dma_set(wr, 0x53, tuning[0], 0xff);
	dma_set(wr, 0x54, (u8)(tuning[1] - 2), 0xff00);
	dma_set(wr, 0x52, dma_min(ref, 0x1fff), 0x1fff);
	dma_set(wr, 0x56, ref, 0x7fff);
	dma_set(wr, 0x62, hist, 0x1fff);
	dma_set(wr, 0x66, hist, 0x7fff);
}

/* The compressed line in 132B.0D: ten pixels per unit uncompressed (mode 0), sixteen in mode 2. */
static int dnr_compression(struct isp_hal *hal, u32 compression, u32 width)
{
	u16 *a = hal->bank[DMA_SLOT_132B];
	u32 line;

	if (compression == 0)
		line = (width + 9) / 10;
	else if (compression == 2)
		line = (width + 15) >> 4;
	else
		return -1;
	dma_set(a, 0x30, compression == 2, 0x1);
	dma_set(a, 0x0d, dma_min(line, 0x1ff), 0x1ff);
	return 0;
}

/* 1328.02: the 3DNR's order of the four Bayer phases. */
static const u8 dnr_bayer[3] = { 1, 3, 2 };

/*
 * cfg: {u16 width, height; u32 Bayer @4, compression @8, arrangement @0xc, block width @0x10,
 * row mode @0x14, history @0x18, reference @0x1c, @0x2c; u8 ring @0x3c; u32 history
 * down-sample @0x40; u8 read tuning @0x44, write tuning @0x46: two bytes each, their meaning unknown, the second
 * stored less 2}.
 */
u32 DrvIsp_DNREngineInit(void *isp, u32 pipe, u16 *cfg)
{
	struct isp_hal *hal = dma_hal(isp);
	const u32 *words = (const u32 *)cfg;
	const u8 *bytes = (const u8 *)cfg;
	u16 *a = hal->bank[DMA_SLOT_132B];
	u32 width = cfg[0], height = cfg[1], bayer = words[1], mode = words[16];
	u32 hist = words[6];
	int ret;

	dma_set(DNR(hal), 0x00, dma_min(width, 0xfff), 0xfff);
	dma_set(DNR(hal), 0x01, dma_min(height, 0xfff), 0xfff);
	dma_set(DNR(hal), 0x02, bayer - 1 < 3 ? dnr_bayer[bayer - 1] : 0, 0x3);
	ret = dnr_compression(hal, words[2], width);
	dnr_arrangement(hal, words[3]);
	dma_set_addr(a, 0x06, hist);
	dma_set_addr(a, 0x08, words[7]);
	dma_set_addr(a, 0x0a, words[11]);
	dma_set(DNR(hal), 0x3c, mode - 1 < 3 ? (u8)mode : 0, 0x3);
	dnr_read_geometry(hal, width, height, words[2], mode, bytes + 0x44);
	dnr_write_geometry(hal, width, words[2], mode, bytes + 0x46);
	return ret;
}
EXPORT_SYMBOL(DrvIsp_DNREngineInit);

/* 3DNR on: 1328.03, then the 2DNR; off: the 2DNR first. */
void DrvIsp_DNREngineEnable(void *isp, u32 pipe, u32 on)
{
	struct isp_hal *hal = dma_hal(isp);

	if (on) {
		dma_set(DNR(hal), 0x03, 1, 0x1);
		dma_set(BNR(hal), 0x00, 1, 0x1);
	} else {
		dma_set(BNR(hal), 0x00, 0, 0x1);
		dma_set(DNR(hal), 0x03, 0, 0x1);
	}
}
EXPORT_SYMBOL(DrvIsp_DNREngineEnable);

void DrvIsp_DNREngineDeInit(void *isp, u32 pipe)
{
	DrvIsp_DNREngineEnable(isp, pipe, 0);
}
EXPORT_SYMBOL(DrvIsp_DNREngineDeInit);

/* The engine runs one way on this chip: nothing to select. */
void DrvIsp_DNREngineParallelMode(void *isp, u32 on)
{
}
EXPORT_SYMBOL(DrvIsp_DNREngineParallelMode);

void DrvIsp_DNREngineClockEnable(void *isp, u32 pipe, u32 on)
{
	dma_set(dma_hal(isp)->bank[ISP_SLOT_1302], 0x04, on, 0x8);
}
EXPORT_SYMBOL(DrvIsp_DNREngineClockEnable);

/*
 * fresh: restart the temporal history (1328.04[0], with the 2DNR on and 1326.11 cleared);
 * otherwise a reset pulse of 1302.08[1].
 */
void DrvIsp_DNREngineSoftwareResetFor1stFrame(void *isp, u32 pipe, u32 fresh)
{
	struct isp_hal *hal = dma_hal(isp);

	if (fresh) {
		dma_set(DNR(hal), 0x04, 1, 0x1);
		dma_set(BNR(hal), 0x00, 1, 0x1);
		dma_set(BNR(hal), 0x11, 0, 0x3f);
		return;
	}
	dma_set(hal->bank[ISP_SLOT_1302], 0x08, 0, 0x2);
	dma_set(hal->bank[ISP_SLOT_1302], 0x08, 1, 0x2);
}
EXPORT_SYMBOL(DrvIsp_DNREngineSoftwareResetFor1stFrame);

/* One MIU for both the 3DNR's reads and writes. */
u32 DrvIsp_DNRMIUSel(void *isp, u32 pipe, u32 miu, u32 unused)
{
	u16 *a = dma_hal(isp)->bank[DMA_SLOT_132B];

	dma_set(a, 0x01, dma_min(miu, 3), 0x3000);
	dma_set(a, 0x01, dma_min(miu, 3), 0xc000);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_DNRMIUSel);

void DrvIsp_3DNR_PV_Enable(void *isp)
{
	u16 *a = dma_hal(isp)->bank[DMA_SLOT_132B];

	dma_set(a, 0x05, 1, 0x1);
	dma_set(a, 0x05, 1, 0x2);
}
EXPORT_SYMBOL(DrvIsp_3DNR_PV_Enable);

/* Reference buffer: whole lines in mode 1, else 0x4000-byte tiles of 128 (80) pixels × 128 lines. */
static u32 dnr_ref_size(u32 width, u32 height, u32 mode, bool compressed)
{
	u32 tiles;

	if (mode == 1)
		return compressed ? (width + 9) / 10 * height * 160 / 10 :
				    (height * ALIGN(width, 16)) & 0xfffffff;
	tiles = compressed ? (width + 79) / 80 : (width + 127) >> 7;
	return ((((height + 3) >> 2) + 31) >> 5) * tiles * 0x4000;
}

u32 DrvIsp_3DNR_CalRefBufSize(const void *cfg)
{
	const u16 *c = cfg;

	if (!c)
		return 0;
	return dnr_ref_size(c[0], c[1], ((const u32 *)c)[3], ((const u32 *)c)[2] != 2);
}
EXPORT_SYMBOL(DrvIsp_3DNR_CalRefBufSize);

u32 DrvIsp_3DNR_CalHistBufSize(const void *cfg)
{
	const u16 *c = cfg;

	if (!c)
		return 0;
	return c[1] * dnr_hist_line(c[0], ((const u32 *)c)[16]) * 16;
}
EXPORT_SYMBOL(DrvIsp_3DNR_CalHistBufSize);

u32 DrvIsp_IsHwPost3DNR(void)
{
	return 1;
}
EXPORT_SYMBOL(DrvIsp_IsHwPost3DNR);

/* 1328.1D[5:0] selects 0x27, the ring index, read in 1328.1F[7:6]; the select is restored. */
u32 isp_dma_nr3d_slot(struct isp_hal *hal)
{
	u16 *d = DNR(hal);
	u8 select = d[2 * 0x1d] & 0x3f, index;

	dma_set(d, 0x1d, 0x27, 0x3f);
	index = (u8)d[2 * 0x1f] >> 6;
	dma_set(d, 0x1d, select, 0x3f);
	return index;
}

/*
 * The noise estimate: 12 records of 48 bytes, three channel groups of five fields each,
 * unpacked into the IQ engine's arrays (isp-4-iq-engine.md §9.2), then 1321.7E / .7F.
 */
struct dnr_ne_group {
	u16 a[12];
	u32 b[12];
	u16 c[12];
	u32 d[12];
	u16 e[12];
};

struct dnr_ne {
	struct dnr_ne_group group[3];
	u32 reserved;
	u16 debug, value;
};

static int dnr_noise(struct isp_hal *hal, u32 pipe, struct dnr_ne *out, const u16 *buf)
{
	const u16 *iq = hal->bank[ISP_SLOT_1321];
	u32 i, g;

	if (!out || !buf) {
		if (isp_mid_log_mask() & LOG_ERR)
			printk("isp dma: no noise-estimate buffer\n");
		return -1;
	}
	for (i = 0; i < 12; i++, buf += 24)
		for (g = 0; g < 3; g++) {
			const u16 *f = buf + 8 * g;
			struct dnr_ne_group *o = &out->group[g];

			o->a[i] = f[0];
			o->b[i] = f[1] | f[2] << 16;
			o->c[i] = f[3];
			o->d[i] = f[4] | f[5] << 16;
			o->e[i] = f[6];
		}
	out->reserved = 0;
	out->debug = iq[2 * 0x7e];
	out->value = iq[2 * 0x7f];
	return 0;
}

void DrvIsp_DNRReadIQNoiseEst(void *isp, u32 pipe, void *out, const u16 *buf)
{
	BUILD_BUG_ON(sizeof(struct dnr_ne) != 0x200);
	dnr_noise(dma_hal(isp), pipe, out, buf);
}
EXPORT_SYMBOL(DrvIsp_DNRReadIQNoiseEst);

/* HDR alignment: sixteen 11-bit values in 131E.1B–.2A. */
void DrvIsp_HDRReadDynamicAlign(void *isp, u32 pipe, u16 *out)
{
	const u16 *h = dma_hal(isp)->bank[ISP_SLOT_131E];
	u32 i;

	for (i = 0; i < 16; i++)
		out[i] = h[2 * (0x1b + i)] & 0x7ff;
}
EXPORT_SYMBOL(DrvIsp_HDRReadDynamicAlign);

/* ---- IMI, the HDR line buffer (1308.78[13], 1303.40[0]) ---- */

u32 DrvIsp_IMI_Enable(void *isp, u32 on, u32 addr)
{
	struct isp_hal *hal = dma_hal(isp);
	u32 use = addr < 0x100000 ? on : 0;	/* the IMI window is the first megabyte */

	dma_set(hal->bank[ISP_SLOT_1308_78], 0x00, use, 0x2000);
	dma_set(hal->bank[ISP_SLOT_1303], 0x40, use, 0x1);
	if (on)
		dnr_arrangement(hal, 1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_IMI_Enable);

u32 DrvIsp_IMI_ReservedSize(void)
{
	return 0x16800;
}
EXPORT_SYMBOL(DrvIsp_IMI_ReservedSize);

u32 DrvIsp_IMI_GetWidthLimit(void)
{
	return 2560;
}
EXPORT_SYMBOL(DrvIsp_IMI_GetWidthLimit);

/* ---- rotation: the engine block's .00–.1F, 1302.02[0] and 1302.04[4] ---- */

/* The engine runs for every code but 0 and 4. */
bool DrvIsp_RotEngineIsEnable(u32 code)
{
	return (code & ~4) != 0;
}
EXPORT_SYMBOL(DrvIsp_RotEngineIsEnable);

void rot_engine(struct isp_hal *hal, u32 on)
{
	dma_set(hal->bank[ISP_SLOT_1302], 0x04, on, 0x10);
}

void rot_ring(struct isp_hal *hal, u32 on, s32 count)
{
	dma_set(ENG(hal), 0x03, on, 0x1);
	dma_set(ENG(hal), 0x03, (u16)dma_smin((count ? count : 1) - 1, 3), 0x70);
}

/* 1302.02[0] flips for codes 2, 3, 4 and 7; the engine turns by 1 (3, 6) or 2 (2, 5). */
static int rot_direction(struct isp_hal *hal, u32 code)
{
	static const s8 flip[8] = { 0, 0, 1, 1, 1, 0, 0, 1 }, turn[8] = { 0, 0, 2, 1, 0, 2, 1, 0 };

	if (code > 7)
		return -1;
	dma_set(hal->bank[ISP_SLOT_1302], 0x02, flip[code], 0x1);
	dma_set(ENG(hal), 0x05, turn[code], 0x3);
	return 0;
}

static int rot_depth(struct isp_hal *hal, u32 depth, u32 width)
{
	u32 line;

	if (depth == 0) {
		dma_set(ENG(hal), 0x04, 1, 0x3);
		line = (width + 7) >> 3;
	} else if (depth == 1) {
		dma_set(ENG(hal), 0x04, 0, 0x3);
		line = (width + 4) / 5;
	} else {
		return -1;
	}
	dma_set(ENG(hal), 0x13, dma_min(line, 0x3ff), 0x3ff);
	return 0;
}

static void rot_buffers(struct isp_hal *hal, const u32 *addr, u8 ring)
{
	u32 i;

	for (i = 0; i < (ring ? 4 : 1); i++)
		dma_set_addr(ENG(hal), 0x08 + 2 * i, addr[i]);
}

static void eng_requests(struct isp_hal *hal, u32 reg, u32 count, u32 cycle)
{
	dma_set(ENG(hal), reg, count ? dma_min(count, 64) : 1, 0x7f);
	dma_set(ENG(hal), reg + 1, cycle, 0xffff);
}

/*
 * cfg: {u32 code; u16 width, height @4; u32 depth @8, arrangement @0xc, block width @0x10,
 * row mode @0x14; u32 addresses @0x18 (four); u8 MIU requests @0x28, cycle @0x29, ring @0x2a}.
 */
u32 DrvIsp_ROTEngineInit(void *isp, u32 *cfg)
{
	struct isp_hal *hal = dma_hal(isp);
	const u8 *bytes = (const u8 *)cfg;
	bool on = DrvIsp_RotEngineIsEnable(cfg[0]);
	/* -1 when the code or the depth has no setting. */
	int ret = rot_direction(hal, cfg[0]);

	if (on) {
		ret |= rot_depth(hal, cfg[2], ((u16 *)cfg)[2]);
		rot_buffers(hal, cfg + 6, bytes[0x2a]);
		eng_requests(hal, 0x1c, bytes[0x28], bytes[0x29]);
	}
	rot_ring(hal, bytes[0x2a], 4);
	rot_engine(hal, on);
	dma_set(ENG(hal), 0x00, on, 0x1);
	return ret;
}
EXPORT_SYMBOL(DrvIsp_ROTEngineInit);

void DrvIsp_ROTEngineDeInit(void *isp)
{
	struct isp_hal *hal = dma_hal(isp);

	rot_direction(hal, 0);
	rot_ring(hal, 0, 1);
	dma_set(ENG(hal), 0x00, 0, 0x1);
	rot_engine(hal, 0);
}
EXPORT_SYMBOL(DrvIsp_ROTEngineDeInit);

int isp_dma_rotator_reset(struct isp_hal *hal, u32 reset)
{
	dma_set(hal->bank[ISP_SLOT_1302], 0x08, reset == 0, 0x4);
	return 0;
}

u32 isp_dma_rotator_lines(struct isp_hal *hal)
{
	return ENG(hal)[2 * 0x1f] & 0x1fff;
}

/* .20[2:0] = 5 puts the rotation base address on the debug output. */
u32 isp_dma_rotator_base(struct isp_hal *hal)
{
	volatile u8 *select = (volatile u8 *)&ENG(hal)[2 * 0x20];

	*select = (*select & ~7) | 5;
	return isp_hal_read_debug_output(hal, 9, 0);
}

void DrvIsp_GetDbgRotBaseAddr(void *isp)
{
	isp_dma_rotator_base(dma_hal(isp));
}
EXPORT_SYMBOL(DrvIsp_GetDbgRotBaseAddr);

u32 DrvIsp_ROT_GetMiuReqNum(void)
{
	return isp_hal_dram_type() == 1 ? 0x40 : 0x20;
}
EXPORT_SYMBOL(DrvIsp_ROT_GetMiuReqNum);

/*
 * The frame-period adaptation of the rotation's horizontal blanking. Its input size has no
 * source on this chip (it reads as 0), so the adaptation stops before any write.
 */
static int rot_hblank(struct isp_hal *hal, u32 period, u32 width, u32 height)
{
	u32 mhz = 0;
	u8 on = 0;
	s32 blank;

	isp_clkgen_read(0, &mhz, &on);
	if (!on || !mhz || !width || !height)
		return 0;
	blank = dma_smin((period * mhz / width - height) >> 1, 0xfff);
	if (blank < 4)
		blank = 4;
	dma_set(ENG(hal), 0x11, blank, 0xffff);
	if (isp_mid_log_mask() & 0x8)
		printk("isp dma: rotation blanking %d at %u MHz\n", blank, mhz);
	return 0;
}

void DrvIsp_ROTSetFramePeriod(void *isp, u32 period, u32 width, u32 height)
{
	rot_hblank(dma_hal(isp), period, width, height);
}
EXPORT_SYMBOL(DrvIsp_ROTSetFramePeriod);

/*
 * The frame-period re-timing would set the rotation's blanking from its input size, which
 * has no source on this chip (it reads as 0): the blanking stays, nothing is written.
 */
u32 DrvIsp_IrqRotProcFramePeriod(void *isp)
{
	return 0;
}
EXPORT_SYMBOL(DrvIsp_IrqRotProcFramePeriod);

/* ---- motion and NE: the engine block's .28–.3C ---- */

int DrvIsp_MotionCalBufSize(u32 width, int height)
{
	return (((((width >> 1) + 8) >> 3) + 15) >> 4) * (((((u32)height + 7) >> 3) + 31) >> 5) * 0x4000;
}
EXPORT_SYMBOL(DrvIsp_MotionCalBufSize);

u32 DrvIsp_MotionRdmaGetMiuReqNum(void)
{
	return 0x40;
}
EXPORT_SYMBOL(DrvIsp_MotionRdmaGetMiuReqNum);

/* Two buffers (read, write) or a ring of four at .30–.37. */
static void motion_buffers(struct isp_hal *hal, const u32 *ring, const u32 *pair, u8 four)
{
	u32 i;

	dma_set_addr(ENG(hal), 0x30, ring[0]);
	if (!four) {
		dma_set_addr(ENG(hal), 0x32, pair[0]);
		return;
	}
	for (i = 1; i < 4; i++)
		dma_set_addr(ENG(hal), 0x30 + 2 * i, ring[i]);
}

/*
 * cfg: {u8 on; u32 rotation code @4; u32 pair @0xc; u32 ring @0x1c (four);
 * u8 write requests / cycle @0x2c / 0x2d, read @0x2e / 0x2f, four @0x30}.
 * The motion engine needs the rotation engine's path.
 */
u32 DrvIsp_MotionEngineInit(void *isp, u8 *cfg)
{
	struct isp_hal *hal = dma_hal(isp);

	if (DrvIsp_RotEngineIsEnable(*(u32 *)(cfg + 4))) {
		motion_buffers(hal, (u32 *)(cfg + 0x1c), (u32 *)(cfg + 0xc), cfg[0x30]);
		eng_requests(hal, 0x39, cfg[0x2c], cfg[0x2d]);
		eng_requests(hal, 0x3b, cfg[0x2e], cfg[0x2f]);
	}
	dma_set(ENG(hal), 0x28, cfg[0], 0x1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_MotionEngineInit);

void DrvIsp_MotionEngineDeInit(void *isp)
{
	dma_set(ENG(dma_hal(isp)), 0x28, 0, 0x1);
}
EXPORT_SYMBOL(DrvIsp_MotionEngineDeInit);

void ne_enable(struct isp_hal *hal, u32 on)
{
	dma_set(ENG(hal), 0x28, on, 0x10);
}

u32 DrvIsp_NE_IsSupported(void)
{
	return 1;
}
EXPORT_SYMBOL(DrvIsp_NE_IsSupported);

/* 12 records of 48 bytes. */
u32 DrvIsp_NE_CalBufSize(void)
{
	return 0x240;
}
EXPORT_SYMBOL(DrvIsp_NE_CalBufSize);

/* Stats places the NE buffer, which shares .30 / .31 with the motion ring. */
int isp_dma_set_noise_stats_address(struct isp_hal *hal, u32 addr)
{
	dma_set_addr(ENG(hal), 0x30, addr);
	return 0;
}

/* With rotation off, NE takes the rotation engine as its carrier. */
u32 DrvIsp_NE_EngineInit(void *isp, void *rot_cfg, void *mot_cfg)
{
	struct isp_hal *hal = dma_hal(isp);
	const char *cfg = mot_cfg;

	if (!DrvIsp_RotEngineIsEnable(*(u32 *)(cfg + 4)) && cfg[0]) {
		rot_ring(hal, 0, 1);
		rot_engine(hal, 1);
		ne_enable(hal, 1);
	} else {
		ne_enable(hal, 0);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_NE_EngineInit);

void DrvIsp_NE_EngineDeInit(void *isp)
{
	ne_enable(dma_hal(isp), 0);
}
EXPORT_SYMBOL(DrvIsp_NE_EngineDeInit);

/* ---- WDR helpers, bank 1322 ---- */

void DrvIsp_WDRSetWdrMloadBuffer(void *isp, u32 addr)
{
	u16 *w = dma_hal(isp)->bank[ISP_SLOT_1322];

	dma_set(w, 0x7e, (addr & 0xfffff) >> 4, 0xffff);
	dma_set(w, 0x7f, (addr & 0x7fffffff) >> 20, 0xfff);
}
EXPORT_SYMBOL(DrvIsp_WDRSetWdrMloadBuffer);

void DrvIsp_WDRSetWdrGlobalSize(void *isp, s16 width, s16 height, u32 unused)
{
	u16 *w = dma_hal(isp)->bank[ISP_SLOT_1322];

	dma_set(w, 0x0b, width - 1, 0x1fff);
	dma_set(w, 0x0c, height - 1, 0x1fff);
}
EXPORT_SYMBOL(DrvIsp_WDRSetWdrGlobalSize);

/* The local WDR size has no register on this chip. */
void DrvIsp_WDRSetWdrLocalSize(void *isp)
{
}
EXPORT_SYMBOL(DrvIsp_WDRSetWdrLocalSize);

void DrvIsp_WDRSetWdrLocalSizeEX(void *isp, u16 w, u16 h, u8 bx, u8 by)
{
}
EXPORT_SYMBOL(DrvIsp_WDRSetWdrLocalSizeEX);

/* No defog statistics on this chip: only the argument is checked. */
u32 DrvIsp_WDRReadDefogStatic(void *isp, void *out)
{
	if (!out) {
		if (isp_mid_log_mask() & LOG_ERR)
			printk("isp dma: no defog buffer\n");
		return -1;
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_WDRReadDefogStatic);

void DrvIsp_WDRMultipleFrameEnable(void *isp, u32 on)
{
	dma_set(dma_hal(isp)->bank[ISP_SLOT_1322], 0x00, on != 0, 0x20);
}
EXPORT_SYMBOL(DrvIsp_WDRMultipleFrameEnable);

/* Only table 13, the WDR table, is known, and it has nothing to read. */
u32 DrvIsp_ReadWDRTbl(void *isp, u32 arg2, int table, u32 arg4)
{
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ReadWDRTbl);
