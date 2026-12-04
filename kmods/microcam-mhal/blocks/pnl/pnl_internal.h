// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Internal definitions for the microcam-mhal PNL (LCD / MIPI-DSI) block
 * targeting SigmaStar SSC8836 / Mercury6.
 */
#ifndef PNL_INTERNAL_H
#define PNL_INTERNAL_H

#include <linux/types.h>
#include <linux/io.h>
#include <linux/string.h>

#include <mhal/core.h>
#include <mhal/pads.h>

/* RIU register banks touched by the panel output subsystem. */
#define PNL_BANK_PM_TOP		0x001EU
#define PNL_BANK_CHIPTOP	0x101EU
#define PNL_BANK_LPLL		0x1033U
#define PNL_BANK_DISPPLL	0x1037U
#define PNL_BANK_CLKGEN		0x1038U
#define PNL_BANK_PADTOP		0x103CU
#define PNL_BANK_DISP_TOP0	0x1150U
#define PNL_BANK_OP2_0		0x1151U
#define PNL_BANK_LCD		0x1154U
#define PNL_BANK_LCD_MISC	0x1156U
#define PNL_BANK_OP2_1		0x1161U
#define PNL_BANK_PAD_116D	0x116DU
#define PNL_BANK_DPHY		0x1535U
#define PNL_BANK_DSI_MAC	0x1A38U
#define PNL_BANK_DSI_CMDQ	0x1A39U

/* Panel link codes of the binary ABI this block drives; a code past PNL_LINK_TTL_SPI reads as TTL. */
enum pnl_link_kind {
	PNL_LINK_TTL		= 0,
	PNL_LINK_MIPI_DSI	= 11,
	PNL_LINK_BT656		= 12,
	PNL_LINK_BT601		= 13,
	PNL_LINK_BT1120		= 14,
	PNL_LINK_MCU		= 15,
	PNL_LINK_SRGB		= 16,
	PNL_LINK_TTL_SPI	= 17,
};

/* Public output bit-depth selector values. */
enum pnl_bit_depth {
	PNL_BITS_10		= 0,
	PNL_BITS_6		= 1,
	PNL_BITS_8		= 2,
	PNL_BITS_565		= 3,
};

/* MIPI-DSI operating mode values. */
enum pnl_dsi_ctrl_mode {
	PNL_DSI_CMD		= 0,
	PNL_DSI_SYNC_PULSE	= 1,
	PNL_DSI_SYNC_EVENT	= 2,
	PNL_DSI_BURST		= 3,
};

/* MIPI-DSI pixel packing formats. */
enum pnl_dsi_pix_fmt {
	PNL_DSI_RGB565		= 0,
	PNL_DSI_RGB666		= 1,
	PNL_DSI_LOOSE_RGB666	= 2,
	PNL_DSI_RGB888		= 3,
};

/* MIPI-DSI packet header family selector. */
enum pnl_dsi_pkt_family {
	PNL_DSI_PKT_DCS		= 0,
	PNL_DSI_PKT_GENERIC	= 1,
};

/* MIPI-TX-DSI clock in clkgen: gate bit (set = clock off) and mux index. */
#define PNL_REG_CLK_DSI		0x5EU
#define PNL_CLK_DSI_GATE	0x0100U
#define PNL_CLK_DSI_MUX_SHIFT	10
#define PNL_CLK_DSI_MUX_MASK	0x1C00U

/* Special markers inside command tables. */
#define PNL_DSI_MARK_DELAY	0xFEU
#define PNL_DSI_MARK_END	0xFFU
#define PNL_MCU_MARK_DELAY	0xFFFFFEU
#define PNL_MCU_MARK_END	0xFFFFFFU

/* ---- Binary ABI structures exchanged with mi_panel / mi_disp ---- */

