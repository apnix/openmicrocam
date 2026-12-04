// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_venc: the encoder's parameters — the channel attribute, rate control, the per-codec settings, ROI,
 * reference, crop, JPEG tables, the frame-lost and super-frame settings, user data and the custom maps
 * (spec §5.2, §6, §8.1, §8.3). A setting is sent to mhal at once («direct») or kept and sent with the next frame.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include "venc.h"

static const u32 rc_ids[3] = { 0x8000000c, 0x8001000a, 0x80020003 };	/* the RC id of each engine */

/* the source frame rate of the RC attr: den 0 → 1, num 0 or above 60 a second → 30/1 (spec §5.2) */
int verify_fps(struct u_attr *a)
{
	u32 *num, *den;

	switch (a->w[A_RC]) {
	case RC_H264CBR: case RC_H264VBR: case RC_H264ABR: case RC_H264AVBR:
	case RC_H265CBR: case RC_H265VBR: case RC_H265AVBR:
		num = &a->w[13];
		break;
	case RC_H264FIXQP: case RC_MJPEGCBR: case RC_H265FIXQP:
		num = &a->w[12];
		break;
	case RC_MJPEGFIXQP:
		num = &a->w[11];
		break;
	default:
		pr_err("microcam_venc: no such rate control %u\n", a->w[A_RC]);
		return E_PARAM;
	}
	den = num + 1;
	if (!*den)
		*den = 1;
	if (*num && *num / *den <= 60)
		return 0;
	*num = 30;
	*den = 1;
	return 0;
}

/* ---- rate control (spec §6.2) ---- */

/* the MI RC attr as mhal's RC struct; the RC id, or an error */
static int convert_rc(struct venc_chn *c, u32 *rc)
{
	u32 *a = c->attr.w + A_RC + 1, m = c->attr.w[A_RC];
	u32 id;

	switch (m) {
	case RC_H264CBR:
	case RC_H265CBR:
	case RC_H264AVBR:
	case RC_H265AVBR:
		rc[2] = m == RC_H264CBR ? 1 : m == RC_H265CBR ? 6 : m == RC_H264AVBR ? 3 : 8;
		memcpy(rc + 3, a, (m == RC_H264CBR || m == RC_H265CBR ? 6 : 7) * 4);
		c->gop = a[0];
		c->bitrate = a[4];
		c->fps_num = a[2];
		c->fps_den = a[3];
		break;
	case RC_H264VBR:
	case RC_H265VBR:
		rc[2] = m == RC_H264VBR ? 2 : 7;
		rc[3] = a[0];
		rc[5] = a[2];
		rc[6] = a[3];
		rc[7] = a[4];
		rc[8] = a[5];
		rc[9] = a[6];
		c->gop = a[0];
		c->bitrate = a[4];
		c->fps_num = a[2];
		c->fps_den = a[3];
		break;
	case RC_H264FIXQP:
	case RC_H265FIXQP:
		rc[2] = m == RC_H264FIXQP ? 5 : 10;
		memcpy(rc + 3, a, 5 * 4);
		c->gop = a[0];
		c->bitrate = 0;
		c->fps_num = a[1];
		c->fps_den = a[2];
		break;
	case RC_MJPEGCBR:
	case RC_MJPEGFIXQP:
		/* the current Q tables kept */
		if (mhal_get(c, 0x80020003, rc))
			return E_FAILED;
		rc[0] = 0xb0;
		rc[1] = 2;
		if (m == RC_MJPEGCBR) {
			rc[2] = 0xc;
			rc[3] = a[0];
			rc[0x24] = a[1];
			rc[0x25] = a[2];
			rc[0x26] = 90;
			rc[0x27] = 20;
			c->bitrate = a[0];
			c->fps_num = a[1];
			c->fps_den = a[2];
		} else {
			rc[2] = 0xb;
			rc[3] = a[2];
			rc[0x24] = a[0];
			rc[0x25] = a[1];
			c->fps_num = a[0];
			c->fps_den = a[1];
		}
		break;
	default:
		pr_err("microcam_venc: dev %u chn %u: rate control %u not had\n", c->dev->id, c->id, m);
		return E_PARAM;
	}
	id = m <= RC_H264AVBR ? 0x8000000c : m <= RC_MJPEGFIXQP ? 0x80020003 : 0x8001000a;
	if (id != rc_ids[c->type]) {
		pr_err("microcam_venc: dev %u chn %u: rate control of another codec\n", c->dev->id, c->id);
		return E_PARAM;
	}
	return id;
}

