// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The GE block's exported API (MApi_GFX_* / MApi_GE_*), as mi_gfx and any other caller see it.
 * State setters only record; the next draw call applies what was recorded since the last one, then draws.
 * Results: 1 success, 0 failure, 4 bad argument, 0x104 called before MApi_GFX_Init (or with a NULL pointer).
 * Specification: docs/firmware/components/gfx-ge.md §4.3-§4.5, §4.12, §4.13.
 */
#include <linux/export.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <microcam_linux.h>
#include MC_UNALIGNED

#include <mhal/core.h>
#include "ge.h"

#define API_FAIL	0
#define API_OK		1
#define API_BAD_ARG	4
#define API_NOT_OPEN	0x104

#define SEM_HOST	1U	/* the engine is used by this CPU; any other value: by another one */
#define SEM_OTHER	2U

/* ---- caller-side structures ---- */

struct gfx_buf {		/* a surface: 0x18 bytes */
	u64 addr;
	u32 width, height, pitch, fmt;
};

struct gfx_point {
	u16 x, y;
};

struct gfx_fill {
	struct ge_box box;
	u32 unused;
	u32 fmt, c0, c1, flag;
};

struct gfx_line {
	u16 x0, y0, x1, y1;
	u32 fmt, c0, c1, width, flag;
};

struct gfx_blit {		/* source box, then the target as a box or a trapezoid */
	struct ge_box src;
	union {
		struct ge_box box;
		struct ge_trap trap;
	} dst;
};

struct gfx_scale {
	u32 step_x, step_y, phase_x, phase_y;
};

struct gfx_config {
	u8 miu, dither;
	u32 vq_bytes;
	u64 vq_addr;
	u8 hk, compat;
} __packed;

/* what the setters changed since the last draw: one bit per group of registers or draw settings it applies */
enum {
	CH_SRC = BIT(0), CH_DST = BIT(1), CH_CLIP = BIT(2), CH_SKEY = BIT(3), CH_DKEY = BIT(4), CH_BLEND = BIT(5),
	CH_DFB = BIT(6), CH_ACMP = BIT(7), CH_CSC = BIT(8), CH_SCK = BIT(9), CH_DITHER = BIT(10),
	CH_SRC_MIRROR = BIT(11), CH_DST_MIRROR = BIT(12), CH_ROTATE = BIT(13),
};

struct key_rec {
	u8 on;
	u32 op, fmt, from, to;
};

static struct {
	bool open;		/* MApi_GFX_Init ran and no MApi_GE_Exit since */
	u32 dirty;
	struct gfx_buf buf[2];	/* source, target */
	struct gfx_point clip[2];
	u8 dfb_on;
	u32 dfb_sop, dfb_dop, dfb_argb;
	u16 dfb_flags;
	u8 blend_on, blend_konst;
	u32 blend_factor, blend_from;
	struct key_rec key[2];
	u8 acmp_on;
	u32 acmp_mode;
	u8 mirror[2][2];	/* [source, target][x, y] */
	u32 angle;
	u32 csc[5];		/* mode, out range, in range, source order, target order */
	u32 sck_type, sck_argb;
	u8 dither;
	/* the command queue settings: each of their four setters sends all of them */
	u8 vq_on;
	u64 vq_addr;
	u32 vq_code;
	u8 vq_rth, vq_wth;
} rec;

/* what one opening keeps; cleared by the MApi_GFX_Init that follows an exit */
static struct {
	bool drv_up;
	u32 konst;		/* the constant colour each draw writes */
	u8 mirror[2][2];
	u32 angle;
	u32 begun;		/* BeginDraw calls not yet ended */
} ses;

/* ---- colour words ---- */

static u8 x5(u8 v) { return (v & 0xf8) + (v >> 5); }
static u8 x6(u8 v) { return (v & 0xfc) + (v >> 6); }
static u8 x4(u8 v) { return (v & 0xf0) + (v >> 4); }

/* Colour `c` (bytes b, g, r, a) widened to 8 bits a channel within format `fmt`, as two register words. */
static u32 wide_words(u32 fmt, u32 c)
{
	u8 b = c, g = c >> 8, r = c >> 16, a = c >> 24;
	u16 lo, hi;

	switch (fmt) {
	case 0x08:			/* RGB565 */
		lo = x5(b) | x6(g) << 8;
		hi = x5(r) | a << 8;
		break;
	case 0x09: case 0x10:		/* ARGB1555, RGBA5551: any alpha is opaque */
		lo = x5(b) | x5(g) << 8;
		hi = x5(r) | (a ? 0xff00 : 0);
		break;
	case 0x0a: case 0x11:		/* ARGB4444, RGBA4444 */
		lo = x4(b) | x4(g) << 8;
		hi = x4(r) | x4(a) << 8;
		break;
	case 0x04:			/* I8: the index in both bytes */
		lo = hi = b | b << 8;
		break;
	default:
		return c;
	}
	return (u32)hi << 16 | lo;
}

/* The register words of colour `c` in format `fmt` for keys and intensities. */
static u32 key_words(u32 fmt, u32 c)
{
	u8 b = c, g = c >> 8;
	u16 ctl = c >> 16, lo, hi;

	switch (fmt) {
	case 0x07:
		lo = hi = (b & 0x1f) | (g & 0x1f) << 5 | (ctl & 0x1f) << 10 | 0x8000;
		return (u32)hi << 16 | lo;
	case 0x06:
		lo = hi = (b & 0x3f) | (g & 0x3f) << 6 | ((ctl >> 2) & 3) << 12 | (ctl & 3) << 14;
		return (u32)hi << 16 | lo;
	default:
		return wide_words(fmt, c);
	}
}

