// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ldc: the overlap of a two-sensor stitch, mixed on the CPU after the engine (spec §5.4, §6.5). A stitch
 * table set has three views: the engine writes view 0 and view 1 side by side and the overlap's second picture as
 * view 2, past them in the same output frame; the overlap is then mixed into the last columns of view 0 under a
 * fixed left-to-right ramp, and the frame's content window is cut to views 0 and 1. Plain integer C: the kernel
 * runs it on a mapped frame, the host tester as it is.
 */
#include "gen/gen.h"

/* the ramp across the overlap's middle: the stock module's 36-sample curve resized to 40 samples, as its alpha map
 * holds it (read under emulation, tools/cam/test/ldcgencompare.py --part blend) */
#define RAMP	40
static const u8 ramp[RAMP] = {
	0, 1, 2, 3, 6, 8, 11, 15, 20, 24, 30, 36, 42, 49, 56, 64, 73, 82, 91, 101,
	111, 122, 134, 146, 158, 170, 181, 192, 201, 210, 219, 226, 232, 238, 243, 247, 250, 253, 254, 255,
};

/* the weights of an overlap w × h: a luma plane w × h, then a chroma plane of (h + 1) / 2 rows, both w bytes a row;
 * every row the same, 0 left of the ramp and 255 right of it; chroma takes the even luma columns of every second
 * row, twice. The memory is zeroed by the caller; false for an overlap narrower than the ramp. */
bool blend_weights(u8 *a, u32 w, u32 h)
{
	u32 side, x, y;
	u8 *uv;

	if (w < RAMP || !h)
		return false;
	side = (w - RAMP) / 2;
	memcpy(a + side, ramp, RAMP);
	memset(a + side + RAMP, 0xff, side);
	for (y = 1; y < h; y++)
		memcpy(a + y * w, a, w);
	uv = a + w * h;
	for (y = 0; y < (h + 1) / 2; y++)
		for (x = 0; x < w; x += 2)
			uv[y * w + x] = uv[y * w + x + 1] = a[2 * y * w + x];
	return true;
}

u32 blend_weights_size(u32 w, u32 h)
{
	return w * h + w * ((h + 1) / 2) + 1;
}

/* s weighted a, d weighted 255 − a, over 255 rounded as the stock module's image library does */
static inline u8 mix(u32 s, u32 d, u32 a)
{
	u32 v = s * a + d * (255 - a);

	return (u8)((v + 1 + (v >> 8)) >> 8);
}

static void mix_plane(u8 *p, u32 stride, u32 from, u32 to, u32 w, u32 h, const u8 *a)
{
	u32 x, y;
	u8 *d;

	for (y = 0; y < h; y++) {
		d = p + y * stride + to;
		for (x = 0; x < w; x++)
			d[x] = mix(p[y * stride + from + x], d[x], a[y * w + x]);
	}
}

/* the overlap w × h at column `from` mixed into the columns from `to`, both planes of an NV12 frame whose rows are
 * `stride` bytes apart */
void blend_frame(u8 *y, u8 *uv, u32 stride, u32 from, u32 to, u32 w, u32 h, const u8 *a)
{
	mix_plane(y, stride, from, to, w, h, a);
	mix_plane(uv, stride, from, to, w, h / 2, a + w * h);
}
