// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_venc: the channels — create, start, stop, destroy, reset — and the stream calls the user reads the encoded
 * frames with: the ring pool's handle, its records, the poll (spec §5.2–§5.5, §7.7, §13).
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include "venc.h"

void lat_add(struct lat *s, u64 v)
{
	s->count++;
	s->last = v;
	if (v < s->min)
		s->min = v;
	if (v > s->max)
		s->max = v;
	s->sum += v;
	s->avg = div64_u64(s->sum, s->count);
}

/* the checks every channel call makes, in the vendor's order (spec §5.1) */
int chn_lookup(u32 dev, u32 chn, struct venc_chn **c)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (chn >= CHNS)
		return E_CHNID;
	*c = devs[dev].chns[chn];
	if (!*c || !(*c)->created)
		return E_UNEXIST;
	return 0;
}

/* ---- resolution (spec §5.2) ---- */

int get_res(struct u_attr *a, u32 *w, u32 *h)
{
	switch (a->w[A_TYPE]) {
	case H264:
	case H265:
		*w = a->w[6];
		*h = a->w[7];
		return 0;
	case JPEG:
		*w = a->w[5];
		*h = a->w[6];
		return 0;
	}
	return E_SUPPORT;
}

int validate_res(struct u_attr *a, struct venc_dev *d)
{
	u32 w, h, mw = a->w[A_MAXW], mh = a->w[A_MAXH], t = a->w[A_TYPE] - 2;

	if (get_res(a, &w, &h) || t > 2)
		return E_PARAM;
	if (w > mw) {
		pr_err("microcam_venc: asked size %ux%u is past the channel's largest %ux%u\n", w, h, mw, mh);
		return E_PARAM;
	}
	if (mw * mh > d->max_w * d->max_h) {
		pr_err("microcam_venc: channel's largest size %ux%u is past the device's %ux%u\n", mw, mh,
		       d->max_w, d->max_h);
		return E_PARAM;
	}
	if ((w & (d->align[t][2] - 1)) || (h & (d->align[t][3] - 1))) {
		pr_err("microcam_venc: size %ux%u is not a multiple of %ux%u\n", w, h, d->align[t][2],
		       d->align[t][3]);
		return E_PARAM;
	}
	if (w < d->spec[t][2] || h < d->spec[t][3] || w > d->spec[t][4] || w * h > d->spec[t][5]) {
		pr_err("microcam_venc: size %ux%u refused\n", w, h);
		return E_PARAM;
	}
	return 0;
}

/* RESOLUTION with the input's format code: NV12 0, NV21 1, YUYV 2 (JPEG only) */
static int send_res(struct venc_chn *c, u32 w, u32 h)
{
	u32 p[5] = { 0x14, 1, w, h, 0 };

	if (c->attr.w[A_TYPE] == JPEG && c->fmt == FMT_YUYV)
		p[4] = 2;
	else if (c->attr.w[A_TYPE] == JPEG && c->fmt == FMT_NV21)
		p[4] = 1;
	else if (c->fmt != FMT_NV12)
		pr_warn("microcam_venc: dev %u chn %u: pixel format not encodable, NV12 taken\n", c->dev->id, c->id);
	return mhal_set(c, ID_RES(c->type) + (c->type == ENG_JPE), p);
}

/* H.264's profile: 66 Baseline, 77 Main, 100 High (spec §6.1) */
static int send_profile(struct venc_chn *c)
{
	struct vword w = { { 0xc, 1 }, 0 };

	if (c->attr.w[A_TYPE] != H264)
		return 0;
	switch (c->attr.w[4]) {
	case 0: w.v = 66; break;
	case 1: w.v = 77; break;
	case 2: w.v = 100; break;
	default:
		pr_warn("microcam_venc: dev %u chn %u: no such profile %u\n", c->dev->id, c->id, c->attr.w[4]);
		return 0;
	}
	return mhal_set(c, 0x8000000a, &w);
}

int config_veattr(struct venc_chn *c)
{
	u32 w, h;

	if (c->attr.w[A_TYPE] - 2 > 2)
		return E_SUPPORT;
	if (get_res(&c->attr, &w, &h))
		return E_PARAM;
	if (send_res(c, w, h))
		return E_PARAM;
	if (send_profile(c))
		return E_PARAM;
	if (send_restart(c))
		return E_PARAM;
	return 0;
}

static int send_pic_res(struct venc_chn *c)
{
	u32 w, h;

	get_res(&c->attr, &w, &h);
	return send_res(c, w, h);
}

