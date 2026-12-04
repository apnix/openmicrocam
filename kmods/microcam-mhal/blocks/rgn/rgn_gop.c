// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * GOP overlay planes, OSD blenders, palette, and chip capabilities for
 * the RGN mhal block on the YIZHAN 4K microscope camera (SigmaStar SSC8836).
 *
 * Drives 6 scaler/DIVP/LDC GOPs (8 GWINs each), 2 display cursor GOPs
 * (1 GWIN, modern layout), 2 display UI GOPs (1 GWIN, stretch-capable
 * legacy layout), and 8 OSD blenders (7 scaler + 1 LDC).
 *
 * Specification: docs/firmware/components/rgn-gop.md §4.2–§4.9.
 */
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/of.h>

#include <mhal/core.h>
#include <mhal/params.h>
#include "rgn_priv.h"

/* RIU addresses shared across GOP / OSD setup. */
#define RIU_DISP_GP_CTRL_21	0x113742U
#define RIU_SCL_OSD_BIND	0x121010U
#define RIU_LDC_OSD_CTRL	0x12F0E2U

/* GOP global register byte offsets (from base bank). */
#define GOP_REG_CTRL		0x00U
#define GOP_REG_CFG2		0x04U
#define GOP_REG_PAL_GB		0x06U
#define GOP_REG_PAL_AR		0x08U
#define GOP_REG_PAL_CTRL	0x0AU
#define GOP_REG_EXT_CFG		0x20U
#define GOP_REG_DMA_THD		0x32U
#define GOP_REG_CK_GB		0x48U
#define GOP_REG_CK_R		0x4AU
#define GOP_REG_STR_W		0x60U
#define GOP_REG_STR_H		0x62U
#define GOP_REG_STR_X		0x64U
#define GOP_REG_STR_Y		0x68U
#define GOP_REG_HRATIO		0x6AU
#define GOP_REG_VRATIO		0x6CU
#define GOP_REG_HINIT		0x70U
#define GOP_REG_VINIT		0x72U
#define GOP_REG_STR_MISC	0x74U
#define GOP_REG_MIU_CFG		0xE0U
#define GOP_REG_DB_LATCH	0xFEU

/* GWIN register byte offsets (within GWIN's 0x20-byte window block). */
#define GWIN_OFF_CTRL		0x00U
#define GWIN_OFF_ADDR_LO	0x02U
#define GWIN_OFF_ADDR_HI	0x04U
#define GWIN_OFF_HSTART_SCL	0x06U
#define GWIN_OFF_HEND_SCL	0x08U
#define GWIN_OFF_VSTART_SCL	0x0AU
#define GWIN_OFF_VEND_SCL	0x0CU
#define GWIN_OFF_PITCH_SCL	0x0EU
#define GWIN_OFF_ALPHA0_SCL	0x10U
#define GWIN_OFF_ALPHA1_SCL	0x12U

#define GWIN_OFF_HSTART_UI	0x08U
#define GWIN_OFF_HEND_UI	0x0AU
#define GWIN_OFF_VSTART_UI	0x0CU
#define GWIN_OFF_VEND_UI	0x10U
#define GWIN_OFF_PITCH_UI	0x12U
#define GWIN_OFF_ALPHA_UI	0x14U

/* Chip capability query codes. */
enum rgn_cap_query {
	RGN_CAP_FMT_SUPPORT	= 0,
	RGN_CAP_OVERLAP		= 1,
	RGN_CAP_XPOS_OVERLAP	= 2,
	RGN_CAP_WIDTH_ALIGN	= 3,
	RGN_CAP_XPOS_ALIGN	= 4,
	RGN_CAP_PITCH_ALIGN	= 5,
	RGN_CAP_GWIN_COUNT	= 6,
};

enum gop_hw_kind {
	GOP_KIND_SCL = 0,	/* 8 GWINs, modern layout, scaler/DIVP/LDC */
	GOP_KIND_CUR = 1,	/* 1 GWIN, modern layout, display cursor */
	GOP_KIND_UI  = 2,	/* 1 GWIN, legacy layout with upscaler */
};

struct gop_hw_desc {
	u16 bank;
	u8 kind;
	u8 init_group;		/* 0 = SCL/DIVP/LDC, 1 = display */
	u8 max_gwins;
};

static const struct gop_hw_desc gop_hw[RGN_GOP_HW_COUNT] = {
	[0] = { .bank = 0x1281U, .kind = GOP_KIND_SCL, .init_group = 0, .max_gwins = 8 },
	[1] = { .bank = 0x1284U, .kind = GOP_KIND_SCL, .init_group = 0, .max_gwins = 8 },
	[2] = { .bank = 0x1287U, .kind = GOP_KIND_SCL, .init_group = 0, .max_gwins = 8 },
	[3] = { .bank = 0x1291U, .kind = GOP_KIND_SCL, .init_group = 0, .max_gwins = 8 },
	[4] = { .bank = 0x1294U, .kind = GOP_KIND_SCL, .init_group = 0, .max_gwins = 8 },
	[5] = { .bank = 0x1297U, .kind = GOP_KIND_SCL, .init_group = 0, .max_gwins = 8 },
	[6] = { .bank = 0x11A1U, .kind = GOP_KIND_CUR, .init_group = 1, .max_gwins = 1 },
	[7] = { .bank = 0x11A4U, .kind = GOP_KIND_UI,  .init_group = 1, .max_gwins = 1 },
	[8] = { .bank = 0x11B1U, .kind = GOP_KIND_CUR, .init_group = 1, .max_gwins = 1 },
	[9] = { .bank = 0x11B4U, .kind = GOP_KIND_UI,  .init_group = 1, .max_gwins = 1 },
};

