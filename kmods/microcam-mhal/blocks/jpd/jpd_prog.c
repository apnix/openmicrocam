// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * JPD: progressive JPEGs. The engine decodes only sequential data, so the CPU decodes every scan into coefficient
 * buffers (T.81 G.1.2) and then hands the engine the coefficients as run-length words, the input buffer serving as
 * the engine's two read halves. Specification: docs/firmware/components/mhal-jpd.md §4.4, §6.6.
 */
#include <linux/kernel.h>
#include <linux/string.h>

#include <mhal/core.h>
#include "jpd.h"


#define FEED_POLLS		1000002
#define RESTART_SEARCH		0x600

/* ---- bits ---- */

/* two more bytes whenever 16 bits or fewer are left: the reading runs up to four bytes ahead of the decoding */
static void refill(struct jpd_pic *p)
{
	while (p->avail <= 16) {
		u32 hi = jpd_next_byte(p);

		p->acc = p->acc << 16 | hi << 8 | jpd_next_byte(p);
		p->avail += 16;
	}
}

static u32 bits(struct jpd_pic *p, u32 n)
{
	u32 v;

	if (!n)
		return 0;
	v = p->acc >> (p->avail - n) & ((1u << n) - 1);
	p->avail -= n;
	refill(p);
	return v;
}

static int huff_sym(struct jpd_pic *p, u32 t)
{
	const struct jpd_fast *f = &p->fast[t];
	s32 word = bits(p, 1);
	u32 l = 1;

	while (l <= 16 && word > f->maxcode[l]) {
		word = word << 1 | bits(p, 1);
		l++;
	}
	if (l > 16)
		return 0;
	return p->huff[t].sym[(u8)(f->valoff[l] + word)];
}

static int extend(u32 v, u32 n)
{
	return n && v < 1u << (n - 1) ? (int)v - (1 << n) + 1 : (int)v;
}

/* ---- coefficient buffers ---- */

static int coefs_open(struct jpd_ctx *ctx, struct jpd_coefs *cb, u32 bw, u32 bh, u32 per_block)
{
	cb->bw = bw;
	cb->bh = bh;
	cb->per_block = per_block;
	cb->data = jpd_pool_get(ctx, bw * bh * per_block * sizeof(s16));
	return cb->data ? 0 : JE_NO_MEMORY;
}

static s16 *coefs_at(struct jpd_ctx *ctx, struct jpd_coefs *cb, u32 x, u32 y)
{
	if (x < cb->bw && y < cb->bh)
		return cb->data + (y * cb->bw + x) * cb->per_block;
	ctx->err = JE_TOO_WIDE;
	jpd_pic_free(&ctx->pic);
	return NULL;
}

/* ---- the four kinds of block decoding (1: done, 0: the scan stops) ---- */

typedef int (*block_fn)(struct jpd_ctx *ctx, u32 c, u32 x, u32 y);

/* is the block past the picture's coded blocks (counted on the coded size, as the encoder did) */
static bool past_coded(const struct jpd_pic *p, u32 x, u32 y)
{
	return x > ((p->width + 7u) >> 3) - 1 || y > ((p->height + 7u) >> 3) - 1;
}

static int dc_first(struct jpd_ctx *ctx, u32 c, u32 x, u32 y)
{
	struct jpd_pic *p = &ctx->pic;
	s16 *co = coefs_at(ctx, &p->dcs[c], x, y);
	int s;

	if (!co)
		return 0;
	s = huff_sym(p, p->dc_tab[c]);
	if (s)
		s = extend(bits(p, s), s);
	p->dc_last[c] += s;
	co[0] = p->dc_last[c] << p->al;
	return 1;
}

static int dc_refine(struct jpd_ctx *ctx, u32 c, u32 x, u32 y)
{
	struct jpd_pic *p = &ctx->pic;
	s16 *co;

	if (!bits(p, 1))
		return 1;
	co = coefs_at(ctx, &p->dcs[c], x, y);
	if (!co)
		return 0;
	co[0] |= 1 << p->al;
	return 1;
}