static void rc_struct(u32 *rc)
{
	memset(rc, 0, 0xb0);
	rc[0] = 0xb0;
	rc[1] = 2;
}

int apply_rc(struct venc_chn *c)
{
	u32 rc[0xb0 / 4];
	int id;

	rc_struct(rc);
	id = convert_rc(c, rc);
	if (id < 0 && id > -0x10000)
		return id;
	return mhal_set(c, id, rc) ? E_FAILED : 0;
}

/* the resolution and the RC first, then the profile and the restart interval (spec §6.1) */
int config_instance_rc(struct venc_chn *c, int (*res)(struct venc_chn *c))
{
	u32 rc[0xb0 / 4];
	int id;

	rc_struct(rc);
	id = convert_rc(c, rc);
	if (id < 0 && id > -0x10000)
		return E_PARAM;
	if (res(c) || mhal_set(c, id, rc))
		return E_PARAM;
	return 0;
}

/* the sub-mode of RC advanced: H.264 CBR 1, VBR 2, AVBR 3, H.265 4, 5, 6 */
static int rc_sub(u32 m)
{
	switch (m) {
	case RC_H264CBR: return 1;
	case RC_H264VBR: return 2;
	case RC_H264AVBR: return 3;
	case RC_H265CBR: return 4;
	case RC_H265VBR: return 5;
	case RC_H265AVBR: return 6;
	}
	return 0;
}

int send_rc_param(struct venc_chn *c)
{
	u32 p[0xb0 / 4], *u = c->rc_param + 3, m = c->attr.w[A_RC], id;
	int sub = rc_sub(m);

	if (m == RC_MJPEGCBR) {
		rc_struct(p);
		if (mhal_get(c, 0x80020003, p))
			return E_FAILED;
		p[0x26] = u[0];
		p[0x27] = u[1];
		return mhal_set(c, 0x80020003, p) ? E_FAILED : 0;
	}
	if (m == RC_MJPEGFIXQP)
		return E_FAILED;
	if (!sub) {
		pr_err("microcam_venc: rate control without parameters to set\n");
		return E_SUPPORT;
	}
	id = c->attr.w[A_TYPE] == H264 ? 0x8000000d : 0x8001000b;
	memset(p, 0, 0x34);
	p[0] = 0x34;
	p[1] = 1;
	p[2] = sub;
	if (mhal_get(c, id, p))
		return E_FAILED;
	p[2] = sub;
	switch (m) {
	case RC_H264CBR:
	case RC_H265CBR:
		memcpy(p + 3, u, 8 * 4);
		break;
	case RC_H264VBR:
	case RC_H265VBR:
		/* mhal's order: MinIQp before MaxIPProp before MaxIQp */
		p[3] = u[0];
		p[4] = u[1];
		p[5] = u[3];
		p[6] = u[4];
		p[7] = u[2];
		p[8] = u[5];
		p[9] = u[6];
		break;
	default:
		memcpy(p + 3, u, 10 * 4);
	}
	return mhal_set(c, id, p) ? E_FAILED : 0;
}

static int get_rc_param(struct venc_chn *c, u32 *o)
{
	u32 p[0xb0 / 4], *u = o + 3, m = c->attr.w[A_RC], id;
	int sub;

	switch (c->attr.w[A_TYPE]) {
	case H264:
	case H265:
		sub = rc_sub(m);
		if (!sub) {
			pr_err("microcam_venc: rate control %u has no parameters to give\n", m);
			return E_SUPPORT;
		}
		id = c->attr.w[A_TYPE] == H264 ? 0x8000000d : 0x8001000b;
		memset(p, 0, 0x34);
		p[0] = 0x34;
		p[1] = 1;
		p[2] = sub;
		if (mhal_get(c, id, p))
			return E_FAILED;
		switch (m) {
		case RC_H264CBR:
		case RC_H265CBR:
			memcpy(u, p + 3, 6 * 4);
			break;
		case RC_H264VBR:
		case RC_H265VBR:
			u[0] = p[3];
			u[1] = p[4];
			u[3] = p[5];
			u[4] = p[6];
			u[2] = p[7];
			break;
		default:
			memcpy(u, p + 3, 10 * 4);
		}
		return 0;
	case JPEG:
		if (m != RC_MJPEGCBR)
			return E_FAILED;
		rc_struct(p);
		if (mhal_get(c, 0x80020003, p))
			return E_FAILED;
		u[0] = p[0x26];
		u[1] = p[0x27];
		return 0;
	}
	pr_err("microcam_venc: codec %u has no rate parameters to give\n", c->attr.w[A_TYPE]);
	return E_SUPPORT;
}

