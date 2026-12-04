// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Exported MHAL_JPE_* API (16 symbols), parameter validation/dispatch,
 * frame scheduling, completion/statistics, and debug dump hooks for the
 * YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 */
#include <linux/preempt.h>
#include <linux/bug.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/mutex.h>

#include "jpe_priv.h"

struct jpe_dev *jpe_active_dev;
DEFINE_MUTEX(jpe_global_lock);

/* Fixed hardware capability table returned by GetDevConfig(0x80030003). */
static const u32 jpe_cap_table[23] = {
	8U, 2U, 0x100U, 0x10U, 8U, 2U, 0x10U, 0x10U,
	0x10U, 0x10U, 0U, 0x10U, 0x10U, 0x10U, 0x10U, 0x10U,
	0x10U, 0x10U, 8U, 8U, 0x10U, 8U, 8U,
};

/* Window lengths in seconds for /proc/jpe/ctx_info statistics. */
static const u32 jpe_stat_secs[JPE_STAT_WIN_COUNT] = { 1U, 3U, 5U, 10U, 60U };

/* ---- Shared helpers ---- */

int jpe_check_otp_budget(struct jpe_dev *dev, u32 w, u32 h,
			 u32 fps_num, u32 fps_den)
{
	u64 rate;

	if (!dev || !dev->otp_cap || fps_num == 0U)
		return JPE_OK;
	if (fps_den == 0U)
		fps_den = 1U;

	rate = div64_u64((u64)w * h * fps_num, fps_den);
	if (rate > JPE_OTP_PX_PER_SEC_MAX)
		return JPE_ERR_UNSUP;
	return JPE_OK;
}

/* Writes back the CPU cache over [va, va + size): the caller's function, or the kernel's. */
void jpe_flush_mem(jpe_flush_fn fn, void *va, u32 size)
{
	if (!va || size == 0U)
		return;
	if (fn)
		fn(va, size);
	else
		mhal_mem_flush(va, size);
}

static bool jpe_hdr_valid(const struct jpe_abi_hdr *h, u32 expect_sz, u32 expect_ver)
{
	return h && h->size == expect_sz && h->ver == expect_ver;
}

static bool jpe_dims_valid(u32 w, u32 h)
{
	if ((w & 7U) || (h & 1U))
		return false;
	if (w < JPE_MIN_DIM || w > JPE_MAX_WIDTH || h < JPE_MIN_DIM)
		return false;
	if ((u64)w * h > JPE_MAX_PIXELS)
		return false;
	return true;
}

/* A new picture size drops a restart interval shorter than one MCU row or as long as the picture. */
static void jpe_revalidate_restart(struct jpe_chan *ch)
{
	u32 w = ch->crop_w ? ch->crop_w : ch->width;
	u32 h = ch->crop_h ? ch->crop_h : ch->height;
	u32 row = DIV_ROUND_UP(w, 16U);

	if (ch->restart_mcu &&
	    (ch->restart_mcu < row || ch->restart_mcu >= row * DIV_ROUND_UP(h, 16U))) {
		ch->restart_mcu = 0U;
		ch->restart_irq = 0U;
	}
}

/* After a new picture size is stored: its rate against the OTP limit. */
static int jpe_check_otp_size(struct jpe_chan *ch)
{
	return jpe_check_otp_budget(ch->dev, ch->crop_w ? ch->crop_w : ch->width,
				    ch->crop_h ? ch->crop_h : ch->height,
				    ch->fps_num, ch->fps_den);
}

/* A job's result area in the internal buffer. */
static u32 *jpe_area_va(const struct jpe_chan *ch, int area)
{
	return (u32 *)((u8 *)ch->albuf_va + area * JPE_DUMP_AREA_BYTES);
}

static int jpe_take_area(struct jpe_chan *ch)
{
	int i;

	for (i = 0; i < (int)JPE_MAX_JOBS; i++) {
		if (!ch->area_busy[i]) {
			ch->area_busy[i] = true;
			return i;
		}
	}
	return -1;
}

static struct jpe_job *jpe_alloc_job_slot(struct jpe_chan *ch)
{
	u32 limit = clamp_t(u32, (u32)mhal_param_jpe_perctx_fire_num,
			    1U, JPE_MAX_JOBS);
	u32 i;

	for (i = 0; i < limit; i++) {
		if (!ch->jobs[i].in_use) {
			memset(&ch->jobs[i], 0, sizeof(ch->jobs[i]));
			INIT_LIST_HEAD(&ch->jobs[i].node);
			ch->jobs[i].in_use = true;
			ch->jobs[i].owner = ch;
			ch->jobs[i].area = -1;
			return &ch->jobs[i];
		}
	}
	return NULL;
}

static u64 jpe_ns_since(u64 to, u64 from)
{
	return to > from ? to - from : 0ULL;
}

/* Closes a window: rates over the time it really lasted, mean times a frame. */
static void jpe_close_window(struct jpe_stat_bucket *b, u64 now_ns)
{
	u64 span_us = div64_u64(now_ns - b->win_start_ns, 1000ULL);
	u64 den = (u64)b->frames * 10000ULL;

	/* Kibibit/s and fps * 100. */
	b->last_kbps = (u32)(div64_u64(b->total_bytes * 8000000ULL, span_us) >> 10);
	b->last_fps_x100 = (u32)div64_u64((u64)b->frames * 100000000ULL, span_us);

	b->last_total_us10 = (u32)div64_u64(b->sum_total_ns, den);
	b->last_fire_us10 = (u32)div64_u64(b->sum_fire_ns, den);
	b->last_isr_us10 = (u32)div64_u64(b->sum_isr_ns, den);
	b->last_isr_done_us10 = (u32)div64_u64(b->sum_isr_done_ns, den);
	b->last_done_us10 = (u32)div64_u64(b->sum_done_ns, den);
	b->last_gap_us10 = (u32)div64_u64(b->sum_gap_ns, den);

	b->win_start_ns = now_ns;
	b->total_bytes = 0;
	b->frames = 0;
	b->sum_total_ns = 0;
	b->sum_fire_ns = 0;
	b->sum_isr_ns = 0;
	b->sum_isr_done_ns = 0;
	b->sum_done_ns = 0;
	b->sum_gap_ns = 0;
}