/* The register words a line's colour takes: the blink formats packed for drawing, the rest widened. */
static u32 line_words(u32 fmt, u32 c)
{
	u8 b = c, g = c >> 8;
	u16 ctl = c >> 16, lo, hi;

	switch (fmt) {
	case 0x07:
		lo = (b & 0x1f) << 3 | (g & 0x1f) << 11;
		hi = (ctl & 0x1f) << 3 | 0x8000;
		return (u32)hi << 16 | lo;
	case 0x06:
		lo = (b & 0x3f) << 2 | (g & 0x3f) << 10;
		hi = ((ctl >> 2) & 3) << 6 | (ctl & 3) << 14;
		return (u32)hi << 16 | lo;
	default:
		return wide_words(fmt, c);
	}
}

/* A fill's colour is the target's own pixel value; only the two blink formats are packed. */
static u32 fill_words(u32 fmt, u32 c)
{
	u8 bg = c, fg = c >> 8;
	u16 ctl = c >> 16;

	if (fmt == 0x07)
		return (u32)((ctl & 7) << 3 | ((ctl >> 3) & 3) << 6 | 0xff00) << 16 |
		       (u16)((bg & 0x1f) << 3 | (fg & 0x1f) << 11);
	if (fmt == 0x06)
		return (u32)(((ctl >> 2) & 3) << 6 | (ctl & 3) << 14) << 16 | (u16)((bg & 0x3f) << 2 | (fg & 0x3f) << 10);
	return c;
}

/* ---- engine settings the API drives ---- */

/* The constant colour: alpha in AKONST's low byte, red and green in one word, blue above the DFB flags. */
static void const_colour(u32 argb)
{
	ge_write(R_AKONST, (ge_read(R_AKONST) & ~0xff) | (argb >> 24));
	ge_write(R_KONST_RG, (argb >> 8) & 0xffff);
	ge_write(R_DFB_FLAGS, (u16)(argb << 8) | (ge_read(R_DFB_FLAGS) & 0xff));
}

/* The DFB blend: its operations share a word with the queue size. Returns its enable bit. */
static u16 dfb_setup(void)
{
	ses.konst = rec.dfb_argb;
	ge_write(R_VQ_SIZE, (ge_read(R_VQ_SIZE) & ~0xff00) | (u16)(rec.dfb_sop << 8) | (u16)(rec.dfb_dop << 12));
	ge_write(R_DFB_FLAGS, (ge_read(R_DFB_FLAGS) & ~0xff) | (rec.dfb_flags & 0xff));
	return rec.dfb_on ? EN_DFB : 0;
}

/* blend coefficient of the API -> the engine's blend operation */
static const u8 blend_op_of[16] = { 0, 1, 2, 3, 8, 9, 10, 11, 4, 5, 6, 7, 15, 12, 13, 14 };

/* The alpha blend; a coefficient or source out of range counts as 0. Returns its enable bit. */
static u16 alpha_setup(void)
{
	u32 factor = rec.blend_factor < 16 ? rec.blend_factor : 0;
	u32 from = rec.blend_from < 16 ? rec.blend_from : 0;

	ses.konst = (ses.konst & 0x00ffffff) | (u32)rec.blend_konst << 24;
	if (rec.blend_on)
		ge_write(R_BLEND, (ge_read(R_BLEND) & ~0xf) | blend_op_of[factor]);
	ge_write(R_ALPHA, (ge_read(R_ALPHA) & ~0x1f00) | from << 8);
	ge_write(R_AKONST, rec.blend_konst);
	return rec.blend_on ? EN_BLEND : 0;
}

/*
 * Colour keys. Ops 0/1: colour equal / not equal, 2/3: alpha equal / not equal, 4/5: both.
 * The source side's "not equal" bit is set for odd ops, the target side's for even ones.
 */
static u16 key_setup(int dst, const struct key_rec *k)
{
	static const struct { u16 colour_en, alpha_en; u16 colour_op, alpha_op; u8 first; } side[2] = {
		{ EN_SKEY, EN_SALPHAKEY, 0x1, 0x4, R_SKEY_HI_L },
		{ EN_DKEY, EN_DALPHAKEY, 0x2, 0x8, R_DKEY_HI_L },
	};
	u32 lo = key_words(k->fmt, k->from), hi = key_words(k->fmt, k->to);
	u16 op = k->op <= 5 ? k->op : 0, en = 0, opbits = 0, words[4];
	unsigned int i;

	if (op != 2 && op != 3) {
		en |= side[dst].colour_en;
		opbits |= side[dst].colour_op;
	}
	if (op >= 2) {
		en |= side[dst].alpha_en;
		opbits |= side[dst].alpha_op;
	}
	if (k->on) {
		/* in register order: the high key's low and high word, then the low key's */
		if (dst) {	/* the target side pairs the words crosswise; it shows in what matches, kept */
			words[0] = words[2] = lo & 0xffff;
			words[1] = words[3] = hi >> 16;
		} else {
			words[0] = hi & 0xffff;
			words[1] = hi >> 16;
			words[2] = lo & 0xffff;
			words[3] = lo >> 16;
		}
		for (i = 0; i < 4; i++)
			ge_write(side[dst].first + i, words[i]);
	}
	ge_set_bits(R_KEYOP, opbits, (op & 1) ^ dst);
	return k->on ? en : 0;
}

static u16 acmp_setup(void)
{
	if (!rec.acmp_on)
		return 0;
	ge_write(R_KEYOP, (ge_read(R_KEYOP) & ~0x10) | (rec.acmp_mode > 1 ? 0 : rec.acmp_mode) << 4);
	return EN_ACMP;
}

