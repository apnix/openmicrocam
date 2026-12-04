// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP picture: a user's 0–100 settings to hardware values through the device's curves (§12.2), and those values
 * into the colour engine the device's colour id picks and the peaking (§12.5).
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include "picture.h"

#define MACE_PEAK	DISP_REG(0x1152, 0x13)		/* device 0: band 1 [5:0], band 2 [13:8] */
#define PQ_PEAK(i)	DISP_REG(0x116F, 0x18 + (i))	/* device 1 */

#define CURVES_AT_START { \
	[CRV_CONTRAST] = { 0, 80, 128, 160, 255 }, \
	[CRV_BRI_R] = { 0, 64, 128, 192, 255 }, [CRV_BRI_G] = { 0, 64, 128, 192, 255 }, \
	[CRV_BRI_B] = { 0, 64, 128, 192, 255 }, \
	[CRV_SATURATION] = { 0, 96, 128, 160, 255 }, \
	[CRV_HUE] = { 30, 40, 50, 60, 100 }, \
	[CRV_SHARP0] = { 0, 8, 24, 44, 63 }, [CRV_SHARP1] = { 0, 8, 24, 44, 63 }, \
}

/* the PQ picture data before any bin gives one (§13.3): what PROCESS applies until then; the first gain is 50 and the
 * hue 128 (clamped to 100 by the engine): the values the camera has always started with */
#define PQ_AT_START { .gain = { 0x32, 0x80, 0x80 }, .at = { [CRV_CONTRAST] = 0x80, [CRV_BRI_R] = 0x80, [CRV_BRI_G] = 0x80, \
	[CRV_BRI_B] = 0x80, [CRV_SATURATION] = 0x80, [CRV_HUE] = 0x80, [CRV_SHARP0] = 0x18, [CRV_SHARP1] = 0x18 }, \
	.coef = { 0x400, 0, 0, 0, 0x400, 0, 0, 0, 0x400 } }

#define ENG_AT_START { .kind = YUV_BYPASS, .gain = { 0x80, 0x80, 0x80 }, .contrast = 0x80, .saturation = 0x80, .hue = 50, \
	.cb = 0x80, .cr = 0x80, .yuv = { 0x400, 0, 0, 0, 0x400, 0, 0, 0, 0x400 } }

/* the curves, the PQ data and the engines' inputs live as long as the module: the PQ bin moves the curves' middle
 * points (§13.3), a device's creation does not set them back */
struct pic_dev pic_devs[DISP_DEVS] = {
	{ .eng = { ENG_AT_START, ENG_AT_START }, .curve = CURVES_AT_START, .pq = PQ_AT_START },
	{ .eng = { ENG_AT_START, ENG_AT_START }, .curve = CURVES_AT_START, .pq = PQ_AT_START },
};

/* y at x on the curve's straight piece over x's quarter (x clamped to 100): the lower y of the piece plus its rise
 * over the part of the quarter it rises across, rounded down */
static u16 on_curve(const u16 *pt, u32 value)
{
	u8 x = min(value, 100u), q = min(x / 25, 3), past = x - 25 * q;
	u16 a = pt[q], b = pt[q + 1];

	if (b > a)
		return a + (u16)((b - a) * past / 25);
	return b + (u16)((a - b) * (u8)(25 - past) / 25);
}

/* the user's 0–100 settings, per curve: luma moves the three brightness curves, the sharpness both bands */
void pic_curves_from_user(u8 dev, const MHAL_DISP_Csc_t *csc, const u32 *sharp, u16 *at)
{
	const u16 (*c)[5] = pic_devs[dev].curve;
	int k;

	for (k = 0; k < CURVES; k++) {
		const u32 *in = k == CRV_CONTRAST ? (csc ? &csc->contrast : NULL) :
				k == CRV_SATURATION ? (csc ? &csc->saturation : NULL) :
				k == CRV_HUE ? (csc ? &csc->hue : NULL) :
				k >= CRV_SHARP0 ? sharp : (csc ? &csc->luma : NULL);

		if (in)
			at[k] = on_curve(c[k], *in);
	}
}

/* the peaking bands (§12.5): device 0's MACE holds both in one register; device 1's four PQ registers go to the
 * queue unmasked, so each band is its own write there */
void pic_sharpness(u8 dev, u16 band1, u16 band2)
{
	struct disp_ch *ch = disp_ch(dev);
	int i;

	if (!ch)
		return;
	if (dev == 0) {
		disp_w16(ch, MACE_PEAK, band1 | (band2 & 0x3F) << 8, 0x3F3F);
		return;
	}
	for (i = 0; i < 4; i++) {
		disp_w16(ch, PQ_PEAK(i), band1, 0x003F);
		disp_w16(ch, PQ_PEAK(i), band2 << 8, 0x3F00);
	}
}

/* a picture's curve values (hue, saturation, contrast, brightness) into the engine the device's colour id picks */
void pic_put(u8 dev, const u16 *at)
{
	u8 e = pic_engine_of(dev);
	struct pic_engine *p = eng(dev, e);
	int i;

	p->hue = at[CRV_HUE];
	p->saturation = at[CRV_SATURATION];
	p->contrast = at[CRV_CONTRAST];
	for (i = 0; i < 3; i++)
		p->bri[i] = at[CRV_BRI_R + i];
	eng_write(dev, e, true);
}

/* a user's setting: the matrix kind (unless the PQ bin set the matrix), the engine, the sharpness */
void pic_apply_user(u8 dev, u32 matrix, const u16 *at)
{
	struct pic_engine *p = eng(dev, pic_engine_of(dev));

	if (!pic_devs[dev].pq_on && (matrix == 0 || matrix == 3 || matrix == 4))
		eng_set_yuv(p, matrix == 0 ? YUV_BYPASS : matrix == 3 ? YUV_SDTV : YUV_HDTV, NULL);
	pic_put(dev, at);
	pic_sharpness(dev, at[CRV_SHARP0], at[CRV_SHARP1]);
}