/* Every frame-done call counts as a frame here, with no bytes if it has none. */
static void jpe_update_stats(struct jpe_chan *ch, u32 bytes, u64 done_start_ns)
{
	u64 now_ns = jpe_mono_ns();
	/* Only an interrupt newer than the previous done belongs to this one. */
	u64 isr_ns = ch->ts_isr_ns > ch->ts_done_end_ns ?
		     jpe_ns_since(ch->ts_isr_ns, ch->ts_fire_start_ns) : 0ULL;
	u32 i;

	for (i = 0; i < JPE_STAT_WIN_COUNT; i++) {
		struct jpe_stat_bucket *b = &ch->stat[i];

		b->total_bytes += bytes;
		b->frames++;
		b->sum_total_ns += jpe_ns_since(now_ns, ch->ts_fire_start_ns);
		b->sum_fire_ns += jpe_ns_since(ch->ts_fire_end_ns,
					       ch->ts_fire_start_ns);
		b->sum_isr_ns += isr_ns;
		b->sum_isr_done_ns += jpe_ns_since(now_ns, ch->ts_isr_ns);
		b->sum_done_ns += jpe_ns_since(now_ns, done_start_ns);
		b->sum_gap_ns += jpe_ns_since(ch->ts_fire_start_ns,
					      ch->ts_done_end_ns);

		if (jpe_ns_since(now_ns, b->win_start_ns) >
		    (u64)jpe_stat_secs[i] * 1000000000ULL)
			jpe_close_window(b, now_ns);
	}
	ch->ts_done_end_ns = now_ns;
}

/*
 * An output window given while the output dump is on: a frame's or an added
 * one.  Added ones come in interrupt context, so the list is the job lock's.
 */
void jpe_note_out_win(struct jpe_chan *ch, u64 phys, u32 size)
{
	if (!ch->dump_out.count || ch->dump_out_win_cnt >= JPE_DUMP_OUT_WINS)
		return;
	ch->dump_out_wins[ch->dump_out_win_cnt].phys = phys;
	ch->dump_out_wins[ch->dump_out_win_cnt].size = size;
	ch->dump_out_win_cnt++;
}

/* One input file per finished job while the dump is on: the job's own frame. */
static void jpe_dump_input(struct jpe_chan *ch, const struct jpe_job *job)
{
	struct jpe_dump_req *req = &ch->dump_in;
	char fname[192];

	if (!req->count || !job)
		return;

	snprintf(fname, sizeof(fname), "%s/dev%02u_chn%02u_%d.yuv",
		 req->dir, ch->dev->id, ch->slot_id, req->count);
	/* One run of both planes' bytes from the luma's address. */
	VcodecDumpBuffer(fname, job->in_bytes, job->raw_y_phys, 0U, job->in_bytes);
	req->count--;
}

/*
 * Every noted window goes into one file, then the list starts again.  The
 * bytes fill the windows in order, each up to its size; a later window the
 * bytes do not reach is written whole, the first one then not at all.
 */
static void jpe_dump_output(struct jpe_chan *ch, u32 bytes)
{
	struct jpe_dump_req *req = &ch->dump_out;
	struct jpe_out_win wins[JPE_DUMP_OUT_WINS];
	unsigned long flags;
	char fname[192];
	u32 i, n, len;

	if (!req->count)
		return;

	/* The file writes may sleep: they work on a copy taken under the lock. */
	spin_lock_irqsave(&ch->dev->job_lock, flags);
	n = ch->dump_out_win_cnt;
	memcpy(wins, ch->dump_out_wins, n * sizeof(wins[0]));
	ch->dump_out_win_cnt = 0;
	spin_unlock_irqrestore(&ch->dev->job_lock, flags);

	snprintf(fname, sizeof(fname), "%s/es_dev%02u_chn%02u_%02d.jpg",
		 req->dir, ch->dev->id, ch->slot_id, req->count);
	/*
	 * Each window takes what is left of the frame; the count goes on below
	 * zero, unsigned, so the windows past one the frame ended inside are
	 * written whole, and the one after a window the frame filled exactly is not.
	 */
	for (i = 0; i < n; i++) {
		len = min(bytes, wins[i].size);
		if (len)
			VcodecDumpBuffer(fname, len, wins[i].phys, 0U, len);
		bytes -= wins[i].size;
	}
	req->count--;
}

/* ---- Exported MHAL_JPE_* interface (16 symbols) ---- */

int MHAL_JPE_CreateDevice(u32 dev_id, void **dev_out)
{
	struct jpe_dev *dev;

	BUILD_BUG_ON(sizeof(struct jpe_res_abi) != 0x14U);
	BUILD_BUG_ON(sizeof(struct jpe_crop_abi) != 0x1CU);
	BUILD_BUG_ON(sizeof(struct jpe_rc_abi) != 0xB0U);
	BUILD_BUG_ON(sizeof(struct jpe_restart_abi) != 0x0CU);
	BUILD_BUG_ON(sizeof(struct jpe_hdromit_abi) != 0x0CU);
	BUILD_BUG_ON(sizeof(struct jpe_userdata_abi) != 0x10U);
	BUILD_BUG_ON(sizeof(struct jpe_streamon_abi) != 0xD8U);
	BUILD_BUG_ON(sizeof(struct jpe_framecfg_abi) != 0x14U);
	BUILD_BUG_ON(sizeof(struct jpe_flushcb_abi) != 0x0CU);
	BUILD_BUG_ON(sizeof(struct jpe_io_abi) != 0xD0U);
	BUILD_BUG_ON(sizeof(struct jpe_done_abi) != 0x58U);
	BUILD_BUG_ON(sizeof(struct jpe_eng_status_abi) != 0x20U);
	BUILD_BUG_ON(sizeof(struct jpe_addbuf_abi) != 0x10U);

	if (!dev_out)
		return JPE_ERR_NULL;

	mutex_lock(&jpe_global_lock);
	if (jpe_active_dev) {
		jpe_active_dev->refcnt++;
		*dev_out = jpe_active_dev;
		mutex_unlock(&jpe_global_lock);
		return JPE_OK;
	}

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		mutex_unlock(&jpe_global_lock);
		return JPE_ERR_FAIL;
	}
	codec_mem_count += JPE_ALLOCS_PER_DEV;

	dev->id = 0U;
	dev->refcnt = 1;
	mutex_init(&dev->chan_lock);
	mutex_init(&dev->hw_lock);
	spin_lock_init(&dev->job_lock);
	INIT_LIST_HEAD(&dev->active_jobs);
	INIT_LIST_HEAD(&dev->done_jobs);

	jpe_active_dev = dev;
	jpe_clk_init_dev(dev);
	jpe_proc_attach();

	*dev_out = dev;
	mutex_unlock(&jpe_global_lock);
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_CreateDevice);

