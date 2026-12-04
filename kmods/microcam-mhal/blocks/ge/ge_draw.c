// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * GE primitives: each programs the engine's registers for one command and writes CMD, which starts it.
 * Trapezoid blits are split into one blit per row or column (the engine has no trapezoid unit).
 * Specification: docs/firmware/components/gfx-ge.md §4.9-§4.15.
 */
#include <linux/kernel.h>

#include "ge.h"

#define SHIFT_MIN	5	/* down-scaling the engine takes: at most 2^5 */
#define FMT_I8		0x04

/* ---- buffers, clip, palette ---- */

int ge_set_buffer(bool is_src, u32 fmt, u64 addr, u16 pitch)
{
	unsigned int shift = is_src ? 0 : 8;
	u16 yuv_bit = is_src ? BIT(13) : BIT(14);
	u8 bytes;
	bool miu2;
	u32 bus;

	fmt &= 0xff;
	bytes = ge_fmt_bytes(fmt, is_src);
	if (!bytes)
		return GE_BAD_FORMAT;
	if (addr & (bytes - 1))
		return GE_BAD_ADDR;
	if (pitch & (bytes - 1))
		return GE_BAD_PITCH;

	ge_write(R_FMT, (ge_read(R_FMT) & ~(0x1f << shift)) | (u16)(ge_hw_fmt(fmt) << shift));
	bus = ge_engine_addr(addr, &miu2);
	/* what the overlap test compares: an MIU2 address keeps bit 31, so it can equal an MIU1 one */
	*(is_src ? &ge.src_phys : &ge.dst_phys) = miu2 ? (addr - 0xC0000000ULL) | (addr & 0x80000000ULL) : addr;
	ge_set_bits(R_YUV, yuv_bit, miu2);
	ge_write(is_src ? R_SRC_LO : R_DST_LO, bus & 0xffff);
	ge_write(is_src ? R_SRC_HI : R_DST_HI, bus >> 16);
	ge_write(is_src ? R_SRC_PITCH : R_DST_PITCH, pitch);
	return GE_OK;
}

void ge_set_clip(u16 x, u16 y, u16 w, u16 h)
{
	ge.clip_l = x;
	ge.clip_t = y;
	ge.clip_r = x + w - 1;
	ge.clip_b = y + h - 1;
	ge_write(R_CLIP_L, ge.clip_l);
	ge_write(R_CLIP_T, ge.clip_t);
	ge_write(R_CLIP_R, ge.clip_r);
	ge_write(R_CLIP_B, ge.clip_b);
}

/* Both ends left, right, above or below the clip on the same side: nothing of it can show. */
static bool outside_clip(u16 x0, u16 y0, u16 x1, u16 y1)
{
	return (x0 < ge.clip_l && x1 < ge.clip_l) || (x0 > ge.clip_r && x1 > ge.clip_r) ||
	       (y0 < ge.clip_t && y1 < ge.clip_t) || (y0 > ge.clip_b && y1 > ge.clip_b);
}

/* An indexed source drawn into a non-indexed target needs the palette in the engine. */
static void palette_if_needed(void)
{
	if (!ge.pal_wanted)
		return;
	if (ge.sem != ge.sem_at_init || ge.pal_dirty) {
		ge_load_palette();
		ge.pal_dirty = false;
		ge.pal_wanted = false;
	}
}

static void rotation(u16 quarter)
{
	ge_write(R_ROT, (ge_read(R_ROT) & ~3) | quarter);
}

/* The engine ignores the clip for the end column: the end's x kept inside it. */
static u16 end_x(u16 x, bool reversed)
{
	u16 l = ge.shadow[R_CLIP_L], r = ge.shadow[R_CLIP_R];

	if (reversed)
		return x < l ? l : x;
	return x > r ? r : x;
}

/* ---- colour gradients ---- */

struct ge_delta {
	u32 r, g, b;
	u16 a;
};

