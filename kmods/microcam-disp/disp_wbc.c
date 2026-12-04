// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_disp: the write-back DMA (spec §4.12). It writes what a device shows back to memory, offered as the output
 * port of one more mi_sys device so another module can bind to it: one WBC object, id 0; the DMA always runs «source
 * device → the other device». Its mi_sys device is registered by whichever comes first, EnableWBC (module 0x23, with the
 * dumpframe command) or DeviceAttach (module 0xF, device 3).
 */
#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/sched.h>
#include <linux/jiffies.h>
#include "disp.h"

#define WAIT_TICKS	1000

static int wbc_dumpframe(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

/* ---- the frame cycle (spec §4.12.5), on mi_sys's asynchronous thread ---- */

/* one NV12 output of the target size when the DMA is on */
static int wbc_poll(void *cmdq, u8 *conf, void *unused, void *usr)
{
	int r = BAD;

	mutex_lock(&wbc.lock);
	conf[4] = 0;
	if (wbc.dma && wbc.enabled) {
		conf[4] = 1;
		*(u32 *)(conf + 0x18) = 1;
		*(u16 *)(conf + 0x30) = wbc.w;
		*(u16 *)(conf + 0x32) = wbc.h;
		*(u32 *)(conf + 0x34) = 0;
		*(u32 *)(conf + 0x38) = FMT_NV12;
		*(u32 *)(conf + 0x3c) = 0;
		r = 0;
	}
	mutex_unlock(&wbc.lock);
	return r;
}

/* 0 the buffer is the DMA's, 2 not now, 3 dropped */
static int wbc_enqueue(void *cmdq, u32 *task, void *usr)
{
	struct buf_info *b = (struct buf_info *)task[0x34 / 4];
	int r = 2;

	mutex_lock(&wbc.lock);
	if (!wbc.dma || !wbc.enabled) {
		r = 3;
		goto out;
	}
	if (wbc.fired)
		goto out;
	if (wbc.changed) {
		struct dma_attr a = {
			.in_kind = wbc.src_kind != 1, .in_fmt = 0x37, .in_w = wbc.src_w, .in_h = wbc.src_h,
			.out_access = 1, .out_fmt = wbc.fmt, .out_w = wbc.w, .out_h = wbc.h,
		};

		MHAL_DISP_DmaSetAttr(wbc.dma, &a);
		wbc.changed = false;
	}
	if (b) {
		struct dma_buf db = { .on = 1, .phy = { b->f.phy[0], b->f.phy[1] },
				      .stride = { b->f.stride[0], b->f.stride[1] } };
		struct reg_flip f = { 1, cmdq };

		if (tracing)
			pr_info("microcam_disp: wbc buffer Y %llx UV %llx\n", b->f.phy[0], b->f.phy[1]);
		MHAL_DISP_DmaSetBufferAttr(wbc.dma, &db);
		MHAL_DISP_SetRegFlipConfig(wbc.dma, &f);
		task[2] = wbc.isrs;
		wbc.fired = task;
		r = 0;
	}
out:
	mutex_unlock(&wbc.lock);
	return r;
}

static int wbc_barrier(void *cmdq, u32 *task, void *usr)
{
	struct reg_cfg w = { 0, cmdq };

	MHAL_DISP_SetRegWaitDoneConfig(wbc.dma, &w);
	return 0;
}

/* a buffer written is handed on one DMA frame later: 0 still the DMA's, 1 done */
static int wbc_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct cmdq *q = cmdq;
	char path[0xa0];

	mutex_lock(&wbc.lock);
	if (!wbc.dma || wbc.unbound) {
		if (wbc.spare == task)
			wbc.spare = NULL;
		if (wbc.fired == task)
			wbc.fired = NULL;
		if (wbc.shown == task)
			wbc.shown = NULL;
		mutex_unlock(&wbc.lock);
		return 1;
	}
	if (wbc.fired && wbc.fired[2] < wbc.isrs) {
		if (!q) {
			wbc.shown = wbc.fired;
			wbc.fired = NULL;
		} else {
			u16 fence = 0;
			u8 busy;

			q->read_dummy(q, &fence);
			if ((u16)(fence - (u16)wbc.fired[0x54 / 4]) < 0x8000) {
				wbc.shown = wbc.fired;
				wbc.fired = NULL;
			} else {
				q->check_busy(q, &busy);	/* diagnostics only */
			}
		}
	}
	if (task == wbc.spare || task == wbc.fired || task == wbc.shown) {
		mutex_unlock(&wbc.lock);
		return 0;
	}
	wbc.fps_count++;
	if (time_after(jiffies, wbc.fps_since + HZ)) {
		wbc.fps = wbc.fps_count;
		wbc.fps_count = 0;
		wbc.fps_since = jiffies;
	}
	if (wbc.shown && wbc.dump_next) {
		struct buf_info *b = (struct buf_info *)wbc.shown[0x34 / 4];

		wbc.dump_next = false;
		snprintf(path, sizeof(path), "%s/dump_disp_wbc%d_size%u_%hu_frame.yuv", wbc.dump_dir, 0, b->f.stride[0],
			 b->f.h);
		dump_frame(b, path);
	}
	mutex_unlock(&wbc.lock);
	return 1;
}