/* ---- the attribute (spec §5.2) ---- */

static int set_attr(struct venc_chn *c, struct u_attr *a)
{
	u32 cmp[10], ow, oh, nw, nh;
	int r;

	r = validate_res(a, c->dev);
	if (r)
		return r;
	if (!memcmp(a->w, c->attr.w, 0x28)) {
		if (!c->reconfig)
			c->re_veattr = false;
	} else {
		/* only the picture size and, for H.26x, the profile may change */
		memcpy(cmp, a->w, sizeof(cmp));
		switch (a->w[A_TYPE]) {
		case H264:
		case H265:
			cmp[4] = c->attr.w[4];
			cmp[6] = c->attr.w[6];
			cmp[7] = c->attr.w[7];
			break;
		case JPEG:
			cmp[5] = c->attr.w[5];
			cmp[6] = c->attr.w[6];
			break;
		default:
			return E_SUPPORT;
		}
		if (memcmp(cmp, c->attr.w, sizeof(cmp)))
			return E_PARAM;
		c->reconfig = c->re_veattr = true;
	}
	get_res(&c->attr, &ow, &oh);
	if (memcmp(a->w + A_RC, c->attr.w + A_RC, 0x24))
		c->re_rc = true;
	verify_fps(a);
	memcpy(&c->attr, a, sizeof(c->attr));
	if (!get_res(&c->attr, &nw, &nh) && (nw != ow || nh != oh) && c->roi_used) {
		pr_warn("microcam_venc: dev %u chn %u: size %u x %u now %u x %u, the regions of interest dropped\n",
			c->dev->id, c->id, ow, oh, nw, nh);
		reset_roi(c);
	}
	c->attr_updates++;
	return 0;
}

/* ---- ROI (spec §6.5) ---- */

void reset_roi(struct venc_chn *c)
{
	int i;

	for (i = 0; i < ROIS; i++) {
		memset(c->roi[i], 0, sizeof(c->roi[i]));
		c->roi[i][0] = 0x28;
		c->roi[i][1] = 2;
	}
	c->re_map = true;
	c->roi_used = false;
}

int send_roi(struct venc_chn *c, int i)
{
	u32 id;
	int r;

	if (!(c->roi_mask & (1u << i)))
		return 0;
	if (c->attr.w[A_TYPE] == H264)
		id = 0x8000000b;
	else if (c->attr.w[A_TYPE] == H265)
		id = 0x80010009;
	else
		return E_SUPPORT;
	r = mhal_set(c, id, c->roi[i]);
	if (r) {
		/* differs: the refused entry is not sent again; the vendor's keeps it marked, so every later start fails */
		memset(c->roi[i], 0, sizeof(c->roi[i]));
		c->roi_mask &= ~(1u << i);
		return r;
	}
	if (!(u8)c->roi[i][4])
		c->roi_mask &= ~(1u << i);
	return 0;
}

static u32 map_size(struct venc_chn *c)
{
	if (c->type == ENG_MFE)
		return ((*c->max_h + 15) >> 4) * ((*c->max_w + 15) >> 4);
	if (c->type == ENG_MHE)
		return ((*c->max_h + 63) >> 6) * ((*c->max_w + 63) >> 6) * 4;
	return 0;
}

static int alloc_map(struct venc_chn *c, int i, u32 n)
{
	char name[0x20];

	snprintf(name, sizeof(name), "venc-map-%d-%d", c->id, i);
	if (mi_sys_PrivateDevChnHeapAlloc(c->dev->sys, c->id, NULL, name, n, &c->map[i].pa, 0))
		return E_NOT_CONFIG;
	c->map[i].va = mi_sys_Vmap(c->map[i].pa, n, 0);
	memset(c->map[i].va, 0x20, n);
	return 0;
}

/* waits, the lock let go, for the next frame to take the map change (10 jiffies a step) */
static void wait_map(struct venc_chn *c)
{
	mutex_unlock(&c->dev->lock);
	while (READ_ONCE(c->re_map) && READ_ONCE(c->started))
		wait_event_timeout(c->map_q, !READ_ONCE(c->re_map), 10);
	mutex_lock(&c->dev->lock);
}

