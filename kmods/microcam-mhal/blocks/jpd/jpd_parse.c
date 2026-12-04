// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * JPD: reading a JPEG's header on the CPU — markers, tables, frame and scan — and the picture's geometry the engine
 * is programmed with. Specification: docs/firmware/components/mhal-jpd.md §6.1-§6.5.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <microcam_linux.h>

#include <mhal/core.h>
#include <mhal/params.h>
#include "jpd.h"

/* the standard Huffman tables of T.81 Annex K as one DHT body (four tables); the quantisers are in jpd_hw.c */
static const u8 annex_k_dht[] = {
	0x00, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
	0x10, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d,
	0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
	0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
	0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
	0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
	0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
	0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
	0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
	0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
	0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
	0x01, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
	0x11, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77,
	0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
	0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
	0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
	0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
	0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
	0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
	0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
	0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
	0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

/* ---- bytes of the picture ---- */

/* the next byte; past the end the input reads as FF D9 FF D9 ... */
static int take(struct jpd_pic *p)
{
	int c;

	if (!p->left) {
		p->eoi_phase ^= 1;
		return p->eoi_phase ? 0xff : 0xd9;
	}
	if (p->left > p->left2)
		c = *p->p1++;
	else
		c = *p->p2++;
	p->left--;
	return c;
}

int jpd_take(struct jpd_pic *p)
{
	return take(p);
}

static u32 take16(struct jpd_pic *p)
{
	u32 hi = take(p);

	return hi << 8 | take(p);
}

/* an entropy-coded byte, FF 00 read as FF; a marker is not passed: it reads as FF bytes until a scan takes it */
int jpd_next_byte(struct jpd_pic *p)
{
	int c;

	if (!p->left) {
		p->eoi_phase ^= 1;
		return 0;
	}
	c = *p->p1++;
	p->left--;
	if (c != 0xff)
		return c;
	if (!p->left) {
		p->p1--;
		p->left++;
		p->eoi_phase ^= 1;
		return 0xff;
	}
	c = *p->p1++;
	p->left--;
	if (c) {
		p->p1 -= 2;
		p->left += 2;
	}
	return 0xff;
}

static void skip_n(struct jpd_pic *p, u32 n)
{
	while (n--)
		take(p);
}

/* ---- the state a new picture starts from ---- */

void jpd_pic_reset(struct jpd_ctx *ctx)
{
	static const u8 default_ids[3] = { 1, 2, 3 };
	struct jpd_pic *p = &ctx->pic;

	memset(p, 0, sizeof(*p));
	p->p1 = ctx->in.va1;
	p->p2 = ctx->in.va2;
	p->left = ctx->in.size1 + ctx->in.size2;
	p->left2 = ctx->in.size2;
	memcpy(p->ids, default_ids, sizeof(default_ids));

	ctx->err = 0;
	ctx->mode = JPD_MODE_FRAME;
	ctx->param4 = 1;
	ctx->lines = 0x20;
}

/* ---- segments ---- */

static int read_dht_body(struct jpd_pic *p, int (*next)(void *), void *src, u32 len)
{
	while (len) {
		u32 sel = next(src), total = 0, i, l;
		u8 count[17] = { 0 }, syms[256];
		struct jpd_huff *h;

		for (l = 1; l <= 16; l++) {
			count[l] = next(src);
			total += count[l];
		}
		if (total > 255)
			return JE_DHT_COUNT;
		for (i = 0; i < total; i++)
			syms[i] = next(src);
		if (len < 17 + total)
			return JE_DHT_LENGTH;
		len -= 17 + total;

		sel = (sel & 0x0f) + ((sel & 0x10) ? 4 : 0);
		if (sel > 7)
			return JE_DHT_INDEX;
		h = &p->huff[sel];
		memcpy(h->count, count, sizeof(count));
		memcpy(h->sym, syms, total);
		for (l = 1, i = 0; l <= 16; i += count[l++])
			h->first[l] = i;
		h->present = 1;
	}
	return 0;
}

static int next_from_stream(void *src)
{
	return take(src);
}

static int read_dht(struct jpd_pic *p)
{
	u32 len = take16(p);
	int err;

	if (len < 2)
		return JE_DHT_LENGTH;
	err = read_dht_body(p, next_from_stream, p, len - 2);
	if (!err)
		p->seen |= JPD_SEEN_DHT;
	return err;
}

struct mem_src {
	const u8 *at;
};

static int next_from_mem(void *src)
{
	struct mem_src *m = src;

	return *m->at++;
}

static void load_annex_k(struct jpd_pic *p)
{
	struct mem_src m = { annex_k_dht };

	read_dht_body(p, next_from_mem, &m, sizeof(annex_k_dht));
	p->seen |= JPD_SEEN_DHT;
}

/* natural (row-major) position of each zig-zag index, T.81 Figure A.6 */
static const u8 zigzag[64] = {
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21,
	28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61,
	54, 47, 55, 62, 63,
};

/* the quantisers, kept for the engine; of a 16-bit value the engine's 8 bits take the low byte */
static int read_dqt(struct jpd_pic *p)
{
	u32 len = take16(p);

	if (len < 2)
		return JE_DQT_LENGTH;
	len -= 2;
	while (len) {
		u32 pt = take(p), wide = pt >> 4, id = pt & 0x0f, used, k;

		if (id > 3)
			return JE_DQT_INDEX;
		for (k = 0; k < 64; k++)
			p->qt[id][zigzag[k]] = wide ? take16(p) : take(p);
		used = wide ? 129 : 65;
		if (len < used)
			return JE_DQT_SHORT;
		len -= used;
		p->qt_present[id] = 1;
	}
	p->seen |= JPD_SEEN_DQT;
	return 0;
}

static int read_dri(struct jpd_pic *p)
{
	if (take16(p) != 4)
		return JE_DRI_LENGTH;
	p->restart = take16(p);
	return 0;
}

static int skip_segment(struct jpd_pic *p)
{
	u32 len = take16(p);

	if (len < 2)
		return JE_SEGMENT_LENGTH;
	skip_n(p, len - 2);
	return 0;
}

/* Exif: its payload goes to the start of the intermediate buffer */
static int keep_app1(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	u32 len = take16(p), i;

	if (len < 2)
		return JE_APP1_LENGTH;
	if (!ctx->dev->work.va) {
		pr_err("jpd: no intermediate buffer for the Exif data\n");
		skip_n(p, len - 2);
		return 0;
	}
	for (i = 0; i < len - 2; i++)
		ctx->dev->work.va[i] = take(p);
	return 0;
}

static int next_marker(struct jpd_pic *p)
{
	int c;

	do {
		while (take(p) != 0xff)
			;
		do
			c = take(p);
		while (c == 0xff);
	} while (!c);
	return c;
}

static bool is_frame_marker(int m)
{
	return m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc;
}

/* read segments up to a frame, scan, SOI or EOI marker and return it, or an error */
static int walk_segments(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;

	for (;;) {
		int m = next_marker(p), err;

		if (is_frame_marker(m) || m == 0xd8 || m == 0xd9 || m == 0xda)
			return m;
		if (m >= 0x02 && m <= 0xbf)	/* reserved: no segment, the search goes on */
			continue;
		if (m == 0x01 || m == 0xc8 || (m >= 0xd0 && m <= 0xd7))
			return JE_MARKER;
		switch (m) {
		case 0xcc:
			return JE_UNSUPPORTED;
		case 0xc4:
			err = read_dht(p);
			break;
		case 0xdb:
			err = read_dqt(p);
			break;
		case 0xdd:
			err = read_dri(p);
			break;
		case 0xe1:
			err = keep_app1(ctx);
			break;
		default:
			err = skip_segment(p);
			break;
		}
		if (err)
			return err;
	}
}

/* ---- frame ---- */

/* the largest width or height a maximum allows: eight times it, clamped to 16 bits */
static u32 size_limit(u16 max)
{
	return max >= 0x1fff ? 0xfff8 : max * 8u;
}

static u32 progressive_need(u32 w, u32 h)
{
	return (((h + 7) & ~7u) * ((w + 7) >> 3) >> 3) * 0x186 + 0x10130;
}

static int read_frame(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	u32 len = take16(p), wlim, hlim, i;

	if (take(p) != 8)
		return JE_PRECISION;
	wlim = size_limit(p->progressive ? ctx->pmax_w : ctx->max_w);
	hlim = size_limit(p->progressive ? ctx->pmax_h : ctx->max_h);
	p->height = p->out_h = take16(p);
	p->width = p->out_w = take16(p);
	if (p->progressive && progressive_need(p->width, p->height) > ctx->dev->work.size) {
		pr_warn("jpd: progressive %ux%u needs %u bytes, the intermediate buffer has %u\n", p->width, p->height,
			progressive_need(p->width, p->height), ctx->dev->work.size);
		return JE_NO_MEMORY;
	}
	if (!p->height || p->height > hlim)
		return JE_HEIGHT;
	if (!p->width || p->width > wlim)
		return JE_WIDTH;
	p->ncomp = take(p);
	if (p->ncomp > 4)
		return JE_COMPONENTS;
	if (len != p->ncomp * 3u + 8)
		return JE_SOF_LENGTH;
	for (i = 0; i < p->ncomp; i++) {
		u32 s;

		p->cid[i] = take(p);
		s = take(p);
		p->hs[i] = s >> 4;
		p->vs[i] = s & 0x0f;
		p->tq[i] = take(p);
		if (!p->cid[i]) {
			p->ids[0] = 0;
			p->ids[1] = 1;
			p->ids[2] = 2;
		}
	}
	if (p->ncomp == 1)
		p->hs[0] = p->vs[0] = 1;
	return 0;
}

static bool ends_with_eoi(const struct jpd_ctx *ctx)
{
	const struct mhal_jpd_input *in = &ctx->in;
	u32 n = in->size1 + in->size2;
	u8 b[2];
	int i;

	if (n < 2)
		return false;
	for (i = 0; i < 2; i++) {
		u32 at = n - 2 + i;

		b[i] = at < in->size1 ? ((u8 *)in->va1)[at] : ((u8 *)in->va2)[at - in->size1];
	}
	return b[0] == 0xff && b[1] == 0xd9;
}

/* SOI, the segments before the frame, the frame */
int jpd_read_header(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	int prev = take(p), cur = take(p), m, n;

	if (prev != 0xff || cur != 0xd8) {
		for (n = 0x1000; ; ) {
			if (--n == 0)
				return JPD_QUIET;
			prev = cur;
			cur = take(p);
			if (prev == 0xff && cur == 0xd8)
				break;
		}
	}
	if (ctx->dev->want_eoi && !ends_with_eoi(ctx)) {
		pr_warn("jpd: the input does not end in FF D9\n");
		return JE_NO_EOI;
	}

	m = walk_segments(ctx);
	if (m < 0)
		return m;
	switch (m) {
	case 0xc2:
		p->progressive = 1;
		if (!mhal_param_jpd_prog_support) {
			pr_warn("jpd: progressive JPEG, and progressive_support is off\n");
			return JPD_QUIET;
		}
		fallthrough;
	case 0xc0:
	case 0xc1:
		return read_frame(ctx);
	case 0xc9:
		return JE_UNSUPPORTED;
	default:
		return JE_NOT_JPEG;
	}
}

/* ---- scan ---- */

static int read_scan(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	u32 len = take16(p), n = take(p), i;

	if (len != 6 + 2 * n || n < 1 || n > 4)
		return JE_SOS_LENGTH;
	p->nscan = n;
	for (i = 0; i < n; i++) {
		u32 id = take(p), t = take(p), c;

		for (c = 0; c < p->ncomp; c++)
			if (p->cid[c] == id)
				break;
		if (c >= p->ncomp)
			return JE_SOS_COMPONENT;
		p->scan[i] = c;
		p->dc_tab[c] = t >> 4;
		p->ac_tab[c] = (t & 0x0f) + 4;
	}
	p->ss = take(p);
	p->se = take(p);
	i = take(p);
	p->ah = i >> 4;
	p->al = i & 0x0f;
	if (!p->progressive) {
		p->ss = 0;
		p->se = 63;
	}
	/* a sequential picture whose second and third frame components decode with different tables */
	if (!p->progressive && n == 3 && (p->dc_tab[1] != p->dc_tab[2] || p->ac_tab[1] != p->ac_tab[2]))
		p->three_tables = 1;
	return 0;
}

/* the next scan: 1 read, 0 at EOI, or an error */
int jpd_find_scan(struct jpd_ctx *ctx)
{
	int m = walk_segments(ctx), err;

	if (m < 0)
		return m;
	if (m == 0xd9)
		return 0;
	if (m != 0xda)
		return JE_MARKER;
	err = read_scan(ctx);
	return err ? err : 1;
}

/* ---- tables a scan needs ---- */

/* the first code of each code length (T.81 Annex C) */
static void derive_codes(struct jpd_huff *h)
{
	u32 l, code = 0;

	for (l = 1; l <= 16; l++) {
		h->lead[l] = h->count[l] ? code : 0;
		code = (code + h->count[l]) << 1;
	}
}

/* the software decoder's view: a code of length l is valid up to maxcode[l]; its symbol is sym[valoff[l] + code] */
static void derive_fast(const struct jpd_huff *h, struct jpd_fast *f)
{
	u32 l, code = 0;	/* the codes counted in full: an over-full table's run past 16 bits */

	for (l = 1; l <= 16; l++) {
		f->maxcode[l] = h->count[l] ? (s32)(code + h->count[l] - 1) : -1;
		f->valoff[l] = (s32)h->first[l] - (s32)code;
		code = (code + h->count[l]) << 1;
	}
	f->maxcode[17] = 0x7fffffff;
}

static bool scan_has_tables(const struct jpd_pic *p)
{
	u32 i;

	for (i = 0; i < p->nscan; i++) {
		u32 c = p->scan[i];

		if (p->ss == 0 && !p->huff[p->dc_tab[c]].present)
			return false;
		if (p->se > 0 && !p->huff[p->ac_tab[c]].present)
			return false;
	}
	return true;
}

/* the Huffman tables ready for the scan: Annex K's when the picture gave none; a scan naming a table not given
 * derives nothing, and the engine is then given the tables without their codes */
int jpd_scan_tables(struct jpd_pic *p)
{
	u32 t;

	if (!(p->seen & JPD_SEEN_DHT))
		load_annex_k(p);
	if (!scan_has_tables(p))
		return JE_BAD_HUFF;
	for (t = 0; t < 8; t++) {
		if (!p->huff[t].present)
			continue;
		derive_codes(&p->huff[t]);
		if (p->progressive)
			derive_fast(&p->huff[t], &p->fast[t]);
	}
	return 0;
}

/* every quantiser the scan names was given, when the picture has a DQT */
static int quant_check(const struct jpd_pic *p)
{
	u32 i;

	if (!(p->seen & JPD_SEEN_DQT))
		return 0;
	for (i = 0; i < p->nscan; i++) {
		u32 t = p->tq[p->scan[i]];

		if (t > 3 || !p->qt_present[t])
			return JE_NO_QUANT;
	}
	return 0;
}

/* ---- geometry ---- */

static void choose_scale(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	u32 mw = p->progressive ? ctx->pmax_w : ctx->max_w;
	u32 mh = p->progressive ? ctx->pmax_h : ctx->max_h;
	u32 w = p->width, h = p->height;
	u32 mcu_w = 8 * p->hs[0], mcu_h = 8 * p->vs[0];

	p->aligned_w = (w + mcu_w - 1) / mcu_w * mcu_w;
	p->aligned_h = (h + mcu_h - 1) / mcu_h * mcu_h;
	if (w > 4 * mw || h > 4 * mh)
		p->scale = 3;
	else if (w > 2 * mw || h > 2 * mh)
		p->scale = 2;
	else if (w > mw || h > mh)
		p->scale = 1;
	else
		p->scale = 0;
	p->out_w = p->aligned_w >> p->scale;
	p->out_h = p->aligned_h >> p->scale;
	p->pitch_w = p->scale ? p->aligned_w & ~((8u << p->scale) - 1) : p->aligned_w;

	/* what the debug view shows as the picture after scaling (the cut one divided by the scale code) */
	p->ratio = 1 << p->scale;
	p->view_h = (h + (1u << p->scale) - 1) >> p->scale;
	if (p->pitch_w != p->aligned_w) {
		p->view_w = p->view_line = p->pitch_w / p->scale;
	} else {
		p->view_w = w >> p->scale;
		p->view_line = p->aligned_w >> p->scale;
	}
}

/* the sampling layouts the engine decodes */
static int choose_layout(struct jpd_pic *p)
{
	static const struct {
		u8 h, v, layout, blocks;
	} y_modes[] = {
		{ 1, 1, 1, 3 }, { 2, 1, 2, 4 }, { 1, 2, 3, 4 }, { 2, 2, 4, 6 }, { 4, 1, 5, 6 },
	};
	u32 i, mcu_w;

	if (p->ncomp == 1) {
		p->layout = 0;
		p->mcu_blocks = 1;
	} else if (p->ncomp == 3) {
		if (p->hs[1] != 1 || p->vs[1] != 1 || p->hs[2] != 1 || p->vs[2] != 1)
			return JE_SAMPLING;
		for (i = 0; i < ARRAY_SIZE(y_modes); i++)
			if (y_modes[i].h == p->hs[0] && y_modes[i].v == p->vs[0])
				break;
		if (i == ARRAY_SIZE(y_modes))
			return JE_SAMPLING;
		if (i == 0 && (p->cid[0] == 'R' || p->cid[0] == 'G' || p->cid[0] == 'B'))
			return JE_SAMPLING;
		p->layout = y_modes[i].layout;
		p->mcu_blocks = y_modes[i].blocks;
	} else {
		return JE_LAYOUT;
	}
	mcu_w = 8 * p->hs[0];
	if (p->mcu_blocks * ((p->out_w + mcu_w - 1) / mcu_w) > 6144)
		return JE_TOO_WIDE;
	return 0;
}

/* what the hardware path needs after the scan header: a layout the engine takes, the tables the scan names */
static int baseline_tail(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	int err = jpd_find_scan(ctx);

	if (err <= 0)
		return err ? err : JPD_QUIET;
	choose_scale(ctx);
	err = choose_layout(p) ? JE_UNSUPPORTED : 0;
	if (!err)
		err = jpd_scan_tables(p);
	if (!err)
		err = quant_check(p);
	if (err) {
		ctx->err = err;
		return JPD_REFUSED;
	}
	return 0;
}

/* after the frame: the first scan and the geometry (baseline), or the whole software decode (progressive) */
int jpd_finish_header(struct jpd_ctx *ctx)
{
	struct jpd_pic *p = &ctx->pic;
	int err;

	if (!p->progressive)
		return baseline_tail(ctx);
	choose_scale(ctx);
	err = choose_layout(p);
	if (err)
		return err;
	return jpd_prog_decode(ctx);
}

/* the progressive decoder's memory: the intermediate buffer past the Exif copy, zeroed, freed all at once */
void *jpd_pool_get(struct jpd_ctx *ctx, u32 size)
{
	struct jpd_pic *p = &ctx->pic;
	u8 *at;

	size = ALIGN(size, 8);
	if (!ctx->dev->work.va || JPD_POOL_START + p->pool_used + size > ctx->dev->work.size)
		return NULL;
	at = ctx->dev->work.va + JPD_POOL_START + p->pool_used;
	p->pool_used += size;
	memset(at, 0, size);
	return at;
}

void jpd_pic_free(struct jpd_pic *p)
{
	p->pool_used = 0;
}
