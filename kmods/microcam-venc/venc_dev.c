// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_venc: our video encoder driver (H.264 and H.265 on the Wave5 core, JPEG on the JPE engine) in place of the
 * vendor mi_venc.ko of the YIZHAN 4K camera (SigmaStar SSC8836 / Mercury6). The vendor's module:
 * docs/firmware/components/mi_venc.md («spec»).
 *
 * Interface: the vendor one. `/dev/mi_venc` takes the same 85 ioctls in the MI wrapper with the same payloads, checks
 * and MI error codes (spec §5), so libmi_venc and any program written for it work unchanged. Each encoder device is an
 * mi_sys device (module 2, 33 channels, one input port, no output port): mi_sys hands it input frames through the
 * pre-process, enqueue, check and dequeue callbacks, the engine's events commit the encoded pieces into the channel's
 * ring pool, and the user reads the ring's records through the stream ioctls (spec §7).
 *
 * It behaves as the vendor's module does on this chip (M6), its faults included, and stands on the vendor's mhal and
 * mi_sys alone. Not carried over: the switches that only print or time (dbg_supfrm, dbg_frmlost, dbg_getout,
 * debug_sed, debug_sram, flow_stat) with the flow table they feed, and the debug_level / debug_file / debug_func /
 * module_version_file files, as microcam_jpd.
 *
 * This file: the module, `/dev/mi_venc`, the devices and their mhal side.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/fcntl.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include "venc.h"

MICROCAM_MEMZERO

/* ---- module parameters (spec §4) ---- */
int max_h26x_width = 4096, max_h26x_height = 2176, max_jpe_width = 8192, max_jpe_height = 8192;
int max_h26x_task = 2, max_jpe_task = 2;
int use_ring_ref = 1, max_ring_pool_size, frm_lost_win = 6;
int discard_max_cnt = 4, discard_dqp = 4, reencode_max_cnt = 4, reencode_dqp = 4;
static int discard_dqf = 8, reencode_dqf = 8;
int thread_priority = 99;
bool h264_height_16x, mi_timeout_reset = true, jpeg_timeout_reset = true, use_anti_tamper;
char *fw_path = "", *mock_in = "";
static char *mock_out = "";
module_param(max_h26x_width, int, 0644);
module_param(max_h26x_height, int, 0644);
module_param(max_jpe_width, int, 0644);
module_param(max_jpe_height, int, 0644);
module_param(max_h26x_task, int, 0644);
module_param(max_jpe_task, int, 0644);
module_param(use_ring_ref, int, 0644);
module_param(max_ring_pool_size, int, 0644);
module_param(h264_height_16x, bool, 0644);
module_param(frm_lost_win, int, 0644);
module_param(discard_max_cnt, int, 0644);
module_param(discard_dqp, int, 0644);
module_param(discard_dqf, int, 0644);
module_param(reencode_max_cnt, int, 0644);
module_param(reencode_dqp, int, 0644);
module_param(reencode_dqf, int, 0644);
module_param(mi_timeout_reset, bool, 0644);
module_param(jpeg_timeout_reset, bool, 0644);
module_param(use_anti_tamper, bool, 0644);
module_param(fw_path, charp, 0644);
module_param(mock_in, charp, 0644);
module_param(mock_out, charp, 0644);
module_param(thread_priority, int, 0644);

struct venc_dev devs[DEVS];
DEFINE_MUTEX(api);		/* serialises the ioctls: the vendor's module mutex */
DEFINE_SPINLOCK(irq);		/* the channel tables, the task lists and what the engine's events touch */
struct proc_dir_entry *venc_dir;
bool inited, exiting;
u8 show_all;

