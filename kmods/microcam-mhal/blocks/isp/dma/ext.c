/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The external WDMA: the ISP's output written to memory [R isp-1-hal.md §7.5]. Mode 7 has its
 * own writer in 130C with the crop in 133E; every other mode borrows WDMA 7.
 */
#include <linux/module.h>
#include "dma.h"

#define EXT_WDMA	7
#define EXT_MODE_OWN	7

#define OUT(hal)	((hal)->bank[ISP_SLOT_130C])
#define CROP(hal)	((hal)->bank[ISP_SLOT_133E])

static u32 ext_format(const struct isp_ext_wdma_cfg *cfg)
{
	return cfg->ext_fmt | (u32)cfg->reserved2 << 16;
}

/* 130C.20[15] runs the writer; stopping it also drops the crop's line 133E.10[10]. */
static void ext_run(struct isp_hal *hal, u32 on)
{
	if (!on)
		dma_set(CROP(hal), 0x10, 0, 0x400);
	dma_set(OUT(hal), 0x20, on != 0, 0x8000);
}

/* The writer's address registers take bits 3..18 and 19..30. */
static void ext_set_addr(struct isp_hal *hal, u32 reg, u32 addr)
{
	dma_set(OUT(hal), reg, (addr & 0x7ffff) >> 3, 0xffff);
	dma_set(OUT(hal), reg + 1, (addr & 0x7fffffff) >> 19, 0x1fff);
}

/* Where the third plane starts after the first: the chroma's size for the 4:2:x formats. */
static u32 ext_third_plane(u32 width, u32 height, u32 format)
{
	u32 pixels = width * height;

	switch (format) {
	case 1: return pixels;
	case 2: case 3: return pixels >> 1;
	case 4: return pixels >> 2;
	default: return 0;
	}
}

/* The output's colour domain as bits: 0 → 130C.20[14], 1..3 → 130C.22[2:0], 4 → 130C.50[4]. */
static u32 ext_domain(u32 format)
{
	static const u8 domain[6] = { 1, 4, 8, 0, 2, 0x10 };

	return format < 6 ? domain[format] : 1;
}

static void ext_configure(struct isp_hal *hal, const struct isp_ext_wdma_cfg *cfg)
{
	u32 format = ext_format(cfg), domain = ext_domain(format);
	u32 third = ext_third_plane(cfg->width, cfg->height, format);

	dma_set(OUT(hal), 0x3e, (u16)cfg->width, 0xffff);
	dma_set(OUT(hal), 0x3f, (u16)cfg->height, 0xffff);
	dma_set(OUT(hal), 0x43, 1, 0x80);
	dma_set(OUT(hal), 0x4a, 5, 0xffff);
	dma_set(OUT(hal), 0x4b, (u16)cfg->height, 0xffff);

	dma_set(OUT(hal), 0x20, domain & 1, 0x4000);
	dma_set(OUT(hal), 0x22, (domain >> 1) & 1, 0x1);
	dma_set(OUT(hal), 0x22, (domain >> 2) & 1, 0x2);
	dma_set(OUT(hal), 0x22, (domain >> 3) & 1, 0x4);
	dma_set(OUT(hal), 0x50, (domain >> 4) & 1, 0x10);

	/* Pitches: as given for the planar formats 1–4, halved for the packed ones, none for 5. */
	if (format != 5) {
		u32 halve = format == 0 || format > 5;

		dma_set(OUT(hal), 0x4c, halve ? (cfg->pitch0 & 0x1ffff) >> 1 : cfg->pitch0 & 0xffff, 0xffff);
		dma_set(OUT(hal), 0x4d, halve ? (cfg->pitch1 & 0x1ffff) >> 1 : cfg->pitch1 & 0xffff, 0xffff);
	}

	ext_set_addr(hal, 0x24, cfg->addr0);
	ext_set_addr(hal, 0x26, cfg->addr1);
	ext_set_addr(hal, 0x28, cfg->addr0 + third);
	dma_set(OUT(hal), 0x3c, 0, 0x18);

	/* Memory requests: MIU 0 for both planes, request levels 0x34, 0x3c and 0x7c. */
	dma_set(OUT(hal), 0x20, 0, 0x1);
	dma_set(OUT(hal), 0x20, 0, 0x2);
	dma_set(OUT(hal), 0x23, 0x34, 0xff);
	dma_set(OUT(hal), 0x23, 0x34, 0xff00);
	dma_set(OUT(hal), 0x3d, 0x34, 0xff);
	dma_set(OUT(hal), 0x3d, 0x34, 0xff00);
	dma_set(OUT(hal), 0x40, 0x3c, 0xff);
	dma_set(OUT(hal), 0x40, 0x3c, 0xff00);
	dma_set(OUT(hal), 0x41, 0x7c, 0xff);

	/* The crop in 133E.50–.54; a crop of all zeroes only switches it off. */
	if (cfg->crop_x || cfg->crop_y || cfg->crop_w || cfg->crop_h) {
		dma_set(CROP(hal), 0x51, (u16)cfg->crop_x, 0x1fff);
		dma_set(CROP(hal), 0x52, (u16)(cfg->crop_w - 1), 0x1fff);
		dma_set(CROP(hal), 0x53, (u16)cfg->crop_y, 0x1fff);
		dma_set(CROP(hal), 0x54, (u16)(cfg->crop_h - 1), 0x1fff);
		dma_set(CROP(hal), 0x50, cfg->node9_flag != 0, 0x6);
		dma_set(CROP(hal), 0x50, cfg->crop_en != 0, 0x1);
	} else {
		dma_set(CROP(hal), 0x50, 0, 0x1);
	}
	dma_set(CROP(hal), 0x10, cfg->node9_flag != 0, 0x400);
}