/* the resolution, the RC, the profile, the restart interval (spec §6.1) */
int config_instance(struct venc_chn *c)
{
	u32 w, h;
	int r;

	if (get_res(&c->attr, &w, &h))
		return E_PARAM;
	if (c->attr.w[A_TYPE] - 2 > 2)
		return E_SUPPORT;
	r = config_instance_rc(c, send_pic_res);
	if (r)
		return r;
	if (send_profile(c) || send_restart(c))
		return E_PARAM;
	return 0;
}

/* RESOLUTION with the channel's max size (spec §7.3) */
int set_max_res(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;
	u32 p[5] = { 0x14, 1, c->attr.w[A_MAXW], c->attr.w[A_MAXH], 0 };

	if (c->attr.w[A_TYPE] - 2 > 2)
		return E_SUPPORT;
	if (p[2] > d->max_w || p[2] * p[3] > d->max_w * d->max_h) {
		pr_err("microcam_venc: chn %u: largest size %u x %u is past the device's %u x %u\n", c->id, p[2], p[3],
		       d->max_w, d->max_h);
		return E_PARAM;
	}
	return mhal_set(c, ID_RES(c->type) + (c->type == ENG_JPE), p) ? E_PARAM : 0;
}

/* ---- private buffers: what QueryBufSize asks for (spec §5.3) ---- */

#define SQ(o) (*(u32 *)(c->stream_on + (o)))

void free_chn_memory(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;

	if (c->al_mem.va) {
		mi_sys_VFlushInvCache(c->al_mem.va, c->al_mem.size);
		mi_sys_UnVmap(c->al_mem.va);
		c->al_mem.va = NULL;
	}
	if (c->al_mem.pa) {
		mi_sys_PrivateDevChnHeapFree(d->sys, c->id, c->al_mem.pa);
		c->al_mem.pa = 0;
	}
	if (c->ref_mem.pa) {
		mi_sys_PrivateDevChnHeapFree(d->sys, c->id, c->ref_mem.pa);
		c->ref_mem.pa = 0;
	}
}

int alloc_buf(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;
	char name[0x20];

	memset(c->stream_on + 8, 0, sizeof(c->stream_on) - 8);
	SQ(0) = sizeof(c->stream_on);
	SQ(4) = 1;
	if (mhal[c->type]->query_buf(c->inst, c->stream_on))
		return E_SYS_NOTREADY;
	c->al_mem.size = SQ(0x18);
	c->ref_mem.size = SQ(0x28);
	if (c->al_mem.size && !c->al_mem.pa) {
		snprintf(name, sizeof(name), "venc-algo-mem%d", c->id);
		if (mi_sys_PrivateDevChnHeapAlloc(d->sys, c->id, NULL, name, c->al_mem.size, &c->al_mem.pa, 0))
			return E_SYS_NOTREADY;
		c->al_mem.va = mi_sys_Vmap(c->al_mem.pa, c->al_mem.size, 1);
		if (!c->al_mem.va) {
			mi_sys_PrivateDevChnHeapFree(d->sys, c->id, c->al_mem.pa);
			c->al_mem.pa = 0;
			return E_SYS_NOTREADY;
		}
	}
	if (c->ref_mem.size) {
		/* mhal asks the H.26x engines for no reference buffers of ours (mhal-vcodec.md §7.1); JPE neither */
		pr_err("microcam_venc: dev %u chn %u: no memory for %u reference pictures\n", d->id, c->id, c->ref_mem.size);
		return E_SYS_NOTREADY;
	}
	*(u64 *)(c->stream_on + 0x10) = c->al_mem.pa;
	*(void **)(c->stream_on + 8) = c->al_mem.va;
	return 0;
}

/* ---- the bitstream ring (spec §7.7) ---- */

static int create_ring(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;
	char heap[0x20] = "", owner[0x20];
	u32 conf[8] = { 0 };
	int r;

	r = mi_sys_GetChnMMAConf(MOD_VENC, d->id, c->id, heap, sizeof(heap));
	if (r) {
		pr_err("microcam_venc: dev %u chn %u: the channel's heap not known (%x)\n", d->id, c->id, r);
		return r;
	}
	if (c->pool)
		return 0;
	if (!c->ring_size) {
		u32 px = c->attr.w[A_MAXW] * c->attr.w[A_MAXH];

		c->ring_size = px / 2 <= 0x25800 ? px & ~1 : px / 2;
	}
	if (max_ring_pool_size > 0)
		c->ring_size = max_ring_pool_size;
	if (!c->ring_size)
		return E_PARAM;
	BUG_ON(!c->max_streams);
	c->min_rec = min(c->ring_size / c->max_streams, c->ring_size / 9);
	conf[0] = c->ring_size;
	conf[1] = c->min_rec;
	conf[2] = 0x20;
	conf[6] = c->n_tasks;
	conf[7] = c->by_frame;
	snprintf(owner, sizeof(owner), "venc-ring-mem%d", c->id);
	r = mi_sys_RingPool_Create(d->sys, c->id, heap[0] ? heap : NULL, owner, conf, &c->pool);
	c->ring_size = conf[0];
	c->min_rec_now = c->min_rec;
	if (r) {
		pr_err("microcam_venc: dev %u chn %u: output ring not made (%x)\n", d->id, c->id, r);
		c->pool = NULL;
		return r;
	}
	return 0;
}

