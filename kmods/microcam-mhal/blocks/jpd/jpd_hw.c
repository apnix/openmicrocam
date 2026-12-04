// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * JPD: the NJPD engine — its reset, the read window, the table memory it loads, and one decode programmed.
 * Specification: docs/firmware/components/mhal-jpd.md §4.3, §5.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kernel.h>

#include <mhal/core.h>
#include "jpd.h"

/* banks beside the engine's own */
#define BANK_MIU0		0x1012
#define BANK_MIU1		0x1006
#define BANK_FPGA_MARK		0x1004
#define MIU_GUARD_REG		0x43	/* bit 7: hold the engine's MIU requests during a reset */
#define MIU1_SELECT_REG		0x7a	/* bit 7: the engine's read port selection */


/* T.81 Annex K quantisers, natural order: what the engine gets for a picture with no DQT */
static const u8 q_luma_std[64] = {
	16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29,
	51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121,
	120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
};
static const u8 q_chroma_std[64] = {
	17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
};

/* ---- register access ---- */

u16 nj_rd(u16 bank, u8 reg)
{
	return readw(mhal_riu_direct(bank, reg));
}

void nj_wr(u16 bank, u8 reg, u16 val)
{
	writew(val, mhal_riu_direct(bank, reg));
}

static void nj_bits(u16 bank, u8 reg, u16 mask, bool on)
{
	u16 v = nj_rd(bank, reg);

	nj_wr(bank, reg, on ? v | mask : v & ~mask);
}

static void byte_bits(u16 bank, u8 reg, u8 mask, bool on)
{
	void __iomem *at = mhal_riu_direct(bank, reg);
	u8 v = readb(at);

	writeb(on ? v | mask : v & ~mask, at);
}

static void nj_wr32(u16 bank, u8 reg, u32 val)
{
	nj_wr(bank, reg, val & 0xffff);
	nj_wr(bank, reg + 1, val >> 16);
}

/* ---- reset ---- */

static void miu_guard(bool on)
{
	byte_bits(BANK_MIU0, MIU_GUARD_REG, 0x80, on);
	byte_bits(BANK_MIU1, MIU_GUARD_REG, 0x80, on);
}

static void arb_pulse(u16 bank, u8 bit)
{
	byte_bits(bank, NJ_ARB_RESET, bit, false);
	byte_bits(bank, NJ_ARB_RESET, bit, true);
}

/*
 * The engine reset with its memory requests held: events cleared, the core held in reset and both arbiter ports
 * pulsed, the settings written while it is held (the core's reset leaves them as written), then the core let go.
 */
void nj_reset(u16 bank)
{
	miu_guard(true);
	nj_wr(bank, NJ_EV_CLEAR, 0xfff);
	nj_wr(bank, NJ_CFG0, 0);
	arb_pulse(bank, 0x01);
	arb_pulse(bank, 0x02);

	nj_wr(bank, NJ_CFG1, nj_rd(bank, NJ_CFG1) & 0x0400);
	nj_wr(bank, NJ_CFG2, 0x1702);
	nj_wr(bank, NJ_BURST, (nj_rd(bank, NJ_BURST) & 0xfc00) | 0x10 << 5 | 0x1f);
	nj_wr(bank, NJ_CRC_MODE, 0x200);
	nj_wr(bank, NJ_SPARE0, 0x2fb);
	nj_wr(bank, NJ_EV_MASK, 0xf400);

	nj_bits(bank, NJ_CFG0, 0x10, true);
	miu_guard(false);
}

/* reset, and the output back to plain DRAM writes */
void nj_reset_outputs(u16 bank)
{
	nj_reset(bank);
	nj_bits(bank, NJ_CFG1, 0x8000, false);
	nj_bits(bank, NJ_RING, 0x8000, false);
}

/* the debug bus walked through its selects, as an error leaves it */
void jpd_debug_bus(u16 bank)
{
	u32 sel;

	for (sel = 0; sel <= 0x7b; sel++)
		nj_wr(bank, NJ_DBG_SEL, sel);
	nj_wr(bank, NJ_DBG_SEL, 0xff);
}

/* ---- the read window ---- */

/*
 * The input as two halves the engine reads in turn: the first ends at the window's half, on a 16-byte boundary (an
 * end inside a unit that holds only part of the data can leave the engine short of its last bits); when the
 * entropy-coded data begin past that, the half is stretched to the 16-byte unit holding their first byte.
 */