static int set_roi(struct venc_chn *c, u32 *m)
{
	struct venc_dev *d = c->dev;
	u32 w, h, i = m[0], *e;
	s32 qp = m[2];
	u8 en = m[1], abs = m[1] >> 8;
	int r = 0;

	if (i >= ROIS)
		return E_PARAM;
	if (get_res(&c->attr, &w, &h))
		return E_PARAM;
	if (m[3] + m[5] > w || m[4] + m[6] > h) {
		pr_err("microcam_venc: dev %u chn %u: region of interest outside the picture\n", d->id, c->id);
		return E_PARAM;
	}
	if (c->attr.w[A_TYPE] != H264 && c->attr.w[A_TYPE] != H265)
		return E_SUPPORT;
	/* differs: an enabled region has each of x, y, w, h aligned, as mhal checks them at the start; the vendor's refuses
	 * one only when no member is aligned (spec §6.5). A disabled one keeps that test: mhal reads its index alone. */
	{
		u32 a = c->attr.w[A_TYPE] == H264 ? 15 : 31;

		if (en ? (m[3] | m[4] | m[5] | m[6]) & a : (m[3] & a) && (m[4] & a) && (m[5] & a) && (m[6] & a))
			return E_PARAM;
	}
	if (abs)
		return E_PARAM;
	if (qp > (s32)d->qp[c->type][4] || qp < (s32)d->qp[c->type][5]) {
		pr_err("microcam_venc: a relative QP goes from %d to %d\n", d->qp[c->type][5], d->qp[c->type][4]);
		return E_PARAM;
	}
	e = c->roi[i];
	memset(e, 0, sizeof(c->roi[i]));
	e[0] = 0x28;
	e[1] = 2;
	e[3] = i;
	e[4] = en | abs << 8;
	e[5] = qp;
	e[6] = m[3];
	e[7] = m[4];
	e[8] = m[5];
	e[9] = m[6];
	c->roi_used = true;
	c->roi_mask |= 1u << i;
	if (!c->map[0].pa) {
		u32 n = map_size(c);

		if (!n)
			return E_PARAM;
		if (alloc_map(c, 0, n))
			return E_PARAM;
		c->map[0].applied = true;
		atomic_set(&c->map[0].busy, 0);
		c->re_map = true;
		wait_map(c);
	}
	if (c->started)
		r = send_roi(c, i);
	return r;
}

/* the stored entry, as SetRoiCfg left it, under the index asked: an entry dropped or never set answers it too */
static int get_roi(struct venc_chn *c, u32 idx, u32 *o)
{
	u32 *e;

	if (idx >= ROIS)
		return E_PARAM;
	e = c->roi[idx];
	o[0] = idx;
	o[1] = e[4] & 0xffff;
	o[2] = e[5];
	memcpy(o + 3, e + 6, 16);
	return 0;
}

static int roi_bg(struct venc_chn *c, u32 *m, bool set)
{
	u32 p[10] = { 0x28, 2, 2 };
	u32 id = c->attr.w[A_TYPE] == H264 ? 0x8000000b : 0x80010009;

	if (c->attr.w[A_TYPE] != H264 && c->attr.w[A_TYPE] != H265)
		return E_SUPPORT;
	if (!set) {
		if (mhal_get(c, id, p))
			return E_FAILED;
		m[0] = p[3];
		m[1] = p[4];
		return 0;
	}
	if (c->qp_map)
		return E_NOT_PERM;
	if (!c->started)
		return E_NOT_STARTED;
	p[3] = m[0];
	p[4] = m[1];
	return mhal_set(c, id, p) ? E_FAILED : 0;
}

/* ---- JPEG (spec §6.6, §6.7) ---- */

int send_restart(struct venc_chn *c)
{
	u32 p[3] = { 0xc, 2, 0 };
	u32 n;

	if (c->attr.w[A_TYPE] != JPEG)
		return 0;
	n = c->attr.w[8] & 0xffff;
	p[2] = n;
	if (n && n < (*c->pic_w + 15) / 16 && !c->by_frame)
		p[2] |= 1 << 16;
	if (mhal_set(c, 0x80020004, p))
		return E_FAILED;
	c->recompute_min = 1;
	c->restart = n;
	return 0;
}

int send_jpeg(struct venc_chn *c)
{
	u32 p[0xb0 / 4];

	rc_struct(p);
	if (mhal_get(c, 0x80020003, p))
		return E_FAILED;
	p[3] = c->jpeg.q;
	memcpy(p + 4, c->jpeg.y, 64);
	memcpy(p + 0x14, c->jpeg.c, 64);
	return mhal_set(c, 0x80020003, p) ? E_FAILED : 0;
}