/* Each field is checked in turn; one out of range takes the value of the field checked before it. */
static void csc_setup(const u32 *c)
{
	static const u8 order[5] = { 0, 1, 2, 4, 3 }, limit[5] = { 1, 1, 1, 3, 3 };
	u32 v[5], last = 0;
	int i;

	for (i = 0; i < 5; i++) {
		if (c[order[i]] <= limit[order[i]])
			last = c[order[i]];
		v[order[i]] = last;
	}
	ge_write(R_YUV, (ge_read(R_YUV) & ~0xff) | v[0] | v[1] << 2 | v[2] << 3 | v[3] << 4 | v[4] << 6);
}

static void sck_setup(u32 type, u32 argb)
{
	if (type > 2)
		return;
	ge_wait_idle();
	ge_write(R_SCK_LO, argb & 0xffff);
	ge_write(R_SCK_HI, argb >> 16);
	ge_write(R_ROT, (ge_read(R_ROT) & ~0xc0) | type << 6);
}

static void clip_points(const struct gfx_point *a, const struct gfx_point *b)
{
	ge_set_clip(a->x, a->y, b->x - a->x + 1, b->y - a->y + 1);
}

/* Apply what the setters changed: buffers and clip, then the pixel tests and blends, whose enables go in at once. */
static void apply_recorded(void)
{
	u32 c = rec.dirty;
	u16 en_mask = 0, en = 0;

	if (c & CH_SRC)
		ge_set_buffer(true, rec.buf[0].fmt, rec.buf[0].addr, rec.buf[0].pitch);
	if (c & CH_DST)
		ge_set_buffer(false, rec.buf[1].fmt, rec.buf[1].addr, rec.buf[1].pitch);
	if (c & CH_CLIP)
		clip_points(&rec.clip[0], &rec.clip[1]);
	if (c & CH_SKEY) {
		en_mask |= EN_SKEY | EN_SALPHAKEY;
		en |= key_setup(0, &rec.key[0]);
	}
	if (c & CH_DKEY) {
		en_mask |= EN_DKEY | EN_DALPHAKEY;
		en |= key_setup(1, &rec.key[1]);
	}
	if (c & CH_ACMP) {
		en_mask |= EN_ACMP;
		en |= acmp_setup();
	}
	if (c & CH_BLEND) {
		en_mask |= EN_BLEND;
		en |= alpha_setup();
	}
	if (c & CH_DFB) {
		en_mask |= EN_DFB;
		en |= dfb_setup();
	}
	if (c & CH_DITHER) {
		en_mask |= EN_DITHER;
		en |= rec.dither ? EN_DITHER : 0;
	}
	if (en_mask)
		ge_write(R_EN, (ge_read(R_EN) & ~en_mask) | en);
	if (c & CH_CSC)
		csc_setup(rec.csc);
	if (c & CH_SCK)
		sck_setup(rec.sck_type, rec.sck_argb);
	/* what the next blit draws with */
	if (c & CH_SRC_MIRROR)
		memcpy(ses.mirror[0], rec.mirror[0], 2);
	if (c & CH_DST_MIRROR)
		memcpy(ses.mirror[1], rec.mirror[1], 2);
	if (c & CH_ROTATE)
		ses.angle = rec.angle;
}

static u32 result(int res)
{
	if (res == GE_OK)
		return API_OK;
	pr_debug("ge: operation failed (%d)\n", res);
	return API_FAIL;
}

/* A draw: take the engine, apply the recorded state, draw, forget the record. `konst`: the draw uses the constant
 * colour, written whether or not it changed. */
static void draw_begin(bool konst)
{
	ge_hold();
	apply_recorded();
	if (konst || (rec.dirty & CH_DFB))
		const_colour(ses.konst);
}

static u32 draw_end(int res)
{
	ge_unhold();
	rec.dirty = 0;
	return result(res);
}

/* ---- driver start and stop ---- */

/* The queue's read and write thresholds, written once the engine idles. */
static void vq_thresholds(u8 rth, u8 wth)
{
	u16 v;

	ge_wait_idle();
	v = (ge_read(R_TH) & ~0x0f00) | rth << 8;
	ge_write(R_TH, (v & ~0x00f0) | wth << 4);
}

static void drv_start(const struct gfx_config *c)
{
	void __iomem *miu = mhal_riu_direct(0x0006, 0x7D);
	unsigned int i;

	ge_clock_on(0);
	memset(&ge, 0, sizeof(ge));
	ge.fence = 1;
	ge.clamp_scale = c->compat;
	ge.up = true;
	ge.vq_bytes = get_unaligned(&c->vq_bytes);
	ge.vq_phys = get_unaligned(&c->vq_addr);
	ge.cfg_hk = c->hk;
	ge.cfg_compat = c->compat;
	ge.sem = ge.sem_at_init = SEM_HOST;
	mutex_init(&ge.lock);
	ge.lock_ok = true;

	ge_hold();
	ge_load_shadow();
	ge_engine_init(ge.vq_bytes, ge.vq_phys);
	vq_thresholds(4, 4);
	writew(readw(miu) | 0x8000, miu);	/* the GE as an MIU1 client */
	/* the palette starts as the engine's CLUT port reads back */
	for (i = 0; i < ARRAY_SIZE(ge.palette); i++) {
		ge_write(R_CLUT_SEL, i & 0xff);
		ge_wait_idle();
		ge.palette[i] = swab32((u32)ge_read(R_CLUT_HI) << 16 | ge_read(R_CLUT_LO));
	}
	ge.pal_dirty = false;
	ge_unhold();
}

static void drv_stop(void)
{
	if (ge.depth > 0) {
		mutex_unlock(&ge.lock);
		ge.depth = 0;
	}
	mutex_destroy(&ge.lock);
	ge.lock_ok = false;
	ge_clock_off();
}

/* ---- init and exit ---- */

