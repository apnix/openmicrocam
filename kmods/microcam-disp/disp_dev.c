// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_disp: our display driver in place of the vendor mi_disp.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/mi_disp-mi_hdmi.md §4 («spec»); mhal's side: mhal-disp.md.
 *
 * Interface: the vendor one. `/dev/mi_disp` takes the same 53 ioctls in the same 16-byte wrapper with the same payloads,
 * checks and answers (spec §4.7, §5), so libmi_disp and any program written for it work unchanged. Two display devices,
 * four video layers and their input ports; each device is an mi_sys device (module 0xF, 17 channels) whose input tasks
 * flip frames to mhal, paced by the device's vsync interrupt (disp_frames.c); the write-back DMA is offered as the output
 * port of a third mi_sys device (disp_wbc.c); BT656 / BT1120 panels take their set-up from SYSCFG (disp_panel.c); the
 * device files /proc/mi_modules/mi_disp/mi_disp0 and mi_disp1 show and take the same as the vendor's (disp_proc.c).
 * The first open of the device file brings the module up, the last close takes it down (spec §4.1, §4.3, §4.4).
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal, mi_sys and mi_gfx alone,
 * but where noted «differs».
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/sched.h>
#include "disp.h"

MICROCAM_MEMZERO

static int thread_priority = 98;
module_param(thread_priority, int, 0444);
MODULE_PARM_DESC(thread_priority, "set disp work thread priority");

struct disp_dev devs[DEVS];
struct layer layers[LAYERS];
struct wbc wbc;
struct sram_req sram_req;
u16 rotating;
struct rotate_buf rot_bufs[LAYERS][PORTS];
bool tracing;
struct proc_dir_entry *disp_dir;

static DEFINE_MUTEX(gate);	/* every call, and the files' opens and closes; mi_sys's callbacks and procfs run beside it */
static u8 users;		/* opens that brought the module up or counted on it */

/* ---- where mhal takes memory ---- */

static int mma_alloc(const char *owner, u32 size, u64 *phy)
{
	return mi_sys_MMA_Alloc(NULL, owner ? owner : "disp-mhal", size, phy);
}

static int mma_free(u64 phy)
{
	return mi_sys_MMA_Free(phy);
}

struct mem_hooks mem_hooks = { mma_alloc, mma_free };

/* ---- timings (spec §4.6.4) ---- */

/* MI output timing → mhal's; past USER, 1080P60 */
static const u8 mhal_timings[T_USER + 1] = {
	0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x0e, 0x0d, 0x07, 0x08, 0x04, 0x05, 0x06, 0x09, 0x0c, 0x0b, 0x0c,
	0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x22, 0x23, 0x1b, 0x24, 0x1c,
	0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x25, 0x26,
};
/* frames per second of an MI timing, for the frame period */
static const u8 timing_fps[T_USER] = {
	25, 30, 25, 30, 60, 50, 60, 50, 50, 60, 24, 25, 30, 50, 60, 50, 60, 60, 60, 60,
	60, 60, 60, 60, 60, 30, 60, 60, 30, 50, 60, 60, 25, 30, 60, 60, 30, 60, 30, 30,
};

/* the active size of the timing device `dev` outputs; 0 × 0 when unknown */
int timing_size(u32 dev, u16 *w, u16 *h)
{
	static const struct { u8 from, to; u16 w, h; } sizes[] = {
		{ 0, 0, 720, 576 }, { 1, 1, 720, 480 }, { 2, 2, 960, 576 }, { 3, 3, 960, 480 }, { 4, 4, 720, 480 },
		{ 5, 5, 720, 576 }, { 6, 6, 720, 480 }, { 7, 7, 720, 576 }, { 8, 9, 1280, 720 }, { 10, 16, 1920, 1080 },
		{ 17, 17, 640, 480 }, { 18, 18, 800, 600 }, { 19, 19, 1024, 768 }, { 20, 20, 1280, 1024 },
		{ 21, 21, 1366, 768 }, { 22, 22, 1440, 900 }, { 23, 23, 1280, 800 }, { 24, 24, 1680, 1050 },
		{ 25, 25, 1920, 2160 }, { 26, 26, 1600, 1200 }, { 27, 27, 1920, 1200 }, { 28, 30, 2560, 1440 },
		{ 31, 31, 2560, 1600 }, { 32, 34, 3840, 2160 }, { 35, 36, 1920, 1080 }, { 37, 38, 1280, 720 },
		{ 39, 39, 3840, 2160 },
	};
	u32 t, i;

	*w = *h = 0;
	if (dev >= DEVS)
		return 0;
	t = devs[dev].timing;
	if (t == T_USER) {
		*w = devs[dev].sync.hact;
		*h = devs[dev].sync.vact;
		return 0;
	}
	for (i = 0; i < ARRAY_SIZE(sizes); i++)
		if (t >= sizes[i].from && t <= sizes[i].to) {
			*w = sizes[i].w;
			*h = sizes[i].h;
		}
	return 0;
}

/* register writes of device context `ctx`: 0 at once by the CPU, 1 batched into the CMDQ */
void reg_path(void *ctx, u32 kind)
{
	struct reg_cfg c = { kind, NULL };

	MHAL_DISP_SetRegAccessConfig(ctx, &c);
}

/* the mi_sys channel of a port (spec §4.9.2): ports of layers 0 / 2 by their id, of layers 1 / 3 channel 16; the
 * vendor's gives the ports 1–15 of layers 1 / 3, which do not exist, channel 0 */
u32 port_chn(u32 l, u32 p)
{
	if (!(l & 1))
		return p;
	return p ? 0 : 16;
}

static struct port *port_at(u32 l, u32 p)
{
	return l < LAYERS && p < PORTS ? &layers[l].ports[p] : NULL;
}

/* ---- up and down (spec §4.3, §4.4) ---- */