static int get_jpeg(struct venc_chn *c, u32 *o)
{
	u32 p[0xb0 / 4];

	rc_struct(p);
	if (mhal_get(c, 0x80020003, p))
		return E_FAILED;
	o[0] = p[3];
	memcpy(o + 1, p + 4, 64);
	memcpy(o + 0x11, p + 0x14, 64);
	return 0;
}

/* ---- VUI (spec §6.4) ---- */

int send_vui(struct venc_chn *c)
{
	if (c->attr.w[A_TYPE] == H264)
		return mhal_set(c, 0x80000003, c->vui264) ? E_FAILED : 0;
	if (c->attr.w[A_TYPE] == H265)
		return mhal_set(c, 0x80010003, c->vui265) ? E_FAILED : 0;
	return E_SUPPORT;
}

static int set_vui(struct venc_chn *c, u8 *m, bool h265)
{
	u32 *v = h265 ? c->vui265 : c->vui264;
	u8 *b = (u8 *)(v + 2);

	if (!h265) {
		memset(v, 0, sizeof(c->vui264));
		v[0] = 0x70;
		v[1] = c->attr.w[A_TYPE];
		memcpy(b, m, 0x1b);
	} else {
		memset(v, 0, sizeof(c->vui265));
		v[0] = 0x120;
		v[1] = 1;
		memcpy(b, m, 9);
		memcpy(b + 0xc, m + 0xc, 8);
		memcpy(b + 0x20, m + 0x14, 7);
	}
	c->re_vui = true;
	return send_vui(c);
}

static int get_vui(struct venc_chn *c, u8 *m, bool h265)
{
	u32 v[0x48];
	u8 *b = (u8 *)(v + 2);

	memset(v, 0, sizeof(v));
	v[0] = h265 ? 0x120 : 0x70;
	v[1] = h265 ? 1 : 2;
	if (mhal_get(c, h265 ? 0x80010003 : 0x80000003, v))
		return E_FAILED;
	if (!h265) {
		memcpy(m, b, 0x1b);
	} else {
		memcpy(m, b, 9);
		memcpy(m + 0xc, b + 0xc, 8);
		memcpy(m + 0x14, b + 0x20, 7);
	}
	return 0;
}

/* ---- custom maps and advanced RC (spec §6.9) ---- */

void free_cust_map(struct venc_chn *c)
{
	int i;

	for (i = 0; i < 2; i++) {
		if (c->map[i].va)
			mi_sys_UnVmap(c->map[i].va);
		if (c->map[i].pa)
			mi_sys_PrivateDevChnHeapFree(c->dev->sys, c->id, c->map[i].pa);
		c->map[i].va = NULL;
		c->map[i].pa = 0;
		c->map[i].applied = false;
	}
}

static int alloc_maps(struct venc_chn *c, u32 *o)
{
	u32 n = map_size(c);
	int i;

	if (!n)
		return E_PARAM;
	for (i = 0; i < 2; i++)
		if (!c->map[i].pa && alloc_map(c, i, n))
			return E_NOT_CONFIG;
	c->map_size = n;
	o[0] = n;
	*(u64 *)(o + 2) = c->map[0].pa;
	*(u64 *)(o + 4) = c->map[1].pa;
	return 0;
}

/* the address of a map the encoder is not using; −1 for none, after waiting for one */
static int free_map(struct venc_chn *c, u32 *o)
{
	int i;

	for (;;) {
		for (i = 0; i < 2; i++)
			if (c->map[i].pa && !atomic_read(&c->map[i].busy)) {
				*(u64 *)o = c->map[i].pa;
				return 0;
			}
		if (!c->map[0].pa && !c->map[1].pa) {
			*(u64 *)o = (u64)-1;
			return 0;
		}
		c->re_map = true;
		mutex_unlock(&c->dev->lock);
		wait_event_timeout(c->map_q, atomic_read(&c->map[0].busy) == 0 || atomic_read(&c->map[1].busy) == 0, 10);
		mutex_lock(&c->dev->lock);
	}
}

static int apply_map(struct venc_chn *c, u64 pa)
{
	int i;

	for (i = 0; i < 2; i++)
		if (c->map[i].pa == pa)
			break;
	if (i == 2)
		return E_BADADDR;
	c->map[i].applied = true;
	c->map[!i].applied = false;
	c->re_map = true;
	return 0;
}