static void set_read_window(u16 bank, u32 base, u32 size, u32 first)
{
	u32 end0 = ALIGN(base + size / 2, 16) - 1;

	if (first > end0)
		end0 = first | 0xf;
	nj_wr32(bank, NJ_RD_START, first);
	nj_wr32(bank, NJ_RD0_FIRST, base);
	nj_wr32(bank, NJ_RD0_LAST, end0);
	nj_wr32(bank, NJ_RD1_FIRST, end0 + 1);
	nj_wr32(bank, NJ_RD1_LAST, base + size - 1);
}

static void flush(void *va, u32 size)
{
	mhal_mem_flush(va, size);
}

/* ---- table memory ---- */

static u32 comp_index(const struct jpd_pic *p, u8 id)
{
	u32 i;

	for (i = 0; i < p->ncomp; i++)
		if (p->cid[i] == id)
			return i;
	return 0;
}

static u32 huff_symbols(const struct jpd_huff *h)
{
	return h->first[16] + h->count[16];
}

static void fill_groups(u8 *at, const struct jpd_huff *h, u8 base)
{
	u32 l;

	for (l = 1; l <= 16; l++, at += 4) {
		at[0] = h->first[l] + base;
		if (h->count[l]) {
			at[1] = h->lead[l] & 0xff;
			at[2] = h->lead[l] >> 8;
		}
		at[3] = h->count[l] != 0;
	}
}

static u32 fill_symbols(u8 *col, const struct jpd_huff *dc, const struct jpd_huff *ac)
{
	u32 n = 0, i;

	for (i = 0; i < 12 && i < huff_symbols(dc); i++, n++)
		col[4 * n] = dc->sym[i];
	for (i = 0; i < 162 && i < huff_symbols(ac); i++, n++)
		col[4 * n] = ac->sym[i];
	return n;
}

/* the Huffman tables: code groups by length and the symbols, luma / chroma (/ second chroma) */
static void write_huffman(struct jpd_ctx *ctx, u16 bank, u8 *va, u32 pa)
{
	struct jpd_pic *p = &ctx->pic;
	const struct jpd_huff *t[3][2];
	u32 c, n = 2;

	for (c = 0; c < 3; c++) {
		u32 i = comp_index(p, p->ids[c]);

		t[c][0] = &p->huff[p->dc_tab[i]];
		t[c][1] = &p->huff[p->ac_tab[i]];
	}
	if (p->seen & JPD_SEEN_DHT) {
		u32 sets = p->three_tables ? 3 : 2, ny, nc, nr;

		for (c = 0; c < sets; c++) {
			fill_groups(va + JPD_TAB_GROUPS + c * 0x80, t[c][0], 0);
			fill_groups(va + JPD_TAB_GROUPS + c * 0x80 + 0x40, t[c][1], huff_symbols(t[c][0]));
		}
		ny = fill_symbols(va + JPD_TAB_SYMBOLS, t[0][0], t[0][1]);
		nc = fill_symbols(va + JPD_TAB_SYMBOLS + 1, t[1][0], t[1][1]);
		c = p->three_tables ? 2 : 1;
		nr = fill_symbols(va + JPD_TAB_SYMBOLS + 2, t[c][0], t[c][1]);
		n = max3(ny, nc, nr);
		if (!(n & 2))
			n = (n & ~3u) + 2;
	}
	flush(va + JPD_TAB_GROUPS, 0x180);
	nj_bits(bank, NJ_CFG1, 0x1000, true);
	nj_wr32(bank, NJ_GTAB, pa + JPD_TAB_GROUPS);

	flush(va + JPD_TAB_SYMBOLS, n * 4);
	nj_bits(bank, NJ_CFG1, 0x0800, true);
	nj_wr32(bank, NJ_HTAB, pa + JPD_TAB_SYMBOLS);
	nj_wr(bank, NJ_HTAB_LEN, n);
}

/* Cr is decoded with its own quantiser column (J:00[7], kept in the value the decode starts with) when its table is
 * not Cb's */
static bool cr_own_quant(const struct jpd_pic *p)
{
	return p->seen & JPD_SEEN_DQT && p->ncomp >= 3 && p->tq[2] != p->tq[1];
}