/* ---- mhal: the engines' exports, one table each (spec §1.5) ---- */
#define MHAL_DECL(e) \
	int MHAL_##e##_CreateDevice(u32 core, void **hdev); int MHAL_##e##_DestroyDevice(void *hdev); \
	int MHAL_##e##_GetDevConfig(void *hdev, u32 id, void *p); int MHAL_##e##_IsrProc(void *hdev); \
	int MHAL_##e##_CreateInstance(void *hdev, void **inst); int MHAL_##e##_DestroyInstance(void *inst); \
	int MHAL_##e##_SetParam(void *inst, u32 id, void *p); int MHAL_##e##_GetParam(void *inst, u32 id, void *p); \
	int MHAL_##e##_EncodeOneFrame(void *inst, void *desc); int MHAL_##e##_EncodeFrameDone(void *inst, void *res); \
	int MHAL_##e##_EncodeAddOutBuff(void *hdev, void *buf); int MHAL_##e##_QueryBufSize(void *inst, void *q); \
	int MHAL_##e##_GetEngStatus(void *hdev, u32 *st); int MHAL_##e##_CheckInstanceStatus(void *inst, u32 *st)
MHAL_DECL(MFE);
MHAL_DECL(MHE);
MHAL_DECL(JPE);
int MHAL_MFE_SetDevConfig(void *hdev, u32 id, void *p);
int MHAL_MHE_SetDevConfig(void *hdev, u32 id, void *p);
int MHAL_JPE_EncodeCancel(void *inst);
int MHAL_JPE_BarrierOneFrame(void *inst);

#define MHAL_OPS(e, set_dev, cancel, barrier) { \
	MHAL_##e##_CreateDevice, MHAL_##e##_DestroyDevice, set_dev, MHAL_##e##_GetDevConfig, MHAL_##e##_IsrProc, \
	MHAL_##e##_CreateInstance, MHAL_##e##_DestroyInstance, MHAL_##e##_SetParam, MHAL_##e##_GetParam, \
	MHAL_##e##_EncodeOneFrame, MHAL_##e##_EncodeFrameDone, cancel, MHAL_##e##_EncodeAddOutBuff, \
	MHAL_##e##_QueryBufSize, MHAL_##e##_GetEngStatus, MHAL_##e##_CheckInstanceStatus, barrier }
/* the H.26x engines have no cancel nor barrier, JPE no device setting: those are no-ops that succeed */
static const struct mhal_ops mfe = MHAL_OPS(MFE, MHAL_MFE_SetDevConfig, NULL, NULL);
static const struct mhal_ops mhe = MHAL_OPS(MHE, MHAL_MHE_SetDevConfig, NULL, NULL);
static const struct mhal_ops jpe = MHAL_OPS(JPE, NULL, MHAL_JPE_EncodeCancel, MHAL_JPE_BarrierOneFrame);
const struct mhal_ops *const mhal[3] = { &mfe, &mhe, &jpe };

/* the engines of this chip and the device each sits on (spec §1.3) */
static const struct { u32 type, dev; } engines[] = { { ENG_MFE, 0 }, { ENG_MHE, 0 }, { ENG_JPE, 8 } };

/* a device operation: before the device exists mhal gets the device id's word as its handle (spec §1.5) */
int dev_get(struct venc_dev *d, u32 t, u32 id, void *p)
{
	void *h = d->hdev[t] ? d->hdev[t] : &d->id;

	return mhal[t]->get_dev ? mhal[t]->get_dev(h, id, p) : 0;
}

int dev_set(struct venc_dev *d, u32 t, u32 id, void *p)
{
	void *h = d->hdev[t] ? d->hdev[t] : &d->id;

	return mhal[t]->set_dev ? mhal[t]->set_dev(h, id, p) : 0;
}

int mhal_set(struct venc_chn *c, u32 id, void *p)
{
	return c->inst ? mhal[c->type]->set(c->inst, id, p) : E_NULL;
}

int mhal_get(struct venc_chn *c, u32 id, void *p)
{
	return c->inst ? mhal[c->type]->get(c->inst, id, p) : E_NULL;
}

/* the channel whose mhal instance is `inst`, under `irq` */
struct venc_chn *chn_of_inst(struct venc_dev *d, void *inst)
{
	int i;