static int adv_rc(struct venc_chn *c, u8 *m)
{
	u32 p[10] = { 0x28, 2, 1 };

	c->histo = m[3];
	if (m[0] == c->qp_map)
		return 0;
	if (c->attr.w[A_TYPE] == JPEG)
		return E_NOT_PERM;
	if (c->attr.w[A_TYPE] != H264 && c->attr.w[A_TYPE] != H265)
		return E_SUPPORT;
	p[3] = m[0];
	p[4] = m[1];
	p[5] = m[2];
	if (mhal_set(c, c->attr.w[A_TYPE] == H264 ? 0x8000000b : 0x80010009, p))
		return E_FAILED;
	c->qp_map = m[0];
	c->abs_qp = m[1];
	c->mode_map = m[2];
	return 0;
}

static int free_maps(struct venc_chn *c)
{
	c->map[0].applied = c->map[1].applied = false;
	if (c->started) {
		c->re_map = true;
		wait_map(c);
	}
	free_cust_map(c);
	return 0;
}

/* ---- the frame-lost strategy and the super frame (spec §8.1, §8.3) ---- */

static int set_frame_lost(struct venc_chn *c, u32 *m)
{
	u32 win = frm_lost_win > 0 ? frm_lost_win : 1, i, R;

	if (m[2])
		return E_SUPPORT;
	if (c->attr.w[A_RC] == RC_MJPEGFIXQP)
		return E_SUPPORT;
	memset(&c->fl, 0, sizeof(c->fl));
	c->fl.open = m[0];
	c->fl.thr = m[1];
	c->fl.mode = m[2];
	c->fl.gaps = m[3];
	R = c->bitrate ? c->bitrate / 8 : c->fl.thr / 16;
	c->fl.i_fig = (c->fl.thr >> 3) * c->last_size / (R ? R : 1);
	c->fl.t = 0xffffffff;
	for (i = 0; i < win && i < ARRAY_SIZE(c->fl.slot); i++) {
		c->fl.slot[i] = 0xffffffff / (2 * win);
		c->fl.sum += c->fl.slot[i];
	}
	return 0;
}

static int set_super_frame(struct venc_chn *c, u32 *m)
{
	u32 p[5] = { 0x14, 1, 0, 0, 0 };

	if (m[0] > 2)
		return E_SUPPORT;
	c->sf.mode = m[0];
	c->sf.i = m[1];
	c->sf.p = m[2];
	c->sf.b = m[3];
	if (!c->started && !use_ring_ref) {
		struct vword w = { { 0xc, 1 }, 0 };

		mhal_set(c, PAR_RING_REF, &w);
	}
	if (m[0] == 2) {
		p[3] = m[1] * 9 / 10;
		p[4] = m[2] * 9 / 10;
	}
	return mhal_set(c, PAR_FRAME_CFG, p) ? E_FAILED : 0;
}

/* ---- the calls ---- */

/* the per-codec structs sent and read back whole: {Set's nr, Get's nr, id, size, MI bytes} (spec §6.4); no codec check,
 * mhal answers a foreign id on its own */
static const struct { u8 set, get; u32 id, size, mi; } plain[] = {
	{ 0x1c, 0x1d, 0x80000008, 0x18, 0x10 },	/* H264InterPred */
	{ 0x1e, 0x1f, 0x80000007, 0x18, 0x10 },	/* H264IntraPred */
	{ 0x20, 0x21, 0x80000006, 0x14, 0xc },	/* H264Trans */
	{ 0x22, 0x23, 0x80000005, 0x10, 0x8 },	/* H264Entropy */
	{ 0x24, 0x25, 0x80000004, 0x14, 0xc },	/* H264Dblk */
	{ 0x30, 0x31, 0x80010004, 0x14, 0xc },	/* H265Dblk */
	{ 0x51, 0x52, 0x80030010, 0x14, 0xc },	/* IntraRefresh */
};

static int plain_call(struct venc_chn *c, int i, bool set, u8 *m)
{
	u32 p[0x28 / 4];

	memset(p, 0, sizeof(p));
	p[0] = plain[i].size;
	p[1] = 1;
	if (set) {
		memcpy(p + 2, m, plain[i].mi);
		return mhal_set(c, plain[i].id, p) ? E_FAILED : 0;
	}
	if (mhal_get(c, plain[i].id, p))
		return E_FAILED;
	memcpy(m, p + 2, plain[i].mi);
	return 0;
}

