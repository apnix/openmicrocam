// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * MIPI-DSI transmitter programming (D-PHY bank 1535, DSI MAC bank 1A38,
 * command queue bank 1A39, and LPLL bank 1033) for SigmaStar SSC8836 / Mercury6.
 */
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/math64.h>

#include "pnl_internal.h"

/* The D-PHY's lane control registers, clock lane and data lanes, in bank 1535. */
static const u8 dsi_lane_regs[5] = { 0x06U, 0x0AU, 0x0EU, 0x22U, 0x25U };

/* The D-PHY's fixed settings once powered (1535.03 also takes the clock lane's select). */
static const struct {
	u8 reg;
	u16 val;
} dphy_settings[] = {
	{ 0x01U, 0x0000U }, { 0x03U, 0x0F03U }, { 0x04U, 0x0000U },
	{ 0x08U, 0x0000U }, { 0x0CU, 0x0000U }, { 0x14U, 0x0080U },
	{ 0x1CU, 0xC000U }, { 0x1DU, 0x0080U }, { 0x20U, 0x0000U },
	{ 0x23U, 0x0000U }, { 0x35U, 0x0000U },
};

/* Common parameter view shared by legacy MhalPnlSetMipiDsiConfig and unified MPD. */
struct dsi_params {
	u8 hs_trail, hs_prpr, hs_zero;
	u8 clk_hs_prpr, clk_hs_exit, clk_trail, clk_zero, clk_hs_post;
	u8 da_hs_exit, cont_det;
	u8 lpx, ta_get, ta_sure, ta_go;
	u16 hactive, hpw, hbp, hfp;
	u16 vactive, vpw, vbp, vfp;
	u16 bllp, fps;
	u32 lane_num, pix_fmt, ctrl_mode;
	const u8 *cmd_buf;
	u32 cmd_buf_size;
	u16 data_clk_skew;
	u8 pol_wire[5];
	u8 swap_ch[5];
	u32 packet_type;
	/* the unified call on a link other than DSI: the LPLL keeps the LCD side's pixel clock */
	const struct pnl_slot *lcd_clock;
};

/* Codes the hardware has no setting for read as the ones it falls back to. */
void pnl_dsi_fold_codes(u32 *lane_num, u32 *pix_fmt, u32 *ctrl_mode,
			u32 *packet_type)
{
	if (*lane_num > 4U)
		*lane_num = 0U;
	if (*pix_fmt > PNL_DSI_RGB888)
		*pix_fmt = PNL_DSI_RGB888;
	if (*ctrl_mode > PNL_DSI_BURST)
		*ctrl_mode = PNL_DSI_CMD;
	*packet_type = (*packet_type == PNL_DSI_PKT_GENERIC);
}

/* Lane code 0 drives one lane. */
static u32 dsi_lane_count(u32 lane_num)
{
	return lane_num ? lane_num : 1U;
}

static u32 dsi_lpll_bpp(u32 pix_fmt)
{
	if (pix_fmt == PNL_DSI_RGB565)
		return 16U;
	if (pix_fmt == PNL_DSI_RGB666 || pix_fmt == PNL_DSI_LOOSE_RGB666)
		return 18U;
	return 24U;
}

static u32 dsi_video_bpp(u32 pix_fmt)
{
	if (pix_fmt == PNL_DSI_RGB565)
		return 16U;
	if (pix_fmt == PNL_DSI_RGB666)
		return 18U;
	return 24U;
}

static void dsi_program_lpll(const struct dsi_params *p, bool lp_mode)
{
	u32 htot = lp_mode ? 858U : (u32)p->hactive + p->hpw + p->hbp + p->hfp;
	u32 vtot = lp_mode ? 525U : (u32)p->vactive + p->vpw + p->vbp + p->vfp;
	u32 lanes = dsi_lane_count(p->lane_num);
	u32 bpp = dsi_lpll_bpp(p->pix_fmt);
	/* The bit rate passes 32 bits at rates the PLL still reaches. */
	u64 lane_rate = div_u64((u64)htot * vtot * p->fps * bpp, lanes);

	if (p->lcd_clock) {
		pnl_lcd_program_lpll(p->lcd_clock);
		return;
	}
	/* A rate past 32 bits stays out of the PLL's range, not wrapped. */
	pnl_lpll_program(PNL_BANK_LPLL, (u32)min_t(u64, lane_rate, U32_MAX), true);
}

