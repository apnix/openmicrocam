// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "core" of the codec group: the device-level exports of both sides — CreateDevice, DestroyDevice,
 * SetDevConfig, GetDevConfig of MHAL_MFE_ / MHAL_MHE_ (through MHAL_VENC_Wrapper_) and of MHAL_VDEC_ — and the log
 * table shared with JPE. Spec: mhal-vcodec.md §7.1, §7.9, §8.1, §8.3, §9.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include "core_priv.h"

/* an MHAL parameter: its size and version head the payload */
struct mh_head { u32 size, ver; };
#define WORD(p, i)	(((u32 *)(p))[2 + (i)])

/* a parameter that must be there with this head: MH_OK, else the code the call answers */
static int param_check(const void *p, u32 size, u32 ver)
{
	const struct mh_head *h = p;

	if (!h)
		return MH_NULL;
	return h->size == size && h->ver == ver ? MH_OK : MH_BAD_ARG;
}

static struct codec_side_dev *side_of(void *dev, enum codec_side s)
{
	return dev == &cc.side[s] ? dev : NULL;
}

/* ---- creation --------------------------------------------------------------------------------------------- */
/* the first user brings the device up; its callbacks must have come before */
static int create(enum codec_side s, void **out)
{
	struct codec_side_dev *d = &cc.side[s];
	int ret;

	if (!out || !d->mma_set)
		return MH_NULL;
	codec_lock();
	ret = codec_dev_get(s);
	codec_unlock();
	if (ret)
		return ret == -EIO ? MH_UNSUPP : MH_NOMEM;	/* the firmware, else the decoder's VLC buffers */
	*out = d;
	return MH_OK;
}

/* the last user takes the callbacks with it: a new device needs them handed in again */
static int destroy(enum codec_side s, void *dev)
{
	struct codec_side_dev *d = side_of(dev, s);

	if (!d)
		return MH_NULL;
	codec_lock();
	codec_dev_put(s);
	if (!d->users)
		d->mma_set = false;
	codec_unlock();
	return MH_OK;
}

static int MHAL_VENC_Wrapper_CreateDevice(u32 id, void **dev)
{
	return create(CODEC_ENC, dev);
}

static int MHAL_VENC_Wrapper_DestroyDevice(void *dev)
{
	return destroy(CODEC_ENC, dev);
}

int MHAL_VDEC_CreateDevice(u32 id, void **dev)
{
	return create(CODEC_DEC, dev);
}
EXPORT_SYMBOL(MHAL_VDEC_CreateDevice);

int MHAL_VDEC_DestroyDevice(void *dev)
{
	return destroy(CODEC_DEC, dev);
}
EXPORT_SYMBOL(MHAL_VDEC_DestroyDevice);

/* ---- configuration ------------------------------------------------------------------------------------------- */
/* the seven MMA callbacks; without any of the first five (alloc, free, map, unmap, flush) none is taken */
static int take_mma(struct codec_side_dev *d, const u32 *fn)
{
	if (!fn[0] || !fn[1] || !fn[2] || !fn[3] || !fn[4])
		return MH_NULL;
	memcpy(&d->cons.mma, fn, sizeof(d->cons.mma));
	d->mma_set = true;
	return MH_OK;
}

/* the out word of a reset step: 1 done, 2 retry, 0 failed */
static const u32 reset_out[] = { 1, 2, 0 };

static int pre_reset(enum codec_side s, void *p)
{
	int r = param_check(p, 0xc, 1);

	if (r)
		return r;
	codec_lock();
	r = codec_reset_pre(s);
	codec_unlock();
	WORD(p, 0) = reset_out[r];
	return MH_OK;
}

/* the firmware's own request (reason 0x1000) is answered by resuming the VPU, unless a pre-reset took it down (§9) */
static int post_reset(enum codec_side s, void *p)
{
	struct codec_side_dev *d = &cc.side[s];
	int r = param_check(p, 0xc, 1);

	if (r)
		return r;
	codec_lock();
	d->resets[d->recover ? s + 1 : 0]++;
	if (d->recover && !w5_in_reset())
		codec_resume();
	else {
		r = codec_reset_post(s);
		if (s == CODEC_DEC)
			vdec_reset_done();
	}
	d->recover = false;
	codec_unlock();
	WORD(p, 0) = reset_out[r];
	return MH_OK;
}

/* the side's largest picture; a size out of range, or empty, gives 4096 x 2176 */
static int max_res(enum codec_side s, u32 maxw, u32 maxarea, const void *p)
{
	u32 w = WORD(p, 0), h = WORD(p, 1);
	bool fits = w && h && w <= maxw && (u64)w * h <= maxarea;

	cc.lim.max_w[s] = fits ? w : 4096;
	cc.lim.max_h[s] = fits ? h : 2176;
	return MH_OK;
}

/* the larger SRAM share of the two sides, once the asking side's device is up */
static int sram_get(enum codec_side s, void *p)
{
	int r;

	if (!p)
		return MH_NULL;
	if (!codec_dev_up(s))
		return MH_NOT_UP;
	r = param_check(p, 0xc, 1);
	if (!r)
		WORD(p, 0) = max(cc.lim.sram_enc, cc.lim.sram_dec);
	return r;
}