int MHAL_JPE_DestroyDevice(void *dev_h)
{
	struct jpe_dev *dev = dev_h;

	if (!dev)
		return JPE_ERR_NULL;

	mutex_lock(&jpe_global_lock);
	if (dev != jpe_active_dev) {
		mutex_unlock(&jpe_global_lock);
		return JPE_ERR_FAIL;
	}

	if (--dev->refcnt > 0) {
		mutex_unlock(&jpe_global_lock);
		return JPE_OK;
	}

	jpe_proc_detach();
	jpe_clk_deinit_dev(dev);
	if (dev->bank_va)
		jpe_hw_set_bank(dev, dev->bank_va);
	jpe_active_dev = NULL;
	codec_mem_count -= JPE_ALLOCS_PER_DEV;
	kfree(dev);
	mutex_unlock(&jpe_global_lock);
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_DestroyDevice);

int MHAL_JPE_GetDevConfig(void *dev_h, u32 cfg_id, void *cfg)
{
	struct jpe_dev *dev = dev_h;
	struct jpe_abi_hdr *hdr = cfg;
	u32 *words = cfg;

	if (!dev || !cfg)
		return JPE_ERR_NULL;

	switch (cfg_id) {
	case JPE_CFG_IRQ:
		if (!jpe_hdr_valid(hdr, 0x0CU, 1U))
			return JPE_ERR_FAIL;
		words[2] = dev->irq;
		return JPE_OK;

	case JPE_CFG_CMDQ_LEN:
		if (!jpe_hdr_valid(hdr, 0x0CU, 1U))
			return JPE_ERR_FAIL;
		words[2] = JPE_CMDQ_BUF_BYTES;
		return JPE_OK;

	case JPE_CFG_CAP_TBL:
		if (!jpe_hdr_valid(hdr, 0x64U, 2U))
			return JPE_ERR_FAIL;
		memcpy(&words[2], jpe_cap_table, sizeof(jpe_cap_table));
		return JPE_OK;

	case JPE_CFG_RES_LIMIT:
		if (!jpe_hdr_valid(hdr, 0x18U, 1U))
			return JPE_ERR_FAIL;
		words[2] = 0x10U;
		words[3] = 0x10U;
		words[4] = JPE_MAX_WIDTH;
		words[5] = (u32)JPE_MAX_PIXELS;
		return JPE_OK;

	case JPE_CFG_CLK:
		if (!jpe_hdr_valid(hdr, 0x0CU, 1U))
			return JPE_ERR_FAIL;
		return JPE_OK;

	case JPE_CFG_DEV_CAP:
		if (!jpe_hdr_valid(hdr, 0x18U, 2U))
			return JPE_ERR_FAIL;
		memset(&words[2], 0, 0x10U);
		*((u16 *)((u8 *)cfg + 0x08U)) = 1U;
		*((u16 *)((u8 *)cfg + 0x0AU)) = 1U;
		words[3] = 0x0A40U;
		words[4] = 0x1000U;
		*((u8 *)cfg + 0x14U) = (u8)mhal_param_jpe_perctx_fire_num;
		*((u8 *)cfg + 0x15U) = (u8)mhal_param_jpe_parallel_chn_inq;
		return JPE_OK;

	case JPE_CFG_SUPPORT_BOOL:
		if (!jpe_hdr_valid(hdr, 0x0CU, 1U))
			return JPE_ERR_FAIL;
		*((u8 *)cfg + 8U) = 1U;
		return JPE_OK;

	default:
		return JPE_ERR_FAIL;
	}
}
EXPORT_SYMBOL(MHAL_JPE_GetDevConfig);

int MHAL_JPE_CreateInstance(void *dev_h, void **inst_out)
{
	struct jpe_dev *dev = dev_h;
	struct jpe_chan *ch;
	u32 slot;

	BUILD_BUG_ON(sizeof(struct jpe_chan) > 4096U);
	BUILD_BUG_ON(sizeof(struct jpe_dev) > 4096U);

	if (!dev || !inst_out)
		return JPE_ERR_NULL;

	ch = kzalloc(sizeof(*ch), GFP_KERNEL);
	if (!ch)
		return JPE_ERR_FAIL;

	ch->cmdq_recs = vmalloc(sizeof(*ch->cmdq_recs) * JPE_CMDQ_REC_CAP);
	ch->hdr_buf = kzalloc(JPE_HDR_MAX_BYTES, GFP_KERNEL);
	if (!ch->cmdq_recs || !ch->hdr_buf) {
		kfree(ch->hdr_buf);
		vfree(ch->cmdq_recs);
		kfree(ch);
		return JPE_ERR_FAIL;
	}
	memset(ch->cmdq_recs, 0, sizeof(*ch->cmdq_recs) * JPE_CMDQ_REC_CAP);
	codec_mem_count += JPE_ALLOCS_PER_CHAN;

	mutex_init(&ch->lock);
	ch->dev = dev;
	ch->pix_fmt = JPE_FMT_YUYV;
	ch->rc_mode = JPE_RC_MODE_FIXQP;
	ch->qfactor = 70U;
	ch->bitrate = 20000000U;
	ch->fps_num = 0U;
	ch->fps_den = 1U;
	ch->max_qf = 90U;
	ch->min_qf = 1U;
	ch->hdr_dirty = true;
	ch->rc_dirty = true;
	memcpy(ch->user_q_y, jpe_std_q_luma, 64U);
	memcpy(ch->user_q_c, jpe_std_q_chroma, 64U);
	jpe_rc_init(&ch->rc);

	mutex_lock(&dev->chan_lock);
	for (slot = 0; slot < JPE_MAX_CHANS; slot++) {
		if (!dev->chans[slot]) {
			dev->chans[slot] = ch;
			ch->slot_id = slot;
			break;
		}
	}
	mutex_unlock(&dev->chan_lock);

	if (slot >= JPE_MAX_CHANS) {
		codec_mem_count -= JPE_ALLOCS_PER_CHAN;
		kfree(ch->hdr_buf);
		vfree(ch->cmdq_recs);
		kfree(ch);
		*inst_out = NULL;
		return JPE_ERR_MAX_CHAN;
	}

	*inst_out = ch;
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_CreateInstance);