/* Per-channel step from c0 towards c1 over `span` pixels: 7.12 for colour, 4.11 for alpha, two's complement. */
static void colour_steps(u32 c0, u32 c1, u16 span, struct ge_delta *d)
{
	u32 *chan[3] = { &d->b, &d->g, &d->r };
	int i;

	for (i = 0; i < 3; i++) {
		u8 from = c0 >> (8 * i), to = c1 >> (8 * i);

		*chan[i] = from > to ? (1U << 20) - ge_fixdiv(from - to, span, 7, 12)
				     : ge_fixdiv(to - from, span, 7, 12);
	}
	if ((c0 >> 24) > (c1 >> 24))
		d->a = (u16)((1U << 16) - ge_fixdiv((c0 >> 24) - (c1 >> 24), span, 4, 11));
	else
		d->a = (u16)ge_fixdiv((c1 >> 24) - (c0 >> 24), span, 4, 11);
}

/* Gradient registers: r, g, b steps as low/high pairs, then alpha; `vert` selects the per-row set. */
static void write_steps(const struct ge_delta *d, bool vert)
{
	unsigned int base = R_GRAD + (vert ? 2 : 0);

	ge_write(base, d->r & 0xffff);
	ge_write(base + 1, d->r >> 16);
	ge_write(base + 4, d->g & 0xffff);
	ge_write(base + 5, d->g >> 16);
	ge_write(base + 8, d->b & 0xffff);
	ge_write(base + 9, d->b >> 16);
	ge_write(0x7e + vert, d->a);
}

/* ---- rectangle fill ---- */

static u8 corner_channel(u32 c0, u32 c1, int sh, u32 ww, u32 hh)
{
	s32 a = (c0 >> sh) & 0xff, b = (c1 >> sh) & 0xff;

	return (u8)((b - a) * (s32)ww / (s32)(ww + hh) + a);
}

int ge_fill(const struct ge_box *b, u32 c0, u32 c1, u32 flags)
{
	struct ge_delta d;
	u32 top_right = 0;
	u16 cmd = CMD_RECT, cfg, f;

	if (!b->w || !b->h)
		return GE_BAD_PARAM;
	if (outside_clip(b->x, b->y, b->x + b->w - 1, b->y + b->h - 1))
		return GE_NOTHING_DRAWN;
	palette_if_needed();
	rotation(0);
	cfg = ge_read(R_CFG) & ~(CFG_STRETCH | CFG_ITALIC);
	ge_write(R_CFG, cfg & ~CFG_SPLIT);

	ge_write(R_X0, b->x);
	ge_write(R_Y0, b->y);
	ge_write(R_X1, end_x(b->x + b->w - 1, false));
	ge_write(R_Y1, b->y + b->h - 1);
	/* four-pixel mode reads the size and takes the target format as the source's */
	ge_write(R_SRC_W, b->w);
	ge_write(R_SRC_H, b->h);
	f = ge_read(R_FMT) & 0x1f00;
	ge_write(R_FMT, f | ((f >> 8) & 0x1f));
	ge_write(R_COLOR_LO, c0 & 0xffff);
	ge_write(R_COLOR_HI, c0 >> 16);

	if ((flags & (F_GRAD_X | F_GRAD_Y)) == (F_GRAD_X | F_GRAD_Y)) {
		u32 ww = (u32)b->w * b->w, hh = (u32)b->h * b->h;

		top_right = corner_channel(c0, c1, 0, ww, hh) | corner_channel(c0, c1, 8, ww, hh) << 8 |
			    corner_channel(c0, c1, 16, ww, hh) << 16 | (u32)corner_channel(c0, c1, 24, ww, hh) << 24;
	} else if (flags & F_GRAD_X) {
		top_right = c1;
	} else if (flags & F_GRAD_Y) {
		top_right = c0;
	}
	if ((flags & F_GRAD_X) && b->w > 1) {
		colour_steps(c0, top_right, b->w - 1, &d);
		write_steps(&d, false);
		cmd |= CMD_GRAD_H;
	}
	if ((flags & F_GRAD_Y) && b->h > 1) {
		colour_steps(top_right, c1, b->h - 1, &d);
		write_steps(&d, true);
		cmd |= CMD_GRAD_V;
	}
	ge_write(R_CMD, cmd);
	return GE_OK;
}

/* ---- line ---- */