static int slice_split(struct venc_chn *c, u8 *m, bool set, bool h265)
{
	u32 p[5] = { 0x14, 2, 0, 0, 0 };
	u32 id = h265 ? 0x80010008 : 0x80000009;

	if (set) {
		p[2] = m[0];
		p[3] = *(u32 *)(m + 4);
		p[4] = !c->by_frame;
		if (mhal_set(c, id, p))
			return E_FAILED;
		c->recompute_min = 1;
		c->slice_split = m[0];
		return 0;
	}
	if (mhal_get(c, id, p))
		return E_FAILED;
	m[0] = p[2];
	*(u32 *)(m + 4) = p[3];
	c->slice_split = m[0];
	return 0;
}

static int h265_pred(struct venc_chn *c, u8 *m, bool set, bool inter)
{
	u32 p[10];

	memset(p, 0, sizeof(p));
	p[0] = inter ? 0x28 : 0x18;
	p[1] = 1;
	if (set) {
		if (inter) {
			p[2] = *(u32 *)m;
			p[3] = *(u32 *)(m + 4);
			p[4] = *(u32 *)(m + 8);
			p[5] = *(u16 *)(m + 0xc) | m[0xe] << 16;
			p[6] = *(u32 *)(m + 0x10);
			p[7] = *(u32 *)(m + 0x14);
			p[8] = *(u32 *)(m + 0x18);
			p[9] = m[0x1c];
		} else {
			memcpy(p + 2, m, 0x10);
		}
		return mhal_set(c, inter ? 0x80010007 : 0x80010006, p) ? E_FAILED : 0;
	}
	if (mhal_get(c, inter ? 0x80010007 : 0x80010006, p))
		return E_FAILED;
	if (inter) {
		*(u32 *)m = p[2];
		*(u32 *)(m + 4) = p[3];
		*(u32 *)(m + 8) = p[4];
		*(u16 *)(m + 0xc) = p[5];
		m[0xe] = p[5] >> 16;
		*(u32 *)(m + 0x10) = p[6];
		*(u32 *)(m + 0x14) = p[7];
		*(u32 *)(m + 0x18) = p[8];
		m[0x1c] = p[9];
	} else {
		/* bConstrainedIntraPredFlag is not returned */
		*(u16 *)m = p[2];
		m[2] = p[2] >> 16;
		memcpy(m + 4, p + 3, 12);
	}
	return 0;
}

static int h265_trans(struct venc_chn *c, u32 *m, bool set)
{
	u32 p[7] = { 0x1c, 1 };

	if (set) {
		p[2] = m[0];
		p[3] = m[1];
		p[4] = p[5] = p[6] = m[2];
		return mhal_set(c, 0x80010005, p) ? E_FAILED : 0;
	}
	if (mhal_get(c, 0x80010005, p))
		return E_FAILED;
	m[0] = p[2];
	m[1] = p[3];
	m[2] = p[5];
	return 0;
}

static int crop(struct venc_chn *c, u32 *m, bool set)
{
	struct venc_dev *d = c->dev;
	u32 *al = d->align[c->type];
	u32 p[7] = { 0x1c, 1 };
	static const u32 ids[3] = { 0x80000001, 0x80010001, 0x80020002 };

	if (!set) {
		if (mhal_get(c, ids[c->type], p))
			return E_FAILED;
		memcpy(m, p + 2, 20);
		return 0;
	}
	if (m[0]) {
		if (!al[4] || !al[5] || !al[6] || !al[7])
			return E_SUPPORT;
		if (m[1] % al[4] || m[2] % al[5] || m[3] % al[6] || m[4] % al[7])
			return E_PARAM;
		c->crop.on = m[0];
		c->crop.x = m[1];
		c->crop.y = m[2];
		c->crop.w = m[3];
		c->crop.h = m[4];
	} else {
		c->crop.on = 0;
		c->crop.x = c->crop.y = 0;
		c->crop.w = *c->pic_w;
		c->crop.h = *c->pic_h;
	}
	c->reconfig = c->re_crop = true;
	return 0;
}