struct osd_hw_desc {
	u16 bank;
	u8 cmdq_ch;
	bool is_ldc;
	bool has_hw;
};

static const struct osd_hw_desc osd_hw[RGN_OSD_COUNT] = {
	[0]  = { .bank = 0x1214U, .cmdq_ch = 0, .has_hw = true },  /* VPE_PORT0 */
	[1]  = { .bank = 0x1215U, .cmdq_ch = 0, .has_hw = true },  /* VPE_PORT1 */
	[2]  = { .bank = 0x1216U, .cmdq_ch = 0, .has_hw = true },  /* VPE_PORT2 */
	[3]  = { .bank = 0x1217U, .cmdq_ch = 0, .has_hw = true },  /* VPE_PORT3 */
	[4]  = { .bank = 0x1219U, .cmdq_ch = 1, .has_hw = true },  /* DIVP */
	[5]  = { .bank = 0x12F0U, .cmdq_ch = 2, .is_ldc = true, .has_hw = true }, /* LDC */
	[6]  = { .bank = 0x1218U, .cmdq_ch = 0, .has_hw = true },  /* VPE_PORT4 */
	[7]  = { .bank = 0x1219U, .cmdq_ch = 0, .has_hw = true },  /* VPE_PORT5 */
	[8]  = { .has_hw = false }, /* DISP0_CUR */
	[9]  = { .has_hw = false }, /* DISP0_UI */
	[10] = { .has_hw = false }, /* DISP1_CUR */
	[11] = { .has_hw = false }, /* DISP1_UI */
};

/* Register format nibbles indexed by enum rgn_pixfmt. */
static const u8 scl_fmt_code[RGN_FMT_COUNT] = {
	[RGN_FMT_ARGB1555] = 0x03U,
	[RGN_FMT_ARGB4444] = 0x04U,
	[RGN_FMT_I2]       = 0x02U,
	[RGN_FMT_I4]       = 0x01U,
	[RGN_FMT_I8]       = 0x00U,
	[RGN_FMT_RGB565]   = 0x0FU,
	[RGN_FMT_ARGB8888] = 0x0FU,
	[RGN_FMT_UV8Y8]    = 0x0FU,
};

static const u8 ui_fmt_code[RGN_FMT_COUNT] = {
	[RGN_FMT_ARGB1555] = 0x06U,
	[RGN_FMT_ARGB4444] = 0x02U,
	[RGN_FMT_I2]       = 0x0EU,
	[RGN_FMT_I4]       = 0x0DU,
	[RGN_FMT_I8]       = 0x04U,
	[RGN_FMT_RGB565]   = 0x01U,
	[RGN_FMT_ARGB8888] = 0x05U,
	[RGN_FMT_UV8Y8]    = 0x09U,
};

static struct rgn_gop_state gop_cache[RGN_GOP_HW_COUNT] = {
	[0] = { .out_yuv = 1 },
	[1] = { .out_yuv = 1 },
	[2] = { .out_yuv = 1 },
	[3] = { .out_yuv = 1 },
	[4] = { .out_yuv = 1 },
	[5] = { .out_yuv = 1 },
	[6] = { .out_yuv = 0 },
	[7] = { .out_yuv = 0 },
	[8] = { .out_yuv = 0 },
	[9] = { .out_yuv = 0 },
};

static u32 route_table[RGN_OSD_COUNT];

static u8 osd_en_cache[RGN_OSD_COUNT];
static u8 pal_clk_held[RGN_OSD_COUNT];

/* ---- Low-level hardware helpers ---- */

static inline bool is_valid_route_mask(u32 mask)
{
	return mask == RGN_ROUTE_DIP || mask == RGN_ROUTE_LDC ||
	       mask == RGN_ROUTE_VPE5;
}

static inline bool gop_is_ui(u32 hw)
{
	return gop_hw[hw].kind == GOP_KIND_UI;
}

static inline u32 gop_pitch_off(u32 hw)
{
	return gop_is_ui(hw) ? GWIN_OFF_PITCH_UI : GWIN_OFF_PITCH_SCL;
}

static inline u16 gwin_bank_of(u32 hw, u32 gwin)
{
	return gop_hw[hw].bank + (gwin < 4U ? 1U : 2U);
}

static inline u32 gwin_reg_addr(u32 hw, u32 gwin, u32 off)
{
	u16 bank = gwin_bank_of(hw, gwin);
	u32 base_off = (gwin & 3U) * 0x20U;

	return ((u32)bank << 8) | (base_off + off);
}

static inline u32 gop_reg_addr(u32 hw, u32 off)
{
	return ((u32)gop_hw[hw].bank << 8) | off;
}

static u32 gop_cmdq_ch(u32 hw)
{
	if (hw < 5U)
		return 0;
	if (hw == 5U) {
		if (mhal_param_rgn_gop_osd_flag & 0x10UL)
			return 1;
		if (mhal_param_rgn_gop_osd_flag & 0x20UL)
			return 2;
		return 0;
	}
	return 3;
}

static void gop_latch_bank(u16 bank, u32 ch)
{
	u32 reg = ((u32)bank << 8) | GOP_REG_DB_LATCH;

	HalRgnWrite2ByteMsk(reg, 0x0000U, 0x0F00U, ch);
	HalRgnWrite2ByteMsk(reg, 0x0100U, 0x0F0FU, ch);
	HalRgnWrite2ByteMsk(reg, 0x0000U, 0x0F00U, ch);
}

