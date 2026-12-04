// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter: the sink's EDID — reading it, the CEA-861 extension
 * parse (audio, video, the HDMI 1.4 and HDMI Forum VSDBs, extended tags)
 * and what the transmitter takes from it.
 * Specification: docs/firmware/components/mhal-hdmitx.md §6.3–§6.5.
 */
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "hdmitx.h"

#define EDID_TRIES	3
#define EDID_RETRY_MS	100
#define EDID_MAX_EXT	4

/* Clear what the last EDID told. */
void hx_sink_clear(void)
{
	hx.sink = (struct hx_sink){ 0 };
}

static void copy_db(u8 *dst, const u8 *src, u8 len)
{
	memcpy(dst, src, min_t(u8, len, HX_DB_LEN));
}

static void take_deep_color(u8 flags)
{
	if (flags & BIT(6))
		hx.sink.depth = HX_CD_48;
	else if (flags & BIT(5))
		hx.sink.depth = HX_CD_36;
	else if (flags & BIT(4))
		hx.sink.depth = HX_CD_30;
	else
		hx.sink.depth = HX_CD_24;
}

/* Mark one SVD with a 3D structure bit. */
static void mark_3d(u8 order, u16 bit)
{
	if (order < HX_SVD_MAX)
		hx.sink.svd[order].s3d |= bit;
}

/*
 * HDMI 1.4 VSDB, p at the OUI, len bytes: physical address, deep colour,
 * latency, HDMI VICs and the 3D description.
 */
static void parse_hdmi_vsdb(const u8 *p, u8 len)
{
	struct hx_sink *s = &hx.sink;
	u8 lat, f, v, n3d, i, at, all_cnt;
	u16 all, mask;

	s->phys[0] = p[3];
	s->phys[1] = p[4];
	if (len <= 5)
		return;
	s->ai = !!(p[5] & BIT(7));
	take_deep_color(p[5]);
	if (len <= 7 || !(p[7] & BIT(5)))
		return;

	switch (p[7] >> 6) {
	case 3:
		lat = 4;
		break;
	case 1:
		lat = 2;
		break;
	default:
		lat = 0;
	}
	s->max_tmds = max(s->max_tmds, p[6]);
	if (lat + 9 >= len)
		return;
	f = p[lat + 8];
	v = p[lat + 9];
	if (!(f & BIT(7)) && !(v >> 5))
		return;

	s->s3d_present = f >> 7;
	s->s3d_multi = (f >> 5) & 3;
	s->s3d_len = v & 0x1F;
	s->hdmi_vic_len = v >> 5;
	if (s->s3d_present) {
		s->sup3d_60 = s->sup_60;
		s->sup3d_50 = s->sup_50;
	}
	if (lat + 9 + s->hdmi_vic_len < len)
		memcpy(s->hdmi_vic, p + lat + 10, min_t(u8, s->hdmi_vic_len, sizeof(s->hdmi_vic)));
	lat += s->hdmi_vic_len;

	n3d = s->s3d_len;
	at = lat + 10;
	all_cnt = min_t(u8, s->nsvd, 16);
	if (s->s3d_multi == 1 && len > lat + 11) {
		all = (p[lat + 10] << 8) | p[lat + 11];
		for (i = 0; i < all_cnt; i++)
			s->svd[i].s3d = all;
		n3d -= 2;
		at = lat + 12;
	} else if (s->s3d_multi == 2 && len > lat + 13) {
		all = (p[lat + 10] << 8) | p[lat + 11];
		mask = (p[lat + 12] << 8) | p[lat + 13];
		for (i = 0; i < all_cnt; i++)
			s->svd[i].s3d = (mask & BIT(i)) ? all : 0;
		n3d -= 4;
		at = lat + 14;
	}
	while (n3d >= 1 && n3d < 0x80) {
		u8 b = p[at];
		u8 st = b & 0xF;

		if (st <= 6) {
			mark_3d(b >> 4, BIT(st));
			at++;
			n3d--;
		} else if (st == 8) {
			mark_3d(b >> 4, 0x100);
			at += 2;
			n3d -= 2;
		} else {
			at++;
			n3d--;
		}
	}
}

/* HDMI Forum VSDB (HDMI 2.0), p at the OUI. */
static void parse_hf_vsdb(const u8 *p)
{
	struct hx_sink *s = &hx.sink;

	s->hf_ver = p[3];
	s->max_tmds = max(s->max_tmds, p[4]);
	s->osd_disparity = !!(p[5] & BIT(0));
	s->dual_view = !!(p[5] & BIT(1));
	s->indep_view = !!(p[5] & BIT(2));
	s->lte_scramble = !!(p[5] & BIT(3));
	s->rr = !!(p[5] & BIT(6));
	s->scdc = !!(p[5] & BIT(7));
	s->y420_dc = p[6] & 7;
}

/* The output colour the sink takes, from the YCbCr bits of the CEA header. */
static void pick_color(u8 caps)
{
	switch (caps & 0x30) {
	case 0x00:
		if (hx.in_color == HX_RGB || hx.in_color == HX_YUV444)
			hx.out_color = HX_RGB;
		break;
	case 0x10:
		if (hx.in_color == HX_YUV444)
			hx.out_color = HX_YUV422;
		break;
	default:
		if (hx.in_color == HX_RGB || hx.in_color == HX_YUV444)
			hx.out_color = HX_YUV444;
	}
}