static void free_ring(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;

	if (c->pool) {
		BUG_ON(mi_sys_RingPool_Destroy(d->sys, c->id, c->pool));
		c->pool = NULL;
	}
}

/* every record of `pool` taken and let go */
static void drain(struct venc_chn *c, void *pool)
{
	struct rec r;

	while (!mi_sys_RingPool_GetHeadRecordTimeout(pool, c->id, &r, 1, 0))
		mi_sys_RingPool_ReleaseHeadRecord(pool, c->id, 0);
}

/* ---- the input port's buffer geometry (spec §11) ---- */

void set_ext_conf(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;
	struct ext_conf e = { 1, 1, 1, 0 };

	if (c->bind == BIND_FRAME) {
		if (c->type == ENG_JPE) {
			e.stride_align = d->align[2][10] * 2;
			e.luma_align = d->align[2][11];
		} else {
			e.stride_align = d->align[c->type][10];
			e.luma_align = d->align[c->type][11];
		}
	}
	e.flag = d->caps[c->type][9];
	if (d->id < 2 && (*c->pic_h & 7))
		e.flag = 1;
	if (mi_sys_SetInputPortBufExtConf(d->sys, c->id, 0, 0, &e))
		pr_err("microcam_venc: dev %u chn %u: input buffer layout refused by mi_sys\n", d->id, c->id);
}

/* ---- create, destroy (spec §5.2, §5.3) ---- */

