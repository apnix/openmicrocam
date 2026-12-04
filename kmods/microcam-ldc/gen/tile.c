// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * From the node maps to the engine: the output cut into blocks the engine can do in one run (lib §3), and the
 * table that carries them (lib §2, stack §6.1). A block's source must fit the engine's input line buffer —
 * (2048 >> hw_mode) pixels wide, (16 << hw_mode) lines high — and its output stays narrower than 2048 pixels.
 */
#include "gen.h"
#include "int.h"

#define MARGIN		2	/* pixels around a block's source */
#define AX		32	/* the source box: x and width in steps of 32 */
#define AY		2	/* y and height in steps of 2 */
#define OUT_LIMIT	0x800
#define OUT_AX		16	/* a block's output ends on a multiple of 16 columns */
#define OUT_AY		2

void split_setup(struct gen *g)
{
	struct split *p = &g->sp;
	s32 r = g->rotate;

	p->out_w = g->v.w;
	p->out_h = g->v.h;
	p->nx = g->nx;
	p->ny = g->ny;
	p->grid_w = g->grid_w;
	p->grid_h = g->grid_h;
	p->mode = g->c.mode;
	p->hw_mode = g->c.hw_mode;
	if (p->hw_mode < 0 || p->hw_mode > 4)
		p->hw_mode = 3;
	p->lines = 16 << p->hw_mode;
	p->in_limit = 0x800 >> p->hw_mode;
	p->xbits = g->c.xbits;
	p->ybits = g->c.ybits;
	if (!p->xbits && !p->ybits)
		p->xbits = p->ybits = 4;
	p->in_w = g->in_w;
	p->in_h = g->in_h;
	/* a turned view needs more bands: one up to 22°, two to 35°, three to 145° and so on round the circle */
	if (r < 23 || (r > 158 && r < 203) || r > 338)
		p->bands = 1;
	else if ((r > 35 && r < 146) || (r > 215 && r < 326))
		p->bands = 3;
	else
		p->bands = 2;
}