static void take_video(const u8 *p, u8 len)
{
	struct hx_sink *s = &hx.sink;
	u8 i, vic;

	for (i = 0; i < len; i++) {
		vic = p[i] & 0x7F;
		if (s->nsvd + i < HX_DB_LEN)
			s->video_db[s->nsvd + i] = p[i];
		if (s->nsvd + i < HX_SVD_MAX)
			s->svd[s->nsvd + i].vic = vic;
		if (vic <= 16 || vic == 35 || vic == 36)
			s->sup_60 = true;
		else if (vic <= 31 || (vic >= 37 && vic <= 39))
			s->sup_50 = true;
	}
	s->nsvd += len;
}

static bool take_extended(const u8 *p, u8 len)
{
	struct hx_sink *s = &hx.sink;
	u8 n = min_t(u8, len - 1, HX_DB_LEN);

	switch (p[0]) {
	case 0:
		if (len != 2)
			return false;
		s->vcdb = p[1];
		break;
	case 1:
		memcpy(s->vs_vdb, p + 1, n);
		break;
	case 5:
		if (len != 3)
			return false;
		s->colorimetry = p[1];
		break;
	case 6:
		memcpy(s->hdr_db, p + 1, n);
		s->hdr = true;
		break;
	case 14:
		memcpy(s->y420_vdb, p + 1, n);
		break;
	case 15:
		memcpy(s->y420_cmdb, p + 1, n);
		break;
	}
	return true;
}

/* One CEA-861 extension block; the parse stops at a malformed one. */
static void parse_cea(const u8 *b)
{
	struct hx_sink *s = &hx.sink;
	u8 d = b[2];
	u8 i = 4;

	if (b[0] != 0x02 || b[1] >= 4 || d <= 4 || d == 0xFF)
		return;
	s->ycc_caps = b[3];
	while (i < d) {
		u8 tag = b[i] >> 5;
		u8 len = b[i] & 0x1F;
		const u8 *p = b + i + 1;

		if (!len) {
			i++;
			continue;
		}
		switch (tag) {
		case 1:
			copy_db(s->audio_db, p, len);
			break;
		case 2:
			take_video(p, len);
			break;
		case 3:
			if (!memcmp(p, hx_oui_hdmi, 3)) {
				s->hdmi = true;
				parse_hdmi_vsdb(p, len);
				copy_db(s->vsdb, p, len);
				s->vsdb_len = len;
				hx.sink_mode |= 2;
				hx.mode |= 2;
				pick_color(b[3]);
			} else if (!memcmp(p, hx_oui_hf, 3)) {
				parse_hf_vsdb(p);
				copy_db(s->hfvsdb, p, len);
				s->hfvsdb_len = len;
				s->hdmi = true;
			}
			break;
		case 7:
			if (!take_extended(p, len))
				return;
			break;
		}
		s->db_len[tag] = len;
		i += len + 1;
	}
}

/* Whether the sink takes 4:2:0 for a VIC (its YCbCr 4:2:0 video data block). */
bool hx_sink_y420(u8 vic)
{
	int i;

	if (!vic)
		return false;
	for (i = 0; i < HX_DB_LEN && hx.sink.y420_vdb[i]; i++)
		if ((hx.sink.y420_vdb[i] & 0x7F) == vic)
			return true;
	return false;
}

/* Read a block, three times at most, 100 ms apart; zeros when the sink never answers. */
static bool read_block(u8 n, u8 *buf)
{
	int t;

	for (t = 0; t < EDID_TRIES; t++) {
		if (t)
			msleep(EDID_RETRY_MS);
		if (hx_edid_block(n, buf))
			return true;
	}
	memset(buf, 0, 128);
	pr_debug("hdmitx: EDID block %u unreadable\n", n);
	return false;
}

static bool sink_supports_color(u8 color)
{
	switch (color) {
	case HX_RGB:
		return true;
	case HX_YUV422:
		return !!(hx.sink.ycc_caps & 0x10);
	case HX_YUV444:
		return !!(hx.sink.ycc_caps & 0x20);
	case HX_YUV420:
		return hx.timing < HX_T_COUNT && hx_sink_y420(hx_modes[hx.timing].vic);
	default:
		return false;
	}
}

/*
 * Read and take the sink's EDID: false when its base block is not an EDID
 * (the output then waits for the next hot-plug change).
 */
bool hx_edid_check(void)
{
	struct hx_sink *s = &hx.sink;
	u8 blk[128];
	u8 ext, n;

	if (!hx.edid_pending)
		return true;
	hx_sink_clear();
	hx.sink_mode &= ~2;
	hx.mode &= ~2;		/* DVI until an HDMI VSDB says otherwise */

	read_block(0, blk);
	if (memcmp(blk, hx_edid_magic, sizeof(hx_edid_magic))) {
		pr_debug("hdmitx: not an EDID\n");
		return false;
	}
	memcpy(s->blk[0], blk, 128);
	s->vendor[0] = (blk[8] >> 2) & 0x1F;
	s->vendor[1] = ((blk[8] & 3) << 3) | (blk[9] >> 5);
	s->vendor[2] = blk[9] & 0x1F;

	ext = min_t(u8, blk[0x7E], EDID_MAX_EXT);
	for (n = 1; n <= ext; n++) {
		read_block(n, blk);
		if (n == 1)
			memcpy(s->blk[1], blk, 128);
		parse_cea(blk);
	}

	/* a colour that waited for an HDMI sink stays pending until the caller or the output step writes it */
	if (hx.color_pending && !hx.force_color && (hx.sink_mode & 2) && sink_supports_color(hx.pending_color))
		hx.out_color = hx.pending_color;
	else
		hx.color_pending = false;
	if (hx.force_color)
		hx.out_color = hx.forced_color;
	if (hx.force_mode)
		hx.mode = hx.sink_mode = hx.forced_mode;
	if (hx.mode < HX_HDMI) {
		hx.out_color = HX_RGB;
		hx.color_pending = false;
	}
	hx.edid_ready = true;
	hx.edid_pending = false;
	return true;
}