void MApi_GFX_Init(struct gfx_config *cfg)
{
	if (!rec.open) {
		memset(&ses, 0, sizeof(ses));
		rec.open = true;
	}
	if (!ses.drv_up)
		drv_start(cfg);
	ge_hold();
	ge_one_pixel(false);	/* this engine's multi-pixel mode is stable */
	ses.drv_up = true;
	ge_unhold();
}
EXPORT_SYMBOL(MApi_GFX_Init);

void MApi_GE_Exit(void)
{
	if (!rec.open)
		return;
	if (ses.drv_up)
		drv_stop();
	rec.open = false;
}
EXPORT_SYMBOL(MApi_GE_Exit);

#define NEED_OPEN()	do { if (!rec.open) return API_NOT_OPEN; } while (0)
/* a call that drives the engine also needs the driver up (an instance GetConfig opened after an exit has none) */
#define NEED_DRV()	do { if (!rec.open || !ses.drv_up) return API_NOT_OPEN; } while (0)
#define NEED_PTR(p)	do { if (!(p)) return API_NOT_OPEN; } while (0)

/* ---- recorded state ---- */

u32 MApi_GFX_SetSrcBufferInfo(const struct gfx_buf *b, u32 flags)
{
	NEED_PTR(b);
	NEED_OPEN();
	rec.buf[0] = *b;
	rec.dirty |= CH_SRC;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetSrcBufferInfo);

u32 MApi_GFX_SetDstBufferInfo(const struct gfx_buf *b, u32 flags)
{
	NEED_PTR(b);
	NEED_OPEN();
	rec.buf[1] = *b;
	rec.dirty |= CH_DST;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDstBufferInfo);

u32 MApi_GFX_GetBufferInfo(struct gfx_buf *src, struct gfx_buf *dst)
{
	NEED_PTR(src);
	NEED_PTR(dst);
	NEED_OPEN();
	*src = rec.buf[0];
	*dst = rec.buf[1];
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetBufferInfo);

u32 MApi_GFX_SetClip(const struct gfx_point *a, const struct gfx_point *b)
{
	if (!a || !b)
		return API_FAIL;
	NEED_OPEN();
	rec.clip[0] = *a;
	rec.clip[1] = *b;
	rec.dirty |= CH_CLIP;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetClip);

u32 MApi_GFX_GetClip(struct gfx_point *a, struct gfx_point *b)
{
	if (!a || !b)
		return API_FAIL;
	NEED_OPEN();
	*a = rec.clip[0];
	*b = rec.clip[1];
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetClip);

static u32 record_key(int dst, u8 on, u32 op, u32 fmt, const u32 *from, const u32 *to)
{
	if (!from || !to)
		return API_FAIL;
	NEED_OPEN();
	rec.key[dst] = (struct key_rec){ on, op, fmt, *from, *to };
	rec.dirty |= dst ? CH_DKEY : CH_SKEY;
	return API_OK;
}

u32 MApi_GFX_SetSrcColorKey(u8 on, u32 op, u32 fmt, const u32 *from, const u32 *to)
{
	return record_key(0, on, op, fmt, from, to);
}
EXPORT_SYMBOL(MApi_GFX_SetSrcColorKey);

u32 MApi_GFX_SetDstColorKey(u8 on, u32 op, u32 fmt, const u32 *from, const u32 *to)
{
	return record_key(1, on, op, fmt, from, to);
}
EXPORT_SYMBOL(MApi_GFX_SetDstColorKey);

u32 MApi_GFX_EnableDFBBlending(u8 on)
{
	NEED_OPEN();
	rec.dfb_on = on;
	rec.dirty |= CH_DFB;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_EnableDFBBlending);

u32 MApi_GFX_SetDFBBldFlags(u16 flags)
{
	NEED_OPEN();
	rec.dfb_flags = flags;
	rec.dirty |= CH_DFB;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDFBBldFlags);

u32 MApi_GFX_SetDFBBldOP(u32 src_op, u32 dst_op)
{
	NEED_OPEN();
	rec.dfb_sop = src_op;
	rec.dfb_dop = dst_op;
	rec.dirty |= CH_DFB;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDFBBldOP);

/* The constant colour is the blend's too: its alpha becomes the blend constant. */
u32 MApi_GFX_SetDFBBldConstColor(u32 argb)
{
	NEED_OPEN();
	rec.dfb_argb = argb;
	rec.blend_konst = argb >> 24;
	rec.dirty |= CH_DFB | CH_BLEND;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDFBBldConstColor);

u32 MApi_GFX_EnableAlphaBlending(u8 on)
{
	NEED_OPEN();
	rec.blend_on = on;
	rec.dirty |= CH_BLEND;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_EnableAlphaBlending);

u32 MApi_GFX_SetAlphaSrcFrom(u32 from)
{
	NEED_OPEN();
	rec.blend_from = from;
	rec.dirty |= CH_BLEND;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetAlphaSrcFrom);

u32 MApi_GFX_SetAlphaBlending(u32 factor, u8 konst)
{
	NEED_OPEN();
	rec.blend_factor = factor;
	rec.blend_konst = konst;
	rec.dfb_argb = (rec.dfb_argb & 0x00ffffff) | (u32)konst << 24;
	rec.dirty |= CH_DFB | CH_BLEND;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetAlphaBlending);

u32 MApi_GFX_SetAlpha(u8 on, u32 factor, u32 from, u8 konst)
{
	NEED_OPEN();
	rec.blend_on = on;
	rec.blend_factor = factor;
	rec.blend_from = from;
	rec.blend_konst = konst;
	rec.dfb_argb = (rec.dfb_argb & 0x00ffffff) | (u32)konst << 24;
	rec.dirty |= CH_DFB | CH_BLEND;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetAlpha);