static int ac_first(struct jpd_ctx *ctx, u32 c, u32 x, u32 y)
{
	struct jpd_pic *p = &ctx->pic;
	s16 *co;
	u32 k;

	if (past_coded(p, x, y))
		return 1;
	if (p->eob_run) {
		p->eob_run--;
		return 1;
	}
	co = coefs_at(ctx, &p->acs[c], x, y);
	if (!co)
		return 0;
	for (k = p->ss; k <= p->se; k++) {
		int s = huff_sym(p, p->ac_tab[c]);
		u32 run = s >> 4;

		s &= 15;
		if (s) {
			k += run;
			if (k > 63)
				goto bad;
			co[k] = extend(bits(p, s), s) << p->al;
		} else if (run == 15) {
			k += 15;
			if (k > 63)
				goto bad;
		} else {
			p->eob_run = (1 << run) + bits(p, run) - 1;
			break;
		}
	}
	return 1;
bad:
	ctx->err = JE_DECODE;
	return 0;
}

/* one correction bit for a coefficient already non-zero */
static void correct(struct jpd_pic *p, s16 *co, int up, int down)
{
	if (*co && bits(p, 1) && !(*co & up))
		*co += *co >= 0 ? up : down;
}

static int ac_refine(struct jpd_ctx *ctx, u32 c, u32 x, u32 y)
{
	struct jpd_pic *p = &ctx->pic;
	s16 *co = coefs_at(ctx, &p->acs[c], x, y);
	int up = 1 << p->al, down = -1 << p->al;
	u32 k = p->ss;

	if (past_coded(p, x, y))
		return 1;
	if (!co)
		return 0;
	if (!p->eob_run) {
		for (; k <= p->se; k++) {
			int s = huff_sym(p, p->ac_tab[c]);
			int run = s >> 4;

			s &= 15;
			if (s) {
				if (s != 1) {
					ctx->err = JE_DECODE;
					return 0;
				}
				s = bits(p, 1) ? up : down;
			} else if (run != 15) {
				p->eob_run = (1 << run) + bits(p, run);
				break;
			}
			/* walk to the run's end: correct the non-zero ones, count the zero ones */
			do {
				if (co[k])
					correct(p, &co[k], up, down);
				else if (--run < 0)
					break;
				k++;
			} while (k <= p->se);
			if (s && k < 64)
				co[k] = s;
		}
	}
	if (p->eob_run) {
		for (; k <= p->se; k++)
			correct(p, &co[k], up, down);
		p->eob_run--;
	}
	return 1;
}

/* ---- scans ---- */

/* the blocks a walk visits: MCUs across and down, and per block of one MCU its component and the block it is,
 * x = MCU column * sx + dx, y = MCU row * sy + dy */
struct jpd_plan {
	u16 cols, rows;
	u8 n;
	struct {
		u8 comp, dx, dy, sx, sy;
	} blk[10];
};

/* a walk over the components comps[]: one alone goes block by block, several go in MCUs (T.81 A.2); counted on the
 * output size */
static void plan_walk(const struct jpd_pic *p, const u8 *comps, u32 n, struct jpd_plan *w)
{
	u32 hmax = 1, vmax = 1, i, dx, dy;

	for (i = 0; i < p->ncomp; i++) {
		hmax = max_t(u32, hmax, p->hs[i]);
		vmax = max_t(u32, vmax, p->vs[i]);
	}
	w->n = 0;
	if (n == 1) {
		u32 c = comps[0];

		w->cols = DIV_ROUND_UP(DIV_ROUND_UP(p->out_w * p->hs[c], hmax), 8);
		w->rows = DIV_ROUND_UP(DIV_ROUND_UP(p->out_h * p->vs[c], vmax), 8);
		w->blk[0].comp = c;
		w->blk[0].dx = w->blk[0].dy = 0;
		w->blk[0].sx = w->blk[0].sy = 1;
		w->n = 1;
		return;
	}
	w->cols = DIV_ROUND_UP(DIV_ROUND_UP(p->out_w, 8), hmax);
	w->rows = DIV_ROUND_UP(DIV_ROUND_UP(p->out_h, 8), vmax);
	for (i = 0; i < n; i++) {
		u32 c = comps[i];

		for (dy = 0; dy < p->vs[c]; dy++)
			for (dx = 0; dx < p->hs[c] && w->n < ARRAY_SIZE(w->blk); dx++) {
				w->blk[w->n].comp = c;
				w->blk[w->n].dx = dx;
				w->blk[w->n].dy = dy;
				w->blk[w->n].sx = p->hs[c];
				w->blk[w->n].sy = p->vs[c];
				w->n++;
			}
	}
}