	for (i = 0; inst && i < CHNS; i++)
		if (d->chns[i] && d->chns[i]->created && d->chns[i]->inst == inst)
			return d->chns[i];
	return NULL;
}

void wake_worker(struct venc_dev *d)
{
	if (d->sys)
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
}

/* ---- mhal's memory for the H.26x device: its channels' private heaps (spec §1.4) ---- */
static u32 heap_chn(void *inst)
{
	struct venc_chn *c;
	unsigned long fl;
	u32 id = (u32)-1;

	spin_lock_irqsave(&irq, fl);
	c = chn_of_inst(&devs[0], inst);
	if (c)
		id = c->id;
	spin_unlock_irqrestore(&irq, fl);
	return id;
}

static int heap_alloc(void *inst, const char *heap, const char *owner, u32 size, u64 *phy)
{
	BUG_ON(!phy || !size);
	return mi_sys_PrivateDevChnHeapAlloc(devs[0].sys, heap_chn(inst), heap, owner, size, phy, 0);
}

static int heap_free(void *inst, u64 phy)
{
	return mi_sys_PrivateDevChnHeapFree(devs[0].sys, heap_chn(inst), phy);
}

static void heap_unmap(void *va)
{
	BUG_ON(!va);
	mi_sys_UnVmap(va);
}

static int heap_flush(void *va, u32 size)
{
	BUG_ON(!va);
	return mi_sys_VFlushInvCache(va, size);
}

/* mhal's codec heap (mhal-vcodec.md §2.6): its name, mi_sys making it of `size` the first time; `kind` is always 0 */
static int heap_name(char *name, u32 len, u32 kind, u32 size)
{
	return mi_sys_GetModuleMMaHeapName(devs[0].sys, name, len, size);
}

static struct {			/* SetDevConfig DEV_MEMORY: seven calls, no header */
	int (*alloc)(void *inst, const char *heap, const char *owner, u32 size, u64 *phy);
	int (*free)(void *inst, u64 phy);
	void *(*map)(u64 phy, u32 size, u8 cached);
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
	int (*heap)(char *name, u32 len, u32 kind, u32 size);
	int (*protect)(void *a, void *b, void *c, void *d);
} memory = { heap_alloc, heap_free, mi_sys_Vmap, heap_unmap, heap_flush, heap_name, mi_sys_setMiuProtectMMa };

/* ---- the codec reset handshake with the decoder (spec §10.2) ---- */

/* the pre-reset, the device's lock let go: mhal answers 2 while the decoder is busy */
int pre_reset(struct venc_dev *d)
{
	struct vword w = { { 0xc, 1 }, 0 };
	int r = dev_set(d, ENG_MFE, DEV_PRE_RESET, &w);

	mutex_lock(&d->lock);
	if (!r) {
		if (w.v == 2)
			d->peer_busy = true;
		d->pre_reset = false;
	}
	mutex_unlock(&d->lock);
	return r;
}

/* STREAM_ON on every created channel with its ROI entries, under the device's lock */
void stream_on_all(struct venc_dev *d)
{
	int i, j;

	for (i = 0; i < SLOTS; i++) {
		struct venc_chn *c = d->slot[i];

		if (!c || !c->created)
			continue;
		if (mhal_set(c, PAR_STREAM_ON, c->stream_on)) {
			pr_err("microcam_venc: dev %u chn %u: encoder did not start again after the reset\n", d->id, c->id);
			continue;
		}
		c->streaming = true;
		for (j = 0; j < ROIS; j++)
			send_roi(c, j);
	}
}

/* STREAM_OFF on every streaming channel, under the device's lock */
void stream_off_all(struct venc_dev *d)
{
	struct vword w = { { 0xc, 1 }, 0 };
	int i;

	for (i = 0; i < SLOTS; i++) {
		struct venc_chn *c = d->slot[i];

		if (c && c->created && c->streaming && !mhal_set(c, PAR_STREAM_OFF, &w))
			c->streaming = false;
	}
}

/* ---- the devices (spec §3) ---- */