u32 MApi_GFX_SetAlphaCmp(u8 on, u32 mode)
{
	NEED_OPEN();
	rec.acmp_on = on;
	rec.acmp_mode = mode;
	rec.dirty |= CH_ACMP;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetAlphaCmp);

u32 MApi_GFX_SetMirror(u8 x, u8 y)
{
	NEED_OPEN();
	rec.mirror[0][0] = x;
	rec.mirror[0][1] = y;
	rec.dirty |= CH_SRC_MIRROR;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetMirror);

u32 MApi_GFX_SetDstMirror(u8 x, u8 y)
{
	NEED_OPEN();
	rec.mirror[1][0] = x;
	rec.mirror[1][1] = y;
	rec.dirty |= CH_DST_MIRROR;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDstMirror);

u32 MApi_GFX_SetRotate(u32 angle)
{
	NEED_OPEN();
	rec.angle = angle;
	rec.dirty |= CH_ROTATE;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetRotate);

u32 MApi_GFX_SetDC_CSC_FMT(u32 mode, u32 yuv_out, u32 in_range, u32 src_order, u32 dst_order)
{
	NEED_OPEN();
	rec.csc[0] = mode;
	rec.csc[1] = yuv_out;
	rec.csc[2] = in_range;
	rec.csc[3] = src_order;
	rec.csc[4] = dst_order;
	rec.dirty |= CH_CSC;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDC_CSC_FMT);

u32 MApi_GFX_SetStrBltSckType(u32 type, const u32 *argb)
{
	rec.sck_type = type;
	rec.sck_argb = *argb;
	rec.dirty |= CH_SCK;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetStrBltSckType);

u32 MApi_GFX_SetDither(u8 on)
{
	NEED_OPEN();
	rec.dither = on;
	rec.dirty |= CH_DITHER;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetDither);

/* ---- draws ---- */

u32 MApi_GFX_RectFill(const struct gfx_fill *f)
{
	struct ge_box b;
	u32 flags;

	NEED_PTR(f);
	NEED_DRV();
	draw_begin(true);
	b = f->box;
	flags = (f->flag & 1 ? F_GRAD_X : 0) | (f->flag & 2 ? F_GRAD_Y : 0);
	return draw_end(ge_fill(&b, fill_words(f->fmt, f->c0), fill_words(f->fmt, f->c1), flags));
}
EXPORT_SYMBOL(MApi_GFX_RectFill);

u32 MApi_GFX_DrawLine(const struct gfx_line *l)
{
	if (!l)
		return API_FAIL;
	NEED_DRV();
	draw_begin(true);
	return draw_end(ge_line(l->x0, l->y0, l->x1, l->y1, line_words(l->fmt, l->c0), line_words(l->fmt, l->c1),
				l->flag & 1 ? F_LINE_GRAD : 0, l->width));
}
EXPORT_SYMBOL(MApi_GFX_DrawLine);

/* The blit's drawing flags from the API's draw flags (1 stretch, 4 / 8 trapezoid) and the mirrors and turn kept. */
static int blit_draw(const struct gfx_blit *r, u32 draw_flags, const struct gfx_scale *sc)
{
	static const u32 mirror_flag[2][2] = {
		{ F_SRC_MIRROR_X, F_SRC_MIRROR_Y }, { F_DST_MIRROR_X, F_DST_MIRROR_Y },
	};
	struct ge_box src = r->src, dst = r->dst.box;
	struct ge_trap trap = r->dst.trap;
	struct ge_steps own, *steps = NULL;
	u32 f = 0;
	int side, axis;

	for (side = 0; side < 2; side++)
		for (axis = 0; axis < 2; axis++)
			if (ses.mirror[side][axis])
				f |= mirror_flag[side][axis];
	if (ses.angle >= 1 && ses.angle <= 3)
		f |= ses.angle << F_ROT_SHIFT;
	f |= (draw_flags & 1 ? F_STRETCH : 0) | (draw_flags & 4 ? F_TRAP_X : 0) | (draw_flags & 8 ? F_TRAP_Y : 0);
	if (sc && sc->step_x && sc->step_y) {
		own = (struct ge_steps){ sc->phase_x, sc->phase_y, sc->step_x, sc->step_y };
		steps = &own;
		f |= F_OWN_STEPS;
	}
	/* a plain copy may read pixels it writes */
	if (!(f & (F_STRETCH | F_SRC_MIRROR_X | F_SRC_MIRROR_Y | F_ROT_MASK)))
		f |= F_OVERLAP;
	if (f & (F_TRAP_X | F_TRAP_Y))
		return ge_trap_blit(&src, &trap, f, steps);
	return ge_blit(&src, &dst, f, steps);
}

u32 MApi_GFX_BitBlt(const struct gfx_blit *r, u32 draw_flags)
{
	NEED_PTR(r);
	NEED_DRV();
	draw_begin(true);
	return draw_end(blit_draw(r, draw_flags, NULL));
}
EXPORT_SYMBOL(MApi_GFX_BitBlt);

u32 MApi_GFX_BitBltEx(const struct gfx_blit *r, u32 draw_flags, const struct gfx_scale *sc)
{
	NEED_PTR(r);
	NEED_PTR(sc);
	NEED_DRV();
	draw_begin(true);
	return draw_end(blit_draw(r, draw_flags, sc));
}
EXPORT_SYMBOL(MApi_GFX_BitBltEx);

/* This engine has no second source: the recorded state is applied and the call fails. */
u32 MApi_GFX_BitbltByTwoSourceBuffer(const struct gfx_buf *dst, const void *rects, u32 draw_flags)
{
	NEED_PTR(dst);
	NEED_PTR(rects);
	NEED_DRV();
	draw_begin(false);
	return draw_end(GE_UNSUPPORTED);
}
EXPORT_SYMBOL(MApi_GFX_BitbltByTwoSourceBuffer);