/*
 * Power the D-PHY, wait for its supply, then set it up: the fixed settings,
 * and on each lane its polarity and which wire it drives.
 */
static void dsi_dphy_power_on(const struct dsi_params *p)
{
	size_t i;

	pnl_wr16(PNL_BANK_DPHY, 0x00U, 0x0001U);
	msleep(100);

	for (i = 0; i < ARRAY_SIZE(dphy_settings); i++) {
		u16 val = dphy_settings[i].val;

		if (dphy_settings[i].reg == 0x03U)
			val |= (p->swap_ch[0] < 6U ? 1U << (p->swap_ch[0] + 2U) : 0U) |
			       0x0080U;
		pnl_wr16(PNL_BANK_DPHY, dphy_settings[i].reg, val);
	}

	for (i = 0; i < ARRAY_SIZE(dsi_lane_regs); i++) {
		u16 wire = p->swap_ch[i];

		pnl_rmw16(PNL_BANK_DPHY, dsi_lane_regs[i], 0x701FU,
			  (wire << 12) | (wire << 2) | (p->pol_wire[i] ? 1U : 0U));
	}
}

static void dsi_set_ctrl_mode(u32 mode)
{
	/* Pulse DSI + D-PHY software reset before switching mode. */
	pnl_wr32(PNL_BANK_DSI_MAC, 0x04U, 0x00000005U);
	pnl_wr32(PNL_BANK_DSI_MAC, 0x04U, 0x00000000U);
	pnl_rmw32(PNL_BANK_DSI_MAC, 0x05U, 0x00000003U, mode);
}

/* The clock lane in HS or LP mode; written only when it changes. */
static void dsi_clock_lane_hs(bool hs)
{
	u32 cur = pnl_rd32(PNL_BANK_DSI_MAC, 0x41U);

	if ((cur & 1U) != (u32)hs)
		pnl_wr32(PNL_BANK_DSI_MAC, 0x41U, (cur & ~1U) | (u32)hs);
}

/* Send the words queued in bank 1A39 and wait (up to 255 us) for the MAC to report them sent. */
static void dsi_send_queued(u32 words)
{
	u32 left = 0xFFU;

	pnl_rmw32(PNL_BANK_DSI_MAC, 0x03U, 2U, 0U);
	pnl_rmw32(PNL_BANK_DSI_MAC, 0x18U, 0x000000FFU, words);
	pnl_rmw32(PNL_BANK_DSI_MAC, 0x00U, 1U, 0U);
	pnl_rmw32(PNL_BANK_DSI_MAC, 0x00U, 1U, 1U);

	do {
		udelay(1);
	} while (!(pnl_rd32(PNL_BANK_DSI_MAC, 0x03U) & 2U) && --left);

	pnl_rmw32(PNL_BANK_DSI_MAC, 0x03U, 2U, 0U);
}

/*
 * One command of the init script: the command byte and nargs arguments. Up to
 * one argument goes in a short packet, more in a long one whose payload is the
 * command byte and the arguments, packed four to a queue word.
 */