static u16 gop_bind_mode_bits(u32 hw)
{
	u16 mode;

	if (hw < 5U)
		mode = 0x4002U;
	else if (hw == 5U)
		mode = (mhal_param_rgn_gop_osd_flag & 0x20UL) ? 0x4000U : 0x4002U;
	else if (gop_is_ui(hw))
		mode = 0x000AU;
	else
		mode = 0x4000U;

	if (gop_cache[hw].out_yuv)
		mode |= 0x0400U;
	return mode;
}

static void gop_apply_bind_hw(u32 hw)
{
	u32 ch = gop_cmdq_ch(hw);

	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_CTRL),
			    gop_bind_mode_bits(hw), 0x440AU, ch);
	if (hw == 5U) {
		u16 sel = (mhal_param_rgn_gop_osd_flag & 0x20UL) ? 0x4000U : 0x2000U;

		HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_EXT_CFG),
				    sel, 0x7800U, ch);
	}
	gop_latch_bank(gop_hw[hw].bank, ch);
}

static void rgn_rebuild_route_table(void)
{
	u32 mask = (u32)mhal_param_rgn_gop_osd_flag;
	u32 i;

	for (i = 0; i < 4U; i++)
		route_table[i] = (mask & BIT(i)) ? i : RGN_GOP_UNBOUND;

	route_table[4] = (mask & 0x10U) ? 5U : RGN_GOP_UNBOUND;
	route_table[5] = (mask & 0x20U) ? 5U : RGN_GOP_UNBOUND;
	route_table[6] = (mask & 0x40U) ? 4U : RGN_GOP_UNBOUND;
	route_table[7] = (mask & 0x80U) ? 5U : RGN_GOP_UNBOUND;

	for (i = 8U; i < RGN_OSD_COUNT; i++)
		route_table[i] = (mask & BIT(i)) ? (i - 2U) : RGN_GOP_UNBOUND;
}

static void osd_write_bind_bit(void)
{
	u16 bit = (mhal_param_rgn_gop_osd_flag & 0x20UL) ? 0x1000U : 0x0000U;

	HalRgnWrite2ByteMsk(RIU_SCL_OSD_BIND, bit, 0x1000U, RGN_CMDQ_DIRECT);
}

/* The LDC blender: bit 0 on, bits 1 and 6 set while it is off. */
static void osd_write_blender_hw(const struct osd_hw_desc *desc, bool en, u32 ch)
{
	if (!desc->has_hw)
		return;

	if (desc->is_ldc)
		HalRgnWrite2ByteMsk(RIU_LDC_OSD_CTRL, en ? 0x0001U : 0x0042U,
				    0x0043U, ch);
	else
		HalRgnWrite2ByteMsk(((u32)desc->bank << 8) | 0xA0U,
				    en ? 0x0001U : 0x0000U, 0x0001U, ch);
}

/* Every blender off and the bind bit of the mask in force, straight to the registers. */
static void osd_reset_all_blenders(void)
{
	u32 i;

	for (i = 0; i < RGN_OSD_COUNT; i++) {
		osd_en_cache[i] = 0;
		osd_write_blender_hw(&osd_hw[i], false, RGN_CMDQ_DIRECT);
	}
	osd_write_bind_bit();
}

static int resolve_hw_gop(u32 gop_id)
{
	u32 hw;

	if (gop_id >= RGN_OSD_COUNT)
		return -1;
	hw = route_table[gop_id];
	if (hw >= RGN_GOP_HW_COUNT)
		return -1;
	return (int)hw;
}

static u32 pixels_to_bytes(u32 px, u8 pixfmt)
{
	switch (pixfmt) {
	case RGN_FMT_I2:
		return px >> 2;
	case RGN_FMT_I4:
		return px >> 1;
	case RGN_FMT_I8:
		return px;
	case RGN_FMT_ARGB8888:
		return px << 2;
	default:
		return px << 1;
	}
}

static void gop_write_gwin_fmt(u32 hw, u8 pixfmt, u32 ch)
{
	u16 reg_val;

	if (gop_is_ui(hw)) {
		reg_val = (u16)ui_fmt_code[pixfmt] << 4;
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, 0, GWIN_OFF_CTRL),
				    reg_val, 0x00F0U, ch);
		gop_latch_bank(gwin_bank_of(hw, 0), ch);
		return;
	}

	reg_val = (u16)scl_fmt_code[pixfmt] << 4;
	if (hw < RGN_GOP_SCL_COUNT) {
		u32 g;

		for (g = 0; g < RGN_GOP_MAX_GWINS; g++)
			HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_CTRL),
					    reg_val, 0x00F0U, ch);
		gop_latch_bank(gwin_bank_of(hw, RGN_GOP_MAX_GWINS - 1U), ch);
	} else {
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, 0, GWIN_OFF_CTRL),
				    reg_val, 0x00F0U, ch);
		gop_latch_bank(gwin_bank_of(hw, 0), ch);
	}
}

static void gop_write_gwin_rect(u32 hw, u32 gwin,
				const struct rgn_rect_u16 *rect,
				u8 pixfmt, u32 ch)
{
	if (gop_is_ui(hw)) {
		u16 hs = (u16)(pixels_to_bytes(rect->x, pixfmt) >> 4);
		u16 he = (u16)(pixels_to_bytes((u32)rect->x + rect->w, pixfmt) >> 4);
		u16 vs = rect->y;
		u16 ve = (u16)(rect->y + rect->h);

		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_HSTART_UI),
				    hs, 0x0FFFU, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_HEND_UI),
				    he, 0x0FFFU, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_VSTART_UI),
				    vs, 0x0FFFU, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_VEND_UI),
				    ve, 0x0FFFU, ch);
	} else {
		u16 hs = rect->x;
		u16 he = (u16)(rect->x + rect->w - 1U);
		u16 vs = rect->y;
		u16 ve = (u16)(rect->y + rect->h - 1U);

		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_HSTART_SCL),
				    hs, 0x0FFFU, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_HEND_SCL),
				    he, 0x0FFFU, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_VSTART_SCL),
				    vs, 0x0FFFU, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_VEND_SCL),
				    ve, 0x0FFFU, ch);
	}
}