static s32 clamp(s32 v, s32 lo, s32 hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static s32 lower(s32 a, s32 b)
{
	return a < b ? a : b;
}

static s32 higher(s32 a, s32 b)
{
	return a > b ? a : b;
}

/* v (not negative) rounded up to whole steps of a */
static s32 up(s32 v, s32 a)
{
	return (v + a - 1) / a * a;
}

/* a span [b, e] of input rows or columns grown to whole steps of `a`, kept inside `size` */
static s32 span(s32 b, s32 e, s32 a, s32 size)
{
	s32 n = e - b + 1, w = n + (a - n % a) % a;

	return w + b > size ? a * ((size - b) / a) : w;
}

/* the input box the engine reads for nodes x0..x1 × y0..y1: every node counts, pulled inside the picture first */
static void bbox(const struct split *p, const s32 *mx, const s32 *my, const struct tile *t, s32 *box)
{
	s32 lx = 0x7fffffff, hx = 0, ly = 0x7fffffff, hy = 0;
	s32 qw = Q15(p->in_w), qh = Q15(p->in_h), x, y, i, j, bx, by, ex, ey, w, h;
	bool flat;

	for (j = t->y0; j <= t->y1; j++) {
		for (i = t->x0; i <= t->x1; i++) {
			x = clamp(mx[j * p->nx + i], 0, qw - 1);
			y = clamp(my[j * p->nx + i], 0, qh - 1);
			lx = lower(lx, x);
			hx = higher(hx, x);
			ly = lower(ly, y);
			hy = higher(hy, y);
		}
	}
	bx = clamp(AX * ((q15_int(lx) - (MARGIN - 1)) / AX), 0, p->in_w);
	by = clamp(AY * ((q15_int(ly) - (MARGIN - 1) - 3) / AY), 0, p->in_h);
	ey = clamp(MARGIN + q15_int(hy), 0, p->in_h);
	ex = clamp(q15_int(hx) + MARGIN, 0, p->in_w);
	/* a box pressed flat against an edge of the picture keeps the smallest size */
	w = AX;
	h = 3 * AY;
	flat = (!bx && !ex) || (!by && !ey) || (bx == p->in_w && ex == p->in_w) || (by == p->in_h && ey == p->in_h);
	if (!flat) {
		w = higher(span(bx, ex, AX, p->in_w), AX);
		h = higher(span(by, ey, AY, p->in_h), 3 * AY);
	}
	if (by > p->in_h - 3 * AY)
		by = p->in_h - 3 * AY;
	if (bx > p->in_w - AX)
		bx = p->in_w - AX;
	if (h - ey < 1 && by == 0)
		h = h + 2 < p->in_h ? h + 2 : p->in_h;
	box[0] = bx;
	box[1] = by;
	box[2] = w;
	box[3] = h;
}

/* the input rows one step between rows `lo` (Q15) and `hi` reaches over */
static s32 row_span(const struct split *p, s32 lo, s32 hi, s32 *start)
{
	s32 b = clamp(AY * ((q15_int(lo) - MARGIN - 2) / AY), 0, p->in_h);
	s32 e = clamp(MARGIN + q15_int(hi), 0, p->in_h);

	*start = b;
	return span(b, e, AY, p->in_h);
}

/* the most input rows the engine must hold between two node rows of the block (lib §3.5) */
static s32 yshift(const struct split *p, const s32 *my, const struct tile *t, s32 box_y)
{
	s32 most = 0, lo = Q15(box_y), b = 0, j, i, rlo, rhi;

	if (t->y1 < t->y0)
		return up(3, AY);
	for (j = t->y0; j <= t->y1; j++) {
		rlo = 0x7fffffff;
		rhi = 0;
		for (i = t->x0; i <= t->x1; i++) {
			rlo = lower(rlo, my[j * p->nx + i]);
			rhi = higher(rhi, my[j * p->nx + i]);
		}
		most = higher(most, row_span(p, lo, rhi, &b));
		lo = rlo;
	}
	/* a last row that does not start at the picture's top reaches no further; else three rows more, in steps */
	return b ? most : up(most + 3, AY);
}

/* the same for RSC: only the block's two end columns, on its first and last rows */
static s32 yshift_rsc(const struct split *p, const s32 *my, const struct tile *t, s32 box_y)
{
	s32 rows[3] = { t->y0, t->y1 - 1, t->y1 };
	s32 lo = Q15(box_y), most = 0, b = 0, k, a, c, s;

	for (k = 0; k < 3; k++) {
		a = my[rows[k] * p->nx + t->x0];
		c = my[rows[k] * p->nx + t->x1];
		s = row_span(p, lo, (a > c ? a : c) < 0 ? 0 : (a > c ? a : c), &b);
		lo = a < c ? a : c;
		if (k != 1 && most < s)
			most = s;
	}
	return b ? most : up(most + 3, AY);
}

/* whether the block shows its source upside down: then its whole source height must fit the line buffer */
static bool upside_down(const struct split *p, const s32 *my, const struct tile *t)
{
	s32 top = 0, bottom = 0, n = t->w - 1, i;

	if (p->mode == 3 || p->mode == 4 || p->mode == 8 || p->mode == 10)
		return p->out_w <= 640;
	if (p->mode == 9 || n < 1)
		return false;
	for (i = 0; i < n; i++) {
		top += q15_int(my[t->y0 * p->nx + t->x0 + i]);
		bottom += q15_int(my[(t->y0 + t->h - 1) * p->nx + t->x0 + i]);
	}
	return bottom / n - top / n < 0;
}

/* a block's box, row reach and orientation */
/* a block's input box, line shift and direction; RSC's own line shift only in the ordinary split (the even split
 * measures every mode alike, lib §3.7) */
static void measure(const struct gen *g, struct tile *t, bool *inverted, bool rsc)
{
	const struct split *p = &g->sp;
	s32 box[4];

	bbox(p, g->mx, g->my, t, box);
	t->bx = box[0];
	t->by = box[1];
	t->bw = box[2];
	t->bh = box[3];
	t->yshift = rsc ? yshift_rsc(p, g->my, t, t->by) : yshift(p, g->my, t, t->by);
	*inverted = upside_down(p, g->my, t);
}

/* cut nb bands into blocks grown from the left while they fit: 0 done, 1 a band does not cut, 2 too many blocks */
static int cut(struct gen *g, s32 nb)
{
	const struct split *p = &g->sp;
	s32 limit = p->lines - 1, ny1 = p->ny - 1, hb, step, y0 = 0, band, s, e, n = 0;
	struct tile t;
	bool inv, fits;

	hb = (ny1 + (nb >> 1)) / nb;
	hb -= hb % 2;
	if (p->grid_w == 16 || p->grid_w == 32 || p->grid_w == 64)
		step = 1;
	else
		step = p->grid_w > 0 ? 16 / p->grid_w : 0;
	if (step < 1)
		return 1;
	for (band = 0; band < nb; band++, y0 += hb) {
		t.y0 = y0;
		t.y1 = band == nb - 1 ? ny1 : y0 + hb;
		t.h = t.y1 - y0 + 1;
		if (step >= p->nx)
			continue;
		s = 0;
		e = step;
		for (;;) {
			t.x0 = s;
			t.x1 = e;
			t.w = e - s + 1;
			measure(g, &t, &inv, p->mode == 9);
			fits = t.bw <= p->in_limit && t.yshift <= limit && p->grid_w * (e - s) < OUT_LIMIT &&
			       e - s < g->c.table_w;
			if (fits && !(inv && t.bh > limit) && e != p->nx - 1) {
				e += step;
				if (e >= p->nx)
					break;
				continue;
			}
			if (!fits || (inv && t.bh > limit))
				e -= step;
			/* emit [s, e] */
			if (e <= s)
				return 1;
			t.x1 = e;
			t.w = e - s + 1;
			measure(g, &t, &inv, p->mode == 9);
			if (t.bw > p->in_limit || e - s >= g->c.table_w || t.yshift > limit ||
			    OUT_LIMIT <= (e - s) * p->grid_w || (inv && t.bh > limit))
				return 1;
			g->tiles[n++] = t;
			if (n > TILES_MAX - 1)
				return 2;
			s = e;
			e += step;
			if (e >= p->nx)
				break;
		}
	}
	g->ntiles = n;
	return 0;
}

/* Equal square tiles for the EIS/RSC path (lib §3.7). Retry with half the side until every source box fits. */
static int eis_split(struct gen *g)
{
	const struct split *p = &g->sp;
	s32 side = 2048, step, x0, y0, nx1 = p->nx - 1, ny1 = p->ny - 1, n;
	struct tile t;
	bool inv, fits;

	if (p->grid_w <= 0 || p->grid_h <= 0 || nx1 < 1 || ny1 < 1)
		return SPLIT_BAD;
	if (side < p->grid_w)
		side = p->grid_w;
	side = ((side + p->grid_w - 1) / p->grid_w) * p->grid_w;
	for (;;) {
		step = side / p->grid_w;
		if (step < 1)
			return SPLIT_BAD;
		n = 0;
		fits = true;
		for (y0 = 0; y0 < ny1 && fits; y0 += step) {
			for (x0 = 0; x0 < nx1; x0 += step) {
				t.x0 = x0;
				t.y0 = y0;
				t.x1 = x0 + step < nx1 ? x0 + step : nx1;
				t.y1 = y0 + step < ny1 ? y0 + step : ny1;
				t.w = t.x1 - t.x0 + 1;
				t.h = t.y1 - t.y0 + 1;
				measure(g, &t, &inv, false);
				fits = t.bw <= p->in_limit && t.yshift <= p->lines - 1 &&
				       p->grid_w * (t.w - 1) < OUT_LIMIT && (!inv || t.bh <= p->lines - 1);
				if (!fits)
					break;
				if (n >= TILES_MAX)
					return EIS_MANY;
				g->tiles[n++] = t;
			}
		}
		if (fits) {
			g->ntiles = n;
			return GEN_OK;
		}
		if (side <= p->grid_w)	/* given up: the last side's block count decides, as the vendor's */
			return ((ny1 + step - 1) / step) * ((nx1 + step - 1) / step) > TILES_MAX ? EIS_MANY : SPLIT_BAD;
		side >>= 1;
		if (side < p->grid_w)
			side = p->grid_w;
		side = ((side + p->grid_w - 1) / p->grid_w) * p->grid_w;
	}
}

int split_run(struct gen *g)
{
	s32 nb;
	int r;

	if (g->c.eis_split == 1)
		return eis_split(g);
	if (g->c.eis_split != 0)
		return SPLIT_BAD;
	for (nb = g->sp.bands; nb < g->sp.bands + 32; nb++) {
		r = cut(g, nb);
		if (r == 2)
			return SPLIT_MANY;
		if (r == 0)
			return GEN_OK;
	}
	return SPLIT_NONE;
}

/* ---- the table (lib §2) ---- */

static void put16(u8 *p, s32 v)
{
	p[0] = (u8)v;
	p[1] = (u8)(v >> 8);
}

static void put32(u8 *p, u32 v)
{
	put16(p, (s32)v);
	put16(p + 2, (s32)(v >> 16));
}

/* the 42 column and 32 row positions a block's table samples: every node when they fit, else spread evenly and
 * snapped to nodes; then the last column also stands 32 pixels further right */
static void positions(s32 n, s32 slots, s32 grid, u16 *pos)
{
	s32 last = n - 1, k, acc, step, used = n, i, v;

	if (slots < n) {
		step = q15_div(Q15(last * grid), Q15(slots - 1));
		k = slots - 1;
		used = slots;
	} else {
		step = Q15(grid);
		k = last;
	}
	pos[0] = 0;
	pos[used - 1] = (u16)(last * grid);
	for (i = 1, acc = step; i < k; i++, acc += step) {
		v = q15_int(acc < 0 ? acc - 0x4000 : acc + 0x4000);
		pos[i] = (u16)(grid * (v / grid));
	}
	for (i = used; i < slots; i++)
		pos[i] = pos[used - 1];
}

/* a node's offset inside the box, eased off the box's edges: [0, 1) to 1, (w − 3, w) to w − 3 */
static s32 ease(s32 v, s32 w)
{
	if (v >= 0 && v < Q15(1))
		return Q15(1);
	if (v < Q15(w) && v > Q15(w - 3))
		return Q15(w - 3);
	return v;
}

/* a displacement in the table's units: 2^-bits of a pixel, rounded half away from zero, cut to 16 bits */
static s16 delta(s32 d, s32 bits)
{
	s32 v = (s32)((u32)d << bits);

	return (s16)q15_to_qn(v < 0 ? v - 0x4000 : v + 0x4000);
}

static void block_deltas(const struct gen *g, const struct tile *t, const u16 *xs, const u16 *ys, u8 *out)
{
	const struct split *p = &g->sp;
	s32 (*dx)[COLS] = g->dx, (*dy)[COLS] = g->dy;
	bool rsc = p->mode == 9;
	s32 i, j, k, vx, vy;
	u8 *e;

	for (j = 0; j < ROWS; j++) {
		for (i = 0; i < COLS; i++) {
			k = (ys[j] / p->grid_h + t->y0) * p->nx + xs[i] / p->grid_w + t->x0;
			vx = g->mx[k] - Q15(t->bx);
			vy = g->my[k] - Q15(t->by);
			if (!rsc || j == 0 || j == ROWS - 1 || i == 0 || i == COLS - 1) {
				vx = ease(vx, t->bw);
				vy = ease(vy, t->bh);
			}
			dx[j][i] = vx - Q15(xs[i]);
			dy[j][i] = vy - Q15((s16)ys[j]);
		}
	}
	/* the extra column samples the same source as the last real one */
	for (j = 0; j < ROWS; j++) {
		dx[j][COLS - 2] = dx[j][COLS - 1];
		dy[j][COLS - 2] = dy[j][COLS - 1];
		dx[j][COLS - 1] -= Q15(32);
	}
	/* 2 × 2 nodes per 16 bytes, the odd row and column first */
	for (j = 0; j < ROWS; j += 2) {
		for (i = 0; i < COLS; i += 2) {
			e = out + 16 * (21 * (j >> 1) + (i >> 1));
			put16(e + 0x0, delta(dy[j + 1][i + 1], p->ybits));
			put16(e + 0x2, delta(dx[j + 1][i + 1], p->ybits));
			put16(e + 0x4, delta(dy[j + 1][i], p->ybits));
			put16(e + 0x6, delta(dx[j + 1][i], p->ybits));
			put16(e + 0x8, delta(dy[j][i + 1], p->ybits));
			put16(e + 0xa, delta(dx[j][i + 1], p->xbits));
			put16(e + 0xc, delta(dy[j][i], p->xbits));
			put16(e + 0xe, delta(dx[j][i], p->xbits));
		}
	}
}

int table_write(struct gen *g, u8 *t, u32 size)
{
	const struct split *p = &g->sp;
	s32 end_x = p->out_w + (OUT_AX - p->out_w % OUT_AX) % OUT_AX;
	s32 end_y = p->out_h + (OUT_AY - p->out_h % OUT_AY) % OUT_AY;
	u16 xs[COLS], ys[ROWS];
	const struct tile *tl;
	s32 x, y, w, h, i;
	u32 b;
	u8 *r;

	if (size < TABLE_HEAD + g->ntiles * TABLE_BLOCK)
		return 0x20a;
	memset(t, 0, TABLE_HEAD);
	put16(t, g->c.mode);
	r = t + 0x20;
	put32(r + 0x00, (u32)g->view);
	put32(r + 0x04, g->ntiles);
	put32(r + 0x08, 0);
	put32(r + 0x0c, (u32)p->hw_mode);
	put32(r + 0x10, (u32)g->flip);
	put16(r + 0x14, 0);
	put16(r + 0x16, 0);
	put16(r + 0x18, g->in_w);
	put16(r + 0x1a, g->in_h);
	put16(r + 0x1c, g->v.x + g->s.x);
	put16(r + 0x1e, g->v.y + g->s.y);
	put16(r + 0x20, g->v.w);
	put16(r + 0x22, g->v.h);
	put16(r + 0x24, g->s.x);
	put16(r + 0x26, g->s.y);
	put16(r + 0x28, g->s.w);
	put16(r + 0x2a, g->s.h);
	for (b = 0; b < g->ntiles; b++) {
		tl = &g->tiles[b];
		r = t + TABLE_HEAD + b * TABLE_BLOCK;
		memset(r, 0, TABLE_BLOCK);
		x = (s16)(tl->x0 * p->grid_w);
		y = (s16)(tl->y0 * p->grid_h);
		if (x >= end_x || y >= end_y)
			return OUT_EDGE;
		w = (u16)((tl->w - 1) * p->grid_w);
		h = (u16)((tl->h - 1) * p->grid_h);
		if (w + x > end_x)
			w = (u16)(end_x - x);
		if (h + y > end_y)
			h = (u16)(end_y - y);
		put16(r + 0x00, tl->bx);
		put16(r + 0x02, tl->by);
		put16(r + 0x04, tl->bw);
		put16(r + 0x06, tl->bh);
		put16(r + 0x0c, w);
		put16(r + 0x0e, h);
		put16(r + 0x10, x + g->v.x);
		put16(r + 0x12, y + g->v.y);
		put16(r + 0x14, w);
		put16(r + 0x16, h);
		r[0x18] = 1;
		r[0x19] = 1;
		r[0x1a] = (u8)p->xbits;
		r[0x1b] = (u8)p->ybits;
		r[0x1c] = 1;
		positions(tl->w, COLS, p->grid_w, xs);
		positions(tl->h, ROWS, p->grid_h, ys);
		block_deltas(g, tl, xs, ys, r + 0xc0);
		xs[COLS - 2] = xs[COLS - 1];
		xs[COLS - 1] += 32;
		for (i = 0; i < COLS; i++)
			put16(r + 0x20 + 2 * i, xs[i]);
		memset(r + 0x74, 0xff, 12);
		for (i = 0; i < ROWS; i++)
			put16(r + 0x80 + 2 * i, ys[i]);
	}
	return GEN_OK;
}