u32 MApi_GFX_DrawOval(const struct ge_oval *o)
{
	NEED_DRV();
	draw_begin(false);
	ge_oval_draw(o);
	return draw_end(GE_OK);
}
EXPORT_SYMBOL(MApi_GFX_DrawOval);

/* ---- direct engine calls ---- */

#define HELD(stmt)	do { ge_hold(); stmt; ge_unhold(); } while (0)

u32 MApi_GFX_BeginDraw(void)
{
	NEED_DRV();
	HELD({ ge_hold(); ses.begun++; });
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_BeginDraw);

u32 MApi_GFX_EndDraw(void)
{
	NEED_DRV();
	HELD({ if (ses.begun) { ge_unhold(); ses.begun--; } });
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_EndDraw);

u32 MApi_GFX_FlushQueue(void)
{
	NEED_DRV();
	HELD(ge_wait_idle());
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_FlushQueue);

static u32 power(bool on)
{
	void __iomem *w = mhal_riu_direct(0x000B, 0x48);

	NEED_DRV();
	HELD({
		ge_wait_idle();
		if (on) {
			writew(readw(w) & ~1, w);
			ge_set_bits(R_EN, EN_ENGINE, true);
		} else {
			ge_set_bits(R_EN, EN_ENGINE, false);
			writew(readw(w) | 1, w);
		}
	});
	return API_OK;
}

u32 MApi_GFX_PowerOn(void)
{
	return power(true);
}
EXPORT_SYMBOL(MApi_GFX_PowerOn);

u32 MApi_GFX_PowerOff(void)
{
	return power(false);
}
EXPORT_SYMBOL(MApi_GFX_PowerOff);

u32 MApi_GFX_SetOnePixelMode(u8 on)
{
	NEED_DRV();
	HELD(ge_one_pixel(on));
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetOnePixelMode);

