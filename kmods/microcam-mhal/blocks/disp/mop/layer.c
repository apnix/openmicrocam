// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP mop: the video layers — their stretch window and its extension, the automatic size at each bind — and the
 * three hooks regpath and output call: the double-buffer latch after a flip, and — to the RIU at once, in any mode —
 * the force write of the access mode and the RSTMOP hold (§3.4, §5.4, §6.3, §11.1).
 */
#include "mop.h"

/* the stretch window's horizontal extension: the blanking of the device's timing, less the MOP's lead */
static u16 hext(u8 dev)
{
	const struct disp_timing *t = &disp_devs[dev].t;

	return (t->htot - t->hact - 9) & 0x1FFF;
}

/* the stretch window of both units of the layer's MOP, and its extension from the timing of the device it is bound to */
int disp_mop_layer_attr(struct disp_ch *ch, u8 dev, u8 layer, const MHAL_DISP_VideoLayerAttr_t *a)
{
	u8 m = mop_of(layer);
	u16 banks[2] = { BK_G(m), BK_S(m) };
	unsigned i;

	if (!ch)
		return DISP_CFGERR;
	for (i = 0; i < 2; i++) {
		disp_w16(ch, DISP_REG(banks[i], G_STRW), a->win.w, 0x1FFF);
		disp_w16(ch, DISP_REG(banks[i], G_STRH), a->win.h, 0x1FFF);
		disp_w16(ch, DISP_REG(banks[i], G_HEXT), hext(dev), 0x1FFF);
	}
	return DISP_OK;
}

int disp_mop_layer_fired(struct disp_ch *ch, u8 layer)
{
	return DISP_NOTSUP;
}

/* the automatic stretch size holds while the device shows at most two layers; past two the windows are merged and
 * sized by hand. The merge bit and the size are set on device 1's top and MOP 0's units whichever device binds. */
void disp_mop_bind(struct disp_ch *ch, const struct disp_dev *d)
{
	bool merged = d->nlayers > 2;
	u16 v = merged ? 0 : CTRL_AUTO;

	disp_w16(ch, DISP_REG(BK_TOP(1), TOP_MOP), merged ? TOP_MERGE : 0, TOP_MERGE);
	disp_w16(ch, DISP_REG(BK_G(0), G_CTRL), v, CTRL_AUTO);
	disp_w16(ch, DISP_REG(BK_S(0), G_CTRL), v, CTRL_AUTO);
}

/* after a flip: both rotation engines' and every MOP's double-buffered registers take the new values */
void disp_mop_latch(struct disp_ch *ch, u8 dev)
{
	u8 m;

	for (m = 0; m < MOPS; m++) {
		disp_w16(ch, DISP_REG(BK_ROT(m), ROT_DBF), 0xC, 0xC);
		disp_w16(ch, DISP_REG(BK_ROT(m), ROT_DBF), 0, 0xC);
	}
	for (m = 0; m < MOPS; m++) {
		disp_w16(ch, DISP_REG(BK_G(m), G_DBF), DBF_LATCH, DBF_LATCH);
		disp_w16(ch, DISP_REG(BK_G(m), G_DBF), 0, DBF_LATCH);
	}
}

void disp_mop_force_write(struct disp_ch *ch, u8 dev, bool on)
{
	u8 m;

	for (m = 0; m < MOPS; m++)
		disp_w16_now(DISP_REG(BK_G(m), G_DBF), on ? DBF_FORCE : 0, DBF_FORCE);
}

void disp_mop_hold(struct disp_ch *ch, u8 dev, bool on)
{
	disp_w16_raw(DISP_REG(BK_G(dev), G_RST), on, 1);
}