int ge_line(u16 x0, u16 y0, u16 x1, u16 y1, u32 c0, u32 c1, u32 flags, u32 width)
{
	u16 dx = x0 >= x1 ? x0 - x1 : x1 - x0;
	u16 dy = y0 >= y1 ? y0 - y1 : y1 - y0;
	bool steep = dy > dx || dx == 0;
	u16 cmd = 0, major, minor, end;
	bool rev;
	u32 i;

	if (outside_clip(x0, y0, x1, y1) && width == 1)
		return GE_NOTHING_DRAWN;
	palette_if_needed();
	rotation(0);
	ge_write(R_CFG, ge_read(R_CFG) & ~(CFG_STRETCH | CFG_ITALIC));

	/* minor-axis slope in 1.12; a negative slope as its 2.12 complement */
	major = steep ? dy : dx;
	minor = ge_fixdiv(steep ? dx : dy, major, 1, 12);
	if (steep ? x0 > x1 : y0 > y1)
		minor = (1U << 14) - minor;
	rev = steep ? y0 > y1 : x0 > x1;
	if (rev)
		cmd |= CMD_DST_XREV;
	ge_write(R_LDELTA, (steep ? 0x8000 : 0) | (u16)(minor << 1));

	ge_write(R_COLOR_LO, c0 & 0xffff);
	ge_write(R_COLOR_HI, c0 >> 16);
	if (flags & F_LINE_GRAD) {
		struct ge_delta d;

		colour_steps(c0, c1, major, &d);
		write_steps(&d, false);
		cmd |= CMD_LINE_GRAD;
	}
	/*
	 * The engine stops one pixel short: the far end moves two pixels on along the major axis and the length counts
	 * one more. The minor axis's ends step one pixel per pass, `width + 1` passes.
	 */
	ge_write(R_LLEN, major + 1);
	if (steep) {
		end = y1 <= y0 ? (y1 >= 2 ? y1 - 2 : y1) : y1 + 2;
		ge_write(R_Y0, y0);
		ge_write(R_Y1, end);
	} else {
		end = x1 <= x0 ? (x1 >= 2 ? x1 - 2 : x1) : x1 + 2;
		ge_write(R_X0, x0);
		ge_write(R_X1, end_x(end, rev));
	}
	for (i = 0; i <= width; i++) {
		if (steep) {
			ge_write(R_X0, x0 + i);
			ge_write(R_X1, end_x(x1 + i, rev));
		} else {
			ge_write(R_Y0, y0 + i);
			ge_write(R_Y1, y1 + i);
		}
		ge_write(R_CMD, CMD_LINE | cmd);
	}
	return GE_OK;
}

/* ---- scaling ---- */

/* One axis: step = src/dst in 5.12 (all ones when beyond the engine's range), start phase signed in bit 12. */
static void axis_steps(u16 src, u16 dst, u32 *step, u32 *phase)
{
	*step = (u32)src >= ((u32)dst << SHIFT_MIN) ? 0xffffffffU : ge_fixdiv(src, dst, SHIFT_MIN, 12);
	*phase = ge_fixdiv_scaled(src - dst, dst, 12, ge_scale_coeff);
	if (src >= dst)
		*phase &= ~0x1000U;
	else
		*phase |= 0x1000U;
}

static void calc_steps(u16 sw, u16 sh, u16 dw, u16 dh, struct ge_steps *s)
{
	axis_steps(sw, dw, &s->step_x, &s->phase_x);
	axis_steps(sh, dh, &s->step_y, &s->phase_y);
}

/* Stretch: a target too small for the engine's down-scaling grows to the least it takes, or the blit fails. */
static bool fit_down(u16 src, u16 *dst)
{
	if (src - 1 < *dst << SHIFT_MIN)
		return true;
	if (!ge.clamp_scale)
		return false;
	*dst = ((src - 1) >> SHIFT_MIN) + 1;
	return true;
}

/* ---- blit ---- */

static bool rects_overlap(const struct ge_box *s, const struct ge_box *d)
{
	return ge.src_phys == ge.dst_phys &&
	       !(s->x + s->w - 1 < d->x || s->x > d->x + d->w - 1 ||
		 s->y + s->h - 1 < d->y || s->y > d->y + d->h - 1);
}

#define F_SRC_MIRRORS	(F_SRC_MIRROR_X | F_SRC_MIRROR_Y)