int chn_create(u32 dev, u32 id, struct u_attr *a)
{
	struct venc_dev *d;
	struct venc_chn *c;
	u32 type = a->w[A_TYPE], mbs, w, h, i, n;
	void *poll = NULL;
	int r, s;

	if (type - 2 > 2)
		return E_PARAM;
	if (dev >= DEVS)
		return E_DEVID;
	if (id >= CHNS)
		return E_CHNID;
	d = &devs[dev];
	if (!d->inited) {
		r = dev_init(dev, dev < 2 ? max_h26x_width : max_jpe_width, dev < 2 ? max_h26x_height : max_jpe_height);
		if (r)
			return r;
	}
	c = d->chns[id];
	if (!c) {
		c = kzalloc(sizeof(*c), GFP_KERNEL);
		if (!c)
			return E_EXIST;
		spin_lock_irq(&irq);
		d->chns[id] = c;
		spin_unlock_irq(&irq);
	} else {
		if (c->created)
			return E_EXIST;
		poll = c->poll;
		memset(c, 0, sizeof(*c));
	}
	init_waitqueue_head(&c->map_q);
	INIT_LIST_HEAD(&c->flight);
	INIT_LIST_HEAD(&c->out_pieces);
	c->poll = poll;
	c->id = id;
	c->dev = d;
	verify_fps(a);
	type = a->w[A_TYPE];
	/* the MB rate of the max picture; a mode of the other codec's is only logged here (spec §5.2) */
	mbs = ((a->w[A_MAXW] + 15) >> 4) * ((a->w[A_MAXH] + 15) >> 4);
	if (type != JPEG) {
		u32 m = a->w[A_RC];
		bool cbr_like = type == H264 ? m == RC_H264CBR || m == RC_H264VBR || m == RC_H264ABR || m == RC_H264AVBR :
					       m == RC_H265CBR || m == RC_H265VBR || m == RC_H265AVBR;
		bool fixqp = type == H264 ? m == RC_H264FIXQP : m == RC_H265FIXQP;

		if (cbr_like)
			c->mb_rate = mbs * a->w[13] / a->w[14];
		else if (fixqp)
			c->mb_rate = mbs * a->w[12] / a->w[13];
		else
			pr_err("microcam_venc: dev %u chn %u: codec %u cannot take rate control %u\n", dev, id, type, m);
	}
	r = validate_res(a, d);
	if (r) {
		pr_err("microcam_venc: an H.264 / H.265 picture's width and height go by 32\n");
		return r;
	}
	for (s = 0; s < SLOTS && d->slot[s]; s++)
		;
	if (s == SLOTS) {
		pr_err("microcam_venc: dev %u: no channel left\n", dev);
		return E_UNEXIST;
	}
	d->slot[s] = c;
	c->type = type - 2;
	if (mhal[c->type]->create_inst(d->hdev[c->type], &c->inst)) {
		pr_err("microcam_venc: dev %u chn %u: no encoder instance\n", dev, id);
		goto fail;
	}
	memcpy(&c->attr, a, sizeof(c->attr));
	c->fmt = FMT_NV12;
	c->ring_size = a->w[A_BUFSIZE];
	if (type == JPEG) {
		c->by_frame = a->w[4];
		c->pic_w = &c->attr.w[5];
		c->pic_h = &c->attr.w[6];
	} else {
		c->by_frame = a->w[5];
		c->pic_w = &c->attr.w[6];
		c->pic_h = &c->attr.w[7];
	}
	c->max_w = &c->attr.w[A_MAXW];
	c->max_h = &c->attr.w[A_MAXH];
	if (config_veattr(c)) {
		pr_err("microcam_venc: dev %u chn %u: settings refused by the encoder\n", dev, id);
		goto fail;
	}
	if (!c->by_frame && type != JPEG) {
		u32 p[5] = { 0x14, 2, 1, 0, 1 };

		get_res(a, &w, &h);
		p[3] = type == H264 ? (h + 15) >> 5 : (h + 31) >> 6;
		if (mhal_set(c, type == H264 ? 0x80000009 : 0x80010008, p))
			pr_err("microcam_venc: dev %u chn %u: a setting refused by the encoder\n", dev, id);
	}
	d->mb_rate += c->mb_rate;
	c->attr_updates = 1;
	c->unconfigured = true;
	c->max_streams = 3;
	atomic_set(&c->held, 0);
	c->w1.at = c->w10.at = ktime_get();
	n = dev == 0 ? max_h26x_task : max_jpe_task;
	if (n - 1 > 3)
		n = 1;
	c->n_tasks = min_t(u32, n, d->caps[c->type][0x14]);
	if (tasks_init(c))
		goto fail;
	atomic_set(&c->in_flight, 0);
	memset(&c->getstream, 0, sizeof(c->getstream));
	c->getstream.min = U64_MAX;
	for (i = 0; i < 2; i++)
		atomic_set(&c->map[i].busy, 0);
	c->created = true;
	return 0;
fail:
	if (c->inst)
		mhal[c->type]->destroy_inst(c->inst);
	c->inst = NULL;
	d->slot[s] = NULL;
	return E_SYS_NOTREADY;
}

int chn_destroy(u32 dev, u32 id)
{
	struct venc_chn *c;
	struct venc_dev *d;
	int i, r = 0, tries;

	for (tries = 101; tries; tries--) {
		r = chn_stop(dev, id);
		if (r != E_BUSY)
			break;
		msleep(10);
	}
	if (r) {
		pr_err("microcam_venc: dev %u chn %u: encoder did not stop (%x)\n", dev, id, r);
		return r;
	}
	d = &devs[dev];
	c = d->chns[id];
	mutex_lock(&d->lock);
	d->mb_rate -= c->mb_rate;
	for (i = 0; i < SLOTS; i++)
		if (d->slot[i] == c)
			break;
	if (i == SLOTS)
		pr_err("microcam_venc: dev %u chn %u: no such channel to remove\n", dev, id);
	else
		d->slot[i] = NULL;
	if (mhal[c->type]->destroy_inst(c->inst)) {
		pr_err("microcam_venc: dev %u chn %u: encoder instance not removed\n", dev, id);
		mutex_unlock(&d->lock);
		return E_NOT_STOPPED;
	}
	spin_lock_irq(&irq);
	c->inst = NULL;
	spin_unlock_irq(&irq);
	kfree(c->user_data);
	c->user_data = NULL;
	c->user_len = 0;
	c->re_vui = false;
	kfree(c->tamper);
	c->tamper = NULL;
	free_cust_map(c);
	tasks_free(c);
	free_chn_memory(c);
	free_ring(c);
	c->created = false;
	mutex_unlock(&d->lock);
	if (c->poll) {
		/* the channel's reference goes with it; a poll fd still holding the object finds it ownerless */
		*(struct venc_chn **)c->poll = NULL;
		MI_COMMON_PollRelease(&c->poll);
		c->poll = NULL;
	}
	return 0;
}

/* ---- start, stop (spec §5.3) ---- */