static void gop_write_alpha_mode(u32 hw, u32 gwin, u8 mode, u8 const_val, u32 ch)
{
	u16 mask = gop_is_ui(hw) ? 0x4000U : 0x0002U;
	u16 bit = mode ? mask : 0x0000U;

	HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, GWIN_OFF_CTRL),
			    bit, mask, ch);
	if (mode == 0) {
		u32 off = gop_is_ui(hw) ? GWIN_OFF_ALPHA_UI : GWIN_OFF_ALPHA0_SCL;

		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, gwin, off),
				    const_val, 0x00FFU, ch);
	}
	gop_latch_bank(gwin_bank_of(hw, gwin), ch);
}

/*
 * One GOP back to its state after reset: the soft-reset pulse, then the GOP's own registers and every
 * window off, I8, at address 0 with an empty rectangle, no pitch, constant alpha 0xFF and no x offset,
 * each bank in address order and latched once.
 */
static void gop_reset_one_hw(u32 hw, u32 ch)
{
	static const struct rgn_rect_u16 zero_rect;
	struct rgn_gop_state *st = &gop_cache[hw];
	bool ui = gop_is_ui(hw);
	u16 ctrl_mask = 0x440AU | 0x0800U | (ui ? 0x0020U : 0U);	/* bind mode, colour keys off */
	u16 thd = mhal_param_rgn_gop_dma_thd ? (u16)(mhal_param_rgn_gop_dma_thd & 0xFFU) : 0x40U;
	u32 g;

	st->ck_en = 0;
	st->ck_r = 0;
	st->ck_g = 0;
	st->ck_b = 0;
	st->src_win = zero_rect;
	st->dst_win = zero_rect;

	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_CTRL), 0x0001U, 0x0001U, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_CTRL), 0x0000U, 0x0001U, ch);

	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_CTRL), gop_bind_mode_bits(hw), ctrl_mask, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_CFG2), 0x0080U, 0x00C0U, ch);
	if (ui)
		HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_EXT_CFG), 0x0501U, 0x0FFFU, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_DMA_THD), thd, 0x00FFU, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_STR_W), 0x0000U, 0x0FFFU, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_STR_H), 0x0000U, 0x0FFFU, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_STR_X), 0x0000U, 0x0FFFU, ch);
	HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_STR_Y), 0x0000U, 0x0FFFU, ch);
	if (!ui)
		HalRgnWrite2ByteMsk(gop_reg_addr(hw, GOP_REG_MIU_CFG), 0x0000U, 0xC000U, ch);
	gop_latch_bank(gop_hw[hw].bank, ch);

	for (g = 0; g < gop_hw[hw].max_gwins; g++) {
		struct rgn_gwin_state *gw = &st->gwins[g];

		memset(gw, 0, sizeof(*gw));
		gw->pixfmt = RGN_FMT_I8;
		gw->const_alpha = 0xFFU;
		gw->argb1555_a1 = 0xFFU;

		/* off, the I8 code, constant alpha */
		if (ui)
			HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_CTRL),
					    (u16)ui_fmt_code[RGN_FMT_I8] << 4, 0x40F1U, ch);
		else
			HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_CTRL),
					    (u16)scl_fmt_code[RGN_FMT_I8] << 4, 0x00F3U, ch);
		HalRgnWrite2Byte(gwin_reg_addr(hw, g, GWIN_OFF_ADDR_LO), 0, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_ADDR_HI), 0x0000U, 0x0FFFU, ch);
		gop_write_gwin_rect(hw, g, &zero_rect, RGN_FMT_I8, ch);
		HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, gop_pitch_off(hw)), 0x0000U, 0x07FFU, ch);
		if (ui) {
			HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_ALPHA_UI),
					    0x00FFU, 0x00FFU, ch);
		} else {
			HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_ALPHA0_SCL),
					    0x00FFU, 0x3FFFU, ch);
			HalRgnWrite2ByteMsk(gwin_reg_addr(hw, g, GWIN_OFF_ALPHA1_SCL),
					    0x00FFU, 0x00FFU, ch);
		}
		if ((g & 3U) == 3U || g + 1U == gop_hw[hw].max_gwins)
			gop_latch_bank(gwin_bank_of(hw, g), ch);
	}
}

/*
 * Every GOP of a group (0 the scaler, DIVP and LDC ones, 1 the display ones; -1 all) reset, on its
 * own queue or straight to the registers. The display path's GP_CTRL word is cleared once ahead.
 */
static void gop_reset_group(int group, bool direct)
{
	bool cleared = false;
	u32 hw;

	for (hw = 0; hw < RGN_GOP_HW_COUNT; hw++) {
		u32 ch = direct ? RGN_CMDQ_DIRECT : gop_cmdq_ch(hw);

		if (group >= 0 && gop_hw[hw].init_group != (u32)group)
			continue;
		if (!cleared) {
			HalRgnWrite2Byte(RIU_DISP_GP_CTRL_21, 0x0000U, ch);
			cleared = true;
		}
		gop_reset_one_hw(hw, ch);
	}
}

static struct clk *gop_lookup_palette_clk(u32 hw)
{
	struct device_node *np;
	int clk_idx;

	if (hw < 5U)
		clk_idx = 1;
	else if (hw == 5U)
		clk_idx = (mhal_param_rgn_gop_osd_flag & 0x20UL) ? 2 : 1;
	else
		clk_idx = 3;

