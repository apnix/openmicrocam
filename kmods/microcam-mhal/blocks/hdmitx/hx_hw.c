// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter registers: power, PHY, mutes, colour conversion, the
 * DTOP timing generator, audio clock regeneration, drive current, clock.
 * Specification: docs/firmware/components/mhal-hdmitx.md §4.1, §4.2, §4.4–§4.7, §5.1.
 */
#include <linux/bitops.h>
#include <linux/io.h>

#include <mhal/core.h>
#include "hdmitx.h"

/* While set, every register write of the block is dropped. */
bool hx_reg_frozen;

u16 hx_rd(u16 bank, u8 reg)
{
	return readw(mhal_riu_direct(bank, reg));
}

void hx_wr(u16 bank, u8 reg, u16 val)
{
	if (!hx_reg_frozen)
		writew(val, mhal_riu_direct(bank, reg));
}

void hx_rmw(u16 bank, u8 reg, u16 mask, u16 val)
{
	hx_wr(bank, reg, (hx_rd(bank, reg) & ~mask) | (val & mask));
}

/* One byte of a bank by its byte index (register * 2 + high byte). */
void hx_wr8(u16 bank, u8 idx, u8 val)
{
	if (!hx_reg_frozen)
		writeb(val, (u8 __iomem *)mhal_riu_direct(bank, idx >> 1) + (idx & 1));
}

static void hx_bit(u16 bank, u8 reg, u16 bit, bool on)
{
	hx_rmw(bank, reg, bit, on ? bit : 0);
}

void hx_power(bool on)
{
	hx_bit(HX_DTOP, HX_R_PWR, BIT(0), on);
	hx_bit(HX_ATOP, HX_R_PD0, BIT(0), !on);
	hx_bit(HX_ATOP, HX_R_PD1, BIT(0), !on);
	hx_rmw(HX_ATOP, HX_R_PD2, 0x1F, on ? 0 : 0x1F);
}

/* The one-time start-up values of the PHY and the two DTOP start bits. */
void hx_start_bits(void)
{
	hx_tgen_clear();
	if (!hx_rd(HX_ATOP, 0x19))
		hx_wr(HX_ATOP, 0x19, 0x1B1A);
	if (!hx_rd(HX_ATOP, 0x1A))
		hx_wr(HX_ATOP, 0x1A, 0x1A19);
	if (!(hx_rd(HX_ATOP, 0x38) & 0xFF))
		hx_rmw(HX_ATOP, 0x38, 0xFF, 0x1A);
	hx_rmw(HX_DTOP, HX_R_INIT, 0x3, 0x3);
}

void hx_tmds(bool on)
{
	hx_rmw(HX_ATOP, HX_R_TMDS, 0xFF, on ? 0xF0 : 0);
}

bool hx_tmds_enabled(void)
{
	return (hx_rd(HX_ATOP, HX_R_TMDS) & 0xFF) != 0;
}

/* Video mute: the three TMDS channel mutes, then the global bit. */
void hx_video_mute(bool mute)
{
	hx_bit(HX_DTOP, HX_R_CHMUTE, 0x38, mute);
	hx_bit(HX_DTOP, HX_R_MODE, BIT(13), mute);
}

void hx_audio_mute(bool mute)
{
	hx_bit(HX_DTOP, HX_R_MODE, BIT(12), mute);
}

/* AV mute travels in the general control packet, which stays enabled. */
void hx_avmute_bit(bool on)
{
	hx_bit(HX_DTOP, HX_R_MODE, BIT(14), on);
	hx_pkt_enable(HX_PK_GC, true);
}

void hx_csc(u8 sel)
{
	hx_rmw(HX_DTOP, HX_R_CSC, 0x0F, sel);
}

void hx_hdmi_bit(bool hdmi)
{
	hx_bit(HX_DTOP, HX_R_MODE, BIT(0), hdmi);
}

void hx_island(bool on)
{
	hx_rmw(HX_DTOP, HX_R_ISLAND, 0xFF, on ? 0x21 : 0);
}

void hx_sync_polarity(u8 timing)
{
	hx_bit(HX_DTOP, HX_R_SYNCPOL, 0x0C, hx_modes[timing].flags & HX_SYNC_NEG);
}

/* Load the timing generator for a mode; false when it has no values for it. */
bool hx_tgen_load(u8 timing)
{
	const struct hx_tgen *g;

	if (timing >= HX_T_COUNT || !hx_tgen[timing].h_total)
		return false;
	g = &hx_tgen[timing];
	hx_wr(HX_DTOP, 0x10, g->h_total);
	hx_wr(HX_DTOP, 0x11, g->v_total);
	hx_wr(HX_DTOP, 0x12, 0);
	hx_wr(HX_DTOP, 0x13, g->hsync_end);
	hx_wr(HX_DTOP, 0x14, 0);
	hx_wr(HX_DTOP, 0x15, g->vsync_end);
	hx_wr(HX_DTOP, 0x16, g->h_act_start);
	hx_wr(HX_DTOP, 0x17, g->h_act_end);
	hx_wr(HX_DTOP, 0x18, g->v_act_start);
	hx_wr(HX_DTOP, 0x19, g->v_act_end);
	return true;
}