static int create_mi_device(struct venc_dev *d, u32 t)
{
	struct dev_info *info;
	u32 tasks;
	u8 mmu = 0;
	int r;

	d->eng[t] = t;
	memset(d->supported[t], 0, sizeof(d->supported[t]));
	d->supported[t][0] = 0xc;
	d->supported[t][1] = 1;
	r = dev_get(d, t, DEV_SUPPORTED, d->supported[t]);
	if (r)
		return r;
	if (!(d->supported[t][2] & 0xff)) {
		pr_info("dev type %d unsupported\n", t);
		return 0;
	}
	d->eng_on[t] = true;
	if (d->mi_created)
		return 0;
	tasks = d->id < 2 ? max_h26x_task : max_jpe_task;
	if (tasks - 1 > 3)
		tasks = 1;
	memset(d->caps[t], 0, sizeof(d->caps[t]));
	((u32 *)d->caps[t])[0] = 0x18;
	((u32 *)d->caps[t])[1] = 2;
	r = dev_get(d, t, DEV_CAPS, d->caps[t]);
	if (r)
		return r;
	if (!d->caps[t][0x15])
		d->tasks_max = min_t(u32, tasks, d->caps[t][0x14]);
	else if (d->id == 8)
		d->tasks_max = min_t(u32, min_t(u32, tasks, d->caps[t][0x14]) * 17, 4);
	else
		d->tasks_max = tasks;
	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return E_NOMEM;
	info->mod = MOD_VENC;
	info->dev = d->id;
	info->in_ports = 1;
	info->chns = CHNS;
	info->passes = 1;
	info->priority = thread_priority;
	mi_sys_IsMmuMma(&mmu);
	if (d->id >= 2 && mmu)
		info->chn_heap = 1;
	info->pass[0] = venc_pass;
	info->pass[0].tasks = d->tasks_max;
	info->pass[0].thread_ms = d->id < 2 ? 1000 : 100;
	info->sram = on_config_sram;
	info->sram_preempt = on_preempt_sram;
	d->sys = mi_sys_RegisterDev(info, d, &venc_dumps, venc_dir);
	kfree(info);
	if (!d->sys) {
		pr_err("microcam_venc: dev %u: mi_sys took no device\n", d->id);
		return E_NOT_CONFIG;
	}
	d->slots = SLOTS;
	atomic_set(&d->in_flight, 0);
	atomic_set(&d->realtime_binds, 0);
	d->meter.at = ktime_get();
	INIT_LIST_HEAD(&d->flight);
	d->mi_created = true;
	d->running = true;
	return 0;
}