struct pnl_legacy_param_abi {
	const char *panel_name;		/* +0x00 (not copied by Get) */
	u16 align_pad0;			/* +0x04 (not copied by Get) */
	u8 dither;			/* +0x06 */
	u32 link_type;			/* +0x08 */
	u8 dual_port;			/* +0x0C */
	u8 swap_port;			/* +0x0D */
	u8 swap_odd_ml;			/* +0x0E */
	u8 swap_even_ml;		/* +0x0F */
	u8 swap_odd_rb;			/* +0x10 */
	u8 swap_even_rb;		/* +0x11 */
	u8 swap_lvds_pol;		/* +0x12 */
	u8 swap_lvds_ch;		/* +0x13 */
	u8 pdp_10bit;			/* +0x14 */
	u8 lvds_ti_mode;		/* +0x15 */
	u8 dclk_delay;			/* +0x16 */
	u8 inv_dclk;			/* +0x17 */
	u8 inv_de;			/* +0x18 */
	u8 inv_hsync;			/* +0x19 */
	u8 inv_vsync;			/* +0x1A */
	u8 dclk_cur;			/* +0x1B */
	u8 de_cur;			/* +0x1C */
	u8 odd_data_cur;		/* +0x1D */
	u8 even_data_cur;		/* +0x1E */
	u16 on_timing1;			/* +0x20 */
	u16 on_timing2;			/* +0x22 */
	u16 off_timing1;		/* +0x24 */
	u16 off_timing2;		/* +0x26 */
	u16 hsync_width;		/* +0x28 */
	u16 hsync_bp;			/* +0x2A */
	u16 vsync_width;		/* +0x2C */
	u16 vsync_bp;			/* +0x2E */
	u16 hstart;			/* +0x30 */
	u16 vstart;			/* +0x32 */
	u16 width;			/* +0x34 */
	u16 height;			/* +0x36 */
	u16 max_htotal;			/* +0x38 */
	u16 htotal;			/* +0x3A */
	u16 min_htotal;			/* +0x3C */
	u16 max_vtotal;			/* +0x3E */
	u16 vtotal;			/* +0x40 */
	u16 min_vtotal;			/* +0x42 */
	u16 max_dclk;			/* +0x44 */
	u16 dclk;			/* +0x46 */
	u16 min_dclk;			/* +0x48 */
	u16 ssc_step;			/* +0x4A */
	u16 ssc_span;			/* +0x4C */
	u8 pwm_per_l;			/* +0x4E */
	u8 pwm_per_h;			/* +0x4F */
	u8 pwm_duty;			/* +0x50 */
	u8 deinter_mode;		/* +0x51 */
	u32 aspect_ratio;		/* +0x54 */
	u16 lvds_tx_swap;		/* +0x58 */
	u32 ti_bit_mode;		/* +0x5C */
	u32 output_bit_mode;		/* +0x60 */
	u8 swap_r;			/* +0x64 */
	u8 swap_g;			/* +0x65 */
	u8 swap_b;			/* +0x66 */
	u8 swap_ml;			/* +0x67 */
	u8 double_clk;			/* +0x68 */
	u32 max_set;			/* +0x6C */
	u32 min_set;			/* +0x70 */
	u32 out_timing_mode;		/* +0x74 */
	u8 noise_dith;			/* +0x78 */
	u32 ch[5];			/* +0x7C..+0x8F */
	u32 packet_type;		/* +0x90 */
};

struct pnl_dsi_cfg_abi {
	u8 hs_trail;			/* +0x00 */
	u8 hs_prpr;			/* +0x01 */
	u8 hs_zero;			/* +0x02 */
	u8 clk_hs_prpr;			/* +0x03 */
	u8 clk_hs_exit;			/* +0x04 */
	u8 clk_trail;			/* +0x05 */
	u8 clk_zero;			/* +0x06 */
	u8 clk_hs_post;			/* +0x07 */
	u8 da_hs_exit;			/* +0x08 */
	u8 cont_det;			/* +0x09 */
	u8 lpx;				/* +0x0A */
	u8 ta_get;			/* +0x0B */
	u8 ta_sure;			/* +0x0C */
	u8 ta_go;			/* +0x0D */
	u16 hactive;			/* +0x0E */
	u16 hpw;			/* +0x10 */
	u16 hbp;			/* +0x12 */
	u16 hfp;			/* +0x14 */
	u16 vactive;			/* +0x16 */
	u16 vpw;			/* +0x18 */
	u16 vbp;			/* +0x1A */
	u16 vfp;			/* +0x1C */
	u16 bllp;			/* +0x1E */
	u16 fps;			/* +0x20 */
	u32 lane_num;			/* +0x24 */
	u32 pix_fmt;			/* +0x28 */
	u32 ctrl_mode;			/* +0x2C */
	u8 *cmd_buf;			/* +0x30 */
	u32 cmd_buf_size;		/* +0x34 */
	u8 sync_calibrate;		/* +0x38 */
	u16 vir_hsync_st;		/* +0x3A */
	u16 vir_hsync_end;		/* +0x3C */
	u16 vsync_ref;			/* +0x3E */
	u16 data_clk_skew;		/* +0x40 */
	u8 pol_ch[5];			/* +0x42..+0x46 */
	u32 packet_type;		/* +0x48 */
};