	np = of_find_compatible_node(NULL, NULL, "sigmastar,gop");
	if (!np)
		return ERR_PTR(-ENODEV);

	return of_clk_get(np, clk_idx);
}

static void gop_palette_clk_gate(u32 hw, bool enable)
{
	struct clk *clk = gop_lookup_palette_clk(hw);

	if (IS_ERR(clk))
		return;

	if (enable) {
		if (!clk_prepare(clk) && clk_enable(clk))
			clk_unprepare(clk);
	} else {
		clk_disable(clk);
		clk_unprepare(clk);
	}
	clk_put(clk);
}

/* ---- State accessors for procfs ---- */

const struct rgn_gop_state *rgn_gop_get_state(u32 hw_gop)
{
	if (hw_gop >= RGN_GOP_HW_COUNT)
		return NULL;
	return &gop_cache[hw_gop];
}

u32 rgn_route_get_hw_gop(u32 mhal_id)
{
	if (mhal_id >= RGN_OSD_COUNT)
		return RGN_GOP_UNBOUND;
	return route_table[mhal_id];
}

u8 rgn_osd_get_enabled(u32 mhal_id)
{
	if (mhal_id >= RGN_OSD_COUNT)
		return 0;
	return osd_en_cache[mhal_id];
}

/* ---- Exported OSD bind and init / deinit ---- */

int MHAL_RGN_SetGopBindOsd(u32 mask)
{
	u32 hw;

	if (!is_valid_route_mask(mask))
		return 0xFF;

	mhal_param_rgn_gop_osd_flag = mask;
	rgn_rebuild_route_table();
	osd_write_bind_bit();

	for (hw = 0; hw < RGN_GOP_HW_COUNT; hw++)
		gop_apply_bind_hw(hw);

	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_SetGopBindOsd);

int MHAL_RGN_GetGopBindOsd(u32 *mask_out)
{
	if (!mask_out)
		return -1;
	*mask_out = (u32)mhal_param_rgn_gop_osd_flag;
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GetGopBindOsd);

/*
 * The start of GOP work: the bus started again (installed queues dropped), the mask checked, the
 * route table and the blenders set from it.
 */
static void gop_start(void)
{
	rgn_bus_init();
	if (!is_valid_route_mask((u32)mhal_param_rgn_gop_osd_flag))
		mhal_param_rgn_gop_osd_flag = RGN_ROUTE_DIP;
	rgn_rebuild_route_table();
	osd_reset_all_blenders();
}

/* The end of GOP work: the default mask, its route table and the blenders off. */
static void gop_stop(void)
{
	mhal_param_rgn_gop_osd_flag = RGN_ROUTE_DIP;
	rgn_rebuild_route_table();
	osd_reset_all_blenders();
}

static u32 gop_group_bit(u32 group)
{
	return group == 0 ? RGN_ACTIVE_GOP0 : group == 1 ? RGN_ACTIVE_GOP1 : 0;
}

/* Starts all GOP work again, also over a GOP user already started. */
int MHAL_RGN_GopInit(void)
{
	gop_start();
	rgn_active_bits |= RGN_ACTIVE_GOP0;
	gop_reset_group(-1, false);
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopInit);

/* Ends all GOP work, also under a GopInitByType(1) user. */
int MHAL_RGN_GopDeinit(void)
{
	gop_reset_group(-1, true);
	rgn_active_bits &= ~RGN_ACTIVE_GOP0;
	gop_stop();
	if (rgn_active_bits == 0)
		rgn_bus_deinit();
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopDeinit);

int MHAL_RGN_GopInitByType(u32 group)
{
	if (!(rgn_active_bits & RGN_ACTIVE_ANY_GOP))
		gop_start();
	rgn_active_bits |= gop_group_bit(group);
	gop_reset_group((int)group, false);
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopInitByType);

int MHAL_RGN_GopDeinitByType(u32 group)
{
	gop_reset_group((int)group, true);
	rgn_active_bits &= ~gop_group_bit(group);
	if (!(rgn_active_bits & RGN_ACTIVE_ANY_GOP))
		gop_stop();
	if (rgn_active_bits == 0)
		rgn_bus_deinit();
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopDeinitByType);

/* ---- Exported GOP operations ---- */

int MHAL_RGN_GopSetPalette(u32 gop_id, u8 a, u8 r, u8 g, u8 b, u8 idx)
{
	int hw = resolve_hw_gop(gop_id);
	u32 base;

	if (hw < 0)
		return -1;

	if (idx == 0 && !pal_clk_held[gop_id]) {
		gop_palette_clk_gate((u32)hw, true);
		pal_clk_held[gop_id] = 1;
	}

	base = (u32)gop_hw[hw].bank << 8;
	HalRgnWrite2ByteMsk(base | GOP_REG_DB_LATCH, 0x0200U, 0x0200U,
			    RGN_CMDQ_DIRECT);
	if (hw == 5 && idx == 0) {
		u16 sel = (mhal_param_rgn_gop_osd_flag & 0x20UL) ? 0x4000U : 0x2000U;

		HalRgnWrite2ByteMsk(base | GOP_REG_EXT_CFG, sel, 0x7800U,
				    RGN_CMDQ_DIRECT);
	}
	HalRgnWrite2ByteMsk(base | GOP_REG_PAL_CTRL, 0x0000U, 0x3000U,
			    RGN_CMDQ_DIRECT);
	HalRgnWrite2Byte(base | GOP_REG_PAL_GB, ((u16)g << 8) | b,
			 RGN_CMDQ_DIRECT);
	HalRgnWrite2Byte(base | GOP_REG_PAL_AR, ((u16)a << 8) | r,
			 RGN_CMDQ_DIRECT);
	HalRgnWrite2ByteMsk(base | GOP_REG_PAL_CTRL, idx, 0x00FFU,
			    RGN_CMDQ_DIRECT);
	HalRgnWrite2ByteMsk(base | GOP_REG_PAL_CTRL, 0x0100U, 0x0100U,
			    RGN_CMDQ_DIRECT);
	HalRgnWrite2ByteMsk(base | GOP_REG_PAL_CTRL, 0x0000U, 0x0100U,
			    RGN_CMDQ_DIRECT);
	HalRgnWrite2ByteMsk(base | GOP_REG_DB_LATCH, 0x0000U, 0x0200U,
			    RGN_CMDQ_DIRECT);

	if (idx == 255 && pal_clk_held[gop_id]) {
		gop_palette_clk_gate((u32)hw, false);
		pal_clk_held[gop_id] = 0;
	}
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetPalette);