int param_dispatch(unsigned int nr, struct venc_chn *c, u32 *k)
{
	u32 *m = k + 2;
	u32 t = c->attr.w[A_TYPE];
	int i, r;

	for (i = 0; i < ARRAY_SIZE(plain); i++)
		if (nr == plain[i].set || nr == plain[i].get) {
			mutex_lock(&c->dev->lock);
			r = plain_call(c, i, nr == plain[i].set, (u8 *)m);
			mutex_unlock(&c->dev->lock);
			return r;
		}
	mutex_lock(&c->dev->lock);
	switch (nr) {
	case 0x9:
		r = set_attr(c, (struct u_attr *)m);
		break;
	case 0xa:
		memcpy(m, c->attr.w, sizeof(c->attr));
		r = 0;
		break;
	case 0x16:
		r = set_roi(c, m);
		break;
	case 0x17:
		r = get_roi(c, m[0], m + 1);
		break;
	case 0x18:
	case 0x19:
		r = roi_bg(c, m, nr == 0x18);
		break;
	case 0x1a:
	case 0x1b:
		r = slice_split(c, (u8 *)m, nr == 0x1a, false);
		break;
	case 0x26:
		r = t == H264 ? set_vui(c, (u8 *)m, false) : E_SUPPORT;
		break;
	case 0x27:
		r = get_vui(c, (u8 *)m, false);
		break;
	case 0x28:
	case 0x29:
		r = slice_split(c, (u8 *)m, nr == 0x28, true);
		break;
	case 0x2a:
	case 0x2b:
		r = h265_pred(c, (u8 *)m, nr == 0x2a, true);
		break;
	case 0x2c:
	case 0x2d:
		r = h265_pred(c, (u8 *)m, nr == 0x2c, false);
		break;
	case 0x2e:
	case 0x2f:
		r = h265_trans(c, m, nr == 0x2e);
		break;
	case 0x32:
		r = t == H265 ? set_vui(c, (u8 *)m, true) : E_SUPPORT;
		break;
	case 0x33:
		r = get_vui(c, (u8 *)m, true);
		break;
	case 0x34:
		if (t != JPEG) {
			r = E_SUPPORT;
			break;
		}
		c->jpeg.q = m[0];
		memcpy(c->jpeg.y, m + 1, 64);
		memcpy(c->jpeg.c, m + 0x11, 64);
		c->jpeg.mcu = m[0x21];
		c->re_jpeg = true;
		r = 0;
		break;
	case 0x35:
		r = get_jpeg(c, m);
		break;
	case 0x36:
		if (t - 2 > 2) {
			r = E_SUPPORT;
			break;
		}
		memcpy(c->rc_param, m, sizeof(c->rc_param));
		c->re_rcparam = true;
		r = 0;
		break;
	case 0x37:
		r = get_rc_param(c, m);
		break;
	case 0x38:
		if (t != H264 && t != H265) {
			r = E_SUPPORT;
			break;
		}
		c->ref.base = m[0];
		c->ref.enhance = m[1];
		c->ref.pred = m[2];
		c->reconfig = c->re_ref = true;
		r = 0;
		break;
	case 0x39:
		if (t != H264 && t != H265) {
			r = E_SUPPORT;
			break;
		}
		m[0] = c->ref.base;
		m[1] = c->ref.enhance;
		m[2] = c->ref.pred;
		r = 0;
		break;
	case 0x3a:
		r = crop(c, m, false);
		break;
	case 0x3b:
		r = crop(c, m, true);
		break;
	case 0x3c:
		r = set_frame_lost(c, m);
		break;
	case 0x3d:
		m[0] = c->fl.open;
		m[1] = c->fl.thr;
		m[2] = c->fl.mode;
		m[3] = c->fl.gaps;
		r = 0;
		break;
	case 0x3e:
		r = set_super_frame(c, m);
		break;
	case 0x3f:
		m[0] = c->sf.mode;
		m[1] = c->sf.i;
		m[2] = c->sf.p;
		m[3] = c->sf.b;
		r = 0;
		break;
	case 0x40:
		if (m[0] - 1 > 1) {
			r = E_PARAM;
			break;
		}
		c->rc_priority = m[0];
		r = 0;
		break;
	case 0x41:
		m[0] = c->rc_priority;
		r = 0;
		break;
	case 0x4a:
		r = alloc_maps(c, m);
		break;
	case 0x4b:
		r = free_map(c, m);
		break;
	case 0x4c:
		r = apply_map(c, *(u64 *)m);
		break;
	case 0x4d:
		r = adv_rc(c, (u8 *)m);
		break;
	case 0x4e:
		memset(m, 0, 0x30);
		m[3] = c->last_intra;
		m[4] = c->last_merge;
		m[5] = c->last_skip;
		r = 0;
		break;
	case 0x4f:
		r = free_maps(c);
		break;
	case 0x50: {
		u32 p[10] = { 0x28, 2 };

		memcpy(p + 2, m + 1, 0x20);
		r = mhal_set(c, PAR_SMART_DET, p) ? E_FAILED : 0;
		break;
	}
	default:
		r = -EIO;
	}
	mutex_unlock(&c->dev->lock);
	return r;
}