struct pnl_timing_abi {
	u16 hsw;			/* +0x00 */
	u16 hbp;			/* +0x02 */
	u16 hfp;			/* +0x04 */
	u16 vsw;			/* +0x06 */
	u16 vbp;			/* +0x08 */
	u16 vfp;			/* +0x0A */
	u16 hstart;			/* +0x0C */
	u16 vstart;			/* +0x0E */
	u16 width;			/* +0x10 */
	u16 height;			/* +0x12 */
	u16 htotal;			/* +0x14 */
	u16 vtotal;			/* +0x16 */
	u16 dclk;			/* +0x18 */
};

/* Step and span when given, else computed from modulation (kHz) and deviation (1/1000). */
struct pnl_ssc_abi {
	u8 enable;
	u16 step;			/* +0x02 */
	u16 span;			/* +0x04 */
	u16 modulation;			/* +0x06 */
	u16 deviation;			/* +0x08 */
};

struct pnl_power_abi {
	u8 on;
};

struct pnl_bl_onoff_abi {
	u8 on;
};

struct pnl_bl_level_abi {
	u16 duty;
	u16 period;
};

struct pnl_drv_current_abi {
	u16 val;
};

struct pnl_test_pat_abi {
	u8 enable;
	u16 r;
	u16 g;
	u16 b;
};

struct pnl_unified_tgn_timing {
	u16 hsw;			/* +0x00 */
	u16 hbp;			/* +0x02 */
	u16 vsw;			/* +0x04 */
	u16 vbp;			/* +0x06 */
	u16 hstart;			/* +0x08 */
	u16 vstart;			/* +0x0A */
	u16 hactive;			/* +0x0C */
	u16 vactive;			/* +0x0E */
	u16 htotal;			/* +0x10 */
	u16 vtotal;			/* +0x12 */
	u32 dclk_hz;			/* +0x14 */
};

struct pnl_unified_mcu_info {
	u32 hactive;			/* +0x00 */
	u32 vactive;			/* +0x04 */
	u8 wr_cnt;			/* +0x08 */
	u8 cs_lead_rw;			/* +0x09 */
	u8 rs_lead_cs;			/* +0x0A */
	u32 mcu_type;			/* +0x0C */
	u32 bus_cfg;			/* +0x10 */
	u32 *init_cmd;			/* +0x14 */
	u32 init_cmd_size;		/* +0x18 */
	u32 *auto_cmd;			/* +0x1C */
	u32 auto_cmd_size;		/* +0x20 */
};

struct pnl_unified_mpd_info {
	u8 hs_trail;			/* +0x00 */
	u8 hs_prpr;			/* +0x01 */
	u8 hs_zero;			/* +0x02 */
	u8 clk_hs_prpr;			/* +0x03 */
	u8 clk_hs_exit;			/* +0x04 */
	u8 clk_trail;			/* +0x05 */
	u8 clk_zero;			/* +0x06 */
	u8 clk_hs_post;			/* +0x07 */
	u8 da_hs_exit;			/* +0x08 */
	u8 cont_det;			/* +0x09 */
	u8 lpx;				/* +0x0A */
	u8 ta_get;			/* +0x0B */
	u8 ta_sure;			/* +0x0C */
	u8 ta_go;			/* +0x0D */
	u16 hactive;			/* +0x0E */
	u16 hpw;			/* +0x10 */
	u16 hbp;			/* +0x12 */
	u16 hfp;			/* +0x14 */
	u16 vactive;			/* +0x16 */
	u16 vpw;			/* +0x18 */
	u16 vbp;			/* +0x1A */
	u16 vfp;			/* +0x1C */
	u16 bllp;			/* +0x1E */
	u16 fps;			/* +0x20 */
	u32 lane_num;			/* +0x24 */
	u32 pix_fmt;			/* +0x28 */
	u32 ctrl_mode;			/* +0x2C */
	u8 *cmd_buf;			/* +0x30 */
	u32 cmd_buf_size;		/* +0x34 */
	u8 sync_calibrate;		/* +0x38 */
	u16 vir_hsync_st;		/* +0x3A */
	u16 vir_hsync_end;		/* +0x3C */
	u16 vsync_ref;			/* +0x3E */
	u16 data_clk_skew;		/* +0x40 */
	u8 pol_ch[5];			/* +0x42..+0x46 */
	u8 swap_ch[5];			/* +0x47..+0x4B */
	u32 packet_type;		/* +0x4C */
};