/* a scan or a restart interval begins: predictions and the EOB run cleared, the bits read afresh */
static void interval_start(struct jpd_pic *p)
{
	memset(p->dc_last, 0, sizeof(p->dc_last));
	p->eob_run = 0;
	p->rst_left = p->restart;
	p->avail = 0;
	refill(p);
}

static int scan_start(struct jpd_pic *p, struct jpd_plan *w)
{
	int err = jpd_scan_tables(p);

	if (err)
		return err;
	plan_walk(p, p->scan, p->nscan, w);
	p->rst_next = 0;
	interval_start(p);
	return 0;
}

static int take_restart(struct jpd_pic *p)
{
	int n, c = 0;

	for (n = RESTART_SEARCH; n > 0; n--)
		if (jpd_take(p) == 0xff)
			break;
	for (; n > 0; n--) {
		c = jpd_take(p);
		if (c != 0xff)
			break;
	}
	/* a restart marker missing or out of turn ends the picture */
	if (!n || c != 0xd0 + p->rst_next)
		return JE_BAD_RESTART;
	p->rst_next = (p->rst_next + 1) & 7;
	interval_start(p);
	return 0;
}

/* calls each for every block of the plan, MCU by MCU; restarts: the scan's restart markers are taken between MCUs */
static int walk_blocks(struct jpd_ctx *ctx, const struct jpd_plan *w, block_fn each, bool restarts)
{
	struct jpd_pic *p = &ctx->pic;
	u32 row, col, b;

	for (row = 0; row < w->rows; row++)
		for (col = 0; col < w->cols; col++) {
			if (restarts && p->restart) {
				if (!p->rst_left) {
					int err = take_restart(p);

					if (err) {
						ctx->err = err;
						return 0;
					}
				}
				p->rst_left--;
			}
			for (b = 0; b < w->n; b++)
				if (!each(ctx, w->blk[b].comp, col * w->blk[b].sx + w->blk[b].dx,
					  row * w->blk[b].sy + w->blk[b].dy))
					return 0;
		}
	return 1;
}

static int check_scan(const struct jpd_pic *p)
{
	if (p->se < p->ss || p->se > 63)
		return JE_BAD_SCAN;
	if (p->ss == 0 ? p->se != 0 : p->nscan != 1)
		return JE_BAD_SCAN;
	if (p->ah && p->al != p->ah - 1)
		return JE_BAD_REFINE;
	return 0;
}

/* every scan of the picture into the coefficient buffers */
int jpd_prog_decode(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	u32 hmax = 1, vmax = 1, mcus_x, mcus_y, i;
	int err;

	if (p->ncomp == 4)
		return JE_LAYOUT;
	for (i = 0; i < p->ncomp; i++) {
		hmax = max_t(u32, hmax, p->hs[i]);
		vmax = max_t(u32, vmax, p->vs[i]);
	}
	mcus_x = DIV_ROUND_UP(p->width, 8 * hmax);
	mcus_y = DIV_ROUND_UP(p->height, 8 * vmax);
	for (i = 0; i < p->ncomp; i++) {
		u32 bw = p->hs[i] * mcus_x, bh = p->vs[i] * mcus_y;

		err = coefs_open(ctx, &p->dcs[i], bw, bh, 1);
		if (!err)
			err = coefs_open(ctx, &p->acs[i], bw, bh, 64);
		if (err)
			return err;
	}

	p->decoded = true;
	for (;;) {
		struct jpd_plan w;
		block_fn fn;

		err = jpd_find_scan(ctx);
		if (err <= 0) {
			if (err)
				ctx->err = err;
			break;
		}
		err = scan_start(p, &w);
		if (err) {
			ctx->err = err;
			break;
		}
		err = check_scan(p);
		if (err) {
			p->scan_failed = true;
			return err;
		}
		if (p->ss == 0)
			fn = p->ah ? dc_refine : dc_first;
		else
			fn = p->ah ? ac_refine : ac_first;
		if (!walk_blocks(ctx, &w, fn, true)) {
			p->scan_failed = true;
			return ctx->err ? ctx->err : JE_DECODE;
		}
	}
	return 0;
}