/* the quantisers, column by column: Annex K's luma, chroma, chroma for a picture with no DQT; else the frame's first,
 * second and third component's, in the frame's order (a gray picture's one in all three, the second's in the third
 * column when Cr has no own one), all 0 before a frame was read and for a table the picture did not give */
static void write_quant(struct jpd_ctx *ctx, u16 bank, u8 *va, u32 pa)
{
	static const u8 none[64];
	const struct jpd_pic *p = &ctx->pic;
	const u8 *col[3] = { none, none, none };
	u8 *at = va + JPD_TAB_QUANT;
	u32 c, k;

	if (!(p->seen & JPD_SEEN_DQT)) {
		col[0] = q_luma_std;
		col[1] = col[2] = q_chroma_std;
	} else if (p->ncomp) {
		for (c = 0; c < 3 && c < p->ncomp; c++)
			col[c] = p->tq[c] < 4 ? p->qt[p->tq[c]] : none;
		if (p->ncomp == 1)
			col[1] = col[0];
		if (!cr_own_quant(p))
			col[2] = col[1];
	}
	for (k = 0; k < 64; k++, at += 4)
		for (c = 0; c < 3; c++)
			at[c] = col[c][(k & 7) * 8 + (k >> 3)];
	flush(va + JPD_TAB_QUANT, 0x100);
	nj_bits(bank, NJ_CFG1, 0x2000, true);
	nj_wr32(bank, NJ_QTAB, pa + JPD_TAB_QUANT);
}

/* ---- one decode ---- */

/* writes outside the output buffer raise the write-guard event */
static void guard_output(u16 bank, u32 phys, u32 size)
{
	u32 lo = phys >> 3, hi = (phys + size) >> 3;

	nj_wr(bank, NJ_WP_UPPER, hi & 0xffff);
	nj_wr(bank, NJ_WP_UPPER + 1, hi >> 16 & 0x1fff);
	nj_wr(bank, NJ_WP_LOWER, lo & 0xffff);
	nj_wr(bank, NJ_WP_LOWER + 1, (lo >> 16 & 0x1fff) | 0x2000);
}

/*
 * Program the engine for the picture read and start it; 0 or an error code. After the reset: where the output goes,
 * the memory port and the tables the engine loads, then the picture (its size, scale, read window, output, restarts,
 * guard and sampling), the read halves and the start.
 */