static void jpe_settle_engine(struct jpe_chan *ch);

int MHAL_JPE_DestroyInstance(void *inst_h)
{
	struct jpe_chan *ch = inst_h;
	struct jpe_dev *dev;
	struct jpe_job *j, *tmp;
	unsigned long flags;
	bool running;

	if (!ch)
		return JPE_ERR_NULL;

	dev = ch->dev;
	mutex_lock(&dev->chan_lock);
	if (ch->slot_id < JPE_MAX_CHANS && dev->chans[ch->slot_id] == ch)
		dev->chans[ch->slot_id] = NULL;
	mutex_unlock(&dev->chan_lock);

	/* The engine stops a frame of this channel before the channel goes. */
	spin_lock_irqsave(&dev->job_lock, flags);
	j = list_first_entry_or_null(&dev->active_jobs, struct jpe_job, node);
	running = j && j->owner == ch;
	spin_unlock_irqrestore(&dev->job_lock, flags);
	if (running)
		jpe_hw_cancel(dev);

	/* Detach any queued jobs that still belong to this channel. */
	spin_lock_irqsave(&dev->job_lock, flags);
	list_for_each_entry_safe(j, tmp, &dev->active_jobs, node) {
		if (j->owner == ch)
			list_del_init(&j->node);
	}
	list_for_each_entry_safe(j, tmp, &dev->done_jobs, node) {
		if (j->owner == ch)
			list_del_init(&j->node);
	}
	spin_unlock_irqrestore(&dev->job_lock, flags);
	/* The engine lock and the power this channel's fire kept go back. */
	if (ch->engine_held)
		jpe_settle_engine(ch);

	if (ch->com_buf)
		codec_mem_count--;
	codec_mem_count -= JPE_ALLOCS_PER_CHAN;
	kfree(ch->hdr_buf);
	kfree(ch->com_buf);
	vfree(ch->cmdq_recs);
	kfree(ch);
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_DestroyInstance);

/* QueryBufSize's record: the word indexes of the buffers the JPE does not ask, two and seven of 0x18 bytes each. */
static const u8 jpe_unasked_words[] = { 10, 11, 15, 21, 27, 33, 39, 45, 51 };

int MHAL_JPE_QueryBufSize(void *inst_h, void *buf_cfg)
{
	struct jpe_chan *ch = inst_h;
	u32 *words = buf_cfg;
	u32 i;

	if (!ch || !buf_cfg)
		return JPE_ERR_NULL;
	if (words[0] < 0x1CU)
		return JPE_ERR_FAIL;

	ch->albuf_asked = true;
	words[6] = JPE_ALBUF_REQ_BYTES;
	/* The record's other buffer sizes, as far as it holds them: the JPE asks none. */
	for (i = 0; i < ARRAY_SIZE(jpe_unasked_words); i++)
		if ((jpe_unasked_words[i] + 1U) * 4U <= words[0])
			words[jpe_unasked_words[i]] = 0U;
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_QueryBufSize);

/* The SetParam ids whose payload carries settings; the others take none, so a NULL payload is no error. */
static bool jpe_set_has_payload(u32 param_id)
{
	return (param_id >= JPE_PAR_RES && param_id <= JPE_PAR_USERDATA) ||
	       param_id == JPE_CFG_FRAME_CFG || param_id == JPE_CFG_FLUSH_CB;
}

