/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP picture, inside the part: the two colour engines of each device (OP2), the user's picture settings per output
 * kind, the 0–100 → hardware curves, gamma and peaking; their state and the helpers the part's files share.
 * Specification: docs/firmware/components/mhal-disp.md §6.1, §12, §13.
 */
#ifndef DISP_PICTURE_H
#define DISP_PICTURE_H

#include "../disp.h"

#define ENGINES		2		/* per device, picked by the colour id (disp_cfg[dev].color_id) */

/* a colour engine's YUV → RGB matrix kinds (§12.1) */
enum { YUV_BYPASS, YUV_HDTV, YUV_SDTV, YUV_USER };

/* one colour engine's inputs; eng_write gives the registers their product */
struct pic_engine {
	u8 kind;			/* YUV_* */
	u8 gain[3];			/* video R / G / B contrast, 0x80 = 1.0 */
	u8 contrast, saturation, hue, cb, cr;
	u8 bri[3];
	s16 yuv[9];			/* 3 × 3, 1.0 = 0x400 */
};

/* the 0–100 curves (§12.2): five points at 0, 25, 50, 75, 100; a curve's value is the input it gives the device */
enum { CRV_CONTRAST, CRV_BRI_R, CRV_BRI_G, CRV_BRI_B, CRV_SATURATION, CRV_HUE, CRV_SHARP0, CRV_SHARP1, CURVES };

/* the user's settings of one output kind, as the device keeps them (HDMI, VGA, LCD) */
struct pic_user {
	MHAL_DISP_Csc_t csc;
	u32 sharpness, gain;
};

struct pic_dev {
	struct pic_engine eng[ENGINES];
	struct pic_user user[3];	/* DISP_PARAM_HDMI, _VGA, _LCD */
	u16 curve[CURVES][5];
	bool pq_on;			/* the PQ bin's picture data took over (§13.3) */
	struct { u8 gain[3]; u16 at[CURVES]; s16 coef[9]; } pq;	/* that data: per curve its middle point */
};
extern struct pic_dev pic_devs[DISP_DEVS];

/* colour.c */
struct pic_engine *eng(u8 dev, u8 e);
void eng_set_yuv(struct pic_engine *p, u8 kind, const s16 *m);
void eng_write(u8 dev, u8 e, bool bri);

/* tone.c */
void pic_curves_from_user(u8 dev, const MHAL_DISP_Csc_t *csc, const u32 *sharp, u16 *at);
void pic_put(u8 dev, const u16 *at);
void pic_apply_user(u8 dev, u32 matrix, const u16 *at);
void pic_sharpness(u8 dev, u16 band1, u16 band2);

/* pq.c */
void pic_pq_apply(u8 dev);

static inline u8 pic_engine_of(u8 dev)
{
	return disp_cfg[dev].color_id;
}

#endif