int jpd_program(struct jpd_ctx *ctx, u32 in_size)
{
	struct jpd_pic *p = &ctx->pic;
	u16 bank = ctx->dev->bank;
	u32 in = (u32)ctx->in.phys1, out = (u32)ctx->frame.out_phys[0];
	u32 w8, h8, cfg0, ecs = p->p1 - (const u8 *)ctx->in.va1;
	bool imi = ctx->kind == JPD_KIND_IMI, ring = imi || ctx->kind == JPD_KIND_RING, roi;
	u8 *tab_va = ctx->out_va;
	u32 tab = out;

	jpd_events = 0;
	nj_reset(bank);
	/* the decode's CFG0 starts from the reset's state: the table-load bits [8:7] below are not in it */
	cfg0 = nj_rd(bank, NJ_CFG0);

	/* the output: whole frames, a ring of lines, or IMI (the tables then in the intermediate buffer's second half) */
	ctx->mode = imi ? JPD_MODE_IMI : ring ? JPD_MODE_RING : JPD_MODE_FRAME;
	if (imi) {
		tab = (u32)ctx->dev->work.phys + ctx->dev->work.size / 2;
		tab_va = ctx->dev->work.va + ctx->dev->work.size / 2;
	}
	nj_bits(bank, NJ_CFG1, 0x8000, imi);
	nj_bits(bank, NJ_RING, 0x8000, ring);
	if (!p->progressive && ecs >= in_size)
		return JE_NO_MEMORY;

	/* the memory port and the tables; a progressive picture comes as run-length words and needs no Huffman tables */
	byte_bits(BANK_MIU1, MIU1_SELECT_REG, 0x80, true);
	nj_wr(bank, NJ_BURST, nj_rd(bank, NJ_BURST) & ~0x0c00);
	if (!p->progressive) {
		nj_wr(bank, NJ_CFG0, (nj_rd(bank, NJ_CFG0) & ~0x180) | (p->three_tables ? 0x100 : 0) |
		      (cr_own_quant(p) ? 0x80 : 0));
		nj_bits(bank, NJ_CFG1, 0x0400, false);
		nj_bits(bank, NJ_CFG1, 0x0400, true);
		write_huffman(ctx, bank, tab_va, tab);
	}
	write_quant(ctx, bank, tab_va, tab);
	if (!imi)
		flush(ctx->out_va, ctx->frame.out_size);
	nj_wr(bank, NJ_TRIG, NJ_LOAD_TABLES);

	/* the picture as coded (the output size before scaling), and the cut a scaled one gets to its line */
	w8 = (p->out_w << p->scale) / 8;
	h8 = (p->out_h << p->scale) / 8;
	nj_wr(bank, NJ_WIDTH8, w8);
	nj_wr(bank, NJ_HEIGHT8, h8);
	nj_wr(bank, NJ_CFG1, (nj_rd(bank, NJ_CFG1) & ~3) | p->scale);
	roi = p->scale && p->pitch_w != p->aligned_w && !p->progressive;
	if (roi) {
		nj_wr(bank, NJ_ROI_X, 0);
		nj_wr(bank, NJ_ROI_Y, 0);
		nj_wr(bank, NJ_ROI_W, p->pitch_w / 8);
		nj_wr(bank, NJ_ROI_H, h8);
		p->out_w = p->pitch_w >> p->scale;
	}

	/* a progressive picture's run-length words start at the input's start, in place of the bit stream */
	set_read_window(bank, in, in_size, p->progressive ? in : in + ecs);
	if (p->progressive) {
		nj_wr(bank, NJ_CFG2, (nj_rd(bank, NJ_CFG2) & 0xd9fb) | 0x2000);
		nj_bits(bank, NJ_CFG1, 0x40, true);
		nj_bits(bank, NJ_SPARE0, 0x01, false);
	}

	nj_wr32(bank, NJ_WR_START, out);
	if (ring && ctx->lines)
		nj_wr(bank, NJ_RING, (nj_rd(bank, NJ_RING) & ~0x7f) | (ctx->lines & 0x7f));
	if (ctx->kind == JPD_KIND_PROTECTED)
		guard_output(bank, out, ctx->frame.out_size);
	nj_wr(bank, NJ_CLK_GATE, 0xff);
	if (p->restart)
		nj_wr(bank, NJ_RST_INTV, p->restart);

	/* sampling of the first component, chroma present, Cr's own quantiser, restarts, ROI; the register holds ten bits */
	cfg0 |= (p->hs[0] - 1) | (p->vs[0] - 1) << 2;
	if (p->ncomp > 1)
		cfg0 |= 0x08;
	if (cr_own_quant(p))
		cfg0 |= 0x80;
	if (p->restart)
		cfg0 |= 0x20;
	if (roi)
		cfg0 |= 0x40;
	nj_wr(bank, NJ_CFG0, (cfg0 | 0x10) & 0x3ff);

	if (!p->progressive) {
		nj_wr(bank, NJ_TRIG, NJ_HALF0_READY);
		udelay(100);
		nj_wr(bank, NJ_TRIG, NJ_HALF1_READY);
	}
	nj_wr(bank, NJ_TRIG, NJ_GO);
	if (ctx->fpga == 2)
		nj_wr(BANK_FPGA_MARK, 0x00, 0x3333);
	return 0;
}

/* hand the engine the run-length buffer: both halves, or the last part; the engine is given 100 us after the first
 * half */
void jpd_feed_half(u16 bank, bool last, bool both)
{
	nj_wr(bank, NJ_EV_CLEAR, NJ_EV_HALF0_EMPTY | NJ_EV_HALF1_EMPTY);
	if (!last) {
		nj_wr(bank, NJ_TRIG, NJ_HALF0_READY);
		udelay(100);
		nj_wr(bank, NJ_TRIG, NJ_HALF1_READY);
	} else if (both) {
		nj_wr(bank, NJ_TRIG, NJ_HALF0_READY);
		udelay(100);
		nj_wr(bank, NJ_TRIG, NJ_LAST_HALF);
		nj_wr(bank, NJ_TRIG, NJ_HALF1_READY);
	} else {
		nj_wr(bank, NJ_TRIG, NJ_LAST_HALF);
		nj_wr(bank, NJ_TRIG, NJ_HALF0_READY);
		udelay(100);
	}
}