static void dev_defaults(struct disp_dev *d)
{
	int i;

	memset(d, 0, sizeof(*d));
	mutex_init(&d->lock);
	init_waitqueue_head(&d->vsync_q);
	INIT_LIST_HEAD(&d->layers);
	d->bg = 0x800080;
	for (i = 0; i < INTFS; i++) {
		d->csc[i][0] = 3;
		d->csc[i][1] = d->csc[i][2] = d->csc[i][3] = d->csc[i][4] = 50;
	}
}

static u8 own_thread(void *mdev, void *graph, void *usr)
{
	return 1;
}

static int bypass(u32 word, u32 id, void *usr)
{
	return 1;
}

static u8 reject_cmdq(void *pass, u32 id, u32 *size, void *usr)
{
	if (size)
		*size = 0x40000;
	return 0;
}

static int done(void *cmdq, u32 *task, void *usr)
{
	return 1;
}

static int out_done(void *cmdq, u32 *task, u32 ms, void *usr)
{
	return 1;
}

static int caps(void *mdev, u32 *self, u32 *peer, u32 *c, void *usr)
{
	c[3] = 0x11;	/* FRAME_BASE, its only bind */
	return 0;
}

static int nothing(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

static int sram(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep)
{
	*need = sram_req.need;
	*size = sram_req.size;
	*keep = sram_req.keep;
	return 0;
}

static u8 sram_preempt(void)
{
	return sram_req.preempt;
}

static u8 sram_move(void)
{
	return sram_req.movable;
}

/* the device's IRQ through `get` / `en`, served by `isr`; a request mhal will not enable is freed again. The lines are
 * shared: fbdev serves the vsync too, and both devices' LCD interrupts come on one line */
static bool irq_up(struct disp_dev *d, u8 (*get)(void *, u32 *), u8 (*en)(void *, u32, u8), irq_handler_t isr,
		   u32 *irq, char *name)
{
	if (get(d->ctx, irq) != MHAL_OK || request_irq(*irq, isr, IRQ_FLAGS, name, d))
		return false;
	if (en(d->ctx, *irq, 1) == MHAL_OK)
		return true;
	free_irq(*irq, d);
	return false;
}

/* the first open brings everything up, later ones only count; a failure leaves what was done and the count at 0, as
 * the vendor's does (an open succeeds all the same) */
static int disp_up(void)
{
	static struct dev_info info;
	struct reg_flip flip = { 1, NULL };
	u32 i, j, *item;
	u32 mm[5];
	struct { u32 flags, size; void *data; } pq = { 1 };

	if (users) {
		users++;
		return 0;
	}
	for (i = 0; i < DEVS; i++)
		dev_defaults(&devs[i]);
	for (i = 0; i < LAYERS; i++) {
		memset(&layers[i], 0, sizeof(layers[i]));
		mutex_init(&layers[i].lock);
		for (j = 0; j < PORTS; j++)
			mutex_init(&layers[i].ports[j].lock);
	}
	mutex_init(&wbc.lock);
	panel_table();
	for (i = 0; i < 2; i++) {
		item = NULL;
		MI_SYSCFG_GetMmapInfo(i ? "E_MMAP_ID_XC_MLOAD" : "E_MMAP_ID_XC_MAIN_FB", &item);
		if (item) {
			memcpy(mm, item, sizeof(mm));
			MHAL_DISP_InitMmapConfig(i, mm);
		}
	}
	pq.data = MI_SYSCFG_GetPqTbl(&pq.size);
	if (pq.data)
		MHAL_DISP_DeviceSetPqConfig(NULL, &pq);	/* the device argument 0, as the vendor's */

	for (i = 0; i < DEVS; i++) {
		struct disp_dev *d = &devs[i];

		d->id = i;
		memset(&info, 0, sizeof(info));
		info = (struct dev_info){
			.mod = MOD_DISP, .dev = i, .in_ports = 1, .out_ports = 1, .chns = DEV_CHNS, .passes = 1,
			.priority = thread_priority, .sram = sram, .sram_preempt = sram_preempt, .sram_move = sram_move,
		};
		info.pass[0] = (struct pass){
			.in_pre = frame_pre, .in_enqueue = frame_enqueue, .in_barrier = frame_barrier,
			.in_check = frame_check, .in_dequeue = done, .out_check = out_done, .out_dequeue = done,
			.own_thread = (void *)own_thread, .reject_cmdq = reject_cmdq, .barrier_bypass = bypass,
			.in_caps = caps, .out_caps = caps, .bind_in = frame_bind, .unbind_in = frame_unbind,
			.bind_out = nothing, .unbind_out = nothing, .tasks = 0x33,
		};
		d->sys = mi_sys_RegisterDev(&info, d, &disp_dumps, disp_dir);
		if (!d->sys)
			return 1;
		proc_commands(d->sys);
		if (MHAL_DISP_DeviceCreateInstance(&mem_hooks, i, &d->ctx) != MHAL_OK)
			return 1;
		snprintf(d->irq_name, sizeof(d->irq_name), "mi_disp%d_isr", i);
		d->irq_on = irq_up(d, MHAL_DISP_GetDevIrq, MHAL_DISP_EnableDevIrq, vsync_isr, &d->irq, d->irq_name);
		snprintf(d->lcd_name, sizeof(d->lcd_name), "mi_disp%d_isr_lcd", i);
		d->lcd_on = irq_up(d, MHAL_DISP_GetLcdIrq, MHAL_DISP_EnableLcdIrq, lcd_isr, &d->lcd_irq, d->lcd_name);
		reg_path(d->ctx, 0);
		MHAL_DISP_SetRegFlipConfig(d->ctx, &flip);
		reg_path(d->ctx, 1);
		d->created = true;
	}
	for (i = 0; i < LAYERS; i++) {
		if (MHAL_DISP_VideoLayerCreateInstance(&mem_hooks, i, &layers[i].ctx) != MHAL_OK)
			return 1;
		layers[i].id = i;
		layers[i].created = true;
	}
	users = 1;
	return 0;
}

int disp_disable_layer(u32 l);

/* the last close takes everything down; the count stays when a step failed, so later opens find the module up */
static int disp_down(void)
{
	struct disp_dev *d;
	int err = 0;
	u32 i, j, t;

	if (users > 1) {
		users--;
		return 0;
	}
	for (i = 0; i < LAYERS; i++) {
		disp_rotate_mode(i, 0);
		for (j = 0; j < PORTS; j++)
			if (layers[i].ports[j].enabled)
				disp_disable_port(i, j);
		if (layers[i].enabled)
			disp_disable_layer(i);
	}
	wbc_down();
	for (t = 1000; (wbc.spare || wbc.fired || wbc.shown) && --t;)
		schedule_timeout_interruptible(1);
	for (i = 0; i < DEVS; i++) {
		d = &devs[i];
		if (!d->ctx)
			continue;
		if (d->lcd_on) {
			if (MHAL_DISP_EnableLcdIrq(d->ctx, d->lcd_irq, 0) == MHAL_OK) {
				free_irq(d->lcd_irq, d);
				d->lcd_on = false;
			} else {
				err = 1;
			}
		}
		if (d->irq_on) {
			if (MHAL_DISP_EnableDevIrq(d->ctx, d->irq, 0) == MHAL_OK) {
				free_irq(d->irq, d);
				d->irq_on = false;
			} else {
				err = 1;
			}
		}
		mutex_lock(&d->lock);
		if (MHAL_DISP_DeviceEnable(d->ctx, 0) == MHAL_OK)
			d->enabled = false;
		mutex_unlock(&d->lock);
	}
	/* as the vendor's: a device unregistered clears an interrupt's failure */
	for (i = 0; i < DEVS; i++) {
		d = &devs[i];
		if (!d->sys)
			continue;
		if (!mi_sys_UnRegisterDev(d->sys)) {
			d->created = false;
			d->sys = NULL;
			err = 0;
		} else {
			err = E_DISP(0x001);
		}
	}
	for (i = 0; i < DEVS; i++)
		if (devs[i].ctx) {
			if (MHAL_DISP_DeviceDestroyInstance(devs[i].ctx) == MHAL_OK)
				devs[i].ctx = NULL;
			else
				err = 1;
		}
	for (i = 0; i < LAYERS; i++)
		if (layers[i].ctx) {
			if (MHAL_DISP_VideoLayerDestoryInstance(layers[i].ctx) == MHAL_OK)
				layers[i].ctx = NULL;
			else
				err = 1;
		}
	/* only device 1's interfaces are looked at, as the vendor's: panels made for device 0 stay */
	if (devs[1].intfs & (BIT(INTF_BT656) | BIT(INTF_BT1120)))
		panels_drop();
	if (!err)
		users--;
	return err;
}

/* ---- the device (spec §4.6, §4.8.1) ---- */

static struct disp_dev *dev_up(u32 d)
{
	return d < DEVS && devs[d].ctx ? &devs[d] : NULL;
}

static int disp_switch(u32 dd, bool on)
{
	struct disp_dev *d = dev_up(dd);
	int r = BAD;

	if (!d)
		return BAD;
	mutex_lock(&d->lock);
	if (MHAL_DISP_DeviceEnable(d->ctx, on) == MHAL_OK) {
		d->enabled = on;
		r = 0;
	}
	mutex_unlock(&d->lock);
	return r;
}

/* the interface bits mhal knows each MI interface by (spec §4.6.1); BT656_H, BT656_L and unknown ones as HDMI */
static u32 mhal_intf(u32 intf)
{
	static const u32 bits[INTFS] = {
		2, 8, 4, 0x40000, 0x100000, 1, 0x10, 1, 1, 0x10000, 0x20000, 0x10000, 0x400000, 0x200000, 0x800000,
	};

	return intf < INTFS ? bits[intf] : 1;
}

/* the timings a BT656 / BT1120 output takes, as bits over timing − 6 (spec §4.6.1) */
static bool bt_timing(u32 intf, u32 t)
{
	u32 mask = intf == INTF_BT656 ? 0xc000006f : 0xe000066f;

	return t - 6 < 32 ? mask >> (t - 6) & 1 : t == T_USER;
}

struct pub_attr { u32 bg, intf, timing; struct sync_info sync; };

static int disp_set_pub(u32 dd, struct pub_attr *a)
{
	struct timing_info ti;
	struct sync_info s;
	struct disp_dev *d;
	u32 mask = 0, i, t = a->timing;
	int r = BAD;

	if (dd >= DEVS || !devs[dd].ctx)
		return BAD;
	d = &devs[dd];
	if ((a->intf == INTF_BT656 || a->intf == INTF_BT1120) && !bt_timing(a->intf, t))
		return BAD;
	mutex_lock(&d->lock);
	reg_path(d->ctx, 0);
	if (MHAL_DISP_DeviceSetBackGroundColor(d->ctx, a->bg) != MHAL_OK)
		goto out;
	for (i = 0; i < INTFS; i++)
		if (d->intfs & BIT(i))
			mask |= mhal_intf(i);
	mask |= mhal_intf(a->intf);
	/* VGA does not carry the timings from 2560x1440_30 on */
	if (t - 28 < 7 && (a->intf == 2 || (mask & 4))) {
		mask &= ~4u;
		if (!mask)
			goto out;
	}
	if (MHAL_DISP_DeviceAddOutInterface(d->ctx, mask) != MHAL_OK)
		goto out;
	memset(&s, 0, sizeof(s));
	if (a->intf - 3 > 0xb || !(0xfcb >> (a->intf - 3) & 1)) {
		s = a->sync;
		s.rsv = s.rsv2 = 0;
	} else {
		panel_sync(a->intf, t, &s);
	}
	ti.timing = t <= T_USER ? mhal_timings[t] : 0x0c;
	if (a->intf == INTF_BT656 || a->intf == INTF_BT1120)
		ti.timing = 0x26;	/* USER */
	ti.sync = &s;
	MHAL_DISP_DeviceSetOutputTiming(d->ctx, mask, &ti);
	if (a->intf == INTF_BT656 || a->intf == INTF_BT1120) {
		panels_drop();
		panel_add(dd, a->intf, t);
	}
	d->bg = a->bg;
	if ((a->intf & 0xff) < 32)
		d->intfs |= BIT(a->intf & 0xff);
	d->period = t < T_USER ? 1000000 / timing_fps[t] : 16666;
	d->timing = t;
	d->sync = s;
	r = 0;
out:
	reg_path(d->ctx, 1);
	mutex_unlock(&d->lock);
	return r;
}

/* the interface the caller sent stays in its payload: only the timing goes back, and only when that is below 15 */
static int disp_get_pub(u32 dd, struct pub_attr *a)
{
	struct disp_dev *d;
	int r = BAD;

	if (dd >= DEVS)
		return BAD;
	d = &devs[dd];
	mutex_lock(&d->lock);
	if (d->enabled) {
		a->bg = d->bg;
		if (a->intf < INTFS)
			a->timing = d->timing;
		a->sync = d->sync;
		r = 0;
	}
	mutex_unlock(&d->lock);
	return r;
}

/* `id` is a layer: the timing of the device it is bound to */
static int disp_output_timing(u32 id, u32 *timing, struct sync_info *s)
{
	struct disp_dev *d;
	int r = BAD;

	if (id >= LAYERS || layers[id].dev_id >= DEVS)
		return BAD;
	d = &devs[layers[id].dev_id];
	mutex_lock(&d->lock);
	if (d->enabled) {
		*timing = d->timing;
		*s = d->sync;
		r = 0;
	}
	mutex_unlock(&d->lock);
	return r;
}

/* ---- video layers (spec §4.8.2, §4.11) ---- */

static int disp_enable_layer(u32 l)
{
	struct layer *y;
	u32 n, p;
	int r = BAD;

	if (l >= LAYERS || !layers[l].ctx)
		return BAD;
	y = &layers[l];
	mutex_lock(&y->lock);
	if (!y->dev || y->enabled)
		goto out;
	n = (l & ~2u) ? 1 : PORTS;
	for (p = 0; p < n; p++) {
		struct port *q = &y->ports[p];

		mutex_lock(&q->lock);
		if (!q->inst) {
			if (!MHAL_DISP_InputPortCreateInstance(&mem_hooks, y->ctx, p, &q->inst) || !q->inst) {
				mutex_unlock(&q->lock);
				goto out;
			}
			if (!p)
				latch_port_off(y->dev_id, l, 0);
		}
		q->id = p;
		q->layer = y;
		mutex_unlock(&q->lock);
	}
	if (MHAL_DISP_VideoLayerEnable(y->ctx, 1)) {
		y->id = l;
		y->enabled = true;
		r = 0;
	}
out:
	mutex_unlock(&y->lock);
	return r;
}

static void rotate_bufs_free(u32 l)
{
	u32 p;

	for (p = 0; p < PORTS; p++)
		if (rot_bufs[l][p].base) {
			mi_sys_MMA_Free(rot_bufs[l][p].base);
			rot_bufs[l][p].base = rot_bufs[l][p].next = 0;
		}
}

/* rotation off without the sideband message, the rotate buffers freed, the port instances destroyed */
int disp_disable_layer(u32 l)
{
	struct layer *y;
	u32 p;
	int r = BAD;

	if (l >= LAYERS || !layers[l].ctx)
		return BAD;
	y = &layers[l];
	mutex_lock(&y->lock);
	if (y->rotate) {
		latch_port_off(y->dev_id, l, 0);
		latch_rotate_off(y->dev_id, l);
		y->rotate = 0;
		rotating &= ~BIT(l);
		if (!strcmp(mc_platform_name(), "M6") && !rotating)
			sram_req.need = false;
	}
	rotate_bufs_free(l);
	for (p = 0; p < PORTS; p++) {
		struct port *q = &y->ports[p];

		mutex_lock(&q->lock);
		if (q->enabled || (q->inst && !MHAL_DISP_InputPortDestroyInstance(q->inst))) {
			mutex_unlock(&q->lock);
			goto out;
		}
		q->inst = NULL;
		mutex_unlock(&q->lock);
	}
	if (MHAL_DISP_VideoLayerEnable(y->ctx, 0)) {
		y->enabled = false;
		r = 0;
	}
out:
	mutex_unlock(&y->lock);
	return r;
}

/* 90° / 270° ask the bound producer for tiled frames and SRAM; 180° is the 2D engine's at each frame (spec §4.11) */
int disp_rotate_mode(u32 l, u32 mode)
{
	struct layer *y;
	u32 dd, chn = (l & ~2u) ? 16 : 0;
	int r = 0;

	if (l >= LAYERS || !layers[l].ctx)
		return BAD;
	y = &layers[l];
	dd = y->dev_id;
	if (dd >= DEVS)
		return BAD;
	mutex_lock(&y->lock);
	if (!mode) {
		if (y->rotate) {
			latch_port_off(dd, l, 0);
			latch_rotate_off(dd, l);
			y->rotate = 0;
			mi_sys_SetInputPortSidebandMsg(devs[dd].sys, chn, 0, 0, 0);
			rotating &= ~BIT(l);
			if (!strcmp(mc_platform_name(), "M6") && !rotating)
				sram_req.need = false;
		}
		goto out;
	}
	if (!y->ports[0].inst && !MHAL_DISP_InputPortCreateInstance(&mem_hooks, y->ctx, 0, &y->ports[0].inst)) {
		r = BAD;
		goto out;
	}
	y->ports[0].layer = y;
	if (mode != 2) {
		/* sideband type 2: deliver tiled frames */
		mi_sys_SetInputPortSidebandMsg(devs[dd].sys, chn, 0, 0, (u64)0x40000000 << 32 | (mode & 0x3ff));
		if (!strcmp(mc_platform_name(), "M6") && !rotating)
			sram_req = (struct sram_req){ .need = true, .size = 0x7800 };
		rotating |= BIT(l);
	}
	y->rotate = mode;
out:
	mutex_unlock(&y->lock);
	return r;
}

/* a pixel format past NV12 is given to mhal as 0 and kept as sent. differs: a layer bound to no device is refused, as
 * EnableVideoLayer refuses it; the vendor's calls mhal, which reads the device's absent context and stops the kernel */
static int disp_set_layer(u32 l, struct layer_attr *a)
{
	struct layer_attr m;
	struct layer *y;
	int r = BAD;

	if (l >= LAYERS || !layers[l].ctx)
		return BAD;
	y = &layers[l];
	mutex_lock(&y->lock);
	if (!y->dev)
		goto out;
	m = *a;
	if (m.fmt > FMT_NV12)
		m.fmt = 0;
	if (MHAL_DISP_VideoLayerSetAttr(y->ctx, &m)) {
		y->win = a->win;
		y->w = a->w;
		y->h = a->h;
		y->fmt = a->fmt;
		r = 0;
	}
out:
	mutex_unlock(&y->lock);
	return r;
}

static int disp_get_layer(u32 l, struct layer_attr *a)
{
	struct layer *y;

	if (l >= LAYERS)
		return BAD;
	y = &layers[l];
	mutex_lock(&y->lock);
	*a = (struct layer_attr){ y->win, y->w, y->h, y->fmt };
	mutex_unlock(&y->lock);
	return 0;
}

/* mhal binds first; a layer already in the device's list is then refused, as the vendor's */
static int disp_bind(u32 l, u32 dd)
{
	struct layer *y, *o;
	struct disp_dev *d;
	int r = BAD;

	if (dd >= DEVS || l >= LAYERS || !devs[dd].ctx || !layers[l].ctx)
		return BAD;
	d = &devs[dd];
	y = &layers[l];
	mutex_lock(&y->lock);
	if (!MHAL_DISP_VideoLayerBind(y->ctx, d->ctx))
		goto out;
	list_for_each_entry(o, &d->layers, node)
		if (o->id == l)
			goto out;
	y->dev_id = dd;
	y->dev = d;
	list_add_tail(&y->node, &d->layers);
	r = 0;
out:
	mutex_unlock(&y->lock);
	return r;
}

/* the layer leaves the device's list, wherever it is; the bound device id stays, as the vendor's */
static int disp_unbind(u32 l, u32 dd)
{
	struct layer *y, *o, *n;
	struct disp_dev *d;
	int r = BAD;

	if (dd >= DEVS || l >= LAYERS || !devs[dd].ctx || !layers[l].ctx)
		return BAD;
	d = &devs[dd];
	y = &layers[l];
	mutex_lock(&y->lock);
	if (MHAL_DISP_VideoLayerUnBind(y->ctx, d->ctx)) {
		list_for_each_entry_safe(o, n, &d->layers, node)
			if (o->id == l) {
				list_del(&o->node);
				o->dev = NULL;
			}
		r = 0;
	}
	mutex_unlock(&y->lock);
	return r;
}

static int disp_tolerance(u32 l, u32 *ms, bool set)
{
	if (l >= LAYERS)
		return BAD;
	mutex_lock(&layers[l].lock);
	if (set)
		layers[l].tolerance = *ms;
	else
		*ms = layers[l].tolerance;
	mutex_unlock(&layers[l].lock);
	return 0;
}

/* ---- input ports (spec §4.8.3) ---- */

static int disp_port_attr(u32 l, u32 p, struct port_attr *a, bool set)
{
	struct port *q = port_at(l, p);

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (set) {
		q->win = a->win;
		q->src_w = a->src_w;
		q->src_h = a->src_h;
	} else {
		*a = (struct port_attr){ q->win, q->src_w, q->src_h };
	}
	mutex_unlock(&q->lock);
	return 0;
}

/* an enabled port answers 0 again; nothing checks that its layer is enabled */
int disp_enable_port(u32 l, u32 p)
{
	struct port *q = port_at(l, p);
	struct ext_conf ext = { 0x10, 2, 0 };
	u32 dd, chn;
	void *sys;
	int r = BAD;

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (q->enabled) {
		r = 0;
		goto out;
	}
	dd = layers[l].dev_id;
	if (dd >= DEVS)
		goto out;
	if (layers[l].rotate)
		ext = (struct ext_conf){ 0x80, 0x40, 0x40 };
	chn = port_chn(l, p);
	sys = devs[dd].sys;
	if (mi_sys_SetInputPortBufExtConf(sys, chn, 0, 0, &ext) || mi_sys_EnableChannel(sys, chn) ||
	    mi_sys_EnableInputPort(sys, chn, 0, 0))
		goto out;
	q->id = p;
	q->enabled = true;
	q->first = true;
	r = 0;
out:
	mutex_unlock(&q->lock);
	return r;
}

/* the window off once the registers latched, the queued frames left to mi_sys's drop; then the frames DISP holds are
 * waited for (up to 1000 jiffies) */
int disp_disable_port(u32 l, u32 p)
{
	struct port *q = port_at(l, p);
	u32 dd, chn, t;

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (!q->inst || !q->enabled)
		goto bad;
	dd = layers[l].dev_id;
	if (dd >= DEVS || !devs[dd].ctx)
		goto bad;
	if (q->first)
		await_vsyncs(dd);
	latch_port_off(dd, l, p);
	chn = port_chn(l, p);
	mi_sys_DisableInputPort(devs[dd].sys, chn, 0, 0);
	mi_sys_DisableChannel(devs[dd].sys, chn);
	q->crop_on = false;
	q->enabled = false;
	q->clearing = true;
	q->sync = 0;
	q->fps = 0;
	q->steps = 0;
	q->check_pts = false;
	q->pts = 0;
	q->pts_n = 0;
	q->recv_n = q->recv_w = q->recv_h = q->content_w = q->content_h = q->recv_stride = q->recv_fmt = 0;
	mutex_unlock(&q->lock);
	for (t = 1000; (q->pending || q->shown) && --t;)
		schedule_timeout_interruptible(1);
	return 0;
bad:
	mutex_unlock(&q->lock);
	return BAD;
}

/* only inside the timing: a window touching its right or bottom edge is refused; an unknown size keeps the position */
static int disp_port_pos(u32 l, u32 p, u16 *xy, bool set)
{
	struct port *q = port_at(l, p);
	u16 w, h;
	int r = 0;

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (!set) {
		xy[0] = q->win.x;
		xy[1] = q->win.y;
		goto out;
	}
	timing_size(layers[l].dev_id, &w, &h);
	if (w && h) {
		if (w <= (u32)q->win.w + xy[0] || h <= (u32)xy[1] + q->win.h) {
			r = BAD;
			goto out;
		}
		q->win.x = xy[0];
		q->win.y = xy[1];
	}
out:
	mutex_unlock(&q->lock);
	return r;
}

/* pause, resume, step, show, hide: what each does is the frame path's (disp_frames.c) */
int disp_port_status(u32 l, u32 p, u32 status)
{
	struct port *q = port_at(l, p);
	int r = BAD;

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (q->enabled) {
		q->asked = q->status = status;
		r = 0;
	}
	mutex_unlock(&q->lock);
	return r;
}

static int disp_sync_mode(u32 l, u32 p, u32 mode)
{
	struct port *q = port_at(l, p);
	int r = BAD;

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (mode - 1 < 2 && q->enabled) {
		q->sync = mode;
		r = 0;
	}
	mutex_unlock(&q->lock);
	return r;
}

struct port_stat { u8 enabled, rsv[3]; u32 status; };

static int disp_query(u32 l, u32 p, struct port_stat *s)
{
	struct port *q = port_at(l, p);

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	s->enabled = q->enabled;
	s->status = q->asked;
	mutex_unlock(&q->lock);
	return 0;
}

/* the crop inside the source size, its size first cut to it; a layer or port out of range is answered 0 */
int disp_zoom(u32 l, u32 p, struct win16 *c)
{
	struct port *q = port_at(l, p);
	int r = 0;

	if (!q)
		return 0;
	mutex_lock(&q->lock);
	c->w = min(c->w, q->src_w);
	c->h = min(c->h, q->src_h);
	if (c->x <= q->src_w && c->y <= q->src_h && c->x + c->w <= q->src_w && c->y + c->h <= q->src_h &&
	    c->w && c->h) {
		q->crop = *c;
		q->crop_on = true;
	} else {
		q->crop = (struct win16){ };
		q->crop_on = false;
		r = BAD;
	}
	mutex_unlock(&q->lock);
	return r;
}

/* all: the queued frames dropped and the next frame shown as a first one; otherwise a flag nothing reads */
int disp_clear_port(u32 l, u32 p, u8 all)
{
	struct port *q = port_at(l, p);
	u32 dd, chn;
	int r = BAD;

	if (!q)
		return BAD;
	mutex_lock(&q->lock);
	if (!q->inst || !q->enabled)
		goto out;
	dd = layers[l].dev_id;
	if (dd >= DEVS)
		goto out;
	if (all == 1) {
		if (q->first)
			await_vsyncs(dd);
		latch_port_off(dd, l, p);
		if (devs[dd].sys) {
			chn = port_chn(l, p);
			mi_sys_DisableInputPort(devs[dd].sys, chn, 0, 0);
			mi_sys_EnableInputPort(devs[dd].sys, chn, 0, 0);
		}
		q->clearing = true;
		q->first = true;
	} else {
		q->cleared = true;
	}
	r = 0;
out:
	mutex_unlock(&q->lock);
	return r;
}

/* ---- picture parameters (spec §4.8.4); a Set keeps its values only when mhal took them ---- */

enum { I_VGA = 2, I_HDMI = 5, I_LCD = 6 };
#define LCD_INTFS	0x7e58

static int get_param(u32 dd, u32 intf, bool on, u32 *p, bool gain)
{
	struct disp_dev *d;
	int r = BAD;

	if (dd >= DEVS)
		return BAD;
	d = &devs[dd];
	mutex_lock(&d->lock);
	if (on) {
		memcpy(p, d->csc[intf], 5 * 4);
		if (gain) {
			p[5] = d->gain[intf];
			p[6] = d->sharp[intf];
		} else {
			p[5] = d->sharp[intf];
		}
		r = 0;
	}
	mutex_unlock(&d->lock);
	return r;
}

static bool csc_ok(u32 *p)
{
	return p[1] <= 100 && p[2] <= 100 && p[3] <= 100 && p[4] <= 100;
}

int disp_get_vga(u32 d, u32 *p)
{
	return get_param(d, I_VGA, d < DEVS && devs[d].intfs & BIT(I_VGA), p, true);
}

int disp_get_hdmi(u32 d, u32 *p)
{
	return get_param(d, I_HDMI, d < DEVS && devs[d].intfs & BIT(I_HDMI), p, true);
}

int disp_get_lcd(u32 d, u32 *p)
{
	return get_param(d, I_LCD, d < DEVS && devs[d].intfs & LCD_INTFS, p, false);
}

/* VGA: CSC, gain and sharpness to mhal; HDMI: CSC and sharpness, the gain kept only; LCD: CSC and sharpness */
static int set_param(u32 dd, u32 intf, u32 *p)
{
	struct disp_dev *d = dev_up(dd);
	u32 m[7];
	int r = BAD;
	u8 ok;

	if (!d)
		return BAD;
	mutex_lock(&d->lock);
	memcpy(m, p, 5 * 4);
	switch (intf) {
	case I_VGA:
		if (!(d->intfs & BIT(I_VGA)) || !csc_ok(p) || p[5] > 256 || p[6] > 256)
			goto out;
		m[5] = p[5];
		m[6] = p[6];
		ok = MHAL_DISP_DeviceSetVgaParam(d->ctx, m);
		break;
	case I_HDMI:
		if (!(d->intfs & BIT(I_HDMI)) || !csc_ok(p))
			goto out;
		m[5] = p[6];
		ok = MHAL_DISP_DeviceSetHdmiParam(d->ctx, m);
		break;
	default:
		if (!(d->intfs & LCD_INTFS) || !csc_ok(p) || p[5] > 256)
			goto out;
		m[5] = p[5];
		ok = MHAL_DISP_DeviceSetLcdParam(d->ctx, m);
		break;
	}
	if (!ok)
		goto out;
	memcpy(d->csc[intf], p, 5 * 4);
	if (intf == I_LCD) {
		d->sharp[intf] = p[5];
	} else {
		d->gain[intf] = p[5];
		d->sharp[intf] = p[6];
	}
	r = 0;
out:
	mutex_unlock(&d->lock);
	return r;
}

int disp_set_vga(u32 d, u32 *p)
{
	return set_param(d, I_VGA, p);
}

int disp_set_hdmi(u32 d, u32 *p)
{
	return set_param(d, I_HDMI, p);
}

int disp_set_lcd(u32 d, u32 *p)
{
	return set_param(d, I_LCD, p);
}

/* Get answers 0 and writes nothing; Set is not kept */
static int disp_cvbs(u32 dd, u8 *on, bool set)
{
	struct disp_dev *d;
	int r = 0;

	if (!set)
		return dd < DEVS ? 0 : BAD;
	d = dev_up(dd);
	if (!d)
		return BAD;
	mutex_lock(&d->lock);
	if (!MHAL_DISP_DeviceSetCvbsParam(d->ctx, on))
		r = BAD;
	mutex_unlock(&d->lock);
	return r;
}

int disp_set_temp(u32 dd, u16 *t)
{
	struct disp_dev *d = dev_up(dd);
	u16 m[6];
	int r = BAD;

	if (!d)
		return BAD;
	mutex_lock(&d->lock);
	memcpy(m, t, sizeof(m));
	if (MHAL_DISP_DeviceSetColorTempeture(d->ctx, m)) {
		memcpy(d->temp, t, sizeof(d->temp));
		r = 0;
	}
	mutex_unlock(&d->lock);
	return r;
}

static int disp_get_temp(u32 dd, u16 *t)
{
	if (dd >= DEVS)
		return BAD;
	mutex_lock(&devs[dd].lock);
	memcpy(t, devs[dd].temp, sizeof(devs[dd].temp));
	mutex_unlock(&devs[dd].lock);
	return 0;
}

/* the three tables copied from the caller's memory for mhal; the caller's record, its pointers included, kept */
static int disp_gamma(u32 dd, u32 *g)
{
	struct { u8 on, rsv; u16 n; u8 *rgb[3]; } m;
	struct disp_dev *d = dev_up(dd);
	u16 n = g[0] >> 16;
	int r = BAD, i;

	if (!d)
		return BAD;
	mutex_lock(&d->lock);
	m.on = g[0];
	m.rsv = 0;
	m.n = n;
	for (i = 0; i < 3; i++)
		m.rgb[i] = kmalloc(max_t(u16, n, 1), GFP_KERNEL);
	if (m.rgb[0] && m.rgb[1] && m.rgb[2]) {
		for (i = 0; i < 3; i++)
			if (copy_from_user(m.rgb[i], (void __user *)(uintptr_t)g[1 + i], n))
				memset(m.rgb[i], 0, n);
		if (MHAL_DISP_DeviceSetGammaParam(d->ctx, &m) == MHAL_OK) {
			memcpy(d->gamma, g, sizeof(d->gamma));
			r = 0;
		}
	}
	mutex_unlock(&d->lock);
	for (i = 0; i < 3; i++)
		kfree(m.rgb[i]);
	return r;
}

/* ---- the calls (spec §4.7), under `gate` ---- */

/* the payloads: the call's arguments in order */
struct two { u32 a, b; };
struct three { u32 a, b, c; };

static int run(unsigned int nr, u32 *p)
{
	/* differs: a call without its payload is refused; the vendor's handler reads address 0 */
	if (!p)
		return BAD;
	switch (nr) {
	case 0x00:
		return disp_switch(p[0], true);
	case 0x01:
		return disp_switch(p[0], false);
	case 0x02:
		return disp_set_pub(p[0], (struct pub_attr *)&p[1]);
	case 0x03:
		return disp_get_pub(p[0], (struct pub_attr *)&p[1]);
	case 0x04:
		return disp_attach(p[0], p[1], &p[2]);
	case 0x05:
		return disp_detach(p[0], p[1]);
	case 0x06:
		return disp_enable_layer(p[0]);
	case 0x07:
		return disp_disable_layer(p[0]);
	case 0x08:
		return disp_set_layer(p[0], (struct layer_attr *)&p[1]);
	case 0x09:
		return disp_get_layer(p[0], (struct layer_attr *)&p[1]);
	case 0x0a:
		return disp_bind(p[0], p[1]);
	case 0x0b:
		return disp_unbind(p[0], p[1]);
	case 0x0d:
		return disp_tolerance(p[0], &p[1], true);
	case 0x0e:
		return disp_tolerance(p[0], &p[1], false);
	case 0x0f:
		return disp_output_timing(p[0], &p[1], (struct sync_info *)&p[2]);
	case 0x10:
		return BAD;		/* GetScreenFrame */
	case 0x11:
		return BAD;		/* ReleaseScreenFrame */
	case 0x12:
	case 0x13:
		return 0;		/* SetVideoLayerAttrBegin / End */
	case 0x14:
		return disp_port_attr(p[0], p[1], (struct port_attr *)&p[2], true);
	case 0x15:
		return disp_port_attr(p[0], p[1], (struct port_attr *)&p[2], false);
	case 0x16:
		return disp_enable_port(p[0], p[1]);
	case 0x17:
		return disp_disable_port(p[0], p[1]);
	case 0x18:
		return disp_port_pos(p[0], p[1], (u16 *)&p[2], true);
	case 0x19:
		return disp_port_pos(p[0], p[1], (u16 *)&p[2], false);
	case 0x1a:
		return disp_port_status(p[0], p[1], 1);
	case 0x1b:
		return disp_port_status(p[0], p[1], 2);
	case 0x1c:
		return disp_port_status(p[0], p[1], 3);
	case 0x1d:
		return disp_port_status(p[0], p[1], 5);
	case 0x1e:
		return disp_port_status(p[0], p[1], 6);
	case 0x1f:
		return disp_sync_mode(p[0], p[1], p[2]);
	case 0x20:
		return disp_query(p[0], p[1], (struct port_stat *)&p[2]);
	case 0x21: {
		struct win16 c = *(struct win16 *)&p[2];	/* the caller's rectangle stays as sent */

		return disp_zoom(p[0], p[1], &c);
	}
	case 0x22:
		return disp_get_vga(p[0], &p[1]);
	case 0x23:
		return disp_set_vga(p[0], &p[1]);
	case 0x24:
		return disp_get_hdmi(p[0], &p[1]);
	case 0x25:
		return disp_set_hdmi(p[0], &p[1]);
	case 0x26:
		return disp_get_lcd(p[0], &p[1]);
	case 0x27:
		return disp_set_lcd(p[0], &p[1]);
	case 0x28:
		return disp_cvbs(p[0], (u8 *)&p[1], false);
	case 0x29:
		return disp_cvbs(p[0], (u8 *)&p[1], true);
	case 0x2a:
		return disp_clear_port(p[0], p[1], (u8)p[2]);
	case 0x2b:
		return disp_rotate_mode(p[0], p[1]);
	case 0x2c:
		return disp_set_temp(p[0], (u16 *)&p[1]);
	case 0x2d:
		return disp_get_temp(p[0], (u16 *)&p[1]);
	case 0x2e:
		return disp_gamma(p[0], &p[1]);
	case 0x2f:
		return disp_wbc_set_source(p[0], &p[1]);
	case 0x30:
		return disp_wbc_get_source(p[0], &p[1]);
	case 0x31:
		return disp_wbc_set_attr(p[0], &p[1]);
	case 0x32:
		return disp_wbc_get_attr(p[0], &p[1]);
	case 0x33:
		return disp_wbc_enable(p[0]);
	case 0x34:
		return disp_wbc_disable(p[0]);
	}
	/* differs: call 0xc, which has no handler, is refused; the vendor's calls address 0 */
	return -EIO;
}

/* ---- the device file: the MI ioctl wrapper (mi-user-abi.md §3.1, mi_sys-2-interfaces.md §1.3) ---- */

#define CALLS		0x35
#define PAYLOAD_MAX	0x40

struct wrap {
	u32 len, pad;
	u64 ptr;
};

static long disp_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), way = _IOC_DIR(cmd);
	void __user *user;
	struct wrap w;
	void *p;
	long r;

	if (_IOC_TYPE(cmd) != 'i' || nr >= CALLS)
		return -EIO;
	if (!arg) {
		mutex_lock(&gate);
		r = run(nr, NULL);
		mutex_unlock(&gate);
		return r;
	}
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(way & (_IOC_READ | _IOC_WRITE)) || ((way & _IOC_WRITE) && !w.len))
		return -EINVAL;
	/* differs: never shorter than the call's payload, and zeroed past what the caller wrote */
	p = kzalloc(max_t(size_t, w.len, PAYLOAD_MAX), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	user = (void __user *)(uintptr_t)w.ptr;
	if ((way & _IOC_WRITE) && copy_from_user(p, user, w.len)) {
		kfree(p);
		return -EFAULT;
	}
	mutex_lock(&gate);
	r = run(nr, p);
	mutex_unlock(&gate);
	/* the payload goes back whatever the answer */
	if ((way & _IOC_READ) && copy_to_user(user, p, w.len))
		r = -EFAULT;
	kfree(p);
	return r;
}