int ge_blit(const struct ge_box *src, struct ge_box *dst, u32 flags, const struct ge_steps *own)
{
	u16 quarter = (flags & F_ROT_MASK) >> F_ROT_SHIFT;
	u16 cmd = 0, cfg, en, now, fmt, sfmt, dfmt;
	u16 x0, y0, x1, y1, x2 = src->x, y2 = src->y;
	struct ge_steps st = { 0, 0, 0x1000, 0x1000 };
	bool overlap = false, multi_ok;

	if (!src->w || !src->h || !dst->w || !dst->h)
		return GE_BAD_PARAM;
	if (outside_clip(dst->x, dst->y, dst->x + dst->w - 1, dst->y + dst->h - 1) &&
	    !(flags & (F_ITALIC | F_ROT_MASK)))
		return GE_NOTHING_DRAWN;
	if (flags & F_OVERLAP) {
		if (flags & (F_STRETCH | F_ITALIC | F_SRC_MIRRORS | F_ROT_MASK))
			return GE_BAD_OVERLAP;
		overlap = rects_overlap(src, dst);
	}
	if ((flags & F_ITALIC) && (flags & (F_SRC_MIRRORS | F_ROT_MASK)))
		return GE_BAD_ITALIC;

	rotation(0);
	cfg = ge_read(R_CFG) & ~(CFG_STRETCH | CFG_ITALIC);
	if (flags & (F_OWN_STEPS | F_STRETCH)) {
		if ((flags & F_OWN_STEPS) && !own)
			return GE_BAD_PARAM;
		cfg |= CFG_STRETCH;
		cmd |= (flags & F_NEAREST) ? CMD_NEAREST : CMD_CLAMP;
	} else if (src->w != dst->w || src->h != dst->h) {
		return GE_BAD_STRETCH;
	}
	if (flags & F_OWN_STEPS) {
		st = *own;
	} else if (flags & F_STRETCH) {
		if (!fit_down(src->w, &dst->w) || !fit_down(src->h, &dst->h))
			return GE_BAD_PARAM;
		calc_steps(src->w, src->h, dst->w, dst->h, &st);
	}
	/* bit 16 of each step rides in bit 15 of its phase */
	ge_write(R_STEP_X, st.step_x & 0xffff);
	ge_write(R_STEP_Y, st.step_y & 0xffff);
	ge_write(R_PHASE_X, (st.phase_x & 0x7fff) | ((st.step_x >> 1) & 0x8000));
	ge_write(R_PHASE_Y, (st.phase_y & 0x7fff) | ((st.step_y >> 1) & 0x8000));

	fmt = ge_read(R_FMT);
	sfmt = fmt & 0x1f;
	dfmt = (fmt >> 8) & 0x1f;
	ge.pal_wanted = sfmt == FMT_I8 && dfmt != FMT_I8;
	palette_if_needed();

	x0 = dst->x;
	y0 = dst->y;
	x1 = x0 + dst->w - 1;
	y1 = y0 + dst->h - 1;
	if (overlap) {
		/* copy from the far end when the source lies before the target */
		if (x2 < x0) {
			swap(x0, x1);
			x2 += src->w - 1;
			cmd |= CMD_SRC_XREV | CMD_DST_XREV;
		}
		if (y2 < y0) {
			swap(y0, y1);
			y2 += src->h - 1;
			cmd |= CMD_SRC_YREV | CMD_DST_YREV;
		}
	}
	if (flags & F_SRC_MIRROR_X)
		cmd |= CMD_SRC_XREV;
	if (flags & F_SRC_MIRROR_Y)
		cmd |= CMD_SRC_YREV;
	if (flags & F_DST_MIRROR_X) {
		swap(x0, x1);
		cmd |= CMD_DST_XREV;
	}
	if (flags & F_DST_MIRROR_Y) {
		swap(y0, y1);
		cmd |= CMD_DST_YREV;
	}
	if (flags & F_ITALIC)
		cfg |= CFG_ITALIC;
	/* a turned target: the corners as the engine walks them for the turn; else the end kept in the clip */
	switch (quarter) {
	case 0:
		x1 = end_x(x1, cmd & CMD_DST_XREV);
		break;
	case 1:
		x0 = dst->x + dst->h - 1;
		y0 = dst->y;
		x1 = dst->x + dst->h + dst->w - 2;
		y1 = dst->y + dst->h - 1;
		break;
	case 2:
		x0 = dst->x + dst->w - 1;
		y0 = dst->y + dst->h - 1;
		x1 = dst->x + 2 * dst->w - 2;
		y1 = dst->y + 2 * dst->h - 2;
		break;
	case 3:
		x0 = dst->x;
		y0 = dst->y + dst->w - 1;
		x1 = dst->x + dst->w - 1;
		y1 = dst->y + dst->h + dst->w - 2;
		break;
	}
	if (quarter)
		rotation(quarter);
	ge_write(R_X0, x0);
	ge_write(R_Y0, y0);
	ge_write(R_X1, x1);
	ge_write(R_Y1, y1);
	ge_write(R_X2, x2);
	ge_write(R_Y2, y2);
	ge_write(R_SRC_W, src->w);
	ge_write(R_SRC_H, src->h);
	ge_write(R_CFG, cfg | CFG_SPLIT);

	/* multi-pixel mode only when the start phase stays within a pixel: no axis is enlarged */
	en = ge_read(R_EN);
	now = en;
	multi_ok = src->w >= dst->w && src->h >= dst->h;
	if (multi_ok == !!(en & EN_ONEPIX)) {
		ge_one_pixel(!multi_ok);
		now = (multi_ok ? en & ~EN_ONEPIX : en | EN_ONEPIX) | EN_BURST;
	}
	/* the source-size bit: off for a scaled or turned blit, else on in burst mode */
	if (((flags & F_STRETCH) && ((st.step_x & 0xffff) != 0x1000 || (st.step_y & 0xffff) != 0x1000)) || quarter)
		now &= ~EN_SRC_WH;
	else if (now & EN_BURST)
		now |= EN_SRC_WH;
	if (sfmt == dfmt || (sfmt == 0x09 && dfmt == 0x0c) || (sfmt == 0x0c && dfmt == 0x09))
		now &= ~EN_DITHER;
	ge_write(R_EN, now);

	ge_write(R_CMD, CMD_BLIT | cmd);
	ge_one_pixel(en & EN_ONEPIX);
	return GE_OK;
}

