// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * LCD timing generator, LPLL/DISPPLL synthesizer, padmux, RGB/BT/SRGB output,
 * test pattern, and Intel 8080 / Motorola 6800 MCU panel control for Mercury6.
 */
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/math64.h>

#include "pnl_internal.h"

/* ---- LPLL / DISPPLL synthesizer ---- */

/* The loop dividers (41..43) and the synthesizer's gain over its output divider. */
struct pnl_lpll_set {
	u16 r41, r42, r43;
	u8 gain, div;
};

/* The pixel clock's bands, each from the next one's top up to its own; a DSI lane runs at eight times them. */
#define PNL_LPLL_FLOOR_HZ	12500000U
static const struct {
	u32 top_hz;
	struct pnl_lpll_set set;
} pnl_lpll_bands[] = {
	{  25000000U, { 0x0420U, 0x0083U, 0x0003U,  2U,  8U } },
	{  50000000U, { 0x0420U, 0x0043U, 0x0002U,  4U,  8U } },
	{ 100000000U, { 0x0420U, 0x0042U, 0x0001U,  8U,  8U } },
	{ 187500000U, { 0x0420U, 0x0041U, 0x0000U, 16U,  8U } },
};

/* The HD panel clocks 74.25 and 148.5 MHz have settings of their own. */
static const struct pnl_lpll_set pnl_lpll_74m25 = { 0x0B10U, 0x0042U, 0x0001U, 22U, 16U };
static const struct pnl_lpll_set pnl_lpll_148m5 = { 0x0B10U, 0x0041U, 0x0000U, 22U,  8U };

static const struct pnl_lpll_set *pnl_lpll_pick(u32 hz, u32 per_pixel)
{
	size_t i;

	if (per_pixel == 1U && hz == 74250000U)
		return &pnl_lpll_74m25;
	if (per_pixel == 1U && hz == 148500000U)
		return &pnl_lpll_148m5;
	if (hz <= PNL_LPLL_FLOOR_HZ * per_pixel)
		return NULL;
	for (i = 0; i < ARRAY_SIZE(pnl_lpll_bands); i++)
		if (hz <= pnl_lpll_bands[i].top_hz * per_pixel)
			return &pnl_lpll_bands[i].set;
	return NULL;
}

/* DISPPLL (1037) when a TTL instance shares the chip with DSI, else the LPLL (1033). */
static u16 pnl_pll_bank(const struct pnl_slot *slot)
{
	if (slot && slot->create_link == PNL_LINK_TTL && pnl_sibling_is_dsi(slot))
		return PNL_BANK_DISPPLL;
	return PNL_BANK_LPLL;
}

/*
 * The PLL for a clock: a panel's pixel clock, or a DSI lane's bit rate (dsi). The SET word is the
 * synthesizer's 432 MHz reference times 2^19 and the gain, over the clock in 125 kHz steps of the pixel.
 */
void pnl_lpll_program(u16 pll_bank, u32 hz, bool dsi)
{
	u32 per_pixel = dsi ? 8U : 1U;
	const struct pnl_lpll_set *set = pnl_lpll_pick(hz, per_pixel);
	u32 steps = hz / (125000U * per_pixel);
	u32 word;

	if (!set || !steps)
		return;
	word = (u32)div_u64((u64)432U * (524288U * 8U / set->div) * set->gain, steps);

	pnl_wr16(pll_bank, 0x40U, 0x2201U);
	pnl_wr16(pll_bank, 0x41U, set->r41);
	pnl_wr16(pll_bank, 0x42U, set->r42);
	pnl_wr16(pll_bank, 0x43U, set->r43);
	pnl_wr16(pll_bank, 0x48U, (u16)word);
	pnl_wr16(pll_bank, 0x49U, (u16)((word >> 16) & 0xFFU));
	pnl_wr16(pll_bank, 0x4AU, 0x0001U);
	pnl_wr16(pll_bank, 0x4BU, 0x0000U);
}

/* The LPLL of the LCD side, from the unified timing's pixel clock. */
void pnl_lcd_program_lpll(const struct pnl_slot *slot)
{
	pnl_lpll_program(pnl_pll_bank(slot), slot->unified.tgn.dclk_hz, false);
}

/* ---- Shared pad & OP2 helpers ---- */