static int disp_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&gate);
	disp_up();
	mutex_unlock(&gate);
	return 0;
}

static int disp_release(struct inode *i, struct file *f)
{
	mutex_lock(&gate);
	disp_down();
	mutex_unlock(&gate);
	return 0;
}

static const struct file_operations disp_fops = {
	.owner = THIS_MODULE,
	.open = disp_open,
	.unlocked_ioctl = disp_ioctl,
	.release = disp_release,
};

static struct miscdevice disp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_disp",
	.fops = &disp_fops,
	.mode = 0660,
};

/* ---- load ---- */

static int __init microcam_disp_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, tasks) != 0x8c ||
		     offsetof(struct pass, in_caps) != 0x40 || offsetof(struct pass, unbind_out) != 0x60);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, pass) != 0x38);
	BUILD_BUG_ON(sizeof(struct sync_info) != 0x28 || offsetof(struct sync_info, rate) != 0x24);
	BUILD_BUG_ON(sizeof(struct pub_attr) != 0x34 || sizeof(struct layer_attr) != 0x14);
	BUILD_BUG_ON(sizeof(struct port_attr) != 0xc || sizeof(struct frame_data) != 0x38);
	BUILD_BUG_ON(offsetof(struct buf_info, f.w) != 0x38 || offsetof(struct buf_info, f.phy) != 0x48 ||
		     offsetof(struct buf_info, f.stride) != 0x60 || offsetof(struct buf_info, f.crop) != 0x7c);
	BUILD_BUG_ON(offsetof(struct meta_frame, phy) != 0x18 || offsetof(struct meta_frame, w) != 0x38 ||
		     offsetof(struct meta_frame, crop) != 0x44);
	BUILD_BUG_ON(offsetof(struct cmdq, read_dummy) != 0x14 || offsetof(struct cmdq, kick) != 0x40 ||
		     offsetof(struct cmdq, check_busy) != 0x48);
	BUILD_BUG_ON(sizeof(struct dma_attr) != 0x24 || sizeof(struct dma_buf) != 0x38 ||
		     offsetof(struct dma_buf, stride) != 0x20);
	BUILD_BUG_ON(sizeof(struct gfx_opt) != 0x54 || offsetof(struct gfx_opt, src_op) != 0x38);
	/* mi_sys puts the devices' files in it */
	disp_dir = proc_mkdir("mi_modules/mi_disp", NULL);
	if (!disp_dir)
		return -ENOENT;
	r = misc_register(&disp_misc);
	if (r)
		proc_remove(disp_dir);
	return r;
}

/* no open file is left: each holds the module */
static void __exit microcam_disp_exit(void)
{
	misc_deregister(&disp_misc);
	proc_remove(disp_dir);
}

module_init(microcam_disp_init);
module_exit(microcam_disp_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: display driver in place of mi_disp");