struct pnl_unified_param_abi {
	const char *panel_name;		/* +0x00 */
	u32 link_type;			/* +0x04 */
	u8 flag_tgn_timing;		/* +0x08 */
	u8 flag_tgn_polarity;		/* +0x09 */
	u8 flag_tgn_rgb_swap;		/* +0x0A */
	u8 flag_tgn_bit_mode;		/* +0x0B */
	u8 flag_tgn_fixed_dclk;		/* +0x0C */
	u8 flag_tgn_ssc;		/* +0x0D */
	u8 flag_tgn_padmux;		/* +0x0E */
	u8 flag_mcu_phase;		/* +0x0F */
	u8 flag_mcu_polarity;		/* +0x10 */
	u8 flag_mcu_rs_pol;		/* +0x11 */
	u8 flag_mcu_config;		/* +0x12 */
	u8 flag_rgb_data;		/* +0x13 */
	u8 flag_rgb_delta;		/* +0x14 */
	u8 flag_mpd;			/* +0x15 */
	struct pnl_unified_tgn_timing tgn;	/* +0x18..+0x2F */
	u32 gap_30;			/* +0x30..+0x33 (untouched by Get) */
	u8 inv_dclk;			/* +0x34 */
	u8 inv_de;			/* +0x35 */
	u8 inv_hsync;			/* +0x36 */
	u8 inv_vsync;			/* +0x37 */
	u8 swap_r;			/* +0x38 */
	u8 swap_g;			/* +0x39 */
	u8 swap_b;			/* +0x3A */
	u8 swap_ml;			/* +0x3B */
	u32 output_bit_mode;		/* +0x3C */
	u32 fixed_dclk;			/* +0x40 */
	u16 gap_44;			/* +0x44..+0x45 (untouched by Get) */
	u16 ssc_step;			/* +0x46 */
	u16 ssc_span;			/* +0x48 */
	u16 padmux;			/* +0x4A */
	u8 mcu_phase;			/* +0x4C */
	u8 mcu_polarity;		/* +0x4D */
	u8 mcu_rs_pol;			/* +0x4E */
	struct pnl_unified_mcu_info mcu;	/* +0x50..+0x73 */
	u8 rgb_dswap;			/* +0x74 */
	u32 rgb_dtype;			/* +0x78 */
	u32 delta_odd;			/* +0x7C */
	u32 delta_even;			/* +0x80 */
	struct pnl_unified_mpd_info mpd;	/* +0x84..+0xD3 */
};

/* ---- Per-instance runtime state ---- */

#define PNL_MAX_SLOTS		2

struct pnl_slot {
	bool in_use;
	u8 slot_id;			/* the timing generator, 0 or 1 */
	u32 create_link;

	struct pnl_timing_abi timing;
	struct pnl_dsi_cfg_abi dsi;
	struct pnl_unified_param_abi unified;
};

/* ---- Direct RIU accessors ---- */

static inline void pnl_wr8(u16 bank, u8 reg, u8 val)
{
	writeb_relaxed(val, mhal_riu_direct(bank, reg));
}

static inline u16 pnl_rd16(u16 bank, u8 reg)
{
	return readw_relaxed(mhal_riu_direct(bank, reg));
}

static inline void pnl_wr16(u16 bank, u8 reg, u16 val)
{
	writew_relaxed(val, mhal_riu_direct(bank, reg));
}