/* All pads in off; where the pads are pinctrl's, the panel has none in the device tree: it is not wired here. */
void pnl_hw_init_pads(void)
{
	if (!mhal_pads_by_block()) {
		pr_warn_once("pnl: no panel pads in the device tree\n");
		return;
	}
	pnl_wr16(PNL_BANK_CHIPTOP, 0x50U, 0x0000U);
	pnl_wr16(PNL_BANK_PAD_116D, 0x71U, 0x0000U);
}

void pnl_hw_disable_rgb(void)
{
	pnl_rmw16(PNL_BANK_LCD, 0x18U, 0x0001U, 0x0000U);
}

static bool pnl_op2_bank(const struct pnl_slot *slot, u16 *bank_out)
{
	if (!slot)
		return false;
	if (slot->slot_id == 0) {
		*bank_out = PNL_BANK_OP2_0;
		return true;
	}
	if (slot->slot_id == 1) {
		*bank_out = PNL_BANK_OP2_1;
		return true;
	}
	return false;
}

/* ---- LCD timing generator (bank 1154 + 1156.23) ---- */

void pnl_lcd_apply_timing(u16 hsw, u16 hbp, u16 vsw, u16 vbp,
			  u16 hact, u16 vact, u16 htt, u16 vtt,
			  bool bt_hbp_mode)
{
	u32 pixels = (u32)hact * (u32)vact;
	u16 h_porch = (u16)(htt - hact);
	u16 v_porch = (u16)(vtt - vact);
	u16 hbp_reg = bt_hbp_mode ? h_porch : (u16)(hsw + hbp);
	u16 vsw_m1 = (u16)(vsw - 1U);
	u16 hsw_m1 = (u16)(hsw - 1U);

	pnl_rmw16(PNL_BANK_LCD, 0x12U, 0x03FFU, (u16)(vsw + vbp));
	pnl_rmw16(PNL_BANK_LCD, 0x13U, 0x03FFU, v_porch);
	pnl_rmw16(PNL_BANK_LCD, 0x14U, 0x03FFU, hbp_reg);
	pnl_rmw16(PNL_BANK_LCD, 0x15U, 0x03FFU, h_porch);
	pnl_wr16(PNL_BANK_LCD, 0x16U, (u16)(((vsw_m1 & 0xFFU) << 8) | (hsw_m1 & 0xFFU)));
	pnl_rmw16(PNL_BANK_LCD, 0x24U, 0x1FFFU, hact);
	pnl_rmw16(PNL_BANK_LCD, 0x25U, 0x1FFFU, vact);
	pnl_wr16(PNL_BANK_LCD, 0x38U, (u16)(pixels & 0xFFFFU));
	pnl_wr16(PNL_BANK_LCD, 0x39U, (u16)((pixels >> 16) & 0xFFFFU));
	/* the generator runs once its timing stands */
	pnl_rmw16(PNL_BANK_LCD_MISC, 0x23U, 0x0010U, 0x0010U);
}

/* ---- Test pattern generator (OP2 bank .1B / .1C) ---- */

void pnl_lcd_apply_test_pattern(const struct pnl_slot *slot,
				const struct pnl_test_pat_abi *pat)
{
	u16 bank;

	if (!pnl_op2_bank(slot, &bank))
		return;

	/* .1B holds green and blue, .1C red with the enable on top */
	pnl_wr16(bank, 0x1BU, (u16)(((pat->g & 0xFFU) << 8) | (pat->b & 0xFFU)));
	pnl_rmw16(bank, 0x1CU, 0x80FFU, (u16)((pat->enable ? 0x8000U : 0U) | (pat->r & 0xFFU)));
}

/* ---- Link prototype, RGB format, swap, bit-depth, padmux, SSC ---- */

static bool pnl_is_bt_link(u32 link)
{
	return link == PNL_LINK_BT656 || link == PNL_LINK_BT601 ||
	       link == PNL_LINK_BT1120;
}

/* Wire encoding of rgb_dtype (indices 0..19) for RGB/SRGB links. */
static const u8 pnl_rgb_dtype_wire[20] = {
	0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U,
	0x08U, 0x09U, 0x0AU, 0x0BU, 0x0CU, 0x0DU,
	0x0FU, 0x1FU, 0x2FU, 0x3FU,
	0x0FU, 0x1FU, 0x2FU, 0x3FU,
};