u32 MApi_GFX_SetIntensity(u32 idx, u32 fmt, const u32 *argb)
{
	if (!argb)
		return API_FAIL;
	NEED_DRV();
	HELD({
		u32 w = key_words(fmt, *argb);

		if (idx < 16) {
			ge_write(R_INTENS0 + 2 * idx, w & 0xffff);
			ge_write(R_INTENS0 + 2 * idx + 1, w >> 16);
		}
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetIntensity);

u32 MApi_GFX_GetIntensity(u32 idx, u32 *argb)
{
	int res = GE_BAD_PARAM;

	if (!argb)
		return API_FAIL;
	NEED_DRV();
	HELD({
		if (idx < 16) {
			*argb = (u32)ge_read(R_INTENS0 + 2 * idx + 1) << 16 | ge_read(R_INTENS0 + 2 * idx);
			res = GE_OK;
		}
	});
	return result(res);
}
EXPORT_SYMBOL(MApi_GFX_GetIntensity);

u32 MApi_GFX_SetROP2(u8 on, u32 rop)
{
	NEED_DRV();
	HELD({
		u16 en = ge_read(R_EN);

		if (on) {
			en |= EN_ROP;
			ge_write(R_ROP, (ge_read(R_ROP) & ~0xf) | (rop < 16 ? rop : 0));
		} else {
			en &= ~EN_ROP;
		}
		ge_write(R_EN, en);
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetROP2);

u32 MApi_GFX_Line_Pattern_Reset(void)
{
	NEED_DRV();
	HELD(ge_set_bits(R_LSTYLE, 0x0100, true));
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_Line_Pattern_Reset);

u32 MApi_GFX_Set_Line_Pattern(u8 on, u8 pattern, u8 repeat)
{
	NEED_DRV();
	HELD({
		u16 en = ge_read(R_EN);

		if (on) {
			en |= EN_LINEPAT;
			ge_write(R_LSTYLE, (ge_read(R_LSTYLE) & 0x0100) | (pattern & 0x3f) | ((repeat << 6) & 0xc0));
		} else {
			en &= ~EN_LINEPAT;
			ge_write(R_LSTYLE, 0x0100);
		}
		ge_write(R_EN, en);
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_Set_Line_Pattern);

u32 MApi_GFX_SetItalic(u8 on, u8 first_line, u8 first_offset, u8 delta)
{
	NEED_DRV();
	HELD({
		ge_write(R_ITALIC_OFS, (u16)first_line << 8 | first_offset);
		ge_write(R_ITALIC_D, delta & 0x1f);
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetItalic);

u32 MApi_GFX_SetPaletteOpt(const u32 *argb, u16 first, u16 last)
{
	u32 i;

	if (!argb)
		return API_FAIL;
	NEED_DRV();
	HELD({
		for (i = first; i <= last; i++, argb++) {
			if (i < ARRAY_SIZE(ge.palette)) {
				ge.palette[i] = *argb;
				ge.pal_dirty = true;
			}
		}
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetPaletteOpt);

u32 MApi_GFX_WriteProtect(u8 miu, u64 lo, u64 hi, u32 type)
{
	NEED_DRV();
	HELD({
		if ((hi & 0x07ffffff) >= (lo & 0x07ffffff) && miu <= 2) {
			unsigned int r = R_PROT0 + 4 * miu;

			if (type <= 1) {
				ge_write(r, lo & 0xffff);
				ge_write(r + 1, ((lo >> 16) & 0x7fff) | type << 15);
				ge_write(r + 2, hi & 0xffff);
				ge_write(r + 3, (hi >> 16) & 0x7fff);
				ge_set_bits(R_CFG, CFG_PROT0 << miu, true);
			} else if (type == 0xff) {
				ge_set_bits(R_CFG, CFG_PROT0 << miu, false);
			}
		}
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_WriteProtect);

/* Configuration: the MIU burst length (type 0) is the only one. */
u32 MApi_GFX_SetConfig(u32 type, const void *list, u32 len)
{
	const struct { u8 on; u32 burst; } *b = list;

	NEED_DRV();
	if (type != 0 || len != 8)
		return API_BAD_ARG;
	HELD({
		ge_set_bits(R_CFG, CFG_LEN_LIMIT, b->on);
		/* mask 0xf200 (bits 9, 12-15), not the five length bits 0x1f00: what this engine has always been given */
		ge_write(R_DBG, (ge_read(R_DBG) & ~0xf200) | (((b->burst - 1) << 8) & 0xf200));
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetConfig);

u32 MApi_GFX_GetConfig(u32 type, struct gfx_config *out, u32 len)
{
	if (!rec.open) {
		memset(&ses, 0, sizeof(ses));
		rec.open = true;
	}
	if (type != 0 || len != 16)
		return API_BAD_ARG;
	if (!ge.up)
		return API_FAIL;
	out->compat = ge.cfg_compat;
	out->hk = ge.cfg_hk;
	put_unaligned(ge.vq_bytes, &out->vq_bytes);
	put_unaligned(ge.vq_phys, &out->vq_addr);
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetConfig);

/* ---- fences ---- */

u32 MApi_GFX_SetTAGID(u16 tag)
{
	NEED_DRV();
	HELD(ge_write_fence(tag));
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetTAGID);

u32 MApi_GFX_GetTAGID(u16 *tag)
{
	NEED_DRV();
	if (!tag)
		return API_FAIL;
	HELD(*tag = ge_read(R_TAG));
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetTAGID);

u16 MApi_GFX_SetNextTAGID(void)
{
	u16 tag;

	NEED_DRV();
	HELD({
		tag = ge_next_fence(true);
		ge_write_fence(tag);
	});
	return tag;
}
EXPORT_SYMBOL(MApi_GFX_SetNextTAGID);

u16 MApi_GFX_GetNextTAGID(u8 step)
{
	u16 tag;

	NEED_DRV();
	HELD(tag = ge_next_fence(step));
	return tag;
}
EXPORT_SYMBOL(MApi_GFX_GetNextTAGID);

u32 MApi_GFX_WaitForTAGID(u16 tag)
{
	NEED_DRV();
	return ge_wait_fence(tag) ? API_OK : API_FAIL;
}
EXPORT_SYMBOL(MApi_GFX_WaitForTAGID);

/* ---- command queue: each setter changes its field and sends the whole set ---- */

static u32 vq_apply(void)
{
	HELD({
		u32 code = rec.vq_code <= 8 ? rec.vq_code : 0;

		ge_wait_idle();
		ge_set_bits(R_CFG, CFG_VQ, rec.vq_on);
		ge_wait_idle();		/* the queue changes only while empty */
		ge_vq_program(rec.vq_addr, code);
		vq_thresholds(rec.vq_rth, rec.vq_wth);
	});
	return API_OK;
}

u32 MApi_GFX_EnableVCmdQueue(u16 on)
{
	NEED_DRV();
	rec.vq_on = on;
	return vq_apply();
}
EXPORT_SYMBOL(MApi_GFX_EnableVCmdQueue);

u32 MApi_GFX_SetVCmdBuffer(u64 addr, u32 code)
{
	NEED_DRV();
	rec.vq_addr = addr;
	rec.vq_code = code;
	return vq_apply();
}
EXPORT_SYMBOL(MApi_GFX_SetVCmdBuffer);

u32 MApi_GE_SetVCmd_R_Thread(u8 t)
{
	NEED_DRV();
	rec.vq_rth = t;
	return vq_apply();
}
EXPORT_SYMBOL(MApi_GE_SetVCmd_R_Thread);

u32 MApi_GE_SetVCmd_W_Thread(u8 t)
{
	NEED_DRV();
	rec.vq_wth = t;
	return vq_apply();
}
EXPORT_SYMBOL(MApi_GE_SetVCmd_W_Thread);

/* ---- ARGB1555 alpha, scaling coefficient ---- */

u32 MApi_GFX_SetAlpha_ARGB1555(u8 a)
{
	NEED_DRV();
	HELD(ge_write(R_BLEND, (ge_read(R_BLEND) & 0x00ff) | (u16)a << 8));
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetAlpha_ARGB1555);

u32 MApi_GFX_GetAlpha_ARGB1555(u8 *a)
{
	NEED_DRV();
	HELD({ if (a) *a = ge_read(R_BLEND) >> 8; });
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetAlpha_ARGB1555);

u32 MApi_GFX_SetAlphaThr_ARGB1555(u8 t)
{
	NEED_DRV();
	HELD(ge_write(R_ALPHA, (ge.shadow[R_ALPHA] & 0xff00) | t));
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetAlphaThr_ARGB1555);

u32 MApi_GFX_GetAlphaThr_ARGB1555(u8 *t)
{
	NEED_DRV();
	HELD({ if (t) *t = ge.shadow[R_ALPHA] & 0xff; });
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetAlphaThr_ARGB1555);

u32 MApi_GFX_SetScallingCoeff(u16 c)
{
	NEED_OPEN();
	ge_scale_coeff = (c >= 1 && c <= 999) ? c : 500;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetScallingCoeff);

u32 MApi_GFX_GetScallingCoeff(u16 *c)
{
	NEED_OPEN();
	*c = ge_scale_coeff;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetScallingCoeff);

/* ---- TLB: this engine has none ---- */

u32 MApi_GFX_SetTLBMode(u32 mode)
{
	NEED_OPEN();
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetTLBMode);

u32 MApi_GFX_SetTLBBaseADDR(u64 src, u64 dst)
{
	NEED_OPEN();
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetTLBBaseADDR);

u32 MApi_GFX_SetTLBFlushTable(u8 on)
{
	NEED_OPEN();
	return API_FAIL;
}
EXPORT_SYMBOL(MApi_GFX_SetTLBFlushTable);

u32 MApi_GFX_SetTLBTag(u16 tag)
{
	NEED_OPEN();
	return API_FAIL;
}
EXPORT_SYMBOL(MApi_GFX_SetTLBTag);

/* ---- information ---- */

u32 MApi_GFX_GetGECaps(u32 cap, void *out, u32 size)
{
	u8 *o = out;
	u32 res = API_OK;

	if (!out)
		return API_FAIL;
	NEED_DRV();
	ge_hold();
	switch (cap) {
	case 0:		/* multi-pixel: the word unit, no multi-pixel mode */
		if (size != 3) {
			res = API_BAD_ARG;
			break;
		}
		put_unaligned((u16)16, (u16 *)o);
		o[2] = 0;
		break;
	case 1:		/* down-scaling: up to 1/32, continuous from 1, full range */
		if (size != 4) {
			res = API_BAD_ARG;
			break;
		}
		o[0] = 1;
		o[1] = 0x20;
		o[2] = 1;
		o[3] = 1;
		break;
	case 2:		/* every DFB blend flag */
		if (size != 2) {
			res = API_BAD_ARG;
			break;
		}
		put_unaligned((u16)0x03ff, (u16 *)o);
		break;
	case 3: {	/* alignment of a format: in {fmt, side, kind}, out base and pitch alignment */
		u8 bytes = ge_fmt_bytes(get_unaligned((u32 *)o), get_unaligned((u32 *)(o + 4)) == 1);

		switch (get_unaligned((u32 *)(o + 8))) {
		case 0:		/* a format the side cannot take answers 4 */
			o[12] = o[13] = bytes ?: 4;
			break;
		case 1:		/* multi-pixel: none */
			o[12] = o[13] = 0;
			res = API_BAD_ARG;
			break;
		}
		break;
	}
	case 4:		/* no TLB */
		if (size != 1) {
			res = API_BAD_ARG;
			break;
		}
		o[0] = 0;
		break;
	default:
		res = API_BAD_ARG;
	}
	ge_unhold();
	return res == API_OK ? API_OK : API_FAIL;
}
EXPORT_SYMBOL(MApi_GFX_GetGECaps);

u32 MApi_GFX_GetAlignCaps(void *info)
{
	MApi_GFX_GetGECaps(3, info, 0x0e);
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetAlignCaps);

u32 MApi_GFX_QueryDFBBldCaps(u16 *flags)
{
	return MApi_GFX_GetGECaps(2, flags, 2);
}
EXPORT_SYMBOL(MApi_GFX_QueryDFBBldCaps);

/* 32 zero bytes, the 128 register words as last written, a zero semaphore word */
u32 MApi_GFX_GetInfo(void *out)
{
	u8 *o = out;

	if (!out)
		return API_FAIL;
	NEED_DRV();
	HELD({
		memset(o, 0, 32);
		memcpy(o + 32, ge.shadow, sizeof(ge.shadow));
		memset(o + 32 + sizeof(ge.shadow), 0, 4);
	});
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetInfo);

u32 MApi_GFX_GetStatus(u8 *busy_free)
{
	*busy_free = 1;
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetStatus);

void MApi_GFX_SetDbgLevel(u32 level)
{
	if (!rec.open || !ses.drv_up)
		return;
	/* nothing here prints by level; the engine is still taken and given back */
	ge_hold();
	ge_unhold();
}
EXPORT_SYMBOL(MApi_GFX_SetDbgLevel);

u32 MApi_GFX_SetHK(u8 hk)
{
	NEED_DRV();
	HELD(ge.sem = hk ? SEM_HOST : SEM_OTHER);
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_SetHK);

u32 MApi_GFX_GetHK(u8 *hk)
{
	NEED_DRV();
	HELD(*hk = ge.sem == SEM_HOST);
	return API_OK;
}
EXPORT_SYMBOL(MApi_GFX_GetHK);

/* ---- interrupt ---- */

u32 MApi_GE_SupportInterrupt(void)
{
	NEED_OPEN();
	return API_OK;
}
EXPORT_SYMBOL(MApi_GE_SupportInterrupt);

u32 MAPI_GE_GetIrqNum(u32 *irq)
{
	*irq = ge_irq_number();
	return API_OK;
}
EXPORT_SYMBOL(MAPI_GE_GetIrqNum);

/*
 * The interrupt word and the fence are touched without holding the engine: ClearInterrupt runs in the interrupt
 * handler, where the engine's mutex cannot be taken (gfx-ge.md §4.7, §4.12).
 */
u32 MApi_GE_EnableInterrupt(void)
{
	NEED_DRV();
	ge_irq_enable();
	return API_OK;
}
EXPORT_SYMBOL(MApi_GE_EnableInterrupt);

u32 MApi_GE_DisableInterrupt(void)
{
	NEED_DRV();
	ge_irq_disable();
	return API_OK;
}
EXPORT_SYMBOL(MApi_GE_DisableInterrupt);

u32 MApi_GE_ClearInterrupt(void)
{
	NEED_DRV();
	ge_irq_clear();
	return API_OK;
}
EXPORT_SYMBOL(MApi_GE_ClearInterrupt);

u32 MApi_GE_TagIsFinish(u16 tag)
{
	bool done;

	NEED_DRV();
	done = ge_fence_done(tag);
	return done;
}
EXPORT_SYMBOL(MApi_GE_TagIsFinish);