/* ---- trapezoid blit, done as a row (or column) of 1-pixel blits ---- */

/*
 * A slanted side's step in signed 20.12 pixels per row or column. It passes through the engine's 6.12 field, sign
 * at bit 17: a side of 32 or more pixels a row, or one going down that rounds to 0, wraps as there; it shows in the
 * drawing and is kept.
 */
static s32 side_step(u16 from, u16 to, u16 run)
{
	bool down = from > to;
	s32 m = ge_fixdiv(down ? from - to : to - from, run, 5, 12);
	s32 v = down ? (1 << 18) - m : m;

	return (v & (1 << 17)) ? v - (1 << 18) : v;
}

static bool trap_outside_clip(const struct ge_trap *t, bool cols)
{
	u16 lo_x, hi_x, lo_y, hi_y;

	if (cols) {
		lo_x = t->x1;
		hi_x = t->x0;
		lo_y = min(t->y0, t->y1);
		hi_y = max(t->y0 + t->len0, t->y1 + t->len1);
	} else {
		lo_y = t->y0;
		hi_y = t->y1;
		lo_x = min(t->x0, t->x1);
		hi_x = max(t->x0 + t->len0, t->x1 + t->len1);
	}
	return hi_x < ge.clip_l || lo_x > ge.clip_r || hi_y < ge.clip_t || lo_y > ge.clip_b;
}

/* x of one slanted side at row y, from its two ends (whole-pixel slope), or 0 when y is off the side */
static u16 side_x_at(u16 y, u16 lo_y, u16 hi_y, u16 xa, u16 xb, bool a_on_top, u16 lo_x, u16 run)
{
	u16 x;

	if (y < lo_y || y > hi_y)
		return 0;
	x = a_on_top ? xa : xb;
	if (x == lo_x)
		return x + (run / (hi_y - lo_y)) * (y - lo_y);
	return x - (run / (hi_y - lo_y)) * (y - lo_y);
}