/* The data type goes out whether or not the caller flagged it. */
static u16 pnl_resolve_rgb_dtype(u32 link, u32 dtype)
{
	if (link == PNL_LINK_BT656 || link == PNL_LINK_BT601) {
		return (dtype >= 13U && dtype <= 19U) ?
		       (u16)(0x20U | (dtype - 12U)) : 0x0020U;
	}
	if (link == PNL_LINK_BT1120) {
		return (dtype >= 13U && dtype <= 19U) ?
		       (u16)(0x10U | (dtype - 12U)) : 0x0010U;
	}
	return (dtype < ARRAY_SIZE(pnl_rgb_dtype_wire)) ?
	       pnl_rgb_dtype_wire[dtype] : 0x0000U;
}

/*
 * The output's protocol: 1154.10 picks the parallel output (2) or the MCU bus (0), .19 the data
 * swap and type, .60 the BT framing bits; the RGB output goes on last.
 */
static void pnl_apply_link_proto(const struct pnl_unified_param_abi *cfg)
{
	u16 swap = cfg->rgb_dswap ? 0x0040U : 0x0000U;
	u16 bt_mask = 0x8104U, bt = 0x0000U;

	switch (cfg->link_type) {
	case PNL_LINK_TTL:
	case PNL_LINK_TTL_SPI:
		break;
	case PNL_LINK_BT656:
		bt_mask |= 0x0200U;
		bt = 0x8200U;
		break;
	case PNL_LINK_BT601:
		bt = 0x0004U;
		break;
	case PNL_LINK_BT1120:
		bt_mask |= 0x0200U;
		bt = 0x8300U;
		break;
	case PNL_LINK_SRGB:
		bt_mask = 0U;
		break;
	case PNL_LINK_MCU:
		pnl_rmw16(PNL_BANK_LCD, 0x10U, 0x0047U, 0x0040U);
		pnl_rmw16(PNL_BANK_LCD, 0x19U, 0x0040U, swap);
		pnl_rmw16(PNL_BANK_DISP_TOP0, 0x25U, 0x0010U, 0x0010U);
		pnl_rmw16(PNL_BANK_LCD_MISC, 0x32U, 0x0003U, 0x0001U);
		return;
	default:
		pnl_rmw16(PNL_BANK_LCD, 0x19U, 0x0040U, swap);
		return;
	}
	pnl_rmw16(PNL_BANK_LCD, 0x10U, 0x0047U, 0x0042U);
	pnl_rmw16(PNL_BANK_LCD, 0x19U, 0x007FU,
		  swap | pnl_resolve_rgb_dtype(cfg->link_type, cfg->rgb_dtype));
	if (bt_mask)
		pnl_rmw16(PNL_BANK_LCD, 0x60U, bt_mask, bt);
	pnl_rmw16(PNL_BANK_LCD, 0x18U, 0x0001U, 0x0001U);
}

static u16 pnl_encode_swap_ch(u8 ch)
{
	return (ch >= 1U && ch <= 3U) ? (u16)ch : 0U;
}

static void pnl_apply_rgb_swap(const struct pnl_slot *slot,
			       u8 ch_r, u8 ch_g, u8 ch_b, u8 swap_ml)
{
	u16 bank;
	u16 rgb;

	if (!pnl_op2_bank(slot, &bank))
		return;

	rgb = (u16)((pnl_encode_swap_ch(ch_r) << 4) |
		    (pnl_encode_swap_ch(ch_g) << 2) |
		    pnl_encode_swap_ch(ch_b));
	pnl_rmw16(bank, 0x7EU, 0x013FU, (u16)(rgb | (swap_ml ? 0x0100U : 0x0000U)));
}

static void pnl_apply_bit_depth(const struct pnl_slot *slot, u32 mode)
{
	u16 bank;
	u16 bits;

	if (!pnl_op2_bank(slot, &bank))
		return;

	if (mode == PNL_BITS_6)
		bits = 0x0040U;
	else if (mode == PNL_BITS_8 || mode == PNL_BITS_10)
		bits = 0x0000U;
	else
		bits = 0x0080U;
	pnl_rmw16(bank, 0x7EU, 0x00C0U, bits);
}