static void dsi_send_command(u32 family, u8 cmd, const u8 *args, u8 nargs)
{
	bool generic = family == PNL_DSI_PKT_GENERIC;
	u8 len = nargs + 1U;
	u32 word = 0;
	u8 k;

	if (nargs < 2U) {
		u32 dt = generic ? (nargs ? 0x13U : 0x03U) : (nargs ? 0x15U : 0x05U);

		pnl_wr32(PNL_BANK_DSI_CMDQ, 0x00U, (dt << 8) | ((u32)cmd << 16) |
			 (nargs ? (u32)args[0] << 24 : 0U));
		dsi_send_queued(1U);
		return;
	}

	pnl_wr32(PNL_BANK_DSI_CMDQ, 0x00U,
		 0x02U | ((generic ? 0x29U : 0x39U) << 8) | ((u32)len << 16));
	for (k = 0; k < len; k++) {
		word |= (u32)(k ? args[k - 1U] : cmd) << (8U * (k % 4U));
		if (k % 4U == 3U || k == len - 1U) {
			pnl_wr32(PNL_BANK_DSI_CMDQ, 1U + k / 4U, word);
			word = 0;
		}
	}
	dsi_send_queued(1U + DIV_ROUND_UP(len, 4U));
}

static void dsi_run_cmd_script(u32 family, const u8 *buf, u32 size)
{
	u32 pos = 0;

	while (pos + 2U <= size) {
		u8 cmd = buf[pos];
		u8 cnt = buf[pos + 1U];

		if (cmd == PNL_DSI_MARK_END && cnt == PNL_DSI_MARK_END)
			break;
		if (cmd == PNL_DSI_MARK_DELAY && cnt == PNL_DSI_MARK_DELAY) {
			if (pos + 2U < size)
				msleep(buf[pos + 2U]);
			pos += 3U;
			continue;
		}
		dsi_send_command(family, cmd, &buf[pos + 2U], cnt);
		/* Zero-argument records carry a 1-byte pad in the table ABI. */
		pos += (cnt == 0U) ? 3U : (u32)(cnt + 2U);
	}
}

/* The period of one lane bit (UI) in ps, from the panel timing. */
static u32 dsi_ui_ps(const struct dsi_params *p)
{
	u32 htot = (u32)p->hactive + p->hpw + p->hfp + p->hbp + p->bllp;
	u32 vtot = (u32)p->vactive + p->vpw + p->vfp + p->vbp;
	u32 pixel_khz = (htot * vtot * (u32)p->fps) / 1000U;
	u32 lane_kbps = (pixel_khz * dsi_video_bpp(p->pix_fmt)) /
			dsi_lane_count(p->lane_num);

	return lane_kbps ? (1000000000U / lane_kbps) : 0U;
}

/*
 * A D-PHY time the caller left 0 takes its default: the cycles of the byte
 * clock (cycle ps) that cover total ps, less the cycles already spent of it.
 */
static u8 dsi_cycles(u8 given, u32 total, u32 spent, u32 cycle)
{
	u32 n;

	if (given)
		return given;
	n = DIV_ROUND_UP(total, cycle);
	return (u8)min_t(u32, n > spent ? n - spent : 0U, U8_MAX);
}