/*
 * The UI upscaler's step and start phase in 1/4096 of a source pixel, 13 bits each; equal sizes
 * (an empty window too) step one pixel.
 */
static void ui_stretch_step(u16 src, u16 dst, u16 *step, u16 *phase)
{
	u32 num = (u32)src << 12;

	if (src == dst) {
		*step = 0x1000U;
		*phase = 0;
	} else {
		*step = (u16)((num / dst) & 0x1FFFU);
		*phase = (u16)((num % dst) & 0x1FFFU);
	}
}

int MHAL_RGN_GopSetBaseWindow(u32 gop_id, const struct rgn_rect_u32 *src,
			      const struct rgn_rect_u32 *dst)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gop_state *st;
	struct rgn_rect_u16 s16, d16;
	u32 ch;
	bool ui;

	if (hw < 0 || !src || !dst)
		return -1;

	st = &gop_cache[hw];
	s16.x = (u16)src->x;
	s16.y = (u16)src->y;
	s16.w = (u16)src->w;
	s16.h = (u16)src->h;
	d16.x = (u16)dst->x;
	d16.y = (u16)dst->y;
	d16.w = (u16)dst->w;
	d16.h = (u16)dst->h;

	if (st->src_win.x == s16.x && st->src_win.y == s16.y &&
	    st->src_win.w == s16.w && st->src_win.h == s16.h &&
	    st->dst_win.x == d16.x && st->dst_win.y == d16.y &&
	    st->dst_win.w == d16.w && st->dst_win.h == d16.h)
		goto out;

	st->src_win = s16;
	st->dst_win = d16;
	ch = gop_cmdq_ch((u32)hw);
	ui = gop_is_ui((u32)hw);

	HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_STR_W),
			 ui ? (u16)(s16.w >> 1) : s16.w, ch);
	HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_STR_H), s16.h, ch);
	HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_STR_X), s16.x, ch);
	HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_STR_Y), s16.y, ch);

	if (ui && s16.w <= d16.w && s16.h <= d16.h) {
		u16 h_step, h_phase, v_step, v_phase;

		ui_stretch_step(s16.w, d16.w, &h_step, &h_phase);
		ui_stretch_step(s16.h, d16.h, &v_step, &v_phase);
		HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_HRATIO), h_step, ch);
		HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_VRATIO), v_step, ch);
		HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_HINIT), h_phase, ch);
		HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_VINIT), v_phase, ch);
		HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_STR_MISC), 0, ch);
	}

	gop_latch_bank(gop_hw[hw].bank, ch);
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetBaseWindow);

int MHAL_RGN_GopSetMirFlip(u32 gop_id, u32 mode)
{
	if (resolve_hw_gop(gop_id) < 0)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetMirFlip);

int MHAL_RGN_GopGwinSetPixelFormat(u32 gop_id, u32 gwin, u32 fmt)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gwin_state *gw;

	if (hw < 0 || fmt >= RGN_FMT_COUNT || gwin >= gop_hw[hw].max_gwins)
		return -1;

	gw = &gop_cache[hw].gwins[gwin];
	if (gw->pixfmt != (u8)fmt) {
		gw->pixfmt = (u8)fmt;
		gop_write_gwin_fmt((u32)hw, (u8)fmt, gop_cmdq_ch((u32)hw));
	}

	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopGwinSetPixelFormat);

int MHAL_RGN_GopGwinSetWindow(u32 gop_id, u32 gwin, u32 w, u32 h,
			      u32 stride, u32 x, u32 y)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gwin_state *gw;
	u32 ch;

	if (hw < 0)
		return -1;
	if (gwin >= gop_hw[hw].max_gwins)
		goto out;

	gw = &gop_cache[hw].gwins[gwin];
	ch = gop_cmdq_ch((u32)hw);

	gw->win.x = (u16)x;
	gw->win.y = (u16)y;
	gw->win.w = (u16)w;
	gw->win.h = (u16)h;
	gop_write_gwin_rect((u32)hw, gwin, &gw->win, gw->pixfmt, ch);
	if (gw->pitch != stride) {
		gw->pitch = stride;
		HalRgnWrite2ByteMsk(gwin_reg_addr((u32)hw, gwin,
						  gop_pitch_off((u32)hw)),
				    (u16)((stride >> 4) & 0x07FFU),
				    0x07FFU, ch);
	}
	gop_latch_bank(gwin_bank_of((u32)hw, gwin), ch);
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopGwinSetWindow);

