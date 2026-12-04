// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Opening a channel, first half: check what the caller asks for and turn it into the channel's settings. */
#include <linux/kernel.h>
#include <linux/string.h>
#include "mid.h"

static bool open_yuv(const struct isp_open_attr *attr)
{
	return attr->pixel == 4 || attr->pixel == 5;
}

/* Sensor Bayer order (the caller's index): the 2x2 phase the ISP starts on, and the order code hal takes. */
static const struct { u8 phase, order; } bayer_map[] = {
	{ 0, 8 }, { 1, 8 }, { 2, 8 }, { 3, 8 }, { 2, 0 }, { 3, 1 },
	{ 2, 2 }, { 3, 3 }, { 1, 4 }, { 0, 5 }, { 1, 6 }, { 0, 7 },
};

int isp_mid_check_open_args(struct isp_open_attr *attr)
{
	bool hdr = isp_mid_uses_hdr_pipe(attr->mode);
	u32 widest = 0;
	int rc = 0;

	/* A YUV open has no 3DNR; past 2 the 3DNR is 2. Open goes on with these. */
	if (open_yuv(attr))
		attr->nr3d = 0;
	attr->nr3d = min(attr->nr3d, 2u);

	if (attr->channel >= ARRAY_SIZE(g_tIspMidHandler.channel))
		rc = -1;
	if (!DrvIsp_CheckLineBufferCapability(attr->width, &widest)) {
		mid_log(2, "isp open: width %u is over the line buffer (%u)\n", attr->width, widest);
		rc = -1;
	}
	if (hdr && !DrvIsp_CheckHdrCapability()) {
		mid_log(2, "isp open: no HDR on this chip (mode %u)\n", attr->mode);
		rc = -1;
	}
	if (hdr && attr->hdr == 3) {
		mid_log(2, "isp open: embedded HDR %u wants a non-HDR mode, not %u\n", attr->hdr, attr->mode);
		rc = -1;
	}
	if (!DrvIsp_CheckRotationCapability(attr->rotation)) {
		mid_log(2, "isp open: rotation %u is not supported\n", attr->rotation);
		rc = -1;
	}
	if (DrvIsp_RotEngineIsEnable(attr->rotation) && !attr->nr3d) {
		mid_log(2, "isp open: rotation %u needs 3DNR\n", attr->rotation);
		rc = -1;
	}
	return rc;
}

int isp_mid_set_channel_formats(struct isp_open_attr *attr, struct isp_channel *ch)
{
	u32 *next, ctrl;
	bool imi;

	if (!attr || !ch)
		return -1;
	ch->frame = 0;
	ch->done = 0;
	ch->ctx_count = 0;

	next = &g_tIspMidHandler.ctrl_next[attr->channel];
	if (*next & BIT(31)) {
		*next &= ~BIT(31);
		ctrl = *next;
	} else {
		ctrl = ch->opened ? ch->ctrl : 0x7f;
	}
	if (open_yuv(attr))
		ctrl = 10;
	if (!ch->plane.shutter_delay)
		ctrl &= ~BIT(4);
	ch->ctrl = ctrl;
	if (!isp_mid_sensor_is_bound(ch->sensor))
		ch->ctrl &= ~0x70u;

	ch->mode = attr->mode;
	ch->dnr_level = attr->nr3d;
	ch->plane.crop_w = attr->width;
	ch->plane.crop_h = attr->height;
	ch->plane.fps_max = 30;
	ch->plane.fps_min = 5;
	ch->plane.bayer = attr->bayer < ARRAY_SIZE(bayer_map) ? bayer_map[attr->bayer].phase : 0;
	switch (attr->pixel) {
	case 0: ch->plane.precision = 0; break;
	case 1: ch->plane.precision = 1; break;
	case 2: case 6: ch->plane.precision = 3; break;
	case 3: ch->plane.precision = 2; break;
	}

	/* IMI holds the HDR lines only for a realtime HDR pipe without 3DNR. */
	imi = attr->open_imi && !isp_mid_is_frame_mode(attr->mode) && isp_mid_uses_hdr_pipe(attr->mode) &&
	      !attr->nr3d;
	if (!imi && attr->open_imi)
		attr->imi = 0;
	if (isp_skip_flags & BIT(6))
		imi = false;
	ch->imi = imi;
	mid_log(1, "isp ch %u: IMI %s\n", attr->channel, imi ? "on" : "off");
	return 0;
}

/* The AF windows: one row, a 4 x 4 grid over the whole frame. */
static void attr_af_windows(struct isp_af_windows *af)
{
	unsigned int i;

	af->rows = 1;
	for (i = 0; i < ARRAY_SIZE(af->window); i++) {
		af->window[i].left = (i % 4) << 8;
		af->window[i].top = (i / 4) << 8;
		af->window[i].right = af->window[i].left + 0xff;
		af->window[i].bottom = af->window[i].top + 0xff;
	}
}