static void dsi_program_phy_timing(const struct dsi_params *p)
{
	u32 ui = dsi_ui_ps(p);
	u32 cycle = ui * 8U;
	u32 lanes = dsi_lane_count(p->lane_num);
	/* Low power: LPX and the bus turnaround, in LPX units. */
	u8 lpx = dsi_cycles(p->lpx, 130000U, 0U, cycle);
	u8 ta_go = p->ta_go ? p->ta_go : (u8)(lpx * 4U);
	u8 ta_sure = p->ta_sure ? p->ta_sure : (u8)(lpx * 3U / 2U);
	u8 ta_get = p->ta_get ? p->ta_get : (u8)(lpx * 5U);
	u8 da_hs_exit = p->da_hs_exit ? p->da_hs_exit : (u8)(lpx * 2U);
	/* Data lanes in HS: prepare, then zero filling 200 ns + 10 UI with it, trail. */
	u8 hs_prpr = dsi_cycles(p->hs_prpr, 60000U + ui * 5U, 0U, cycle);
	u8 hs_zero = dsi_cycles(p->hs_zero, 200000U + ui * 10U, hs_prpr, cycle);
	u8 hs_trail = dsi_cycles(p->hs_trail, 60000U + ui * 4U * lanes, 0U, cycle);
	/* Clock lane: prepare, then zero filling 400 ns with it, trail, post, exit. */
	u8 clk_hs_prpr = dsi_cycles(p->clk_hs_prpr, 64000U, 0U, cycle);
	u8 clk_zero = dsi_cycles(p->clk_zero, 400000U, clk_hs_prpr, cycle);
	u8 clk_trail = max_t(u8, dsi_cycles(p->clk_trail, 100000U, 0U, cycle) + 10U, 2U);
	u8 clk_hs_post = dsi_cycles(p->clk_hs_post, 80000U + ui * 52U, 0U, cycle);
	u8 clk_hs_exit = p->clk_hs_exit ? p->clk_hs_exit : (u8)(lpx * 2U);

	pnl_wr32(PNL_BANK_DSI_MAC, 0x44U, lpx | (hs_prpr << 8) | (hs_zero << 16) |
		 ((u32)hs_trail << 24));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x45U, ta_go | (ta_sure << 8) | (ta_get << 16) |
		 ((u32)da_hs_exit << 24));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x46U, p->cont_det | (1U << 8) | (clk_zero << 16) |
		 ((u32)clk_trail << 24));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x47U, clk_hs_prpr | (clk_hs_post << 8) |
		 (clk_hs_exit << 16));
}

/* A horizontal span in bytes on the link, less the overhead of its packet. */
static u32 dsi_span_bytes(u32 pixels, u32 bpp, u32 overhead)
{
	u32 bytes = pixels * bpp / 8U;

	return bytes > overhead ? bytes - overhead : 0U;
}

/* A span register holds at least one byte, in whole words. */
static u32 dsi_span_reg(u32 bytes)
{
	return ALIGN(max(bytes, 1U), 4U);
}

static void dsi_program_video_timing(const struct dsi_params *p)
{
	u32 bpp = dsi_video_bpp(p->pix_fmt);
	/* Sync events and burst send no sync pulse: its time goes to the back porch. */
	bool pulses = p->ctrl_mode != PNL_DSI_SYNC_EVENT &&
		      p->ctrl_mode != PNL_DSI_BURST;
	u32 hsa = pulses ? dsi_span_bytes(p->hpw, bpp, 10U) : 0U;
	u32 hbp = dsi_span_bytes(pulses ? p->hbp : (u32)p->hbp + p->hpw, bpp, 10U);
	/* The front porch also carries the lanes' return to LP and back to HS. */
	u32 lane_turn = ((u32)p->clk_hs_exit + p->lpx + p->hs_prpr + p->hs_zero) *
			dsi_lane_count(p->lane_num);
	u32 hfp = dsi_span_bytes(p->hfp, bpp, 12U);

	hfp = hfp > lane_turn ? hfp - lane_turn : 0U;

	pnl_rmw32(PNL_BANK_DSI_MAC, 0x07U, 0x00033FFFU,
		  (dsi_span_reg(p->hactive * bpp / 8U) & 0x3FFFU) |
		  (p->pix_fmt << 16));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x08U, p->vpw);
	pnl_wr32(PNL_BANK_DSI_MAC, 0x09U, p->vbp);
	pnl_wr32(PNL_BANK_DSI_MAC, 0x0AU, p->vfp);
	pnl_wr32(PNL_BANK_DSI_MAC, 0x0BU, p->vactive);
	pnl_wr32(PNL_BANK_DSI_MAC, 0x14U, dsi_span_reg(hsa));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x15U, dsi_span_reg(hbp));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x16U, dsi_span_reg(hfp));
	pnl_wr32(PNL_BANK_DSI_MAC, 0x17U, ALIGN(dsi_span_bytes(p->bllp, bpp, 6U), 4U));
}

