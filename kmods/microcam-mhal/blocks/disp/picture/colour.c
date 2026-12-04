// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP picture: the colour engines (OP2, §12.1). Each engine keeps its inputs — the YUV → RGB matrix, hue and
 * saturation, the R / G / B and overall contrast, a colour-correction matrix — and the hardware gets their product:
 * colour-correction × contrast × (YUV → RGB × hue / saturation), 3 × 3, 1.0 = 0x400.
 *
 * Registers of engine e on device d: control at 1151:30 + 0xC·e (device 1: 1161), the nine coefficients after it,
 * brightness at +0xA (R [7:0], G [15:8]) and +0xB (B [7:0]).
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <mhal/core.h>
#include "picture.h"

#define ENG_BANK(dev)		((dev) ? 0x1161 : 0x1151)
#define ENG_REG(dev, e, r)	DISP_REG(ENG_BANK(dev), 0x30 + 0xC * (e) + (r))
#define CTRL_MATRIX		0x000B
#define CTRL_BYPASS		0x0001
#define CTRL_KIND		0x000F
#define CTRL_BRI		0x0100
#define ONE			0x400

/* 1024 · sin and cos of (50 − hue)° for the 0–100 hue, truncated; sin at 20 is 511, one below its truncation */
static const s16 hue_sin[101] = {
	784, 772, 760, 748, 736, 724, 711, 698, 685, 671, 658, 644,
	630, 616, 601, 587, 572, 557, 542, 527, 511, 496, 480, 464,
	448, 432, 416, 400, 383, 366, 350, 333, 316, 299, 282, 265,
	247, 230, 212, 195, 177, 160, 142, 124, 107, 89, 71, 53,
	35, 17, 0, -17, -35, -53, -71, -89, -107, -124, -142, -160,
	-177, -195, -212, -230, -247, -265, -282, -299, -316, -333, -350, -366,
	-383, -400, -416, -432, -448, -464, -480, -496, -512, -527, -542, -557,
	-572, -587, -601, -616, -630, -644, -658, -671, -685, -698, -711, -724,
	-736, -748, -760, -772, -784,
};
static const s16 hue_cos[101] = {
	658, 671, 685, 698, 711, 724, 736, 748, 760, 772, 784, 795,
	806, 817, 828, 838, 848, 858, 868, 877, 886, 895, 904, 912,
	920, 928, 935, 942, 949, 955, 962, 968, 973, 979, 984, 989,
	993, 997, 1001, 1005, 1008, 1011, 1014, 1016, 1018, 1020, 1021, 1022,
	1023, 1023, 1024, 1023, 1023, 1022, 1021, 1020, 1018, 1016, 1014, 1011,
	1008, 1005, 1001, 997, 993, 989, 984, 979, 973, 968, 962, 955,
	949, 942, 935, 928, 920, 912, 904, 895, 886, 877, 868, 858,
	848, 838, 828, 817, 806, 795, 784, 772, 760, 748, 736, 724,
	711, 698, 685, 671, 658,
};

static const s16 unit[9] = { ONE, 0, 0, 0, ONE, 0, 0, 0, ONE };
static const s16 yuv_hd[9] = { 0x072C, 0x04A8, 0, -0x0223, 0x04A8, -0x00DA, 0, 0x04A8, 0x0876 };
static const s16 yuv_sd[9] = { 0x0662, 0x04A8, 0, -0x0341, 0x04A8, -0x0190, 0, 0x04A8, 0x0812 };

struct pic_engine *eng(u8 dev, u8 e)
{
	return &pic_devs[dev].eng[e != 0];
}

/* out = a × b, rows by columns, in 1.0 = 0x400 */
static void mul3(const s16 *a, const s16 *b, s16 *out)
{
	int r, c;

	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			out[3 * r + c] = ((s32)a[3 * r] * b[c] + (s32)a[3 * r + 1] * b[3 + c] +
					  (s32)a[3 * r + 2] * b[6 + c]) >> 10;
}

/* a coefficient as the register holds it: magnitude [11:0], sign bit 12; the magnitude is taken in 16 bits, so
 * −32768 keeps its own (0x9000) */
static u16 coef(s16 v)
{
	s16 mag = v < 0 ? -v : v;

	return (mag > 0xFFF ? 0xFFF : (u16)mag) | (v < 0 ? 0x1000 : 0);
}

static void w(struct disp_ch *ch, u8 dev, u8 e, u8 r, u16 val, u16 mask)
{
	disp_w16(ch, ENG_REG(dev, e, r), val, mask);
}

void eng_set_yuv(struct pic_engine *p, u8 kind, const s16 *m)
{
	if (kind != YUV_USER)
		m = kind == YUV_HDTV ? yuv_hd : kind == YUV_SDTV ? yuv_sd : unit;
	p->kind = kind;
	memcpy(p->yuv, m, sizeof(unit));
}

/* the engine's state into its registers: the coefficients, the brightness when asked, then the control that uses them */
void eng_write(u8 dev, u8 e, bool bri)
{
	struct disp_ch *ch = disp_ch(dev);
	struct pic_engine *p = eng(dev, e);
	u8 h = min_t(u8, p->hue, 100);
	s32 sb = (s32)p->saturation * p->cb, sr = (s32)p->saturation * p->cr;
	s16 hs[9] = {
		[0] = (hue_cos[h] * sr) >> 14, [2] = (-hue_sin[h] * sb) >> 14,
		[4] = ONE,
		[6] = (hue_sin[h] * sr) >> 14, [8] = (hue_cos[h] * sb) >> 14,
	};
	s16 m[9];
	u16 ctrl = p->kind == YUV_BYPASS || !memcmp(p->yuv, unit, sizeof(unit)) ? CTRL_BYPASS : CTRL_MATRIX;
	int i;

	if (!ch)
		return;
	mul3(p->yuv, hs, m);
	for (i = 0; i < 9; i++) {		/* row i scaled by its colour's contrast */
		s32 c = ((u16)p->gain[i / 3] * p->contrast) >> 4;

		w(ch, dev, e, 1 + i, coef((s16)((c * m[i]) >> 10)), 0xFFFF);
	}
	if (bri) {
		w(ch, dev, e, 0xA, p->bri[0] | p->bri[1] << 8, 0xFFFF);
		w(ch, dev, e, 0xB, p->bri[2], 0x00FF);
	}
	w(ch, dev, e, 0, ctrl | (bri ? CTRL_BRI : 0), CTRL_KIND | (bri ? CTRL_BRI : 0));
}