irqreturn_t wbc_isr(int irq, void *w)
{
	struct irq_flag f = { };

	if (!wbc.dma)
		return IRQ_HANDLED;
	MHAL_DISP_GetDmaIrqFlag(wbc.dma, &f);
	if (f.flag & f.mask) {
		MHAL_DISP_ClearDmaInterrupt(wbc.dma, &f);
		wbc.isrs++;
		if (wbc.sys)
			mi_sys_NotifyWakeupISREvent(wbc.sys, 0);
	}
	return IRQ_HANDLED;
}

static int wbc_done(void *cmdq, u32 *task, void *usr)
{
	return 1;
}

static u8 wbc_own_thread(void *mdev, void *graph, void *usr)
{
	return 1;
}

static u8 wbc_reject(void *pass, u32 id, u32 *size, void *usr)
{
	if (size)
		*size = 0x20000;
	return 0;
}

static int wbc_caps(void *mdev, u32 *self, u32 *peer, u32 *c, void *usr)
{
	c[3] = 0x11;
	return 0;
}

static int wbc_nothing(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

/* ---- /proc/mi_modules/mi_disp/mi_wbc0 (spec §4.13) ---- */

static int wbc_show(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "================================wbc%d=============================\n", dev);
	h.print(h, "%15s%15s%15s\n", "irqnum", "isrcnt", "irq enable");
	h.print(h, "%15d%15d%15d\n", wbc.irq, wbc.isrs, wbc.irq_on);
	h.print(h, "%15s%15s%15s%15s%15s%15s\n", "src dev", "srcw", "srch", "src type", "targetW", "targetH");
	h.print(h, "%15d%15d%15d%15d%15d%15d\n", wbc.src_dev, wbc.src_w, wbc.src_h, wbc.src_kind, wbc.w, wbc.h);
	h.print(h, "%15s%15s%15s\n", "OnScreenTask", "FiredTask", "fps");
	h.print(h, "%15p", wbc.shown);
	h.print(h, "%15p", wbc.fired);
	h.print(h, "%15d\n", wbc.fps);
	return 0;
}

static int wbc_empty(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int wbc_help(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "Dumpframe: echo dumpframe [path] > /proc/mi_modules/mi_disp/mi_wbc%d\n", dev);
	return 0;
}

static struct dumps wbc_dumps = { wbc_show, wbc_empty, wbc_empty, wbc_empty, wbc_help };

/* differs: another device id is refused; the vendor's stops the kernel (BUG_ON) */
static int wbc_dumpframe(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	if (dev)
		return BAD;
	if (argc < 2) {
		h.print(h, "Unsupport command count: %d.\n", argc);
		return BAD;
	}
	strscpy(wbc.dump_dir, argv[1], sizeof(wbc.dump_dir));
	wbc.dump_next = true;
	h.print(h, "dumpframe WBC:%d\n", 0);
	return 0;
}

/* ---- the WBC device and DMA ---- */

/* the mi_sys device registered as module `mod`, device `dev`, and the DMA made; the handle of a device registered
 * before is overwritten, as the vendor's does */
void wbc_register(u32 mod, u32 dev)
{
	static struct dev_info info;

	memset(&info, 0, sizeof(info));
	info.mod = mod;
	info.dev = dev;
	info.out_ports = info.chns = info.passes = 1;
	info.pass[0] = (struct pass){
		.out_enqueue = wbc_enqueue, .out_barrier = wbc_barrier, .out_check = wbc_check, .out_dequeue = wbc_done,
		.out_poll = wbc_poll, .own_thread = (void *)wbc_own_thread, .reject_cmdq = wbc_reject,
		.out_caps = wbc_caps, .bind_out = wbc_nothing, .unbind_out = wbc_nothing,
	};
	wbc.sys = mi_sys_RegisterDev(&info, &wbc, &wbc_dumps, disp_dir);
	if (!wbc.sys)
		return;
	if (mod == MOD_WBC)
		mi_sys_RegistCommand("dumpframe", 1, wbc_dumpframe, wbc.sys);
	MHAL_DISP_DmaCreateInstance(&mem_hooks, 0, &wbc.dma);
	if (wbc.dma)
		reg_path(wbc.dma, 1);
}