static int create_mhal_device(struct venc_dev *d, u32 t)
{
	struct vword w;
	u32 cb[5];
	int r;

	if (!d->eng_on[t])
		return 0;
	if (!d->mi_created)
		return E_NOT_CONFIG;
	memset(d->align[t], 0, sizeof(d->align[t]));
	d->align[t][0] = 100;
	d->align[t][1] = 2;
	if (dev_get(d, t, DEV_ALIGN, d->align[t]))
		return E_NOT_CONFIG;
	memset(d->spec[t], 0, sizeof(d->spec[t]));
	d->spec[t][0] = 0x18;
	d->spec[t][1] = 1;
	if (dev_get(d, t, DEV_SPEC, d->spec[t]))
		return E_NOT_CONFIG;
	if (d->max_w < d->spec[t][2] || d->max_h < d->spec[t][3] || d->max_w > d->spec[t][4] ||
	    d->max_w * d->max_h > d->spec[t][5]) {
		pr_err("microcam_venc: dev %u: largest size %ux%u is past the engine's\n", d->id, d->max_w, d->max_h);
		return E_PARAM;
	}
	if (d->id < 2) {
		u32 res[5] = { 0x14, 1, d->max_w, d->max_h, 0 };

		if (dev_set(d, t, DEV_MEMORY, &memory) || dev_set(d, t, DEV_MAX_RES, res) ||
		    dev_set(d, t, DEV_FW_PATH, fw_path))
			return E_NOT_CONFIG;
	}
	r = mhal[t]->create_dev(d->id == 8 ? 0 : d->id, &d->hdev[t]);
	if (r) {
		pr_err("microcam_venc: dev %u: engine %u not made (%x)\n", d->id, t, r);
		d->hdev[t] = NULL;
		return E_DEVID;
	}
	if (t == ENG_JPE) {
		d->sram_flags = 0x100;
		d->sram_preempt = 0;
		d->sram_size = 0;
	} else {
		w = (struct vword){ { 0xc, 1 }, 0 };
		if (dev_get(d, t, DEV_SRAM, &w)) {
			r = E_NOT_CONFIG;
			goto fail;
		}
		d->sram_size = w.v;
		d->sram_preempt = 0;
		d->sram_flags = 1;
	}
	memset(d->caps[t], 0, sizeof(d->caps[t]));
	((u32 *)d->caps[t])[0] = 0x18;
	((u32 *)d->caps[t])[1] = 2;
	if (dev_get(d, t, DEV_CAPS, d->caps[t])) {
		r = E_NOT_CONFIG;
		goto fail;
	}
	if (t == ENG_JPE) {
		/* the JPEG engine's own interrupt, which mhal does not take (its number 10000 for none) */
		w = (struct vword){ { 0xc, 1 }, 0 };
		if (dev_get(d, t, DEV_IRQ, &w)) {
			pr_err("microcam_venc: dev %u: the engine has no interrupt line\n", d->id);
			return 0;
		}
		if (w.v == 10000)
			return 0;
		if (request_threaded_irq(w.v, jpeg_isr, NULL, IRQF_SHARED, "VENC-ISR", &d->eng[t])) {
			pr_err("microcam_venc: dev %u: interrupt %u not had\n", d->id, w.v);
			return 0;
		}
		d->irq_line = w.v;
		return 0;
	}
	memset(d->qp[t], 0, sizeof(d->qp[t]));
	d->qp[t][0] = 0x18;
	d->qp[t][1] = 1;
	if (dev_get(d, t, DEV_QP_LIMITS, d->qp[t])) {
		r = E_NOT_CONFIG;
		goto fail;
	}
	cb[0] = 0xc;
	cb[1] = 1;
	cb[2] = (u32)venc_event;
	if (dev_set(d, t, DEV_EVENT_CB, cb)) {
		r = E_NOT_CONFIG;
		goto fail;
	}
	cb[2] = (u32)venc_reset_cb;
	if (dev_set(d, t, DEV_RESET_CB, cb)) {
		r = E_NOT_CONFIG;
		goto fail;
	}
	return 0;
fail:
	mhal[t]->destroy_dev(d->hdev[t]);
	d->hdev[t] = NULL;
	return r;
}

/* every channel stopped and destroyed, the engines' devices and the mi_sys device gone (spec §3.4) */
static int destroy_device(struct venc_dev *d)
{
	int i, round, r = 0;
	bool clean;
	u32 t;

	for (t = 0; t < 3; t++) {
		if (!d->eng_on[t] || !d->running)
			continue;
		for (round = 0; round < 4; round++) {
			clean = true;
			for (i = 0; i < SLOTS; i++) {
				struct venc_chn *c = d->slot[i];

				if (!c)
					continue;
				if (c->started && (r = chn_stop(d->id, c->id)))
					clean = false;
				if (c->created && (r = chn_destroy(d->id, c->id)))
					clean = false;
			}
			if (clean)
				break;
			msleep(1000);
		}
		d->running = false;
		if (r) {
			pr_err("microcam_venc: dev %u: mi_sys device not stopped\n", d->id);
			return E_NOT_CONFIG;
		}
	}
	if (d->irq_line) {
		free_irq(d->irq_line, &d->eng[ENG_JPE]);
		d->irq_line = 0;
	}
	for (t = 0; t < 3; t++) {
		if (!d->hdev[t])
			continue;
		if (mhal[t]->destroy_dev(d->hdev[t])) {
			pr_err("microcam_venc: dev %u: engine not removed\n", d->id);
			return E_NOT_CONFIG;
		}
		d->hdev[t] = NULL;
	}
	if (d->mi_created) {
		if (mi_sys_UnRegisterDev(d->sys)) {
			pr_err("microcam_venc: dev %u: mi_sys device not removed\n", d->id);
			return E_NOT_CONFIG;
		}
		d->sys = NULL;
		/* differs: the vendor's frees the states of channels 0..16 only and loses those of 17..32 (spec §3.4) */
		for (i = 0; i < CHNS; i++) {
			struct venc_chn *c = d->chns[i];

			if (!c)
				continue;
			if (c->poll)
				MI_COMMON_PollRelease(&c->poll);
			spin_lock_irq(&irq);
			d->chns[i] = NULL;
			spin_unlock_irq(&irq);
			kfree(c);
		}
		d->mi_created = false;
	}
	return 0;
}