/*
 * A channel fed through a ring is bound and started only with its source mode set (1-3) and a ring that mode can use:
 * the one-frame mode (1) a ring the picture's height, the half-frame mode (2) half of it; mode 3 has no ring height it
 * can use. Differs at the start: the vendor's answers 0 there with the channel not started (spec §5.3).
 */
int ring_check(struct venc_chn *c, const char *step)
{
	u32 m = c->input_mode;

	if (m < 1 || m > 3) {
		pr_err("microcam_venc: dev %u chn %u: input source not set, the %s needs it\n", c->dev->id, c->id, step);
		return E_NOT_CONFIG;
	}
	if (m == 3 || !c->ring_h || *c->pic_h / c->ring_h != m) {
		pr_err("microcam_venc: dev %u chn %u: input ring of %u rows does not fit\n", c->dev->id, c->id, c->ring_h);
		return E_PARAM;
	}
	return 0;
}

/* the reset of the codec: StartRecvPicEx and StopRecvPic wait up to 1000 jiffies for its end, the lock let go */
static void wait_reset(struct venc_dev *d)
{
	if (!d->reset_pending)
		return;
	mutex_unlock(&d->lock);
	wait_event_timeout(d->reset_q, !READ_ONCE(d->reset_pending), 1000);
	mutex_lock(&d->lock);
	if (d->reset_pending)
		pr_err("microcam_venc: dev %u: no event came in time\n", d->id);
}

int stream_on(struct venc_chn *c)
{
	int i, r;

	r = mhal_set(c, PAR_STREAM_ON, c->stream_on);
	if (r)
		return r;
	c->gop_pos = 0;
	c->streaming = true;
	for (i = 0; i < ROIS; i++) {
		r = send_roi(c, i);
		if (r)
			return r;
	}
	return 0;
}

int chn_start(u32 dev, u32 id)
{
	struct venc_chn *c;
	struct venc_dev *d;
	struct { struct vhead h; void *fn; } flush = { { 0xc, 1 }, mi_sys_VFlushInvCache };
	bool first = false;
	int r;

	r = chn_lookup(dev, id, &c);
	if (r)
		return r;
	if (c->started) {
		pr_warn("microcam_venc: dev %u chn %u: started before\n", dev, id);
		return 0;
	}
	d = c->dev;
	mutex_lock(&d->lock);
	wait_reset(d);
	if (c->bound && c->bind == BIND_RING) {
		r = ring_check(c, "start");
		if (r)
			goto out;
	}
	if (c->unconfigured) {
		struct vword w = { { 0xc, 1 }, (u8)use_ring_ref };

		r = set_max_res(c);
		if (r)
			goto out;
		mhal_set(c, PAR_RING_REF, &w);
		r = alloc_buf(c);
		if (r)
			goto out;
		first = true;
		r = create_ring(c);
		if (r)
			goto fail;
		r = config_instance(c);
		if (r)
			goto fail;
		if (h264_height_16x && c->attr.w[A_TYPE] == H264) {
			u32 p[4] = { 0x10, 1, 0, 1 };

			mhal_set(c, PAR_HEIGHT16, p);
		}
		c->unconfigured = false;
	}
	r = mhal_set(c, PAR_FLUSH_FN, &flush);
	if (r)
		goto fail;
	if (c->input_mode - 1 < 3) {
		u32 p[4] = { 0x10, 1, 2, c->input_mode == 3 ? 3 : c->input_mode - 1 };

		mhal_set(c, PAR_INPUT_SRC, p);
	}
	r = stream_on(c);
	if (r) {
		pr_err("microcam_venc: dev %u chn %u: encoder did not start (%x)\n", dev, id, r);
		goto fail;
	}
	if (mi_sys_EnableInputPort(d->sys, id, 0, 0) || mi_sys_EnableChannel(d->sys, id))
		pr_warn("microcam_venc: dev %u chn %u: ports not enabled\n", dev, id);
	if (!c->bound && !c->input_mode) {
		/* frames handed in by hand: the input port takes FRAME_BASE geometry */
		c->bound = true;
		c->bind = BIND_FRAME;
		set_ext_conf(c);
	}
	c->started = true;
	mutex_unlock(&d->lock);
	return 0;
fail:
	if (c->streaming) {
		struct vword w = { { 0xc, 1 }, 0 };

		if (!mhal_set(c, PAR_STREAM_OFF, &w))
			c->streaming = false;
	}
	if (first && !c->streaming) {
		/* differs: the vendor's leaves the channel marked set up with its memory gone; the next start sets it up again */
		free_ring(c);
		free_chn_memory(c);
		c->unconfigured = true;
	}
out:
	mutex_unlock(&d->lock);
	return r;
}