static void dsi_apply_common(const struct pnl_slot *slot,
			     const struct dsi_params *p, bool is_unified)
{
	u8 reg;

	/* Pads, where the block sets them: the DSI group (the legacy call, unless padmux owns the pads); the TTL pads off. */
	if (!is_unified && !mhal_padmux_active()) {
		pnl_wr16(PNL_BANK_CHIPTOP, 0x09U, 0x0000U);
		pnl_wr16(PNL_BANK_CHIPTOP, 0x0FU, 0x0000U);
		pnl_wr16(PNL_BANK_CHIPTOP, 0x0DU,
			 (p->lane_num == 2U) ? 0x2000U : 0x1000U);
	}
	if (mhal_pads_by_block())
		for (reg = 0x38U; reg <= 0x3FU; reg++)
			pnl_wr16(PNL_BANK_CHIPTOP, reg, 0x0000U);

	/* Display path: this timing generator's output to the DSI side. */
	if (slot->slot_id == 0 || slot->slot_id == 1)
		pnl_rmw16(slot->slot_id ? PNL_BANK_OP2_1 : PNL_BANK_OP2_0,
			  0x10U, 0x0004U, 0x0004U);
	if (!is_unified)
		pnl_rmw16(PNL_BANK_DISP_TOP0, 0x32U, 0x0001U, 0x0001U);

	/* Clock: the data-to-clock skew, and the low-power rate for bring-up and commands. */
	pnl_rmw16(PNL_BANK_LPLL, 0x44U, 0xFF00U,
		  (u16)((p->data_clk_skew ? p->data_clk_skew : 7U) << 8));
	dsi_program_lpll(p, true);

	dsi_dphy_power_on(p);
	pnl_rmw32(PNL_BANK_DSI_MAC, 0x06U, 0x0000003CU,
		  ((1U << p->lane_num) - 1U) << 2);

	/* The panel's init commands: the unified call sends them in LP, the legacy one in HS. */
	if (p->cmd_buf && p->cmd_buf_size) {
		dsi_set_ctrl_mode(PNL_DSI_CMD);
		dsi_clock_lane_hs(!is_unified);
		dsi_run_cmd_script(p->packet_type, p->cmd_buf, p->cmd_buf_size);
	}
	dsi_clock_lane_hs(true);

	/* The panel's own clock and timing, then the video stream. */
	dsi_program_lpll(p, false);
	dsi_program_video_timing(p);
	dsi_program_phy_timing(p);
	dsi_set_ctrl_mode(p->ctrl_mode);

	pnl_rmw32(PNL_BANK_DSI_MAC, 0x00U, 1U, 0U);
	pnl_rmw32(PNL_BANK_DSI_MAC, 0x00U, 1U, 1U);
}

bool pnl_dsi_apply_legacy(struct pnl_slot *slot,
			  const struct pnl_dsi_cfg_abi *cfg)
{
	struct dsi_params p;
	bool is_u02;
	int i;

	/* A refused config is still kept, as read back by MhalPnlGetMipiDsiConfig. */
	slot->dsi = *cfg;
	pnl_dsi_fold_codes(&slot->dsi.lane_num, &slot->dsi.pix_fmt,
			   &slot->dsi.ctrl_mode, &slot->dsi.packet_type);
	cfg = &slot->dsi;

	is_u02 = (pnl_rd16(PNL_BANK_PM_TOP, 0x67U) & 0x0100U) != 0U;
	if (slot->create_link != PNL_LINK_MIPI_DSI || cfg->lane_num == 0U ||
	    (!is_u02 && cfg->ctrl_mode == PNL_DSI_BURST))
		return false;

	memset(&p, 0, sizeof(p));
	p.hs_trail = cfg->hs_trail;
	p.hs_prpr = cfg->hs_prpr;
	p.hs_zero = cfg->hs_zero;
	p.clk_hs_prpr = cfg->clk_hs_prpr;
	p.clk_hs_exit = cfg->clk_hs_exit;
	p.clk_trail = cfg->clk_trail;
	p.clk_zero = cfg->clk_zero;
	p.clk_hs_post = cfg->clk_hs_post;
	p.da_hs_exit = cfg->da_hs_exit;
	p.cont_det = cfg->cont_det;
	p.lpx = cfg->lpx;
	p.ta_get = cfg->ta_get;
	p.ta_sure = cfg->ta_sure;
	p.ta_go = cfg->ta_go;
	p.hactive = cfg->hactive;
	p.hpw = cfg->hpw;
	p.hbp = cfg->hbp;
	p.hfp = cfg->hfp;
	p.vactive = cfg->vactive;
	p.vpw = cfg->vpw;
	p.vbp = cfg->vbp;
	p.vfp = cfg->vfp;
	p.bllp = cfg->bllp;
	p.fps = cfg->fps;
	p.lane_num = cfg->lane_num;
	p.pix_fmt = cfg->pix_fmt;
	p.ctrl_mode = cfg->ctrl_mode;
	p.cmd_buf = cfg->cmd_buf;
	p.cmd_buf_size = cfg->cmd_buf_size;
	p.data_clk_skew = cfg->data_clk_skew;
	p.packet_type = cfg->packet_type;
	/* the legacy call carries no lane map: every lane select field is 0 */
	for (i = 0; i < 5; i++)
		p.pol_wire[i] = (cfg->pol_ch[i] == 2U) ? 0U : 1U;

	dsi_apply_common(slot, &p, false);
	return true;
}