int dev_init(u32 id, u32 w, u32 h)
{
	struct venc_dev *d;
	u32 dw, dh, i;
	int r;

	if (id >= DEVS)
		return E_DEVID;
	d = &devs[id];
	if (d->inited)
		return E_NOT_PERM;
	memset(d, 0, offsetof(struct venc_dev, lock));
	d->id = id;
	dw = id < 2 ? max_h26x_width : max_jpe_width;
	dh = id < 2 ? max_h26x_height : max_jpe_height;
	d->max_w = dw;
	d->max_h = dh;
	if (w * h < 0xe1000)
		pr_warn("microcam_venc: dev %u: size %ux%u below the least, %ux%u taken\n",
			id, w, h, dw, dh);
	else if (w * h <= dw * dh) {
		d->max_w = w;
		d->max_h = h;
	} else
		pr_warn("microcam_venc: dev %u: size %ux%u past the most, %ux%u taken\n",
			id, w, h, dw, dh);
	for (i = 0; i < ARRAY_SIZE(engines); i++)
		if (engines[i].dev == id && create_mi_device(d, engines[i].type))
			goto fail;
	for (i = 0; i < ARRAY_SIZE(engines); i++)
		if (engines[i].dev == id && (r = create_mhal_device(d, engines[i].type)))
			goto fail;
	if (d->mi_created)
		proc_register(d);
	d->inited = true;
	return 0;
fail:
	destroy_device(d);
	return E_NOT_CONFIG;
}

int dev_deinit(u32 id)
{
	struct venc_dev *d = &devs[id];
	int r;

	if (!d->inited)
		return E_NOT_PERM;
	r = destroy_device(d);
	if (!r)
		d->inited = false;
	return r;
}

/* the process init / exit of the vendor's: not counted, any file's close takes every device down (spec §1.1) */
static void venc_init(void)
{
	if (inited)
		return;
	inited = true;
}

void venc_deinit(void)
{
	u32 i;

	exiting = true;
	for (i = 0; i < DEVS; i++)
		dev_deinit(i);
	inited = false;
	exiting = false;
}

/* ---- /dev/mi_venc ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k, u32 len)
{
	switch (nr) {
	case 0:
	case 1:
		return E_SUPPORT;
	case 0x44:
	case 0x46:
	case 0x47:
		return 0x1f;
	case 0x53:
		return dev_init(k[0], k[1], k[2]);
	case 0x54:
		if (k[0] >= DEVS)
			return E_DEVID;
		wait_reading(k[0], -1);
		return dev_deinit(k[0]);
	}
	return chn_dispatch(nr, k, len);
}

/* the largest payload: GetHeadRecord's 0x50, the custom-map calls', the RC parameters' 0x40; InsertUserData's bytes
 * come from the user pointer it names */
#define PAYLOAD_MAX	0x100

