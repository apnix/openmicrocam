// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP picture: the entries core calls (disp.h «picture») — a device's picture at its creation (§6.1), the
 * per-output picture settings, the colour temperature and gamma (§12).
 */
#include <linux/printk.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <mhal/core.h>
#include "picture.h"

#define GAMMA_BANK(dev)	((dev) ? 0x1163 : 0x1153)
#define GAMMA_POINTS	33

void disp_pic_dev_open(struct disp_dev *d)
{
	struct pic_dev *p = &pic_devs[d->id];
	u8 dev = d->id, e = pic_engine_of(dev), other = e == 0;
	struct pic_engine *o = eng(dev, other);
	u16 at[CURVES];
	int k;

	memset(p->user, 0, sizeof(p->user));
	for (k = 0; k < 3; k++) {
		MHAL_DISP_Csc_t *c = &p->user[k].csc;

		c->luma = c->contrast = c->hue = c->saturation = 50;
	}
	/* the engine the colour id does not pick: plain */
	eng_set_yuv(o, YUV_BYPASS, NULL);
	memset(o->gain, 0x80, 3);
	memset(o->bri, 0x80, 3);
	o->contrast = o->saturation = 0x80;
	o->hue = 50;
	eng_write(dev, other, true);
	if (p->pq_on) {
		pic_pq_apply(dev);
		return;
	}
	eng_set_yuv(eng(dev, e), YUV_HDTV, NULL);
	pic_curves_from_user(dev, &p->user[DISP_PARAM_HDMI].csc, NULL, at);
	pic_put(dev, at);
}

#define ERR(fmt, ...)	printk("\033[1;31m%s %d, " fmt "\n\033[m", ##__VA_ARGS__)

/* the refusal texts as the log has always shown them, an entry's name and line included: people and scripts read it */
static const struct { const char *fn; int line; } refusal[3] = {
	[DISP_PARAM_HDMI] = { "_HalDispIfGetInfoDeviceHdmiParam", 1835 },
	[DISP_PARAM_VGA] = { "_HalDispIfGetInfoDeviceVgaParam", 1774 },
	[DISP_PARAM_LCD] = { "_HalDispIfGetInfoDeviceLcdParam", 1886 },
};

static const char *const matrix_name[] = {
	"BYPASS", "BT601_TO_BT709", "BT709_TO_BT601", "BT601_TO_RGB_PC", "BT709_TO_RGB_PC", "RGB_TO_BT601_PC",
	"RGB_TO_BT709_PC",
};

/* a picture setting takes a matrix to RGB or none */
static bool matrix_ok(unsigned kind, u32 m)
{
	if (m == 0 || m == 3 || m == 4)
		return true;
	ERR("Not Support %s", refusal[kind].fn, refusal[kind].line,
	    m < ARRAY_SIZE(matrix_name) ? matrix_name[m] : "UNKNOWN");
	return false;
}

int disp_pic_param_set(struct disp_dev *d, unsigned kind, const void *arg)
{
	struct pic_user *u;
	u16 at[CURVES];

	if (kind == DISP_PARAM_CVBS)
		return DISP_OK;
	u = &pic_devs[d->id].user[kind];
	if (kind == DISP_PARAM_VGA) {
		const MHAL_DISP_VgaParam_t *p = arg;

		if (!matrix_ok(kind, p->csc.matrix))
			return DISP_CFGERR;
		*u = (struct pic_user){ p->csc, p->sharpness, p->gain };
	} else {
		const MHAL_DISP_HdmiParam_t *p = arg;	/* the LCD param has the same layout */

		if (!matrix_ok(kind, p->csc.matrix))
			return DISP_CFGERR;
		*u = (struct pic_user){ p->csc, p->sharpness };
	}
	pic_curves_from_user(d->id, &u->csc, &u->sharpness, at);
	pic_apply_user(d->id, u->csc.matrix, at);
	return DISP_OK;
}

int disp_pic_param_get(struct disp_dev *d, unsigned kind, void *arg)
{
	const struct pic_user *u = &pic_devs[d->id].user[kind];

	if (kind == DISP_PARAM_VGA)
		*(MHAL_DISP_VgaParam_t *)arg = (MHAL_DISP_VgaParam_t){ u->csc, u->gain, u->sharpness };
	else
		*(MHAL_DISP_HdmiParam_t *)arg = (MHAL_DISP_HdmiParam_t){ u->csc, u->sharpness };
	return DISP_OK;
}

int disp_pic_colortemp(struct disp_dev *d, const MHAL_DISP_ColorTemp_t *c)
{
	struct pic_engine *p = eng(d->id, pic_engine_of(d->id));

	p->gain[0] = c->r;
	p->gain[1] = c->g;
	p->gain[2] = c->b;
	eng_write(d->id, pic_engine_of(d->id), false);
	return DISP_OK;
}

/* §12.3: 33 points per colour, two to a register from 1153:01 (G from :12, B from :23), the 33rd alone; the table
 * before its enable */
int disp_pic_gamma(struct disp_dev *d, const MHAL_DISP_GammaParam_t *g)
{
	const u8 *const rgb[3] = { g->r, g->g, g->b };
	struct disp_ch *ch = disp_ch(d->id);
	u8 c, i;

	if (g->entries != GAMMA_POINTS) {
		ERR("CtxId:%d, DevId:%d ColorEntyr is %d, not 32", "_HalDispIfGetInfoDeviceGammaParam", 1923, d->id,
		    d->id, g->entries);
		return DISP_CFGERR;
	}
	if (!ch)
		return DISP_OK;
	for (c = 0; c < 3; c++) {
		u8 first = 0x01 + 0x11 * c;

		for (i = 0; i < GAMMA_POINTS - 1; i += 2)
			disp_w16(ch, DISP_REG(GAMMA_BANK(d->id), first + i / 2), rgb[c][i] | rgb[c][i + 1] << 8, 0xFFFF);
		disp_w16(ch, DISP_REG(GAMMA_BANK(d->id), first + 0x10), rgb[c][GAMMA_POINTS - 1], 0x00FF);
	}
	disp_w16(ch, DISP_REG(GAMMA_BANK(d->id), 0), g->enable ? 1 : 0, 0x0001);
	return DISP_OK;
}