static void dsi_params_from_mpd(struct dsi_params *p, const struct pnl_unified_mpd_info *mpd)
{
	int i;

	memset(p, 0, sizeof(*p));
	p->hs_trail = mpd->hs_trail;
	p->hs_prpr = mpd->hs_prpr;
	p->hs_zero = mpd->hs_zero;
	p->clk_hs_prpr = mpd->clk_hs_prpr;
	p->clk_hs_exit = mpd->clk_hs_exit;
	p->clk_trail = mpd->clk_trail;
	p->clk_zero = mpd->clk_zero;
	p->clk_hs_post = mpd->clk_hs_post;
	p->da_hs_exit = mpd->da_hs_exit;
	p->cont_det = mpd->cont_det;
	p->lpx = mpd->lpx;
	p->ta_get = mpd->ta_get;
	p->ta_sure = mpd->ta_sure;
	p->ta_go = mpd->ta_go;
	p->hactive = mpd->hactive;
	p->hpw = mpd->hpw;
	p->hbp = mpd->hbp;
	p->hfp = mpd->hfp;
	p->vactive = mpd->vactive;
	p->vpw = mpd->vpw;
	p->vbp = mpd->vbp;
	p->vfp = mpd->vfp;
	p->bllp = mpd->bllp;
	p->fps = mpd->fps;
	p->lane_num = mpd->lane_num;
	p->pix_fmt = mpd->pix_fmt;
	p->ctrl_mode = mpd->ctrl_mode;
	p->cmd_buf = mpd->cmd_buf;
	p->cmd_buf_size = mpd->cmd_buf_size;
	p->data_clk_skew = mpd->data_clk_skew;
	p->packet_type = mpd->packet_type;
	for (i = 0; i < 5; i++) {
		p->pol_wire[i] = mpd->pol_ch[i] ? 1U : 0U;
		p->swap_ch[i] = mpd->swap_ch[i];
	}
}

void pnl_dsi_apply_unified(const struct pnl_slot *slot,
			   const struct pnl_unified_mpd_info *mpd)
{
	struct dsi_params p;

	dsi_params_from_mpd(&p, mpd);
	if (slot->unified.link_type != PNL_LINK_MIPI_DSI)
		p.lcd_clock = slot;
	dsi_apply_common(slot, &p, true);
}

/* The PLL at the panel's own clock, from the DSI timing alone. */
void pnl_dsi_program_clock(const struct pnl_unified_mpd_info *mpd)
{
	struct dsi_params p;

	dsi_params_from_mpd(&p, mpd);
	dsi_program_lpll(&p, false);
}
