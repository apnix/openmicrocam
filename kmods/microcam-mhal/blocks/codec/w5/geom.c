// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Part "w5": frame-buffer geometry and the line buffers an instance keeps in the SRAM window. */
#include <linux/kernel.h>
#include <mhal/core.h>
#include "w5_priv.h"

#define UP(v, n)	(((v) + (n) - 1) & ~((n) - 1))

u32 w5_stride(u32 width, enum w5_fb_kind kind)
{
	return kind == W5_FB_COMPRESSED ? UP(width, 16) : UP(width, 32);
}

/* luma plane, then the chroma: one plane of half the lines for the compressed frame, two quarter planes for the linear */
u32 w5_fb_size(u32 stride, u32 height, enum w5_fb_kind kind)
{
	u32 luma = stride * height;

	if (kind == W5_FB_COMPRESSED)
		return luma + UP(stride, 32) / 2 * height;
	return luma + 2 * (stride / 2 * (height / 2));
}

u64 w5_fb_chroma(u64 luma, u32 stride, u32 height)
{
	return luma + stride * height;
}

/* the standards of the instance word: bit 0 set for an encoder, bit 1 for H.264 */
#define STD_ENC		1
#define STD_AVC		2

static u32 line_size(int which, u32 std, u32 w)
{
	switch (which) {
	case 0: return UP(5 * w, 64);
	case 1: return 2 * UP(w, 16);
	case 2: return std & STD_ENC ? 0 : UP(w, 32) * (std & STD_AVC ? 7 : 8);
	default: return 4 * UP(w, 64);
	}
}

static u32 enc_size(int which, u32 std, u32 w)
{
	bool avc = (std & (STD_ENC | STD_AVC)) == (STD_ENC | STD_AVC);

	switch (which) {
	case 0: return UP(w, 32);
	case 1: return avc ? 6 * UP(w, 64) : UP(w, 64) * 9 / 2;
	default: return avc ? 7 * UP(w, 16) : 8 * UP(w, 64);
	}
}

/*
 * The four line buffers go into the window in order while they fit. An encoder's own buffers 0 and 2 follow when all
 * four fit; buffer 1 is then given the address after them, and W5_SA_ENC says that address is not 0.
 */
u32 w5_secaxi(u32 std, u32 width, u32 base, u32 size)
{
	static const u8 enc_first[2] = { 0, 2 };
	u32 left = size, fit = 0, n;
	int i;

	if (!size)
		return 0;
	for (i = 0; i < 4; i++) {
		n = line_size(i, std, width);
		if (n > left)
			return fit;
		left -= n;
		fit |= W5_SA_LINE(i);
	}
	if (!(std & STD_ENC))
		return fit;
	for (i = 0; i < 2; i++) {
		n = enc_size(enc_first[i], std, width);
		if (n > left)
			return fit;
		left -= n;
	}
	return base + (size - left) ? fit | W5_SA_ENC : fit;
}