/* the DMA's interrupt, once */
static void wbc_irq(void)
{
	if (!wbc.dma || wbc.irq_on || MHAL_DISP_GetDmaIrq(wbc.dma, &wbc.irq) != MHAL_OK ||
	    request_irq(wbc.irq, wbc_isr, IRQ_FLAGS, "mi_disp_wbc_isr", &wbc))
		return;
	MHAL_DISP_EnableDmaIrq(wbc.dma, wbc.irq, 1);
	wbc.irq_on = true;
}

static void wbc_irq_off(void)
{
	if (!wbc.irq_on)
		return;
	MHAL_DISP_EnableDmaIrq(wbc.dma, wbc.irq, 0);
	free_irq(wbc.irq, &wbc);
	wbc.irq_on = false;
}

/* the DMA from device `src` to the other one */
static struct dma_pair pair(u32 src)
{
	return (struct dma_pair){ devs[src].ctx, devs[!src].ctx };
}

static void wbc_ports(bool on)
{
	if (!wbc.sys)
		return;
	if (on) {
		mi_sys_EnableChannel(wbc.sys, 0);
		mi_sys_EnableOutputPort(wbc.sys, 0, 0, 0);
	} else {
		mi_sys_DisableOutputPort(wbc.sys, 0, 0, 0);
		mi_sys_DisableChannel(wbc.sys, 0);
	}
}

/* wait for the DMA's buffers to come back, up to `n` jiffies */
static void wbc_drain(u32 n, bool shown_too)
{
	while ((wbc.fired || (shown_too && wbc.shown)) && --n)
		schedule_timeout_interruptible(1);
}

/* device `src` mirrored onto `dst` through the DMA (spec §4.12.4); 0 also when no DMA could be made */
int disp_attach(u32 src, u32 dst, u32 *mode)
{
	struct disp_dev *s, *d;
	struct layer *y, *pick = NULL;
	u16 w, h;
	int r = BAD;

	if (src >= DEVS || dst >= DEVS || !devs[src].ctx || !devs[dst].ctx)
		return BAD;
	s = &devs[src];
	d = &devs[dst];
	mutex_lock(&s->lock);
	if (d != s)
		mutex_lock(&d->lock);
	if (!s->enabled || !d->enabled || list_empty(&d->layers) || list_empty(&s->layers))
		goto out;
	timing_size(src, &w, &h);
	if (!w || !h)
		goto out;
	wbc.src_w = w;
	wbc.src_h = h;
	list_for_each_entry(y, &d->layers, node)
		if (!(y->id & ~2u)) {
			pick = y;
			break;
		}
	if (!wbc.dma)
		wbc_register(MOD_DISP, 3);
	if (pick && wbc.dma && pick->ports[0].inst) {
		struct dma_pair pp = { s->ctx, d->ctx };

		mutex_lock(&wbc.lock);
		wbc.src_kind = !(*mode & ~2u);
		wbc.w = pick->ports[0].src_w;
		wbc.h = pick->ports[0].src_h;
		wbc.fmt = FMT_NV12;
		wbc.attr_set = wbc.changed = true;
		wbc.src_dev = src;
		MHAL_DISP_DmaBind(wbc.dma, &pp);
		wbc_irq();
		wbc.enabled = true;
		wbc.unbound = false;
		mutex_unlock(&wbc.lock);
		wbc_ports(true);
	}
	r = 0;
out:
	if (d != s)
		mutex_unlock(&d->lock);
	mutex_unlock(&s->lock);
	return r;
}

int disp_detach(u32 src, u32 dst)
{
	if (src >= DEVS || dst >= DEVS)
		return BAD;
	mutex_lock(&wbc.lock);
	wbc_ports(false);
	wbc.enabled = false;
	mutex_unlock(&wbc.lock);
	wbc_drain(999, false);
	mutex_lock(&wbc.lock);
	if (wbc.dma) {
		struct dma_pair pp = { devs[src].ctx, devs[dst].ctx };

		reg_path(wbc.dma, 0);
		wbc_irq_off();
		MHAL_DISP_DmaUnBind(wbc.dma, &pp);
		reg_path(wbc.dma, 1);
		wbc.unbound = true;
	}
	mutex_unlock(&wbc.lock);
	wbc_drain(WAIT_TICKS, true);
	return 0;
}