/* ---- feeding the engine ---- */

static int wait_halves(struct jpd_ctx *ctx)
{
	u32 n;

	for (n = 0; n < FEED_POLLS; n++) {
		u32 ev = jpd_events;

		/* done wins over an error that came with it */
		if (ev & NJ_EV_DONE)
			return 0;
		if (ev & 0x1e)
			break;
		if ((ev & (NJ_EV_HALF0_EMPTY | NJ_EV_HALF1_EMPTY)) == (NJ_EV_HALF0_EMPTY | NJ_EV_HALF1_EMPTY))
			return 0;
		cpu_relax();
	}
	nj_reset(ctx->dev->bank);
	return JE_ENGINE;
}

static int send(struct jpd_ctx *ctx, struct jpd_feed *f, bool last)
{
	u16 bank = ctx->dev->bank;

	mhal_mem_flush(f->buf, f->cap);
	if (!f->started) {
		int err = jpd_program(ctx, f->cap);

		if (err)
			return err;
		f->started = true;
	}
	jpd_events = 0;
	jpd_feed_half(bank, last, f->n * 4 > f->cap / 2);
	return last ? 0 : wait_halves(ctx);
}

static int put_word(struct jpd_ctx *ctx, struct jpd_feed *f, u32 w)
{
	if (f->n == f->cap / 4) {
		int err = send(ctx, f, false);

		if (err)
			return err;
		f->n = 0;
	}
	f->buf[f->n++] = w;
	return 0;
}

/* one block as run-length words: the DC difference, (zero run, value) per non-zero AC, end of block */
static int feed_block(struct jpd_ctx *ctx, u32 c, u32 x, u32 y)
{
	struct jpd_pic *p = &ctx->pic;
	struct jpd_feed *f = &ctx->feed;
	s16 *ac = coefs_at(ctx, &p->acs[c], x, y);
	s16 *dc = coefs_at(ctx, &p->dcs[c], x, y);
	u32 k, run = 0;

	if (!ac || !dc)
		return 0;
	f->err = put_word(ctx, f, 0x8000 | ((dc[0] - f->prev_dc[c]) & 0xfff));
	f->prev_dc[c] = dc[0];
	for (k = 1; k < 64 && !f->err; k++) {
		if (!ac[k]) {
			run++;
			continue;
		}
		for (; run > 15 && !f->err; run -= 16)
			f->err = put_word(ctx, f, 0xf000);
		if (!f->err)
			f->err = put_word(ctx, f, run << 12 | (ac[k] & 0xfff));
		run = 0;
	}
	if (!ac[63] && !f->err)
		f->err = put_word(ctx, f, 0x10000);
	return !f->err;
}

/* the coefficients of every component to the engine, in MCU order */
int jpd_prog_feed(struct jpd_ctx *ctx, u32 in_size)
{
	static const u8 all[3] = { 0, 1, 2 };
	struct jpd_pic *p = &ctx->pic;
	struct jpd_feed *f = &ctx->feed;
	struct jpd_plan w;
	int err;

	memset(f, 0, sizeof(*f));
	f->buf = ctx->in.va1;
	f->cap = in_size;
	if (!p->decoded)
		return 0;
	if (p->scan_failed)
		plan_walk(p, p->scan, p->nscan, &w);
	else
		plan_walk(p, all, p->ncomp, &w);
	if (!w.rows || !w.cols)
		return 0;
	if (!walk_blocks(ctx, &w, feed_block, false))
		err = f->err ? f->err : ctx->err;
	else
		err = send(ctx, f, true);
	if (err)
		ctx->err = err;
	return err;
}
