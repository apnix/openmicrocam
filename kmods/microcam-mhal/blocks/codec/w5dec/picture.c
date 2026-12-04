// SPDX-License-Identifier: MIT-0 OR GPL-2.0
#include "dec_priv.h"

#define FB_BATCH	7	/* frames per SET_FB: an eighth slot would reach the in-place bounds at 0x1a4 */
#define FB_FIRST	BIT(3)
#define FB_LAST		BIT(4)

static int set_fb_pool(const struct dec_fbs *f, u32 count, bool display)
{
	u32 first;

	for (first = 0; first < count; first += FB_BATCH) {
		u32 n = min_t(u32, count - first, FB_BATCH);
		u32 flags = (first ? 0 : FB_FIRST) | (first + n == count ? FB_LAST : 0);
		u32 i;
		int ret;

		for (i = 0; i < n; i++) {
			u32 index = first + i;
			u32 reg = 0x134 + i * 16;

			if (display) {	/* a display picture has no tables */
				w5_wr(0x1b4 + i * 4, 0);
				w5_wr(reg + 12, 0);
				w5_wr(reg + 8, ~0u);
				w5_wr(reg + 4, lower_32_bits(f->disp_chroma[index]));
				w5_wr(reg, lower_32_bits(f->disp_luma[index]));
				continue;
			}
			w5_wr(0x1b4 + i * 4, lower_32_bits(f->mv[index]));
			w5_wr(reg + 12, lower_32_bits(f->fbc_c[index]));
			w5_wr(reg + 8, lower_32_bits(f->fbc_y[index]));
			w5_wr(reg + 4, lower_32_bits(f->chroma[index]));
			w5_wr(reg, lower_32_bits(f->luma[index]));
		}
		/* each in-place picture's bounds: its last luma byte, its last byte */
		for (i = 0; !display && !first && i < f->ring_ref; i++) {
			u32 luma = lower_32_bits(f->luma[i]), chroma = lower_32_bits(f->chroma[i]);

			w5_wr(0x1a4 + i * 8, chroma - 1);
			w5_wr(0x1a8 + i * 8, luma + w5_fb_size(f->stride, (chroma - luma) / f->stride, f->fb_kind) - 1);
		}
		w5_wr(0x120, first << 8 | (first + n - 1));
		w5_wr(0x104, flags);
		ret = w5_op_issue(DEC_SET_FB, ~0u, NULL);
		if (ret)
			return ret;
	}
	return W5_OK;
}

int w5dec_set_fb(struct w5dec_state *d, const struct dec_fbs *f)
{
	u32 size = dec_dimensions(d->sequence.width, f->height);
	/* the display pool holds the scaler's pictures when it scales */
	u32 disp_size = dec_dimensions(f->scale_w ?: d->sequence.width, f->scale_h ?: f->height);
	u32 format = !!d->open.cbcr_interleave << 23;
	u32 dpb = f->mv_range << 16 | f->ring_ref;	/* the motion range and the in-place pictures, with both pools */
	int ret;

	if (!f->count || f->count > W5DEC_FB_MAX || f->disp_count > W5DEC_FB_MAX)
		return W5_BAD_FB;

	w5_op_begin(dec_instance(d));
	/* the display pool's layout first, a command of its own, then its pictures; the reference pool after */
	w5_wr(0x118, 0x30010000 | format | (f->disp_count ? f->disp_stride : 0));
	w5_wr(0x11c, disp_size);
	w5_wr(0x1dc, dpb);
	w5_wr(0x120, 0xffff);
	w5_wr(0x104, FB_FIRST | FB_LAST);
	ret = w5_op_issue(DEC_SET_FB, ~0u, NULL);
	if (!ret)
		ret = set_fb_pool(f, f->disp_count, true);
	if (!ret) {
		w5_wr(0x118, format | f->stride);
		w5_wr(0x11c, size);
		w5_wr(0x1dc, dpb);
		ret = set_fb_pool(f, f->count, false);
	}
	if (!ret) {
		d->scale_w = f->scale_w ?: d->sequence.width;
		d->scale_h = f->scale_h ?: d->sequence.height;
	}
	w5_op_end();
	return ret;
}

/* the bit of 0x150 that puts line buffer n in the SRAM */
static const u8 line_bit[4] = { 0, 5, 9, 15 };

/* the output words of a picture, with the SRAM use for the sequence's width in the picture's SRAM (0x150) */
static u32 dec_output_args(struct w5dec_state *d, const struct dec_pic *p)
{
	u32 sa = w5_secaxi(dec_standard(d), d->sequence.width, p->sram_base, p->sram_size);
	u32 use = 0;
	int i;

	d->scale_w = p->out_w ?: d->scale_w;
	d->scale_h = p->out_h ?: d->scale_h;
	/* the caller's planes (none in mhal-buffer mode), the output size, the crop */
	w5_wr(0x158, lower_32_bits(p->out_y));
	w5_wr(0x15c, lower_32_bits(p->out_c));
	w5_wr(0x160, lower_32_bits(p->out_cr));
	w5_wr(0x164, p->out_stride);
	w5_wr(0x154, dec_dimensions(d->scale_w, d->scale_h));
	w5_wr(0x178, !!p->tiled);
	/* the crop's inclusive edges, the far one in the high half; none without both far edges */
	w5_wr(0x170, p->crop_right && p->crop_bottom ? p->crop_right << 16 | p->crop_left : 0);
	w5_wr(0x174, p->crop_right && p->crop_bottom ? p->crop_bottom << 16 | p->crop_top : 0);
	for (i = 0; i < 4; i++)
		if (sa & W5_SA_LINE(i))
			use |= 1u << line_bit[i];
	return use;
}

/* the output words alone, as a sequence change sends them before its buffers are registered */
int w5dec_linear(struct w5dec_state *d, const struct dec_pic *p)
{
	int ret;

	w5_op_begin(dec_instance(d));
	d->sram_flags = dec_output_args(d, p);
	w5_wr(0x150, d->sram_flags);
	ret = dec_query(0x41);
	w5_op_end();
	return ret;
}

int w5dec_decode(struct w5dec_state *d, const struct dec_pic *p)
{
	u32 sram_flags, opt;
	int ret;

	w5_op_begin(dec_instance(d));
	opt = p->skip_mode | (!!p->thumbnail << 4) | (p->repeat ? BIT(16) : 0);
	dec_es_args(d);
	/* the picture's output, its VLC buffer, its SRAM, then the decode options */
	sram_flags = dec_output_args(d, p);
	w5_wr(0x134, !d->open.out_mode);
	w5_wr(0x168, p->vlc_vpu ?: lower_32_bits(d->open.temp_vpu));
	w5_wr(0x16c, p->vlc_size ?: d->open.temp_size);
	w5_wr(0x17c, p->sram_base);
	w5_wr(0x180, 0x10000000 | p->sram_size);
	w5_wr(0x150, sram_flags);
	w5_wr(0x128, 0x000d0000 | (d->open.codec == CODEC_HEVC ? BIT(5) : 0));
	w5_wr(0x130, 7);
	w5_wr(0x124, 1);
	w5_wr(0x12c, 0);
	ret = dec_issue_picture(DEC_PIC, opt);
	if (!ret) {
		d->sram_flags = sram_flags;
		d->rd_pending = false;
	}
	w5_op_end();
	return ret;
}