/* Whether the VIF hands the ISP a real Bayer frame; otherwise the ISP runs simple Bayer (no 3A). */
static bool attr_vif_bayer(struct isp_channel *ch)
{
	u32 sensor = ch->sensor;

	if (isp_skip_flags & BIT(4))
		return false;
	if (isp_mid_sensor_is_bound(sensor) &&
	    !DrvVif_GetSensorInputFmt(isp_mid_sensor_to_vif(sensor)))
		return false;
	return DrvVif_GetWdmaInputFmt(isp_mid_channel_to_vif(ch)) && isp_mid_sensor_is_bound(sensor);
}

int isp_mid_build_mode(struct isp_open_attr *attr, struct isp_channel *ch, struct isp_attr *out)
{
	const u32 *pos;
	bool turned, simple;
	u32 *cus3a;

	if (!attr || !ch || !out)
		return -1;
	pos = attr->reserved0;		/* the input's x, y */
	cus3a = &g_tIspMidHandler.cus3a[attr->channel];
	memset(out, 0, sizeof(*out));

	if (attr->bayer < ARRAY_SIZE(bayer_map)) {
		out->bayer_phase = bayer_map[attr->bayer].phase;
		out->bayer_order = bayer_map[attr->bayer].order;
	} else {
		out->bayer_order = 8;
	}
	if (attr->yuv_order == 0 || attr->yuv_order == 2)
		out->yuv_order = 1;
	out->mode = attr->mode;
	out->hdr = attr->hdr;
	switch (attr->pixel) {
	case 1: out->depth = 1; break;
	case 2: out->depth = 3; break;
	case 3: case 4: case 5: out->depth = 2; break;
	case 6: out->depth = 10; break;
	}

	/* A 90 or 270 degree turn swaps the crop; before a post-3DNR stage it swaps the input too. */
	turned = attr->rotation == 1 || attr->rotation == 3 || attr->rotation == 6 || attr->rotation == 7;
	if (turned && !isp_mid_uses_post_nr3d(attr->mode, attr->hdr)) {
		out->in = (struct isp_window){ pos[1], pos[0], attr->width, attr->height };
	} else {
		out->in = (struct isp_window){ pos[0], pos[1], attr->height, attr->width };
	}
	out->crop_w = turned ? attr->height : attr->width;
	out->crop_h = turned ? attr->width : attr->height;
	out->ae_window = out->in;
	out->awb_window = out->in;
	out->plane_w = ch->plane.crop_w;
	out->plane_h = ch->plane.crop_h;
	out->rotation = attr->rotation;
	out->frame_mode = isp_mid_is_frame_mode(attr->mode);
	out->hdr_pipe = isp_mid_uses_hdr_pipe(attr->mode);
	out->post_3dnr = isp_mid_uses_post_nr3d(attr->mode, attr->hdr);
	out->yuv = open_yuv(attr);
	out->ack_tie = attr->ack_tie;
	out->gamma_16to12 = isp_mid_uses_gamma_16_to_12(attr->mode, attr->hdr, attr->pixel);
	mid_log(8, "isp ch %u: in %ux%u, crop %ux%u, rotation %u\n", attr->channel, out->plane_w,
		out->plane_h, out->in.width, out->in.height, out->rotation);

	out->ae.blocks_x = 32;
	out->ae.blocks_y = 32;
	out->awb.blocks_x = 128;
	out->awb.blocks_y = 90;
	attr_af_windows(&out->af);
	out->af_source = out->hdr_pipe ? 6 : 2;

	simple = !out->yuv && !attr_vif_bayer(ch);
	if (simple) {
		ch->ctrl &= ~0x70u;
		ch->cus3a &= ~0x1au;
		*cus3a &= ~0x1au;
		out->simple_bayer = 1;
		if (isp_skip_flags & BIT(13)) {
			/* Forced normal Bayer: user AE stays on, the ISP gets the frame as is. */
			out->simple_bayer = 0;
			ch->ctrl |= BIT(5);
			ch->cus3a |= BIT(3);
			*cus3a |= BIT(3);
		}
		mid_log(1, "isp ch %u: simple Bayer%s\n", attr->channel,
			out->simple_bayer ? "" : " overridden");
	} else {
		u32 sensor = ch->sensor;
		u32 sensor_fmt = isp_mid_sensor_is_bound(sensor) ?
			DrvVif_GetSensorInputFmt(isp_mid_sensor_to_vif(sensor)) : 0;
		s32 vif = isp_mid_channel_to_vif(ch);
		u32 wdma_fmt = DrvVif_GetWdmaInputFmt(vif);

		mid_log(1, "isp ch %u: %s input, sensor format %u, VIF %d format %u\n", attr->channel,
			out->yuv ? "YUV" : "Bayer", sensor_fmt, vif, wdma_fmt);
	}
	if (g_tIspMidHandler.simple_count != 0x21)
		g_tIspMidHandler.simple_count = out->simple_bayer ? 0x20 : 0x21;

	out->ae_on = (out->simple_bayer && isp_mid_sensor_is_bound(ch->sensor)) ||
		     (ch->ctrl & BIT(4));
	out->awb_on = !!(ch->ctrl & BIT(5));
	memcpy(&ch->inout, out, sizeof(*out));
	return 0;
}