/* The sync starts at zero and the high bytes of the 8-bit ends, before any mode is loaded. */
void hx_tgen_clear(void)
{
	hx_wr(HX_DTOP, 0x12, 0);
	hx_wr(HX_DTOP, 0x14, 0);
	hx_rmw(HX_DTOP, 0x13, 0xFF00, 0);
	hx_rmw(HX_DTOP, 0x15, 0xFF00, 0);
	hx_rmw(HX_DTOP, 0x18, 0xFF00, 0);
}

/* Audio sample layout (2 or 8 channels) and clock regeneration for a rate: CTS and N, their high nibbles together. */
void hx_audio_regs(u8 rate, u8 ch)
{
	const struct hx_acr *a = &hx_acr_tab[rate & 7];

	hx_rmw(HX_DTOP, HX_R_MODE, 0x0F02, ch == 8 ? 0x0F02 : 0);
	hx_rmw(HX_DTOP, HX_R_ASF, 0x0F, 0);
	hx_wr(HX_DTOP, HX_R_ACR_CTS, a->cts & 0xFFFF);
	hx_wr(HX_DTOP, HX_R_ACR_N, a->n & 0xFFFF);
	hx_rmw(HX_DTOP, HX_R_ACR_HI, 0xFF, ((a->n >> 16) << 4) | (a->cts >> 16));
}

void hx_pkt_enable(u8 bits, bool on)
{
	hx_rmw(HX_DTOP, HX_R_PKTEN, bits, on ? bits : 0);
}

void hx_pkt_ready(u8 bits, bool on)
{
	hx_rmw(HX_DTOP, HX_R_PKTRDY, bits, on ? bits : 0);
}

/*
 * Tap 1 / tap 2 currents of the four TMDS lanes and the three power-down
 * fields. An all-zero set is never written: DISP's per-timing PHY table
 * stays in force then.
 */
void hx_drive_current(const u8 cur[11])
{
	int i;

	for (i = 0; i < 11; i++)
		if (cur[i])
			break;
	if (i == 11)
		return;
	for (i = 0; i < 4; i++)
		hx_rmw(HX_ATOP, HX_R_DRV_T1A + i, 0x3F3F,
		       ((u16)cur[2 * i + 1] << 8) | cur[2 * i]);
	hx_rmw(HX_ATOP, HX_R_PD_DRV, 0x0FFF,
	       ((u16)(cur[10] & 0xF) << 8) | ((cur[9] & 0xF) << 4) | (cur[8] & 0xF));
}

void hx_drive_current_read(u8 cur[11])
{
	u16 v;
	int i;

	for (i = 0; i < 4; i++) {
		v = hx_rd(HX_ATOP, HX_R_DRV_T1A + i);
		cur[2 * i] = v & 0x3F;
		cur[2 * i + 1] = (v >> 8) & 0x3F;
	}
	v = hx_rd(HX_ATOP, HX_R_PD_DRV);
	cur[8] = v & 0xF;
	cur[9] = (v >> 4) & 0xF;
	cur[10] = (v >> 8) & 0xF;
}

/* The 432 MHz clock: CLKGEN 1038:48 high byte, bit 8 gate, bits 10..11 source. */
void hx_clk_reg(bool on, u8 mux)
{
	hx_rmw(HX_CLKGEN, HX_R_CLK, 0x0D00, (on ? 0 : BIT(8)) | ((u16)(mux & 3) << 10));
}

void hx_clk_reg_read(bool *on, u8 *mux)
{
	u16 v = hx_rd(HX_CLKGEN, HX_R_CLK);

	*on = !(v & BIT(8));
	*mux = (v >> 10) & 3;
}

/* Take the hot-plug line as an input. */
void hx_hpd_take(void)
{
	mhal_line_take(&hx.hpd);
	mhal_line_in(&hx.hpd);
}

/* The hot-plug line by its pad, as a caller names it. */
void hx_hpd_pin(u8 pin)
{
	mhal_line_set_pad(&hx.hpd, pin);
	hx_hpd_take();
}

/*
 * Sink state: bit 1 = TMDS clock lines sensed (Rx sense), bit 0 = hot-plug
 * pin high. With hot-plug detection switched off the sink counts as present.
 */
u8 hx_rx_status(void)
{
	u8 st = 0;

	if (!(hx_rd(HX_ATOP, HX_R_RXSENSE) & 0xCCCC))
		st |= 2;
	if (mhal_line_level(&hx.hpd))
		st |= 1;
	return hx.hpd_detect ? st : 3;
}