/* The spread: its span, then the step with the enable (bank 1033 also when DISPPLL drives the panel). */
static void pnl_ssc_write(bool enable, u16 step, u16 span)
{
	pnl_rmw16(PNL_BANK_LPLL, 0x4FU, 0x3FFFU, span & 0x3FFFU);
	pnl_rmw16(PNL_BANK_LPLL, 0x4EU, 0x8FFFU,
		  (u16)((enable ? 0x8000U : 0x0000U) | (step & 0x0FFFU)));
}

/*
 * The SSC call on its own: step and span as given, or from a modulation of at least 15 kHz
 * and a deviation against the PLL's SET word. The enable and both fields are written in
 * every case, on bank 1033.
 */
bool pnl_lcd_set_ssc(const struct pnl_slot *slot, const struct pnl_ssc_abi *in)
{
	u16 step = in->step, span = in->span;

	if (!step || !span) {
		u16 bank = pnl_pll_bank(slot);
		u32 set_val, period;

		if (!in->modulation || !in->deviation || in->modulation < 15U)
			return false;
		set_val = pnl_rd16(bank, 0x48U) | ((u32)pnl_rd16(bank, 0x49U) << 16);
		period = (432000U / in->modulation) << 17;
		span = set_val ? (u16)(period / set_val) : 0U;
		step = span ? (u16)((u32)div_u64((u64)set_val * in->deviation, 1000U) / span) : 0U;
	}
	pnl_ssc_write(in->enable, step, span);
	return true;
}

/* MCU bus-width class for padmux and bus register encoding. */
static int pnl_mcu_bus_width_group(u32 bus_cfg)
{
	if (bus_cfg <= 2U)
		return 16;
	if ((bus_cfg >= 3U && bus_cfg <= 7U) || bus_cfg == 14U || bus_cfg == 15U)
		return 8;
	if (bus_cfg >= 8U && bus_cfg <= 13U)
		return 18;
	return 0;
}

static void pnl_apply_padmux(const struct pnl_unified_param_abi *cfg)
{
	u16 pm = cfg->padmux;
	int mcu_grp;

	switch (cfg->link_type) {
	case PNL_LINK_TTL:
	case PNL_LINK_TTL_SPI:
		pnl_rmw16(PNL_BANK_PADTOP, 0x6CU, 0x0737U, pm);
		break;
	case PNL_LINK_BT656:
		pnl_rmw16(PNL_BANK_PADTOP, 0x60U, 0x0030U,
			  (u16)((pm & 0x03U) << 4));
		break;
	case PNL_LINK_BT601:
		pnl_rmw16(PNL_BANK_PADTOP, 0x72U, 0x0030U,
			  (u16)((pm & 0x03U) << 4));
		break;
	case PNL_LINK_BT1120:
		pnl_rmw16(PNL_BANK_PADTOP, 0x72U, 0x0003U, (u16)(pm & 0x03U));
		break;
	case PNL_LINK_SRGB:
		/*
		 * 8-bit SRGB uses mask 0x0300; all other output modes (10-bit,
		 * 6-bit, and 565) use mask 0x1000.
		 */
		if (cfg->output_bit_mode == PNL_BITS_8)
			pnl_rmw16(PNL_BANK_PADTOP, 0x74U, 0x0300U,
				  (u16)((pm & 0x03U) << 8));
		else
			pnl_rmw16(PNL_BANK_PADTOP, 0x74U, 0x1000U,
				  (u16)((pm & 0x01U) << 12));
		break;
	case PNL_LINK_MCU:
		mcu_grp = pnl_mcu_bus_width_group(cfg->mcu.bus_cfg);
		if (mcu_grp == 16)
			pnl_rmw16(PNL_BANK_PADTOP, 0x78U, 0x000CU,
				  (u16)((pm & 0x03U) << 2));
		else if (mcu_grp == 8)
			pnl_rmw16(PNL_BANK_PADTOP, 0x78U, 0x0003U,
				  (u16)(pm & 0x03U));
		else if (mcu_grp == 18)
			pnl_rmw16(PNL_BANK_PADTOP, 0x78U, 0x0030U,
				  (u16)((pm & 0x03U) << 4));
		break;
	default:
		break;
	}
}

/* ---- MCU 8080 / 6800 command & bus control ---- */

/* A command word in slot n (0..6) of 1154.40..4D, low half first. */
static void pnl_mcu_put_word(u32 n, u32 word)
{
	pnl_wr16(PNL_BANK_LCD, (u8)(0x40U + 2U * n), (u16)(word & 0xFFFFU));
	pnl_wr16(PNL_BANK_LCD, (u8)(0x41U + 2U * n), (u16)(word >> 16));
}