/* differs: only id 0 is taken; the vendor's compares the id signed, so a negative one writes before the object, into
 * layer 3's state */
int disp_wbc_set_source(u32 id, u32 *src)
{
	u16 w, h;

	if (id || src[1] >= DEVS || !devs[src[1]].enabled)
		return BAD;
	mutex_lock(&wbc.lock);
	timing_size(src[1], &w, &h);
	wbc.src_w = w;
	wbc.src_h = h;
	wbc.src_kind = src[0];
	wbc.src_dev = src[1];
	wbc.source_set = true;
	mutex_unlock(&wbc.lock);
	return 0;
}

int disp_wbc_get_source(u32 id, u32 *src)
{
	if (id)
		return BAD;
	mutex_lock(&wbc.lock);
	src[0] = wbc.src_kind;
	src[1] = wbc.src_dev;
	mutex_unlock(&wbc.lock);
	return 0;
}

/* no up-scaling */
int disp_wbc_set_attr(u32 id, u32 *a)
{
	int r = BAD;

	if (id)
		return BAD;
	mutex_lock(&wbc.lock);
	if (wbc.source_set && a[0] <= wbc.src_w && a[1] <= wbc.src_h) {
		wbc.w = a[0];
		wbc.h = a[1];
		wbc.fmt = a[2];
		wbc.attr_set = wbc.changed = true;
		r = 0;
	}
	mutex_unlock(&wbc.lock);
	return r;
}

int disp_wbc_get_attr(u32 id, u32 *a)
{
	if (id)
		return BAD;
	mutex_lock(&wbc.lock);
	a[0] = wbc.w;
	a[1] = wbc.h;
	a[2] = wbc.fmt;
	mutex_unlock(&wbc.lock);
	return 0;
}

/* 0 also when no DMA could be made, as the vendor's */
int disp_wbc_enable(u32 id)
{
	struct dma_pair pp;

	if (id)
		return BAD;
	mutex_lock(&wbc.lock);
	if (!wbc.attr_set) {
		mutex_unlock(&wbc.lock);
		return BAD;
	}
	if (!wbc.dma)
		wbc_register(MOD_WBC, 0);
	if (wbc.dma && wbc.src_dev < DEVS) {
		pp = pair(wbc.src_dev);
		MHAL_DISP_DmaBind(wbc.dma, &pp);
		wbc_irq();
		wbc_ports(true);
		wbc.enabled = true;
		wbc.unbound = false;
	}
	mutex_unlock(&wbc.lock);
	return 0;
}

int disp_wbc_disable(u32 id)
{
	struct dma_pair pp;

	if (id)
		return BAD;
	mutex_lock(&wbc.lock);
	wbc_ports(false);
	wbc.enabled = false;
	mutex_unlock(&wbc.lock);
	wbc_drain(999, false);
	mutex_lock(&wbc.lock);
	if (wbc.dma && wbc.src_dev < DEVS) {
		pp = pair(wbc.src_dev);
		reg_path(wbc.dma, 0);
		wbc_irq_off();
		MHAL_DISP_DmaUnBind(wbc.dma, &pp);
		reg_path(wbc.dma, 1);
		wbc.unbound = true;
	}
	mutex_unlock(&wbc.lock);
	wbc_drain(WAIT_TICKS, true);
	return 0;
}

/* the module going down: the DMA unbound and destroyed, its mi_sys device unregistered */
void wbc_down(void)
{
	struct dma_pair pp;

	mutex_lock(&wbc.lock);
	if (wbc.irq_on) {
		MHAL_DISP_EnableDmaIrq(wbc.dma, wbc.irq, 0);
		free_irq(wbc.irq, &wbc);
		wbc.irq_on = false;
	}
	if (wbc.dma) {
		if (wbc.enabled && wbc.src_dev < DEVS) {
			pp = pair(wbc.src_dev);
			reg_path(wbc.dma, 0);
			MHAL_DISP_DmaUnBind(wbc.dma, &pp);
			reg_path(wbc.dma, 1);
			wbc.enabled = false;
		}
		MHAL_DISP_DmaDestoryInstance(wbc.dma);
		wbc.dma = NULL;
	}
	mutex_unlock(&wbc.lock);
	if (wbc.sys) {
		mi_sys_UnRegisterDev(wbc.sys);
		wbc.sys = NULL;
	}
}