static long venc_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0x54 || nr == 0x15)
		return -EIO;
	if (!arg) {
		/* a call without its payload: Set / GetModParam and the three stubs read none and answer as with one; the
		 * vendor's other handlers read address 0, ours answer NULL_PTR */
		if (nr > 1 && nr != 0x44 && nr != 0x46 && nr != 0x47)
			return E_NULL;
		return dispatch(nr, NULL, 0);
	}
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) || ((_IOC_DIR(cmd) & _IOC_WRITE) && !w.len))
		return -EINVAL;
	k = kzalloc(max_t(u32, ALIGN(w.len, 8), PAYLOAD_MAX), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(k);
		return -EFAULT;
	}
	mutex_lock(&api);
	ret = dispatch(nr, k, w.len);
	mutex_unlock(&api);
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

/* the device frame takes a file open for reading and writing only */
static int venc_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	venc_init();
	mutex_unlock(&api);
	return 0;
}

static int venc_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	wait_reading(-1, -1);
	venc_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations venc_fops = {
	.owner = THIS_MODULE,
	.open = venc_open,
	.unlocked_ioctl = venc_ioctl,
	.release = venc_release,
};

static struct miscdevice venc_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_venc",
	.fops = &venc_fops,
	.mode = 0660,
};

static int __init microcam_venc_init(void)
{
	int i, r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, in_check) != 0x1c ||
		     offsetof(struct pass, own_thread) != 0x30 || offsetof(struct pass, in_caps) != 0x40 ||
		     offsetof(struct pass, unbind_in_after) != 0x54 || offsetof(struct pass, unbind_out) != 0x60 ||
		     offsetof(struct pass, frc_changed) != 0x80 || offsetof(struct pass, tasks) != 0x8c);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, sram) != 0x2c);
	BUILD_BUG_ON(sizeof(struct rec) != 0x50 || offsetof(struct rec, pa) != 0x20 || offsetof(struct rec, len) != 0x2c ||
		     offsetof(struct rec, qp) != 0x30 || offsetof(struct rec, in) != 0x40);
	BUILD_BUG_ON(sizeof(struct enc_desc) != 0xd0 || offsetof(struct enc_desc, y) != 0x28 ||
		     offsetof(struct enc_desc, c) != 0x40 || offsetof(struct enc_desc, out) != 0x68 ||
		     offsetof(struct enc_desc, out_len) != 0x78 || offsetof(struct enc_desc, flush) != 0x94 ||
		     offsetof(struct enc_desc, gradient) != 0x9c || offsetof(struct enc_desc, qp) != 0xa4 ||
		     offsetof(struct enc_desc, sram) != 0xb0 || offsetof(struct enc_desc, sram_size) != 0xbc ||
		     offsetof(struct enc_desc, imi) != 0xc8);
	BUILD_BUG_ON(sizeof(struct enc_done) != 0x58 || offsetof(struct enc_done, bytes) != 0x18 ||
		     offsetof(struct enc_done, intra) != 0x3c || offsetof(struct enc_done, ref) != 0x4c ||
		     offsetof(struct enc_done, qp) != 0x54);
	BUILD_BUG_ON(offsetof(struct buf_info, layout) != 0x34 || offsetof(struct buf_info, phy) != 0x48 ||
		     offsetof(struct buf_info, size) != 0x6c || offsetof(struct buf_info, gradient) != 0x78 ||
		     offsetof(struct buf_info, crop_w) != 0x80);
	for (i = 0; i < DEVS; i++) {
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].reset_q);
		devs[i].en_recover = 1;
	}
	/* mi_sys puts the devices' files in it */
	venc_dir = proc_mkdir("mi_modules/mi_venc", NULL);
	if (!venc_dir)
		return -ENOENT;
	r = misc_register(&venc_misc);
	if (r) {
		proc_remove(venc_dir);
		return r;
	}
	return 0;
}

static void __exit microcam_venc_exit(void)
{
	misc_deregister(&venc_misc);
	mutex_lock(&api);
	venc_deinit();
	mutex_unlock(&api);
	proc_remove(venc_dir);
}

module_init(microcam_venc_init);
module_exit(microcam_venc_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: H.264 / H.265 / JPEG encoder driver in place of mi_venc");