int chn_stop(u32 dev, u32 id)
{
	struct venc_chn *c;
	struct venc_dev *d;
	struct vword w = { { 0xc, 1 }, 0 };
	u8 info[0x100];
	int r, waited = 0;

	r = chn_lookup(dev, id, &c);
	if (r)
		return r;
	if (!c->started)
		return 0;
	d = c->dev;
	if (mi_sys_DisableChannel(d->sys, id))
		pr_warn("microcam_venc: dev %u chn %u: channel not disabled\n", dev, id);
	if (mi_sys_DisableInputPort(d->sys, id, 0, 0))
		pr_warn("microcam_venc: dev %u chn %u: input port not disabled\n", dev, id);
	for (;;) {
		memset(info, 0, sizeof(info));
		if (mi_sys_GetChnBufInfo(d->sys, id, 0, info))
			return E_SYS_NOTREADY;
		if (!*(u16 *)(info + 8) && !*(u16 *)(info + 0x28) && !atomic_read(&c->in_flight))
			break;
		if (!exiting)
			return E_BUSY;
		waited += 100;
		msleep(100);
		if (waited >= 1000)
			break;
	}
	mutex_lock(&d->lock);
	wait_reset(d);
	r = mhal_set(c, PAR_STREAM_OFF, &w);
	if (!r) {
		c->streaming = false;
		d->ring_chns &= ~(1u << id);
		c->started = false;
	} else
		pr_err("microcam_venc: dev %u chn %u: encoder did not stop (%x)\n", dev, id, r);
	mutex_unlock(&d->lock);
	return r;
}

/* ---- the stream calls (spec §5.4, §13.3, §13.4) ---- */

static int query(struct venc_chn *c, u32 *o)
{
	struct venc_dev *d = c->dev;
	u8 info[0x100];
	int r;

	mutex_lock(&d->lock);
	if (!c->pool) {
		r = E_SYS_NOTREADY;
		goto out;
	}
	memset(info, 0, sizeof(info));
	r = mi_sys_GetChnBufInfo(d->sys, c->id, 0, info);
	if (r) {
		r = E_SYS_NOTREADY;
		goto out;
	}
	mi_sys_Ringpool_GetRecordUnreadNum(c->pool, c->id, 0, &c->unread);
	o[2] = c->unread;
	o[0] = *(u16 *)(info + 8) + *(u16 *)(info + 0x28);
	mi_sys_Ringpool_GetHeadRecordTotalNum(c->pool, c->id, 0, &o[4]);
	o[5] = 0;
	o[6] = 0;
	o[1] = c->total_bytes;
	o[3] = c->fps_num ? c->fps_den * o[2] * 1000 / c->fps_num : 0;
	o[7] = (s32)(c->fps1[1] * 0x10001) / 100 + c->fps1[0] * 0x10001;
	o[8] = 0x10001;
	o[9] = c->kbps1;
	c->n_query++;
out:
	mutex_unlock(&d->lock);
	return r;
}

/* GetStream: bookkeeping only, the data comes through the ring calls */
static int get_stream(struct venc_chn *c, u8 *stream)
{
	struct venc_dev *d = c->dev;
	int r = 0;

	mutex_lock(&d->lock);
	switch (c->attr.w[A_TYPE]) {
	case H264:
		*(u32 *)(stream + 0x40) = c->attr_updates;
		break;
	case H265:
		*(u32 *)(stream + 0x38) = c->attr_updates;
		break;
	case JPEG:
		*(u32 *)(stream + 0x14) = c->attr_updates;
		break;
	default:
		r = E_NOT_CONFIG;
		goto out;
	}
	atomic_inc(&c->held);
	c->n_get++;
out:
	mutex_unlock(&d->lock);
	return r;
}

static int release_stream(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;
	int r = 0;

	mutex_lock(&d->lock);
	if (!atomic_read(&c->held)) {
		r = E_NOBUF;
		goto out;
	}
	atomic_dec(&c->held);
	mi_sys_Ringpool_GetRecordTotalNum(c->pool, c->id, 0, &c->closed);
	c->n_release++;
out:
	mutex_unlock(&d->lock);
	return r;
}

/* the poll object's state: readable while the ring holds unread records */
static u32 poll_state(void **obj)
{
	struct venc_chn *c = obj ? *obj : NULL;
	void *pool;
	u32 n = 0;

	if (!c || !c->poll)
		return 0;
	pool = c->pool;
	if (!pool)
		return 0;
	mi_sys_Ringpool_GetRecordUnreadNum(pool, c->id, 0, &c->unread);
	n = c->unread;
	if (!n) {
		c->n_poll_fail++;
		return 0;
	}
	c->n_poll_ready++;
	return 1;
}