static void ext_own(struct isp_hal *hal, const struct isp_ext_wdma_cfg *cfg)
{
	if (cfg->enable) {
		ext_run(hal, 0);
		ext_configure(hal, cfg);
	}
	ext_run(hal, cfg->enable != 0);
}

/* The WDMA multiplexer's source for each borrowed mode. */
static u32 ext_source(u32 mode)
{
	static const u8 source[11] = { 0, 0, 1, 2, 3, 4, 5, 6, 7, 0, 3 };

	return mode < 11 ? source[mode] : 0;
}

/*
 * The borrowed WDMA 7. Modes 9 and 10 would take the size of the ISP crop, which this chip
 * does not report; the configured size stands for it.
 */
static void ext_borrowed(struct isp_hal *hal, const struct isp_ext_wdma_cfg *cfg)
{
	u32 mode = cfg->node;

	/* Where the data comes from: the multiplexer, the store bit, mode 8's RGB-IR monitor. */
	isp_hal_select_write_mux(hal, 0, ext_source(mode));
	wdma_store_mode(hal, EXT_WDMA, true);
	if (mode == 8)
		isp_stats_hw_enable_rgbir_monitor(hal);
	/* The engine: 8-bit Bayer for mode 8, else 16-bit, into one buffer. */
	wdma_layout(hal, EXT_WDMA, mode == 8 ? 0 : 2, cfg->width, cfg->height);
	wdma_line_count(hal, EXT_WDMA, cfg->height - 1);
	wdma_address(hal, EXT_WDMA, cfg->addr0);
	wdma_requests(hal, EXT_WDMA, 1, 0xb, 0xf, 0x20);
	wdma_auto(hal, EXT_WDMA, cfg->comp_en);
	wdma_enable(hal, EXT_WDMA, 1, 0);
	wdma_trigger(hal, EXT_WDMA);
}

u32 DrvIsp_ExtWdmaActConfig(void *isp, struct isp_ext_wdma_cfg cfg)
{
	struct isp_hal *hal = dma_hal(isp);

	if (cfg.node == EXT_MODE_OWN)
		ext_own(hal, &cfg);
	else
		ext_borrowed(hal, &cfg);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ExtWdmaActConfig);

/* direct: at once, also under a CMDQ target; a stop then leaves the crop line alone. */
static void ext_enable(struct isp_hal *hal, u32 on, u32 direct)
{
	volatile u8 *run = (volatile u8 *)OUT(hal) + 0x81;
	volatile u8 *crop = (volatile u8 *)CROP(hal) + 0x41;

	if (!direct) {
		ext_run(hal, on);
		return;
	}
	if (!on)
		*crop &= ~0x4;
	*run = (*run & 0x7f) | (on != 0) << 7;
}

u32 DrvIsp_ExtWdmaActDisable(void *isp, int mode, int direct)
{
	struct isp_hal *hal = dma_hal(isp);

	if (mode == EXT_MODE_OWN)
		ext_enable(hal, 0, direct);
	else
		wdma_enable(hal, EXT_WDMA, 0, direct);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ExtWdmaActDisable);

/* The writer's line count, 130C.44. */
u32 isp_dma_output_lines(struct isp_hal *hal)
{
	return OUT(hal)[2 * 0x44];
}

u32 DrvIsp_IsExtWdmaActEnable(void *isp)
{
	struct isp_hal *hal = dma_hal(isp);

	return isp_dma_output_lines(hal) ? 1 : OUT(hal)[2 * 0x20] >> 15;
}
EXPORT_SYMBOL(DrvIsp_IsExtWdmaActEnable);

/* The writer outputs 4:2:0; it has no second output. */
int isp_dma_output_is_420(void)
{
	return 1;
}

u32 DrvIsp_IsExtWdma420(void)
{
	return 1;
}
EXPORT_SYMBOL(DrvIsp_IsExtWdma420);

u32 DrvIsp_IsExtWdma2(void)
{
	return 0;
}
EXPORT_SYMBOL(DrvIsp_IsExtWdma2);