int MHAL_JPE_SetParam(void *inst_h, u32 param_id, void *param)
{
	struct jpe_chan *ch = inst_h;
	struct jpe_abi_hdr *hdr = param;
	int ret = JPE_OK;

	if (!ch || (!param && jpe_set_has_payload(param_id)))
		return JPE_ERR_NULL;

	mutex_lock(&ch->lock);
	switch (param_id) {
	case JPE_PAR_RES: {
		struct jpe_res_abi *r = param;

		if (!jpe_hdr_valid(hdr, sizeof(*r), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		if (!jpe_dims_valid(r->width, r->height)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		/* An unknown format keeps the one before, the size is stored even so; the OTP limit is checked last. */
		if (r->fmt <= JPE_FMT_YVYU)
			ch->pix_fmt = r->fmt;
		else
			ret = JPE_ERR_FAIL;
		if (ch->width != r->width || ch->height != r->height || !ch->crop_set) {
			ch->crop_x = 0U;
			ch->crop_y = 0U;
			ch->crop_w = r->width;
			ch->crop_h = r->height;
		}
		ch->width = r->width;
		ch->height = r->height;
		jpe_revalidate_restart(ch);
		ch->hdr_dirty = true;
		ch->rc_dirty = true;
		if (jpe_check_otp_size(ch) != JPE_OK)
			ret = JPE_ERR_UNSUP;
		break;
	}

	case JPE_PAR_CROP: {
		struct jpe_crop_abi *c = param;

		if (!jpe_hdr_valid(hdr, sizeof(*c), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		if ((c->x & 255U) || (c->y & 15U) || !jpe_dims_valid(c->w, c->h)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		if (c->x + c->w > ch->width || c->y + c->h > ch->height) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ch->crop_x = c->x;
		ch->crop_y = c->y;
		ch->crop_w = c->w;
		ch->crop_h = c->h;
		ch->crop_set = true;
		jpe_revalidate_restart(ch);
		ch->hdr_dirty = true;
		ch->rc_dirty = true;
		ret = jpe_check_otp_size(ch);
		break;
	}

	case JPE_PAR_RC: {
		struct jpe_rc_abi *rc = param;

		if (ch->inflight > 0U)
			break;

		if (!jpe_hdr_valid(hdr, sizeof(*rc), 2U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		if (rc->type == JPE_RC_API_FIXQP) {
			ch->rc_mode = JPE_RC_MODE_FIXQP;
			ch->qfactor = rc->qf_or_br;
			memcpy(ch->user_q_y, rc->q_luma, 64U);
			memcpy(ch->user_q_c, rc->q_chroma, 64U);
			ch->fps_num = rc->fps_num;
			ch->fps_den = rc->fps_den ? rc->fps_den : 1U;
			ch->hdr_dirty = true;
			ch->rc_dirty = true;
		} else if (rc->type == JPE_RC_API_CBR) {
			u32 max_qf = rc->max_qf & 0xFFU;
			u32 min_qf = rc->min_qf & 0xFFU;

			ch->rc_mode = JPE_RC_MODE_CBR;
			ch->bitrate = rc->qf_or_br;
			memcpy(ch->user_q_y, rc->q_luma, 64U);
			memcpy(ch->user_q_c, rc->q_chroma, 64U);
			ch->init_qf = 0U;
			ch->max_qf = (max_qf >= 1U && max_qf <= 90U) ? (u8)max_qf : 90U;
			ch->min_qf = (min_qf >= 1U && min_qf <= 90U) ? (u8)min_qf : 1U;
			ch->fps_num = rc->fps_num;
			ch->fps_den = rc->fps_den ? rc->fps_den : 1U;
			ch->hdr_dirty = true;
			ch->rc_dirty = true;
		} else {
			ret = JPE_ERR_FAIL;
		}
		break;
	}

	case JPE_PAR_RESTART: {
		struct jpe_restart_abi *rst = param;
		u32 w, h, mb_w, mbs, interval;

		if (ch->inflight > 0U)
			break;

		if (!jpe_hdr_valid(hdr, sizeof(*rst), 2U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		w = ch->crop_w ? ch->crop_w : ch->width;
		h = ch->crop_h ? ch->crop_h : ch->height;
		mb_w = ALIGN(w, 16U) >> 4;
		mbs = mb_w * (ALIGN(h, 16U) >> 4);
		interval = (u32)rst->mcu_rows * mb_w;
		if (mbs > 0U && interval >= mbs)
			interval = 0U;
		ch->restart_mcu = interval;
		ch->restart_irq = rst->irq_flag;
		ch->hdr_dirty = true;
		break;
	}

	case JPE_PAR_HDR_OMIT: {
		struct jpe_hdromit_abi *ho = param;

		if (ch->inflight > 0U)
			break;

		if (!jpe_hdr_valid(hdr, sizeof(*ho), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ch->hdr_omit = ho->omit;
		break;
	}

	case JPE_PAR_USERDATA: {
		struct jpe_userdata_abi *ud = param;

		if (ch->inflight > 0U)
			break;

		if (!jpe_hdr_valid(hdr, sizeof(*ud), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ret = jpe_pack_userdata(ch, (const u8 *)(unsigned long)ud->ptr, ud->len);
		break;
	}

	case JPE_CFG_STREAM_ON: {
		struct jpe_streamon_abi *so = param;
		u32 w = ch->crop_w ? ch->crop_w : ch->width;
		u32 h = ch->crop_h ? ch->crop_h : ch->height;

		if (!so)
			break;
		if (!jpe_hdr_valid(hdr, sizeof(*so), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ret = jpe_check_otp_budget(ch->dev, w, h, ch->fps_num, ch->fps_den);
		if (ret != JPE_OK)
			break;

		if (so->va == 0U || so->phys == 0ULL) {
			ch->albuf_va = NULL;
			ch->albuf_phys = 0ULL;
			memset(ch->area_busy, 0, sizeof(ch->area_busy));
			break;
		}

		/* A buffer the encoder cannot use is refused here, the channel's state left as it was. */
		if (!ch->albuf_asked || (so->phys & 15ULL) || so->size < JPE_ALBUF_MIN_BYTES) {
			ret = JPE_ERR_FAIL;
			break;
		}

		ch->albuf_va = (void *)(unsigned long)so->va;
		ch->albuf_phys = so->phys;
		ch->albuf_miu1 = (so->phys >= JPE_MIU1_BASE);
		memset(ch->area_busy, 0, sizeof(ch->area_busy));
		break;
	}

	case JPE_CFG_STREAM_OFF:
		ch->cmdq_enabled = false;
		ch->cmdq = NULL;
		usleep_range(4000U, 4000U);
		break;

	case JPE_CFG_PARTIAL_NOTIFY:
		break;

	case JPE_CFG_FRAME_CFG: {
		struct jpe_framecfg_abi *fc = param;

		if (ch->inflight > 0U)
			break;

		if (!jpe_hdr_valid(hdr, sizeof(*fc), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ch->pending_dqf = fc->qf_step;
		ch->frame_cfg_thr = (fc->size_thr & 15U) ? 0U : fc->size_thr;
		break;
	}

	case JPE_CFG_FLUSH_CB: {
		struct jpe_flushcb_abi *cb = param;

		if (!jpe_hdr_valid(hdr, sizeof(*cb), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ch->flush_cb = (jpe_flush_fn)(unsigned long)cb->fn_ptr;
		break;
	}

	default:
		if (param_id >= JPE_CFG_IRQ && param_id <= JPE_CFG_COMMON_MAX)
			ret = JPE_OK;
		else
			ret = JPE_ERR_UNSUP;
		break;
	}
	mutex_unlock(&ch->lock);
	return ret;
}
EXPORT_SYMBOL(MHAL_JPE_SetParam);

int MHAL_JPE_GetParam(void *inst_h, u32 param_id, void *param)
{
	struct jpe_chan *ch = inst_h;
	struct jpe_abi_hdr *hdr = param;
	int ret = JPE_OK;

	if (!ch || !param)
		return JPE_ERR_NULL;

	mutex_lock(&ch->lock);
	switch (param_id) {
	case JPE_PAR_RES: {
		struct jpe_res_abi *r = param;

		if (!jpe_hdr_valid(hdr, sizeof(*r), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		r->width = ch->width;
		r->height = ch->height;
		r->fmt = ch->pix_fmt;
		break;
	}

	case JPE_PAR_CROP: {
		struct jpe_crop_abi *c = param;

		if (!jpe_hdr_valid(hdr, sizeof(*c), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		/* On when the crop in effect is smaller than the picture: Set applies a crop whatever its enable. */
		c->enable = ch->crop_w != ch->width || ch->crop_h != ch->height;
		c->x = ch->crop_x;
		c->y = ch->crop_y;
		c->w = ch->crop_w;
		c->h = ch->crop_h;
		break;
	}

	case JPE_PAR_RC: {
		struct jpe_rc_abi *rc = param;

		if (!jpe_hdr_valid(hdr, sizeof(*rc), 2U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		if (ch->rc_mode == JPE_RC_MODE_CBR) {
			rc->type = JPE_RC_API_CBR;
			rc->qf_or_br = ch->bitrate;
			rc->max_qf = ch->max_qf;
			rc->min_qf = ch->min_qf;
		} else {
			rc->type = JPE_RC_API_FIXQP;
			rc->qf_or_br = ch->qfactor;
		}
		memcpy(rc->q_luma, ch->user_q_y, 64U);
		memcpy(rc->q_chroma, ch->user_q_c, 64U);
		rc->fps_num = ch->fps_num;
		rc->fps_den = ch->fps_den;
		break;
	}

	case JPE_PAR_RESTART: {
		struct jpe_restart_abi *rst = param;
		u32 w = ch->crop_w ? ch->crop_w : ch->width;
		u32 mb_w = ALIGN(w, 16U) >> 4;

		if (!jpe_hdr_valid(hdr, sizeof(*rst), 2U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		rst->mcu_rows = mb_w ? (u16)(ch->restart_mcu / mb_w) : 0U;
		rst->irq_flag = ch->restart_irq;
		break;
	}

	case JPE_PAR_HDR_OMIT: {
		struct jpe_hdromit_abi *ho = param;

		if (!jpe_hdr_valid(hdr, sizeof(*ho), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		ho->omit = ch->hdr_omit;
		break;
	}

	case JPE_PAR_USERDATA:
		ret = JPE_ERR_UNSUP;
		break;

	case JPE_CFG_FRAME_CFG: {
		struct jpe_framecfg_abi *fc = param;

		if (!jpe_hdr_valid(hdr, sizeof(*fc), 1U)) {
			ret = JPE_ERR_FAIL;
			break;
		}
		fc->qf_step = ch->pending_dqf;
		fc->size_thr = ch->frame_cfg_thr;
		fc->rsv = 0U;
		break;
	}

	default:
		if (param_id >= JPE_CFG_IRQ && param_id <= JPE_CFG_COMMON_MAX)
			ret = JPE_OK;
		else
			ret = JPE_ERR_UNSUP;
		break;
	}
	mutex_unlock(&ch->lock);
	return ret;
}
EXPORT_SYMBOL(MHAL_JPE_GetParam);

/* ---- Input address calculation & MIU checks for EncodeOneFrame ---- */

static int jpe_check_miu_consistency(const struct jpe_chan *ch,
				     const struct jpe_io_abi *io,
				     bool *miu1_out)
{
	bool is_422 = jpe_fmt_is_422(ch->pix_fmt);
	bool ref_miu1;

	if (io->out_phys == 0ULL)
		return JPE_ERR_PARAM;

	ref_miu1 = (io->out_phys >= JPE_MIU1_BASE);
	if (io->y_phys != 0ULL && ((io->y_phys >= JPE_MIU1_BASE) != ref_miu1))
		return JPE_ERR_PARAM;
	if (!is_422 && io->c_phys != 0ULL &&
	    ((io->c_phys >= JPE_MIU1_BASE) != ref_miu1))
		return JPE_ERR_PARAM;
	if (io->v_phys != 0ULL && ((io->v_phys >= JPE_MIU1_BASE) != ref_miu1))
		return JPE_ERR_PARAM;
	if (ch->albuf_phys != 0ULL && (ch->albuf_miu1 != ref_miu1))
		return JPE_ERR_PARAM;

	*miu1_out = ref_miu1;
	return JPE_OK;
}

static void jpe_compute_input_addrs(const struct jpe_chan *ch,
				    const struct jpe_io_abi *io,
				    struct jpe_job *job)
{
	bool is_422 = jpe_fmt_is_422(ch->pix_fmt);
	u32 crop_x = ch->crop_x;
	u32 crop_y = ch->crop_y;
	u32 pitch_px = is_422 ? (job->pitch_bytes >> 1) : job->pitch_bytes;
	u32 w = ch->crop_w ? ch->crop_w : ch->width;

	if (pitch_px < w)
		pitch_px = w;

	switch (job->input_mode) {
	case JPE_IN_FRAME:
		if (is_422) {
			job->hw_y_addr = (u32)io->y_phys + (crop_y * pitch_px + crop_x) * 2U;
			job->hw_c_addr = 0U;
		} else {
			job->hw_y_addr = (u32)io->y_phys + crop_y * pitch_px + crop_x;
			job->hw_c_addr = (u32)io->c_phys + (crop_y * pitch_px) / 2U + crop_x;
		}
		break;

	case JPE_IN_RING2: {
		u32 row_lines = is_422 ? 8U : 16U;
		u32 start_row = io->ring_start / row_lines;
		u32 last_row = (io->ring_height >= row_lines) ?
			       (io->ring_height / row_lines - 1U) : 0U;

		job->hw_y_addr = (u32)io->y_phys;
		job->hw_c_addr = is_422 ? 0U : (u32)io->c_phys;
		job->ring_start_row = (u16)start_row;
		job->ring_last_row = (u16)last_row;
		job->ring_y_start = (u32)io->y_phys + start_row * pitch_px * 16U;
		job->ring_c_start = is_422 ? 0U : (u32)io->c_phys + start_row * pitch_px * 8U;
		break;
	}

	default:	/* IMI: the planes where the caller put them */
		job->hw_y_addr = (u32)io->y_phys;
		job->hw_c_addr = is_422 ? 0U : (u32)io->c_phys;
		break;
	}
}

int MHAL_JPE_EncodeOneFrame(void *inst_h, void *io_buf)
{
	struct jpe_chan *ch = inst_h;
	struct jpe_io_abi *io = io_buf;
	struct jpe_dev *dev;
	struct jpe_job *job = NULL;
	u32 crop_w, crop_h, qf, hdr_bytes = 0U;
	bool miu1 = false, release_hw_early = false;
	int area;
	unsigned long flags;
	int ret;

	if (!ch || !io)
		return JPE_ERR_NULL;

	dev = ch->dev;
	crop_w = ch->crop_w ? ch->crop_w : ch->width;
	crop_h = ch->crop_h ? ch->crop_h : ch->height;

	/* The encoder takes a frame, ring 2 and IMI; ring 1 and EMI it refuses. */
	switch (io->input_mode) {
	case JPE_IN_FRAME:
		if (io->y_phys == 0ULL)
			return JPE_ERR_PARAM;
		break;
	case JPE_IN_RING2:
	case JPE_IN_IMI:
		/* Fed by another engine: through CMDQ, the whole picture. */
		if (io->cmdq_ptr == 0U || ch->crop_x != 0U || ch->crop_y != 0U ||
		    crop_w != ch->width || crop_h != ch->height)
			return JPE_ERR_FAIL;
		break;
	default:
		return JPE_ERR_FAIL;
	}

	if (io->input_mode == JPE_IN_IMI) {
		u32 w8 = ALIGN(crop_w, 8U);

		if (io->imi_mode != 1U)
			return JPE_ERR_UNSUP;
		if (jpe_fmt_is_422(ch->pix_fmt)) {
			if (io->y_size < w8 * 32U)
				return JPE_ERR_SRAM;
		} else {
			if (io->y_size < w8 * 32U || io->c_size < w8 * 16U)
				return JPE_ERR_SRAM;
		}
	}

	if ((io->out_phys & 15ULL) || (io->out_size & 15U) ||
	    io->out_va == 0U || io->out_size == 0U)
		return JPE_ERR_PARAM;

	ret = jpe_check_miu_consistency(ch, io, &miu1);
	if (ret != JPE_OK)
		return ret;

	ret = jpe_check_otp_budget(dev, crop_w, crop_h, ch->fps_num, ch->fps_den);
	if (ret != JPE_OK)
		return ret;

	mutex_lock(&ch->lock);
	ch->cnt_fire++;
	ch->ts_fire_start_ns = jpe_mono_ns();

	if (!ch->albuf_va) {
		mutex_unlock(&ch->lock);
		return JPE_ERR_FAIL;
	}

	if (io->flush_cb != 0U)
		ch->flush_cb = (jpe_flush_fn)(unsigned long)io->flush_cb;

	if (io->cmdq_ptr != 0U) {
		ch->cmdq_enabled = true;
		ch->cmdq = (struct cq_iface *)(unsigned long)io->cmdq_ptr;
	} else {
		ch->cmdq_enabled = false;
		ch->cmdq = NULL;
	}

	/* Select frame QF (fixed-QF or CBR rate controller) and apply one-shot step. */
	if (ch->rc_mode == JPE_RC_MODE_CBR) {
		if (ch->rc_dirty || !ch->rc.ready) {
			jpe_rc_configure(&ch->rc, ch);
			ch->rc_dirty = false;
		}
		qf = jpe_rc_pick_qf(&ch->rc);
	} else {
		qf = ch->qfactor;
	}

	if (ch->pending_dqf != 0) {
		int adj = (int)qf - (int)ch->pending_dqf;

		qf = (u32)clamp(adj, 1, 90);
		ch->pending_dqf = 0;
		ch->hdr_dirty = true;
	}
	/* The rate controller may ask up to 99; a frame is encoded, and its APP15 says, at most 90. */
	qf = min(qf, 90U);

	if (qf != ch->cur_qf || ch->frame_cnt == 0U)
		ch->hdr_dirty = true;
	ch->cur_qf = qf;

	/* Scale Q tables and build/copy JFIF header into output buffer. */
	jpe_scale_qtables(ch, qf);

	if (ch->hdr_omit && !ch->hdr_dirty && ch->hdr_len > 0U) {
		hdr_bytes = 0U;
	} else {
		ret = jpe_build_jfif_header(ch, io->out_phys, qf);
		if (ret != JPE_OK) {
			mutex_unlock(&ch->lock);
			return ret;
		}
		if (ch->hdr_len >= io->out_size) {
			mutex_unlock(&ch->lock);
			return JPE_ERR_FAIL;
		}
		memcpy((void *)(unsigned long)io->out_va, ch->hdr_buf, ch->hdr_len);
		jpe_flush_mem(ch->flush_cb, (void *)(unsigned long)io->out_va, ch->hdr_len);
		hdr_bytes = ch->hdr_len;
	}

	job = jpe_alloc_job_slot(ch);
	if (!job) {
		mutex_unlock(&ch->lock);
		return JPE_ERR_FAIL;
	}

	area = jpe_take_area(ch);
	if (area < 0) {
		job->in_use = false;
		mutex_unlock(&ch->lock);
		return JPE_ERR_FAIL;
	}

	job->area = area;
	job->via_cmdq = ch->cmdq_enabled;
	job->input_mode = io->input_mode;
	job->raw_y_phys = io->y_phys;
	job->in_bytes = io->y_size + io->c_size;
	job->pitch_bytes = io->pitch;
	job->frame_idx = (u8)min_t(u32, io->frame_idx, 15U);
	job->miu1 = miu1;
	job->out_body_phys = io->out_phys + hdr_bytes;
	job->out_body_size = io->out_size - hdr_bytes;
	job->cur_win_phys = io->out_phys;
	job->hdr_bytes = hdr_bytes;
	job->used_qf = qf;
	job->flush_cb = ch->flush_cb;

	jpe_compute_input_addrs(ch, io, job);
	/* The engine writes its result here: an area left empty means none. */
	memset(jpe_area_va(ch, area), 0, JPE_DUMP_AREA_BYTES);
	jpe_flush_mem(ch->flush_cb, jpe_area_va(ch, area), JPE_DUMP_AREA_BYTES);

	/* Acquire engine mutex, power on clocks, and emit hardware sequence. */
	mutex_lock(&dev->hw_lock);
	jpe_clk_set_power(dev, true);
	ret = jpe_hw_fire_job(dev, ch, job);

	release_hw_early = (mhal_param_jpe_parallel_chn_inq != 0U && ch->cmdq_enabled);
	if (release_hw_early)
		mutex_unlock(&dev->hw_lock);
	else
		ch->engine_held = true;

	if (ret == JPE_OK && ch->cmdq_enabled)
		ret = jpe_hw_replay_cmdq(ch);

	ch->last_input_mode = io->input_mode;
	if (ret != JPE_OK) {
		/* A frame the engine or the command queue refuses gives back its job, its buffers and the engine. */
		spin_lock_irqsave(&dev->job_lock, flags);
		list_del_init(&job->node);
		spin_unlock_irqrestore(&dev->job_lock, flags);
		ch->area_busy[area] = false;
		job->in_use = false;
		jpe_settle_engine(ch);
		mutex_unlock(&ch->lock);
		return ret;
	}
	ch->inflight++;
	ch->ts_fire_end_ns = jpe_mono_ns();
	spin_lock_irqsave(&dev->job_lock, flags);
	jpe_note_out_win(ch, io->out_phys, io->out_size);
	spin_unlock_irqrestore(&dev->job_lock, flags);
	mutex_unlock(&ch->lock);
	return ret;
}
EXPORT_SYMBOL(MHAL_JPE_EncodeOneFrame);

int MHAL_JPE_BarrierOneFrame(void *inst_h)
{
	struct jpe_chan *ch = inst_h;
	int ret;

	if (!ch)
		return JPE_ERR_NULL;

	mutex_lock(&ch->lock);
	ret = jpe_hw_barrier(ch);
	ch->cnt_barrier++;
	mutex_unlock(&ch->lock);
	return ret;
}
EXPORT_SYMBOL(MHAL_JPE_BarrierOneFrame);

int MHAL_JPE_GetEngStatus(void *dev_h, void *status_out)
{
	struct jpe_dev *dev = dev_h;

	/* the status is read only in the interrupt */
	if (!in_interrupt())
		return JPE_ERR_NOT_IN_IRQ;
	if (!dev || !status_out)
		return JPE_ERR_NULL;

	jpe_hw_handle_isr(dev, status_out);
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_GetEngStatus);

int MHAL_JPE_EncodeAddOutBuff(void *dev_h, void *add_buf)
{
	struct jpe_dev *dev = dev_h;

	if (!dev || !add_buf)
		return JPE_ERR_NULL;

	return jpe_hw_add_outbuf(dev, add_buf);
}
EXPORT_SYMBOL(MHAL_JPE_EncodeAddOutBuff);

int MHAL_JPE_EncodeCancel(void *inst_h)
{
	struct jpe_chan *ch = inst_h;
	int ret;

	if (!ch)
		return JPE_ERR_NULL;

	mutex_lock(&ch->lock);
	ch->cnt_cancel++;
	ret = jpe_hw_cancel(ch->dev);
	mutex_unlock(&ch->lock);
	return ret;
}
EXPORT_SYMBOL(MHAL_JPE_EncodeCancel);

int MHAL_JPE_CheckInstanceStatus(void *inst_h, u32 *status_out)
{
	struct jpe_chan *ch = inst_h;

	if (!ch || !status_out)
		return JPE_ERR_NULL;

	*status_out = jpe_hw_check_chan_status(ch->dev, ch);
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_CheckInstanceStatus);

/*
 * Bytes the finished job produced: the pieces already reported, plus what the
 * engine left in the dump area (write pointer - start + byte index); with no
 * piece reported, the header joins the dump's bytes.  An empty dump area drops
 * the job: only its reported pieces are counted.
 */
static u32 jpe_job_bytes(struct jpe_chan *ch, struct jpe_job *job)
{
	const u32 *dw = jpe_area_va(ch, job->area);
	const u8 *db = (const u8 *)dw;

	jpe_flush_mem(job->flush_cb, (void *)dw, JPE_DUMP_AREA_BYTES);
	if (dw[2] == 0U || dw[3] == 0U) {
		job->dropped = true;
		return job->accum_bytes;
	}

	return (job->accum_bytes ? job->accum_bytes : job->hdr_bytes) +
	       ((dw[3] - dw[2]) << 2) + (db[7] & 3U) + 1U;
}

/*
 * Ends the channel's use of the engine: power off when nothing is encoding, and
 * give back the mutex if this channel's fire kept it, whether or not a job
 * finished.  A CMDQ channel that released early takes it for the check.
 */
static void jpe_settle_engine(struct jpe_chan *ch)
{
	struct jpe_dev *dev = ch->dev;

	if (!ch->engine_held) {
		if (!ch->cmdq_enabled)
			return;
		mutex_lock(&dev->hw_lock);
	}
	if (!jpe_hw_encoding(dev))
		jpe_clk_set_power(dev, false);
	ch->engine_held = false;
	mutex_unlock(&dev->hw_lock);
}

/* The result words this call owns: 0x18 and everything from 0x20 on. */
static void jpe_clear_result(struct jpe_done_abi *res)
{
	res->total_bytes = 0U;
	memset(&res->hdr_bytes, 0,
	       sizeof(*res) - offsetof(struct jpe_done_abi, hdr_bytes));
}

int MHAL_JPE_EncodeFrameDone(void *inst_h, void *res_buf)
{
	struct jpe_chan *ch = inst_h;
	struct jpe_done_abi *res = res_buf;
	struct jpe_job *job;
	u64 start_ns;
	u32 bytes;

	if (!ch)
		return JPE_ERR_NULL;
	/* The output dump comes before the result is looked at; the input dump needs a finished job. */
	if (!res) {
		mutex_lock(&ch->lock);
		jpe_dump_output(ch, 0U);
		mutex_unlock(&ch->lock);
		return JPE_ERR_NULL;
	}

	mutex_lock(&ch->lock);
	ch->cnt_done++;
	start_ns = jpe_mono_ns();
	jpe_clear_result(res);

	job = jpe_hw_take_done_job(ch->dev, ch);
	bytes = job ? jpe_job_bytes(ch, job) : 0U;

	/* A frame that came out spends the COM user data, counts, and teaches CBR its size. */
	if (bytes > 0U) {
		if (ch->com_len > 0U) {
			ch->com_len = 0U;
			ch->hdr_dirty = true;
		}
		ch->frame_cnt++;
		ch->last_out_bits = bytes * 8U;
		if (ch->rc_mode == JPE_RC_MODE_CBR)
			jpe_rc_finish_frame(&ch->rc, bytes * 8U, job->used_qf);
	}

	jpe_dump_input(ch, job);
	jpe_dump_output(ch, bytes);
	if (job) {
		if (job->dropped) {
			res->flags = 0x00800000U;
		} else {
			res->total_bytes = bytes;
			res->hdr_bytes = job->hdr_bytes;
		}
	}
	jpe_update_stats(ch, bytes, start_ns);

	if (job) {
		ch->area_busy[job->area] = false;
		job->in_use = false;
		if (ch->inflight > 0U)
			ch->inflight--;
	}
	jpe_settle_engine(ch);

	mutex_unlock(&ch->lock);
	return job ? JPE_OK : JPE_ERR_FAIL;
}
EXPORT_SYMBOL(MHAL_JPE_EncodeFrameDone);

int MHAL_JPE_IsrProc(void *dev_h)
{
	return JPE_OK;
}
EXPORT_SYMBOL(MHAL_JPE_IsrProc);
