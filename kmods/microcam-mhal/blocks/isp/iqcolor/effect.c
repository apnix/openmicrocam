/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "color.h"

enum iq_style {
	EFFECT_VIVID, EFFECT_PALE, EFFECT_SEPIA, EFFECT_MONO,
	EFFECT_EMBOSS, EFFECT_NEGATIVE, EFFECT_SKETCH, EFFECT_OIL,
};

static void fill_le16(u8 *first, unsigned int count, u16 value)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		put_unaligned_le16(value, first + i * 2);
}

static void effect_chroma(u8 *out, enum iq_style style, int strength)
{
	u8 *lut = out + 0x30;
	unsigned int i;

	if (style == EFFECT_VIVID) {
		for (i = 0; i < 3; i++)
			lut[i] += (255 - lut[i]) * strength / 100;
		lut[4] += ((lut[4] + 255) / 2 - lut[4]) * strength / 100;
	} else {
		lut[3] -= (lut[3] - lut[3] / 2) * strength / 100;
		lut[4] -= lut[4] * strength / 100;
		lut[5] -= lut[5] * strength / 100;
	}
	memcpy(lut + 6, lut, 6);
	out[0] = 1;
}

static void effect_edges(u8 *out, enum iq_style style)
{
	const unsigned int sketch = style == EFFECT_SKETCH;
	const unsigned int oil = style == EFFECT_OIL;

	fill_le16(out + 0x16a, 9, sketch ? 0 : 256);
	memset(out + 0x1e2, oil ? 128 : 160, 9);
	if (!oil) {
		out[0x5a] = 1;
		memset(out + 0x1d8, 160, 9);
		put_unaligned_le16(200, out + 0x20e);
	}
	if (sketch) {
		fill_le16(out + 0x13e, 3, 256);
		fill_le16(out + 0x26e, 16, 256);
		out[0x6c] = 80;
		out[0x78] = 0;
	} else {
		memset(out + 0x138, 0, 6);
		memset(out + 0xf8, 0, 32);
		out[0x7e] = oil ? 127 : 60;
		out[0x84] = 0;
	}
	put_unaligned_le16(oil ? 500 : 200, out + 0x210);
}

int iq_apply_style(struct iq_ctx *ctx, u32 ip)
{
	const u8 *api = ctx->api_payloads.effect;
	enum iq_style style = get_unaligned_le32(api + 4);
	u8 *out;
	unsigned int i;

	if (get_unaligned_le32(api) != 1)
		return 0;

	switch (ip) {
	case IQ_ADJUV:
		if (style == EFFECT_VIVID || style == EFFECT_PALE)
			effect_chroma(color_bytes(ctx, ADJUV_OUT), style, min_t(int, api[8], 100));
		break;
	case IQ_YCUVM10:
		out = color_bytes(ctx, YCUVM10_OUT);
		if (style == EFFECT_SEPIA || style == EFFECT_MONO) {
			memset(out + 8, 0, 4);
			out[0] = 1;
		} else if (style == EFFECT_OIL) {
			out[8] = out[11] = 64;
			out[9] = out[10] = 0;
		}
		break;
	case IQ_COLORTRANS:
		out = color_bytes(ctx, COLORTRANS_OUT);
		if (style == EFFECT_SEPIA) {
			out[0] = out[2] = 1;
			put_unaligned_le16(0x762, out + 0x1a);
			put_unaligned_le16(100, out + 0x1c);
		} else if (style == EFFECT_EMBOSS || style == EFFECT_SKETCH) {
			out[0] = 1;
			put_unaligned_le16(400, out + 0x18);
		}
		break;
	case IQ_YEE:
		if (style == EFFECT_EMBOSS || style == EFFECT_SKETCH || style == EFFECT_OIL)
			effect_edges(color_bytes(ctx, YEE_OUT), style);
		break;
	case IQ_GAMMA_RGB:
		if (style == EFFECT_NEGATIVE) {
			out = color_bytes(ctx, RGB_GAMMA_OUT + 2);
			for (i = 0; i < 3 * 256; i++, out += 2)
				put_unaligned_le16(max(1023 - get_unaligned_le16(out), 0), out);
		}
		break;
	case IQ_SPIKE_NR:
		if (style == EFFECT_OIL) {
			out = color_bytes(ctx, SPIKE_OUT);
			out[4] = 15;
			fill_le16(out + 0x1e, 5, 2047);
		}
		break;
	case IQ_GNR:
		if (style == EFFECT_OIL) {
			out = color_bytes(ctx, GNR_OUT);
			fill_le16(out + 4, 2, 256);
			memset(out + 0x1a, 0, 30);
		}
		break;
	default:
		break;
	}
	return 0;
}

static int effect_level(u32 input)
{
	return clamp(input + 14, 14U, 114U);
}

int iq_gamma_effect_lut(struct iq_ctx *ctx, void *output, const void *reference,
			void *work, u32 contrast, u32 brightness, u32 lightness)
{
	u8 *lut = output, *scratch = work;
	const u8 *base = reference;
	const bool dark = lightness < 50;
	const u16 *curve = dark ? ctx->run.contrast_low : ctx->run.contrast_high;
	int mix = abs(effect_level(lightness) - 64);
	int contrast_step = effect_level(contrast) - 64;
	int scale = 1000 + contrast_step * (contrast_step < 0 ? 10 : 30);
	int bias = (effect_level(brightness) - 64) * 6;
	unsigned int i;
	u16 last = 0;

	for (i = 0; i < 256; i++) {
		int ramp = i == 255 ? 1023 : i * 4;
		int value = (mix * curve[i] + (64 - mix) * ramp) / 64;

		if (i && (dark ? value <= last : value == last))
			value = min(last + 1, 1023);
		last = value;
		put_unaligned_le16(value, scratch + 2 * i);
	}
	for (i = 0; i < 256; i++) {
		int value = (scale * get_unaligned_le16(scratch + 2 * i) + 500) / 1000 + bias;

		put_unaligned_le16(clamp(value, 0, 1023), scratch + 2 * i);
	}
	for (i = 0; i < 256; i++) {
		unsigned int bin = (255 * get_unaligned_le16(scratch + 2 * i) + 511) / 1023;
		u16 value = min_t(u16, get_unaligned_le16(base + bin * 2), 1023);

		if (i && value <= last)
			value = min(last + 1, 1023);
		last = value;
		put_unaligned_le16(value, lut + 2 * i);
	}
	return 0;
}