static void pnl_mcu_trigger(bool is_cmd)
{
	/*
	 * Set the trigger bit in 1154.08 directly without an initial clear;
	 * clear 1154.0D only when the matching status bit in 1154.0B is high.
	 */
	u16 sta_bit = is_cmd ? 0x0004U : 0x0002U;
	u16 ctl_bit = is_cmd ? 0x0010U : 0x0004U;

	if (pnl_rd16(PNL_BANK_LCD, 0x0BU) & sta_bit)
		pnl_rmw16(PNL_BANK_LCD, 0x0DU, sta_bit, sta_bit);
	pnl_rmw16(PNL_BANK_LCD, 0x00U, ctl_bit, ctl_bit);
	pnl_rmw16(PNL_BANK_LCD, 0x08U, sta_bit, sta_bit);
}

/*
 * The MCU panel: its bus and frame registers in order, then with the output on the init records
 * one by one (a command in slot 1, data in slot 0, each triggered), the output off, the RS line
 * turned for the frame, and the auto-sent records loaded and started.
 */
static void pnl_mcu_apply_config(const struct pnl_unified_mcu_info *mcu, u8 rs_pol)
{
	u32 pixels = mcu->hactive * mcu->vactive;
	u16 bus_mask = 0x0000U, bus = 0x0000U, kinds = 0x0000U;
	u32 i, n = 0;

	if (mcu->mcu_type <= 1U) {
		bus_mask |= 0x0040U;
		bus |= mcu->mcu_type ? 0x0040U : 0x0000U;
	}
	switch (pnl_mcu_bus_width_group(mcu->bus_cfg)) {
	case 16:
		bus_mask |= 0x0003U;
		bus |= 0x0001U;
		break;
	case 8:
		bus_mask |= 0x0003U;
		break;
	case 18:
		bus_mask |= 0x0003U;
		bus |= 0x0002U;
		break;
	}

	pnl_rmw16(PNL_BANK_LCD, 0x10U, 0x0043U, 0x0040U);
	pnl_rmw16(PNL_BANK_LCD, 0x24U, 0x1FFFU, (u16)mcu->hactive);
	pnl_rmw16(PNL_BANK_LCD, 0x25U, 0x1FFFU, (u16)mcu->vactive);
	pnl_wr16(PNL_BANK_LCD, 0x38U, (u16)(pixels & 0xFFFFU));
	pnl_wr16(PNL_BANK_LCD, 0x39U, (u16)(pixels >> 16));
	pnl_rmw16(PNL_BANK_LCD, 0x3AU, 0x0002U, 0x0002U);
	pnl_rmw16(PNL_BANK_LCD, 0x3CU, 0x0002U, 0x0002U);
	if (bus_mask)
		pnl_rmw16(PNL_BANK_LCD, 0x50U, bus_mask, bus);
	pnl_rmw16(PNL_BANK_LCD, 0x51U, 0x0001U, 0x0001U);
	/* bit 4 of the bus word marks bus 6 alone */
	pnl_wr16(PNL_BANK_LCD, 0x52U, (u16)((mcu->bus_cfg & ~0x0010U) | (mcu->bus_cfg == 6U ? 0x0010U : 0U)));
	pnl_wr8(PNL_BANK_LCD, 0x58U, mcu->rs_lead_cs);
	pnl_wr8(PNL_BANK_LCD, 0x5AU, mcu->cs_lead_rw);
	pnl_wr8(PNL_BANK_LCD, 0x5CU, mcu->wr_cnt);

	pnl_rmw16(PNL_BANK_LCD, 0x18U, 0x0001U, 0x0001U);
	for (i = 0; mcu->init_cmd && i < mcu->init_cmd_size; i += 2U) {
		u32 word = mcu->init_cmd[i];
		u32 kind = mcu->init_cmd[i + 1U];
		bool cmd = kind == 1U;

		if (word == PNL_MCU_MARK_END)
			break;
		if (word == PNL_MCU_MARK_DELAY) {
			msleep(kind);
			continue;
		}
		pnl_mcu_put_word(cmd ? 1U : 0U, word);
		pnl_rmw16(PNL_BANK_LCD, 0x4EU, cmd ? 0x0003U : 0x0001U, cmd ? 0x0003U : 0x0000U);
		pnl_mcu_trigger(cmd);
	}
	pnl_rmw16(PNL_BANK_LCD, 0x18U, 0x0001U, 0x0000U);
	pnl_rmw16(PNL_BANK_LCD, 0x51U, 0x0008U, rs_pol ? 0x0000U : 0x0008U);

	if (mcu->auto_cmd_size > 14U)
		return;
	for (i = 0; mcu->auto_cmd && i < mcu->auto_cmd_size; i += 2U, n++) {
		pnl_mcu_put_word(n, mcu->auto_cmd[i]);
		/* a record's kind is its low byte */
		if ((u8)mcu->auto_cmd[i + 1U])
			kinds |= (u16)(1U << n);
	}
	if (n)
		pnl_rmw16(PNL_BANK_LCD, 0x4EU, (u16)((1U << n) - 1U), kinds);
	pnl_rmw16(PNL_BANK_LCD, 0x00U, 0x0040U, 0x0040U);
	pnl_wr16(PNL_BANK_LCD, 0x5EU, (u16)(n & 0x07U));
}