int MHAL_RGN_GopGwinSetBufferXoffset(u32 gop_id, u32 gwin, u16 xoff)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gwin_state *gw;

	if (hw < 0)
		return -1;
	if (gwin >= gop_hw[hw].max_gwins)
		goto out;

	gw = &gop_cache[hw].gwins[gwin];
	if (gw->xoff != xoff) {
		gw->xoff = xoff;
		if (!gop_is_ui((u32)hw)) {
			u32 ch = gop_cmdq_ch((u32)hw);

			HalRgnWrite2ByteMsk(gwin_reg_addr((u32)hw, gwin,
							  GWIN_OFF_ALPHA0_SCL),
					    (u16)((xoff & 0x3FU) << 8),
					    0x3F00U, ch);
			gop_latch_bank(gwin_bank_of((u32)hw, gwin), ch);
		}
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopGwinSetBufferXoffset);

int MHAL_RGN_GopGwinSetBuffer(u32 gop_id, u32 gwin, u64 phy_addr)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gwin_state *gw;
	u32 addr32 = (u32)phy_addr;

	if (hw < 0)
		return -1;
	if (gwin >= gop_hw[hw].max_gwins)
		goto out;

	gw = &gop_cache[hw].gwins[gwin];
	if (gw->base_addr != addr32) {
		u32 ch = gop_cmdq_ch((u32)hw);
		u32 units = addr32 >> 4;

		gw->base_addr = addr32;
		HalRgnWrite2Byte(gwin_reg_addr((u32)hw, gwin, GWIN_OFF_ADDR_LO),
				 (u16)(units & 0xFFFFU), ch);
		HalRgnWrite2Byte(gwin_reg_addr((u32)hw, gwin, GWIN_OFF_ADDR_HI),
				 (u16)((units >> 16) & 0x0FFFU), ch);
		gop_latch_bank(gwin_bank_of((u32)hw, gwin), ch);
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopGwinSetBuffer);

int MHAL_RGN_GopGwinEnable(u32 gop_id, u32 gwin)
{
	int hw = resolve_hw_gop(gop_id);
	const struct osd_hw_desc *odesc;
	struct rgn_gwin_state *gw;

	if (hw < 0 || gwin >= gop_hw[hw].max_gwins)
		return -1;

	gw = &gop_cache[hw].gwins[gwin];
	if (!gw->enabled) {
		u32 ch = gop_cmdq_ch((u32)hw);

		gw->enabled = 1;
		HalRgnWrite2ByteMsk(gwin_reg_addr((u32)hw, gwin, GWIN_OFF_CTRL),
				    0x0001U, 0x0001U, ch);
		gop_latch_bank(gwin_bank_of((u32)hw, gwin), ch);
	}

	odesc = &osd_hw[gop_id];
	if (!osd_en_cache[gop_id]) {
		osd_en_cache[gop_id] = 1;
		osd_write_blender_hw(odesc, true, odesc->cmdq_ch);
	}

	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopGwinEnable);

int MHAL_RGN_GopGwinDisable(u32 gop_id, u32 gwin)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gop_state *st;
	struct rgn_gwin_state *gw;
	bool others_on = false;
	u32 g;

	if (hw < 0)
		return -1;
	if (gwin >= gop_hw[hw].max_gwins)
		goto out;

	st = &gop_cache[hw];
	gw = &st->gwins[gwin];
	for (g = 0; g < gop_hw[hw].max_gwins; g++)
		others_on |= g != gwin && st->gwins[g].enabled;

	/* The blender goes off with the GOP's last window on. */
	if (gw->enabled && !others_on && osd_en_cache[gop_id]) {
		osd_en_cache[gop_id] = 0;
		osd_write_blender_hw(&osd_hw[gop_id], false, osd_hw[gop_id].cmdq_ch);
	}

	if (gw->enabled) {
		u32 ch = gop_cmdq_ch((u32)hw);

		gw->enabled = 0;
		HalRgnWrite2ByteMsk(gwin_reg_addr((u32)hw, gwin, GWIN_OFF_CTRL),
				    0x0000U, 0x0001U, ch);
		gop_latch_bank(gwin_bank_of((u32)hw, gwin), ch);
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopGwinDisable);

int MHAL_RGN_GopSetColorkey(u32 gop_id, u8 en, u8 r, u8 g, u8 b)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gop_state *st;
	bool en_b = en != 0;

	if (hw < 0)
		return -1;

	/* The enable byte is kept as given: /proc/mrgn/gop shows it so. */
	st = &gop_cache[hw];
	if (st->ck_en != en || st->ck_r != r || st->ck_g != g || st->ck_b != b) {
		u32 ch = gop_cmdq_ch((u32)hw);

		st->ck_en = en;
		st->ck_r = r;
		st->ck_g = g;
		st->ck_b = b;

		HalRgnWrite2ByteMsk(gop_reg_addr((u32)hw, GOP_REG_CTRL),
				    en_b ? 0x0800U : 0x0000U, 0x0800U, ch);
		if (en_b) {
			HalRgnWrite2Byte(gop_reg_addr((u32)hw, GOP_REG_CK_GB),
					 ((u16)g << 8) | b, ch);
			HalRgnWrite2ByteMsk(gop_reg_addr((u32)hw, GOP_REG_CK_R),
					    r, 0x00FFU, ch);
		}
		gop_latch_bank(gop_hw[hw].bank, ch);
	}

	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetColorkey);

int MHAL_RGN_GopSetAlphaType(u32 gop_id, u32 gwin, u32 alpha_mode, u8 const_val)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gwin_state *gw;

	if (hw < 0 || alpha_mode > 1U)
		return -1;
	if (gwin >= gop_hw[hw].max_gwins)
		goto out;

	gw = &gop_cache[hw].gwins[gwin];
	/* Per-pixel alpha takes no value: a new one alone changes nothing. */
	if (gw->alpha_mode != (u8)alpha_mode ||
	    (alpha_mode == 0 && gw->const_alpha != const_val)) {
		gw->alpha_mode = (u8)alpha_mode;
		if (alpha_mode == 0)
			gw->const_alpha = const_val;
		gop_write_alpha_mode((u32)hw, gwin, (u8)alpha_mode, const_val,
				     gop_cmdq_ch((u32)hw));
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetAlphaType);