static void poll_release(void **obj)
{
	struct venc_chn *c = obj ? *obj : NULL;

	BUG_ON(!obj);
	if (c && c->poll)
		c->poll = NULL;
}

/* wakes the poll client: called with the ring's unread count known */
void update_poll(struct venc_chn *c)
{
	if (c->poll)
		MI_COMMON_WakeUpClient(c->poll);
}

/* differs: the poll object's id on every call, each with a reference of its own, which the poll fd's release (mi_sys's
 * PutPollData) gives back; the channel holds one more until its destroy, so one fd's release does not take the object
 * from another. The vendor's gives the id on the first call only, its one reference to the first fd and the channel
 * both (spec §5.5). */
static int get_poll(struct venc_chn *c, u32 *out)
{
	int r = 0;

	mutex_lock(&c->dev->lock);
	if (!c->poll) {
		if (MI_COMMON_CreatePoll(&c->poll, poll_state, poll_release)) {
			r = E_NOMEM;
			goto out;
		}
		*(struct venc_chn **)c->poll = c;
	}
	MI_COMMON_CreatePoll(&c->poll, poll_state, poll_release);
	*out = (u32)c->poll;
out:
	mutex_unlock(&c->dev->lock);
	return r;
}

static int reset_chn(struct venc_chn *c)
{
	struct venc_dev *d = c->dev;
	int r = 0;

	mutex_lock(&d->lock);
	if (c->started) {
		r = E_FAILED;
		goto out;
	}
	if (c->pool)
		drain(c, c->pool);
out:
	mutex_unlock(&d->lock);
	return r;
}

/* the GetHeadRecords waiting for a record, `api` let go: one bit a (device, channel) */
static DECLARE_BITMAP(reading, DEVS * CHNS);
static DECLARE_WAIT_QUEUE_HEAD(reading_q);

static bool is_reading(int dev, int chn)
{
	if (dev < 0)
		return !bitmap_empty(reading, DEVS * CHNS);
	if (chn < 0)
		return find_next_bit(reading, (dev + 1) * CHNS, dev * CHNS) < (dev + 1) * CHNS;
	return test_bit(dev * CHNS + chn, reading);
}

/* differs: a call on channel (dev, chn) — chn −1: on the device, dev −1: on every device — waits, `api` let go, while a
 * GetHeadRecord waits for a record of that channel's ring (of any of them). The vendor's holds its module mutex across
 * that wait, so every call waits; here the other channels' calls go on, and the waiting channel and its ring stay as they
 * are until the wait ends. */
void wait_reading(int dev, int chn)
{
	while (is_reading(dev, chn)) {
		mutex_unlock(&api);
		wait_event(reading_q, !is_reading(dev, chn));
		mutex_lock(&api);
	}
}

/* differs: the live channel, of any device, whose ring the caller names, once no GetHeadRecord waits on it; NULL for
 * any other word. The vendor's hands the word to mi_sys as the ring, whose check of it stops the kernel (spec §5.4). */
static struct venc_chn *ring_user(u32 ring)
{
	struct venc_chn *c;
	int d, i;

again:
	for (d = 0; ring && d < DEVS; d++)
		for (i = 0; i < CHNS; i++) {
			c = devs[d].chns[i];
			if (!c || !c->created || (u32)c->pool != ring)
				continue;
			if (!is_reading(d, i))
				return c;
			wait_reading(d, i);
			goto again;
		}
	return NULL;
}

/* GetHeadRecord: a record of the ring, waiting up to the caller's time (spec §5.4), `api` let go (wait_reading) */
static int head_record(struct venc_chn *c, u32 *k)
{
	u32 bit = c->dev->id * CHNS + c->id;
	struct venc_chn *s;
	struct rec r;
	int ret;

	memset(&r, 0, sizeof(r));
	set_bit(bit, reading);
	mutex_unlock(&api);
	ret = mi_sys_RingPool_GetHeadRecordTimeout(c->pool, k[0xf], &r, 1, (s32)k[0xd]);
	mutex_lock(&api);
	clear_bit(bit, reading);
	wake_up_all(&reading_q);
	*(u64 *)(k + 2) = r.flags;
	*(u64 *)(k + 4) = r.pts;
	*(u64 *)(k + 6) = r.seq;
	*(u64 *)(k + 8) = *(u64 *)&r.eos;
	*(u64 *)(k + 10) = r.pa;
	k[0xc] = r.len;
	*(u8 *)(k + 0x10) = r.qp;
	k[0x11] = r.poc;
	k[0x12] = r.gradient;
	if (ret)
		return ret;
	/* the latency from the input's time stamp to its record's read */
	if (k[0xe] < DEVS && r.chn < CHNS && !chn_lookup(k[0xe], r.chn, &s)) {
		s64 lag = div_s64(ktime_get_ns() - *(u64 *)r.in, 1000) - (s32)r.in[2];

		lat_add(&s->getstream, lag);
	}
	return 0;
}