static inline void pnl_rmw16(u16 bank, u8 reg, u16 mask, u16 val)
{
	void __iomem *addr = mhal_riu_direct(bank, reg);
	u16 cur = readw_relaxed(addr);

	writew_relaxed((cur & ~mask) | (val & mask), addr);
}

static inline u32 pnl_rd32(u16 bank, u8 reg)
{
	return readl_relaxed(mhal_riu_direct(bank, reg));
}

static inline void pnl_wr32(u16 bank, u8 reg, u32 val)
{
	writel_relaxed(val, mhal_riu_direct(bank, reg));
}

static inline void pnl_rmw32(u16 bank, u8 reg, u32 mask, u32 val)
{
	void __iomem *addr = mhal_riu_direct(bank, reg);
	u32 cur = readl_relaxed(addr);

	writel_relaxed((cur & ~mask) | (val & mask), addr);
}

/* Core slot lookup shared with dual-PLL selection. */
bool pnl_sibling_is_dsi(const struct pnl_slot *slot);

/* LCD / LPLL / MCU hardware programming (pnl_lcd.c). */
void pnl_hw_init_pads(void);
void pnl_hw_disable_rgb(void);
void pnl_lpll_program(u16 pll_bank, u32 hz, bool dsi);
void pnl_lcd_program_lpll(const struct pnl_slot *slot);
void pnl_lcd_apply_timing(u16 hsw, u16 hbp, u16 vsw, u16 vbp,
			  u16 hact, u16 vact, u16 htt, u16 vtt,
			  bool bt_hbp_mode);
bool pnl_lcd_set_ssc(const struct pnl_slot *slot, const struct pnl_ssc_abi *in);
void pnl_lcd_apply_test_pattern(const struct pnl_slot *slot,
				const struct pnl_test_pat_abi *pat);
void pnl_lcd_apply_unified(const struct pnl_slot *slot);

/* MIPI-DSI hardware programming (pnl_dsi.c). */
void pnl_dsi_fold_codes(u32 *lane_num, u32 *pix_fmt, u32 *ctrl_mode,
			u32 *packet_type);
bool pnl_dsi_apply_legacy(struct pnl_slot *slot,
			  const struct pnl_dsi_cfg_abi *cfg);
void pnl_dsi_apply_unified(const struct pnl_slot *slot,
			   const struct pnl_unified_mpd_info *mpd);
void pnl_dsi_program_clock(const struct pnl_unified_mpd_info *mpd);

/* pnl_core.c */
void *DrvPnlOsMemAlloc(u32 size);
void DrvPnlOsMemRelease(void *ptr);
u8 MhalPnlCreateInstanceEx(void **ctx_out, u32 link_type, u16 id);
u8 MhalPnlCreateInstance(void **ctx_out, u32 link_type);
u8 MhalPnlDestroyInstance(void *ctx);
u8 MhalPnlSetParamConfig(void *ctx, void *cfg);
u8 MhalPnlGetParamConfig(void *ctx, void *cfg);
u8 MhalPnlSetMipiDsiConfig(void *ctx, void *cfg);
u8 MhalPnlGetMipiDsiConfig(void *ctx, void *cfg);
u8 MhalPnlSetSscConfig(void *ctx, void *cfg);
u8 MhalPnlSetTimingConfig(void *ctx, void *cfg);
u8 MhalPnlGetTimingConfig(void *ctx, void *cfg);
u8 MhalPnlSetPowerConfig(void *ctx, void *cfg);
u8 MhalPnlGetPowerConfig(void *ctx, void *cfg);
u8 MhalPnlSetBackLightOnOffConfig(void *ctx, void *cfg);
u8 MhalPnlGetBackLightOnOffConfig(void *ctx, void *cfg);
u8 MhalPnlSetBackLightLevelConfig(void *ctx, void *cfg);
u8 MhalPnlGetBackLightLevelConfig(void *ctx, void *cfg);
u8 MhalPnlSetDrvCurrentConfig(void *ctx, void *cfg);
u8 MhalPnlSetTestPatternConfig(void *ctx, void *cfg);
u8 MhalPnlSetDebugLevel(void *level);
u8 MhalPnlSetUnifiedParamConfig(void *ctx, void *cfg);
u8 MhalPnlGetUnifiedParamConfig(void *ctx, void *cfg);

#endif /* PNL_INTERNAL_H */