/* Does the source rectangle cut the trapezoid (row-wise trapezoids only)? */
static bool trap_overlap(const struct ge_box *r, const struct ge_trap *t)
{
	u16 lo_x = min(t->x0, t->x1), hi_x = max(t->x0, t->x1);
	u16 lo_y = min(t->y0, t->y1), hi_y = max(t->y0, t->y1);
	u16 top = r->y, bottom = r->y + r->h - 1;
	u16 ea = t->x0 + t->len0, eb = t->x1 + t->len1;
	bool a_top = t->y0 == lo_y;
	u16 l0, l1, r0, r1, lo_e;

	if (r->y > hi_y || bottom < hi_y)
		return false;
	l0 = side_x_at(top, lo_y, hi_y, t->x0, t->x1, a_top, lo_x, hi_x - lo_x);
	l1 = side_x_at(bottom, lo_y, hi_y, t->x0, t->x1, a_top, lo_x, hi_x - lo_x);
	lo_e = min(ea, eb);
	r0 = side_x_at(top, lo_y, hi_y, ea, eb, a_top, lo_e, max(ea, eb) - lo_e);
	r1 = side_x_at(bottom, lo_y, hi_y, ea, eb, a_top, lo_e, max(ea, eb) - lo_e);
	if ((l0 || r0) && (r->x > r0 || r->x + r->w - 1 < l0))
		return false;
	if ((l1 || r1) && (r->x > r1 || r->x + r->w - 1 < l1))
		return false;
	return true;
}

int ge_trap_blit(const struct ge_box *src, const struct ge_trap *t, u32 flags, const struct ge_steps *own)
{
	bool cols = flags & F_TRAP_Y;
	struct ge_steps local;
	const struct ge_steps *st = (flags & F_OWN_STEPS) ? own : &local;
	s32 sx, sy, ax, ay, bx, by, dsx, dsy, dax, day, dbx, dby;
	u32 rows, i, bflags;
	u16 sw, sh;

	if (!st)
		return GE_BAD_PARAM;
	if (!src->w || !src->h || (!cols && t->y0 >= t->y1) || (cols && t->x0 <= t->x1) || !t->len0 || !t->len1)
		return GE_BAD_PARAM;
	if (trap_outside_clip(t, cols) && !(flags & F_ITALIC))
		return GE_NOTHING_DRAWN;
	if (flags & F_OVERLAP) {
		if (trap_overlap(src, t))
			return GE_BAD_OVERLAP;
		flags &= ~F_OVERLAP;
	}
	if ((flags & F_ITALIC) && (flags & F_SRC_MIRRORS))
		return GE_BAD_ITALIC;
	if (!(flags & F_STRETCH)) {
		u16 want = cols ? src->h : src->w;

		if ((u32)t->len0 + 1 != want || (u32)t->len1 + 1 != want)
			return GE_BAD_STRETCH;
	}
	flags &= ~F_ROT_MASK;

	rows = cols ? t->x0 - t->x1 + 1 : t->y1 - t->y0 + 1;
	if (!(flags & F_OWN_STEPS)) {
		if (cols)
			calc_steps(src->w, src->h, rows, t->len0, &local);
		else
			calc_steps(src->w, src->h, t->len0, rows, &local);
	}
	palette_if_needed();

	/* everything walks in 20.12: the source edge, both target ends of the strip */
	bflags = flags & (F_STRETCH | F_NEAREST | F_ITALIC);
	/* the strip's two ends start on the trapezoid's first edge and walk its two slanted sides */
	ax = t->x0;
	ay = t->y0;
	if (cols) {
		bflags |= flags & F_SRC_MIRROR_Y;
		sx = (flags & F_SRC_MIRROR_X) ? src->x : src->x + src->w;
		sy = (flags & F_SRC_MIRROR_Y) ? src->y + src->h - 1 : src->y;
		sw = 1;
		sh = src->h;
		dsx = (flags & F_SRC_MIRROR_X) ? (s32)st->step_x : -(s32)st->step_x;
		dsy = 0;
		bx = t->x0;
		by = (u16)(t->y0 + t->len0);
		dax = dbx = -(1 << 12);
		day = side_step(t->y0, t->y1, t->x0 - t->x1);
		dby = side_step(t->y0 + t->len0, t->y1 + t->len1, t->x0 - t->x1);
	} else {
		bflags |= flags & F_SRC_MIRROR_X;
		sx = (flags & F_SRC_MIRROR_X) ? src->x + src->w - 1 : src->x;
		sy = (flags & F_SRC_MIRROR_Y) ? src->y + src->h : src->y;
		sw = src->w;
		sh = 1;
		dsx = 0;
		dsy = (flags & F_SRC_MIRROR_Y) ? -(s32)st->step_y : (s32)st->step_y;
		bx = (u16)(t->x0 + t->len0);
		by = t->y0;
		dax = side_step(t->x0, t->x1, t->y1 - t->y0);
		dbx = side_step(t->x0 + t->len0, t->x1 + t->len1, t->y1 - t->y0);
		day = dby = 1 << 12;
	}
	sx <<= 12;
	sy <<= 12;
	ax <<= 12;
	ay <<= 12;
	bx <<= 12;
	by <<= 12;
	for (i = 0; i < rows; i++) {
		struct ge_box s = { sx >> 12, sy >> 12, sw, sh };
		struct ge_box d = { ax >> 12, ay >> 12, 0, 0 };

		d.w = (bx >> 12) - d.x + 1;
		d.h = (by >> 12) - d.y + 1;
		if (ge_blit(&s, &d, bflags, NULL) == GE_BAD_STRETCH)
			return GE_BAD_STRETCH;
		sx += dsx;
		sy += dsy;
		ax += dax;
		ay += day;
		bx += dbx;
		by += dby;
	}
	return GE_OK;
}