static int MHAL_VENC_Wrapper_SetDevConfig(void *dev, u32 id, void *p)
{
	struct codec_side_dev *d = &cc.side[CODEC_ENC];
	int r;

	switch (id) {
	case 0x80030013: case 0x80030017: case 0x80030020:
		return MH_OK;
	case 0x80030014:
		return p ? take_mma(d, p) : MH_NULL;
	case 0x80030016:	/* no head; once the device is up the call is taken and changes nothing */
		if (!p)
			return MH_NULL;
		return codec_dev_up(CODEC_ENC) ? MH_OK : max_res(CODEC_ENC, 8192, 0x2000000, p);
	case 0x80030019:	/* a path too long for the buffer is dropped */
		if (!p)
			return MH_NULL;
		if (strlen(p) < sizeof(d->cons.fw_path))
			strscpy(d->cons.fw_path, p, sizeof(d->cons.fw_path));
		return MH_OK;
	case 0x8003001c:
		r = param_check(p, 0xc, 1);
		if (!r && dev)
			d->cons.event = (void *)WORD(p, 0);
		return r;
	case 0x8003001d:
		return post_reset(CODEC_ENC, p);
	case 0x8003001f:
		return pre_reset(CODEC_ENC, p);
	case 0x80030021:
		r = param_check(p, 0xc, 1);
		if (!r && dev)
			d->cons.reset = (void *)WORD(p, 0);
		return r;
	}
	return MH_BAD_ARG;
}

/* a {size, ver} answer: zeroed whole, head too, then its words */
static int fill(void *p, u32 size, u32 ver, const u32 *w, int n)
{
	int r = param_check(p, size, ver);

	if (r)
		return r;
	memset(p, 0, size);
	memcpy(&WORD(p, 0), w, n * 4);
	return MH_OK;
}

static int MHAL_VENC_Wrapper_GetDevConfig(void *dev, u32 id, void *p)
{
	static const u32 align[] = { 8, 2, 16, 16, 8, 2, 32, 32, 32, 32, 0, 32, 2, 2 };
	static const u32 qp[] = { 48, 12, 31, (u32)-32 };

	switch (id) {
	case 0x80030013: case 0x80030017: case 0x80030020:
		return MH_OK;
	case 0x80030001:
		if (!p || !side_of(dev, CODEC_ENC))
			return MH_NULL;
		WORD(p, 0) = cc.irq;
		return MH_OK;
	case 0x80030003:
		return fill(p, 100, 2, align, ARRAY_SIZE(align));
	case 0x8003000e:
		return fill(p, 0x18, 1, (u32[]){ cc.lim.min_w, cc.lim.min_h, 8192, 0x2000000 }, 4);
	case 0x8003001a:
		return fill(p, 0x18, 2, (u32[]){ 1, 0, 0, 0x101 }, 4);
	case 0x8003001e:
		return fill(p, 0x18, 1, qp, ARRAY_SIZE(qp));
	case 0x80030023:
		return sram_get(CODEC_ENC, p);
	}
	return MH_BAD_ARG;
}

int MHAL_VDEC_SetDevConfig(void *dev, u32 id, void *p)
{
	struct codec_side_dev *d = &cc.side[CODEC_DEC];
	int r;

	switch (id) {
	case 0x80020003:
		r = param_check(p, 0x24, 2);
		return r ? r : take_mma(d, &WORD(p, 0));
	case 0x80020005:
		r = param_check(p, 0x14, 1);
		if (r)
			return r;
		return codec_dev_up(CODEC_DEC) ? MH_NOT_UP : max_res(CODEC_DEC, 4096, 0x880000, p);
	case 0x80020008:
		r = dev ? param_check(p, 0xc, 1) : MH_NULL;
		if (!r)
			d->cons.event = (void *)WORD(p, 0);
		return r;
	case 0x80020009:
		return dev ? post_reset(CODEC_DEC, p) : MH_NULL;
	case 0x8002000b:
		return pre_reset(CODEC_DEC, p);
	case 0x8002000c:
		r = param_check(p, 0xc, 1);
		if (!r && dev)
			d->cons.reset = (void *)WORD(p, 0);
		return r;
	}
	return MH_BAD_ARG;
}
EXPORT_SYMBOL(MHAL_VDEC_SetDevConfig);

int MHAL_VDEC_GetDevConfig(void *dev, u32 id, void *p)
{
	int r;

	switch (id) {
	case 0x8002000d:
		return sram_get(CODEC_DEC, p);
	case 0x8002000e: case 0x8002000f:
		r = param_check(p, 0xc, 1);
		if (!r)
			*((u8 *)p + 8) = 1;
		return r;
	}
	return MH_UNSUPP;
}
EXPORT_SYMBOL(MHAL_VDEC_GetDevConfig);

/* ---- the two encoder prefixes: H.264 (MFE) and H.265 (MHE) ---------------------------------------------------- */
static int presence(void *p)
{
	int r = param_check(p, 0xc, 1);

	if (!r)
		*((u8 *)p + 8) = 1;
	return r;
}

/* each export with its prototype, as no header of ours declares the prefixes' calls */
#define ENC_PREFIX(P) \
int P##CreateDevice(u32 id, void **dev); \
int P##CreateDevice(u32 id, void **dev) { return MHAL_VENC_Wrapper_CreateDevice(id, dev); } \
EXPORT_SYMBOL(P##CreateDevice); \
int P##DestroyDevice(void *dev); \
int P##DestroyDevice(void *dev) { return MHAL_VENC_Wrapper_DestroyDevice(dev); } \
EXPORT_SYMBOL(P##DestroyDevice); \
int P##SetDevConfig(void *dev, u32 id, void *p); \
int P##SetDevConfig(void *dev, u32 id, void *p) { return MHAL_VENC_Wrapper_SetDevConfig(dev, id, p); } \
EXPORT_SYMBOL(P##SetDevConfig); \
int P##GetDevConfig(void *dev, u32 id, void *p); \
int P##GetDevConfig(void *dev, u32 id, void *p) \
{ return id == 0x80030024 ? presence(p) : MHAL_VENC_Wrapper_GetDevConfig(dev, id, p); } \
EXPORT_SYMBOL(P##GetDevConfig);

ENC_PREFIX(MHAL_MFE_)
ENC_PREFIX(MHAL_MHE_)