static int set_input_source(struct venc_chn *c, u32 mode)
{
	struct venc_dev *d = c->dev;
	u32 bit = 1u << c->id;
	int r = 0;

	mutex_lock(&d->lock);
	if (c->started) {
		r = E_NOT_CONFIG;
		goto out;
	}
	if (mode >= 4) {
		r = E_SUPPORT;
		goto out;
	}
	if (mode == 1 || mode == 2) {
		/* a ring input: one channel a device, a frame-mode channel (spec §5.5) */
		if ((d->ring_chns && d->ring_chns != bit) || !c->by_frame) {
			r = E_SUPPORT;
			goto out;
		}
		d->ring_chns |= bit;
	}
	c->input_mode = mode;
out:
	mutex_unlock(&d->lock);
	return r;
}

int chn_dispatch(unsigned int nr, u32 *k, u32 len)
{
	struct venc_chn *c;
	int r;

	switch (nr) {
	case 0x43:
	case 0x45:
	case 0x48:
		c = ring_user(k[0]);
		if (!c)
			return E_PARAM;
		if (nr == 0x45)
			return head_record(c, k);
		if (nr == 0x48) {
			mi_sys_RingPool_ReleaseHeadRecord(c->pool, k[2], 0);
			return 0;
		}
		{
			struct rec t;

			if (mi_sys_RingPool_GetRingPoolTotalSpace(c->pool, &t))
				return 0;
			*(u64 *)(k + 2) = t.pa;
			k[4] = t.len;
			return 0;
		}
	}
	if (k[0] < DEVS && k[1] < CHNS)
		wait_reading(k[0], k[1]);
	switch (nr) {
	case 2:
		return chn_create(k[0], k[1], (struct u_attr *)(k + 2));
	case 3:
		return chn_destroy(k[0], k[1]);
	case 5:
	case 6:
		return chn_start(k[0], k[1]);
	case 7:
		return chn_stop(k[0], k[1]);
	}
	r = chn_lookup(k[0], k[1], &c);
	if (r)
		return r;
	switch (nr) {
	case 4:
		return reset_chn(c);
	case 8:
		return query(c, k + 2);
	case 0xb:
		return get_stream(c, (u8 *)(k + 2));
	case 0xc:
		return release_stream(c);
	case 0xd: {
		u32 n = k[3];

		if (n > USER_DATA_MAX)
			return E_PARAM;
		if (c->attr.w[A_TYPE] != H264 && c->attr.w[A_TYPE] != H265)
			return E_SUPPORT;
		mutex_lock(&c->dev->lock);
		if (!c->user_data)
			c->user_data = kmalloc(USER_DATA_MAX, GFP_KERNEL);
		r = !c->user_data ? E_NOBUF : copy_from_user(c->user_data, (void __user *)k[2], n) ? E_BADADDR : 0;
		if (!r)
			c->user_len = n;
		mutex_unlock(&c->dev->lock);
		return r;
	}
	case 0xe:
		c->max_streams = k[2];
		return 0;
	case 0xf:
		k[2] = c->max_streams;
		return 0;
	case 0x10:
		if (!c->started)
			return E_NOT_STARTED;
		if (c->attr.w[A_TYPE] != H264 && c->attr.w[A_TYPE] != H265)
			return E_SUPPORT;
		mutex_lock(&c->dev->lock);
		c->drop_out = k[2];
		c->force_idr = true;
		if (k[2] && c->pool)
			drain(c, c->pool);
		mutex_unlock(&c->dev->lock);
		return 0;
	case 0x11:
		c->idr_pending = true;
		c->idr_enable = k[2];
		return 0;
	case 0x12:
	case 0x13:
		return E_SUPPORT;
	case 0x14:
		return get_poll(c, k + 2);
	case 0x42:
		k[2] = (u32)c->pool;
		return k[2] ? 0 : E_NULL;
	case 0x49:
		return set_input_source(c, k[2]);
	}
	return param_dispatch(nr, c, k);
}