/* ---- oval: horizontal spans of the midpoint ellipse, mirrored about the centre row ---- */

static void oval_span(s32 cx, s32 cy, s32 x, s32 y)
{
	ge_write(R_X0, cx - x);
	ge_write(R_X1, end_x(cx + x, false));
	ge_write(R_Y0, cy + y);
	ge_write(R_Y1, cy + y + 1);
	ge_write(R_LLEN, (x << 1) + 1);
	ge_write(R_CMD, CMD_LINE);
	ge_write(R_Y0, cy - y);
	ge_write(R_Y1, cy - y + 1);
	ge_write(R_CMD, CMD_LINE);
}

int ge_oval_draw(const struct ge_oval *o)
{
	u32 rx = (o->box.w >> 1) - o->line_w, ry = (o->box.h >> 1) - o->line_w;
	s32 cx = o->box.x + rx + o->line_w, cy = o->box.y + ry + o->line_w;
	s32 a2 = (s32)(rx * rx) << 1, b2 = (s32)(ry * ry) << 1;
	s32 x, y, ex, ey, err, stop_x, stop_y;

	palette_if_needed();
	ge_write(R_LSTYLE, 0x0100 | 0x3f);
	ge_write(R_LSTYLE, 0x3f);
	ge_write(R_LDELTA, 0);
	ge_write(R_COLOR_LO, o->argb & 0xffff);
	ge_write(R_COLOR_HI, o->argb >> 16);

	/* the flat part, stepping in y */
	x = rx - 1;
	y = 0;
	stop_x = b2 * rx;
	stop_y = 0;
	ex = (b2 >> 1) - stop_x;
	ey = a2 >> 1;
	err = 0;
	while (stop_x > stop_y) {
		oval_span(cx, cy, x, y);
		y++;
		stop_y += a2;
		err += ey;
		ey += a2;
		if ((err << 1) + ex > 0) {
			x--;
			stop_x -= b2;
			err += ex;
			ex += b2;
		}
	}
	/* the steep part, stepping in x */
	x = 0;
	y = ry - 1;
	stop_x = 0;
	stop_y = a2 * ry;
	ex = b2 >> 1;
	ey = (a2 >> 1) - stop_y;
	err = 0;
	while (stop_x < stop_y) {
		oval_span(cx, cy, x, y);
		x++;
		stop_x += b2;
		err += ex;
		ex += b2;
		if ((err << 1) + ey > 0) {
			y--;
			stop_y -= a2;
			err += ey;
			ey += a2;
		}
	}
	return GE_OK;
}