int MHAL_RGN_GopSetArgb1555AlphaVal(u32 gop_id, u32 gwin, u32 which, u8 val)
{
	int hw = resolve_hw_gop(gop_id);
	struct rgn_gwin_state *gw;
	u8 *slot;

	if (hw < 0 || which > 1U)
		return -1;
	if (gwin >= gop_hw[hw].max_gwins)
		goto out;

	gw = &gop_cache[hw].gwins[gwin];
	slot = (which == 0) ? &gw->const_alpha : &gw->argb1555_a1;
	if (*slot != val) {
		*slot = val;
		if (!gop_is_ui((u32)hw)) {
			u32 ch = gop_cmdq_ch((u32)hw);
			u32 off = (which == 0) ? GWIN_OFF_ALPHA0_SCL : GWIN_OFF_ALPHA1_SCL;

			HalRgnWrite2ByteMsk(gwin_reg_addr((u32)hw, gwin, off),
					    val, 0x00FFU, ch);
			gop_latch_bank(gwin_bank_of((u32)hw, gwin), ch);
		}
	}
out:
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetArgb1555AlphaVal);

int MHAL_RGN_GopSetAlphaZeroOpaque(u32 gop_id, u8 en, u8 const_alpha, u32 fmt)
{
	int hw = resolve_hw_gop(gop_id);
	u32 ch;
	bool invert;

	if (hw < 0)
		return -1;

	if (gop_is_ui((u32)hw))
		invert = (!const_alpha && fmt == RGN_FMT_ARGB1555) ? (en != 0) : (en == 0);
	else
		invert = (en != 0);

	ch = gop_cmdq_ch((u32)hw);
	HalRgnWrite2ByteMsk(gop_reg_addr((u32)hw, GOP_REG_CTRL),
			    invert ? 0x8000U : 0x0000U, 0x8000U, ch);
	gop_latch_bank(gop_hw[hw].bank, ch);
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetAlphaZeroOpaque);

int MHAL_RGN_GopSetOutputFormat(u32 gop_id, u32 yuv)
{
	int hw = resolve_hw_gop(gop_id);
	u32 ch;

	if (hw < 0)
		return -1;

	gop_cache[hw].out_yuv = yuv ? 1U : 0U;
	ch = gop_cmdq_ch((u32)hw);
	HalRgnWrite2ByteMsk(gop_reg_addr((u32)hw, GOP_REG_CTRL),
			    gop_cache[hw].out_yuv ? 0x0400U : 0x0000U,
			    0x0400U, ch);
	gop_latch_bank(gop_hw[hw].bank, ch);
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetOutputFormat);

int MHAL_RGN_GopCheckAvailable(u32 gop_id)
{
	return resolve_hw_gop(gop_id) >= 0 ? 0 : -1;
}
EXPORT_SYMBOL(MHAL_RGN_GopCheckAvailable);

int MHAL_RGN_GetChipCapability(u32 cap_type, u32 fmt)
{
	switch (cap_type) {
	case RGN_CAP_FMT_SUPPORT:
		return fmt < 5U ? 1 : 0;
	case RGN_CAP_OVERLAP:
	case RGN_CAP_XPOS_OVERLAP:
		return 1;
	case RGN_CAP_WIDTH_ALIGN:
	case RGN_CAP_XPOS_ALIGN:
		return fmt < 5U ? 1 : -1;
	case RGN_CAP_PITCH_ALIGN:
		return 16;
	case RGN_CAP_GWIN_COUNT:
		return (int)RGN_GOP_MAX_GWINS;
	default:
		return -1;
	}
}
EXPORT_SYMBOL(MHAL_RGN_GetChipCapability);

int MHAL_RGN_GopSetVideoTimingInfo(u32 gop_id, const struct rgn_timing_cfg *cfg)
{
	int hw = resolve_hw_gop(gop_id);

	if (hw < 0 || !cfg)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetVideoTimingInfo);

int MHAL_RGN_GopSetCscConfig(u32 gop_id, const struct rgn_csc_cfg *cfg)
{
	if (resolve_hw_gop(gop_id) < 0 || !cfg)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetCscConfig);

/* ---- Colour-inverse stubs (no hardware effect on Mercury6) ---- */

int MHAL_RGN_GopSetColorInverseEnable(u32 gop_id, u8 en)
{
	if (gop_id >= RGN_OSD_COUNT)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetColorInverseEnable);

int MHAL_RGN_GopSetColorInverseParam(u32 gop_id, u32 ae_id, const void *cfg)
{
	if (gop_id >= RGN_OSD_COUNT)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetColorInverseParam);

int MHAL_RGN_GopSetColorInverseUpdate(u32 gop_id)
{
	if (gop_id >= RGN_OSD_COUNT)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopSetColorInverseUpdate);

int MHAL_RGN_GopWriteColorInverseData(u32 gop_id, u32 ae_id, u32 len,
				      const u32 *data)
{
	if (gop_id >= RGN_OSD_COUNT)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopWriteColorInverseData);

int MHAL_RGN_GopReadColorInverseData(u32 gop_id, u32 ae_id, u32 len, u32 *data)
{
	if (gop_id >= RGN_OSD_COUNT)
		return -1;
	rgn_bus_flush();
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_GopReadColorInverseData);