/* ---- Unified parameter application ---- */

void pnl_lcd_apply_unified(const struct pnl_slot *slot)
{
	const struct pnl_unified_param_abi *cfg = &slot->unified;

	pnl_apply_link_proto(cfg);

	/* a DSI panel has no LCD timing: its PLL runs from the DSI timing */
	if (cfg->flag_tgn_timing && cfg->link_type == PNL_LINK_MIPI_DSI) {
		pnl_dsi_program_clock(&cfg->mpd);
	} else if (cfg->flag_tgn_timing) {
		pnl_lcd_apply_timing(cfg->tgn.hsw, cfg->tgn.hbp,
				     cfg->tgn.vsw, cfg->tgn.vbp,
				     cfg->tgn.hactive, cfg->tgn.vactive,
				     cfg->tgn.htotal, cfg->tgn.vtotal,
				     pnl_is_bt_link(cfg->link_type));
		pnl_lcd_program_lpll(slot);
	}

	if (cfg->flag_tgn_polarity)
		pnl_rmw16(PNL_BANK_LCD, 0x18U, 0x0038U,
			  (u16)((cfg->inv_dclk ? 0x0008U : 0U) |
				(cfg->inv_vsync ? 0x0010U : 0U) |
				(cfg->inv_hsync ? 0x0020U : 0U)));

	if (cfg->flag_tgn_rgb_swap)
		pnl_apply_rgb_swap(slot, cfg->swap_r, cfg->swap_g,
				   cfg->swap_b, cfg->swap_ml);

	if (cfg->flag_tgn_bit_mode)
		pnl_apply_bit_depth(slot, cfg->output_bit_mode);

	if (cfg->flag_tgn_ssc)
		pnl_ssc_write(true, cfg->ssc_step, cfg->ssc_span);
	else
		pnl_rmw16(PNL_BANK_LPLL, 0x4EU, 0x8000U, 0x0000U);

	if (cfg->flag_tgn_padmux && mhal_pads_by_block())
		pnl_apply_padmux(cfg);

	if (cfg->flag_mcu_phase)
		pnl_rmw16(PNL_BANK_LCD, 0x50U, 0x0010U,
			  cfg->mcu_phase ? 0x0010U : 0x0000U);

	if (cfg->flag_mcu_polarity)
		pnl_rmw16(PNL_BANK_LCD, 0x50U, 0x0020U,
			  cfg->mcu_polarity ? 0x0020U : 0x0000U);

	if (cfg->flag_mcu_rs_pol)
		pnl_rmw16(PNL_BANK_LCD, 0x51U, 0x0008U,
			  (cfg->mcu_rs_pol == 1U) ? 0x0008U : 0x0000U);

	if (cfg->flag_mcu_config)
		pnl_mcu_apply_config(&cfg->mcu, cfg->mcu_rs_pol);

	if (cfg->flag_rgb_delta)
		pnl_rmw16(PNL_BANK_LCD, 0x1BU, 0x00FDU,
			  (u16)(0x0001U | ((cfg->delta_odd & 0x07U) << 2) |
				((cfg->delta_even & 0x07U) << 5)));

	if (cfg->flag_mpd)
		pnl_dsi_apply_unified(slot, &cfg->mpd);
}
