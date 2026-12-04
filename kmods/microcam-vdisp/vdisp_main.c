// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vdisp: our virtual-display compositor in place of the vendor's mi_vdisp.ko on the YIZHAN 4K camera
 * (SigmaStar SSC8836 / Mercury6). The vendor's module: docs/firmware/components/mi_vdisp-mi_shadow.md §2–§5
 * («spec»).
 *
 * Interface: the vendor one. `/dev/mi_vdisp` takes the same 12 ioctls in the MI wrapper with the same payloads and MI
 * codes (spec §2.2), so libmi_vdisp and any program written for it work unchanged. Each of up to 4 devices is an
 * mi_sys device (module 0x0E, 20 input channels, one output port, one pass); its output frames are composed from the
 * channels' pictures (vdisp_frame.c).
 *
 * Not carried over: the debug_level / debug_file / debug_func files and the log lines they gate (as the other
 * modules of ours).
 *
 * This file: the module, `/dev/mi_vdisp`, the control calls.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/fcntl.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include "vdisp.h"

MICROCAM_MEMZERO

unsigned short bufq_depth = 3;
module_param_named(vdisp_bufq_depth, bufq_depth, ushort, 0644);
MODULE_PARM_DESC(vdisp_bufq_depth, "Depth of vdisp's bufq to neutralize jitter");

DEFINE_MUTEX(api);
struct vdisp_dev devs[DEVS];
struct proc_dir_entry *vdisp_dir;
bool inited;
/* dump-in settings outlive an Exit and the next Init (spec §5.3) */
static struct { bool on; char dir[0x80]; } kept[DEVS][CHNS];

u64 now_us(void)
{
	return ktime_to_us(ktime_get());
}

static bool even(u32 v)
{
	return !(v & 1);
}

/* ---- the 10 ms tick that lets the pass look at deadlines without input (spec §4.7) ---- */

static void tick(struct timer_list *t)
{
	struct vdisp_dev *d = timer_container_of(d, t, timer);

	mi_sys_NotifyWakeupISREvent(d->sys, 0);
	mod_timer(&d->timer, jiffies + msecs_to_jiffies(10));
}

static void tick_on(struct vdisp_dev *d)
{
	if (!d->timer_on)
		mod_timer(&d->timer, jiffies + msecs_to_jiffies(10));
	d->timer_on = true;
}

static void tick_off(struct vdisp_dev *d)
{
	if (d->timer_on)
		timer_delete_sync(&d->timer);
	d->timer_on = false;
}

/* mi_sys's channels of a device: each enabled input channel, and channel 0, which carries the output port */
static void sys_channels(struct vdisp_dev *d, bool on)
{
	int (*set)(void *h, u32 chn) = on ? mi_sys_EnableChannel : mi_sys_DisableChannel;
	u32 c;

	for (c = 0; c < CHNS; c++)
		if (d->chn[c].state == CHN_ON)
			set(d->sys, c);
	set(d->sys, 0);
}

/* ---- checks of the rectangles (spec §3.2) ---- */

static bool fits(struct vdisp_dev *d, struct u_chn *a)
{
	return a->w && a->h && a->x + a->w <= d->out.w && a->y + a->h <= d->out.h;
}

static bool overlaps(struct u_chn *a, struct u_chn *b)
{
	return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* a normal channel's rectangle against the other enabled normal channels */
static bool clashes(struct vdisp_dev *d, u32 chn, struct u_chn *a)
{
	u32 c;

	for (c = 0; c < NORMAL; c++)
		if (c != chn && d->chn[c].state == CHN_ON && overlaps(a, &d->chn[c].a)) {
			pr_err("vdisp: channel %u at %u,%u %ux%u would cover enabled channel %u\n", chn, a->x, a->y, a->w,
			       a->h, c);
			return true;
		}
	return false;
}

static bool chn_legal(struct vdisp_dev *d, u32 chn, struct u_chn *a)
{
	bool nv12 = d->out_set && d->out.fmt == F_NV12;

	if (d->out_set && !fits(d, a))
		return false;
	if (chn < NORMAL && clashes(d, chn, a))
		return false;
	return even(a->x) && even(a->w) && (!nv12 || (even(a->y) && even(a->h)));
}

/* ---- the control calls (spec §3.3) ---- */

static int dev_of(u32 dev, struct vdisp_dev **d)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (!inited)
		return E_NOT_INIT;
	*d = &devs[dev];
	return 0;
}

int vd_init(void)
{
	u32 d, c;

	if (inited)
		return E_INITED;
	for (d = 0; d < DEVS; d++)
		for (c = 0; c < CHNS; c++) {
			kept[d][c].on = devs[d].chn[c].dump_in;
			memcpy(kept[d][c].dir, devs[d].chn[c].dump_dir, sizeof(kept[d][c].dir));
		}
	memset(devs, 0, sizeof(devs));
	for (d = 0; d < DEVS; d++) {
		devs[d].id = d;
		mutex_init(&devs[d].lock);
		spin_lock_init(&devs[d].q);
		INIT_LIST_HEAD(&devs[d].frames);
		for (c = 0; c < CHNS; c++) {
			INIT_LIST_HEAD(&devs[d].chn[c].overlays);
			devs[d].chn[c].dump_in = kept[d][c].on;
			memcpy(devs[d].chn[c].dump_dir, kept[d][c].dir, sizeof(kept[d][c].dir));
		}
	}
	inited = true;
	return 0;
}

int vd_exit(void)
{
	u32 d;

	if (!inited)
		return 0;
	for (d = 0; d < DEVS; d++)
		vd_close(d);
	for (d = 0; d < DEVS; d++)
		if (devs[d].state != DEV_CLOSED)
			return E_NOT_CLOSED;
	inited = false;
	return 0;
}

int vd_open(u32 dev)
{
	struct dev_info info = {
		.mod = MOD_VDISP, .in_ports = 1, .out_ports = 1, .chns = CHNS, .passes = 1,
	};
	struct vdisp_dev *d;
	u32 c;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (d->state != DEV_CLOSED)
		return E_OPEN;
	d->prev = NULL;
	d->deadline_us = 0;
	atomic_set(&d->allocators, 0);
	for (c = 0; c < CHNS; c++) {
		d->chn[c].bound = false;
		d->chn[c].place = false;
		d->chn[c].recv = 0;
	}
	d->nframes = 0;
	d->next_id = 0;
	d->accepting = false;
	info.dev = dev;
	info.pass[0] = vdisp_pass;
	info.pass[0].tasks = bufq_depth * CHNS;
	d->sys = mi_sys_RegisterDev(&info, d, &vdisp_dumps, vdisp_dir);
	if (!d->sys)
		return E_FAILED;
	mi_sys_EnsureOutportBkRefFifoDepth(d->sys, 0, 0, 0, 1);
	proc_commands(d);
	timer_setup(&d->timer, tick, 0);
	d->timer_on = false;
	tick_on(d);
	/* a user GetBuf on a normal channel's input port gets a place too */
	for (c = 0; c < NORMAL; c++) {
		struct valloc *a = valloc_new(d, c);

		if (!a || mi_sys_SetInputPortUsrAllocator(d->sys, c, 0, 0, a)) {
			valloc_put(a);
			while (c--)
				mi_sys_SetInputPortUsrAllocator(d->sys, c, 0, 0, NULL);
			tick_off(d);
			mi_sys_UnRegisterDev(d->sys);
			d->sys = NULL;
			return E_FAILED;
		}
	}
	d->state = DEV_OPEN;
	return 0;
}

int vd_set_out(u32 dev, u32 port, struct u_out *a)
{
	struct vdisp_dev *d;
	u32 c;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (port != 0)
		return E_PARAM;
	if (d->state == DEV_CLOSED)
		return E_NOT_OPEN;
	for (c = 0; c < CHNS; c++) {
		struct u_chn *ch = &d->chn[c].a;

		if (d->chn[c].state == CHN_ON && (ch->x + ch->w > a->w || ch->y + ch->h > a->h))
			return E_PARAM;
	}
	if (a->fmt != F_YUYV && a->fmt != F_NV12) {
		pr_err("vdisp: output format %u is neither YUYV (0) nor NV12 (11)\n", a->fmt);
		return E_FORMAT;
	}
	if (!even(a->w) || (a->fmt == F_NV12 && !even(a->h)))
		return E_PARAM;
	mi_sys_EnsureOutportBkRefFifoDepth(d->sys, 0, 0, 0, 1);
	mutex_lock(&d->lock);
	d->out = *a;
	d->next_pts = a->pts;
	d->interval_us = a->rate ? 1000000 / a->rate : 33333;
	d->out_set = true;
	mutex_unlock(&d->lock);
	if (d->dump_out && !d->dump_file)
		dump_out_open(d);
	return 0;
}

int vd_get_out(u32 dev, u32 port, struct u_out *a)
{
	struct vdisp_dev *d;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (port != 0)
		return E_PARAM;
	if (!d->out_set)
		return E_NOT_CONFIG;
	*a = d->out;
	return 0;
}

int vd_set_chn(u32 dev, u32 chn, struct u_chn *a)
{
	struct vdisp_dev *d;
	struct vchn *c;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (chn >= CHNS)
		return E_PARAM;
	if (d->state == DEV_CLOSED)
		return E_NOT_OPEN;
	if (!chn_legal(d, chn, a)) {
		pr_err("vdisp: channel %u: rectangle %u,%u %ux%u refused\n", chn, a->x, a->y, a->w, a->h);
		return E_PARAM;
	}
	c = &d->chn[chn];
	mutex_lock(&d->lock);
	c->a = *a;
	if (chn < NORMAL)
		place_set(d, chn);
	if (c->state == CHN_UNSET)
		c->state = CHN_SET;
	mutex_unlock(&d->lock);
	if (chn < NORMAL)
		check_alignment(d, chn);
	return 0;
}

int vd_get_chn(u32 dev, u32 chn, struct u_chn *a)
{
	struct vdisp_dev *d;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (chn >= CHNS)
		return E_PARAM;
	if (d->chn[chn].state == CHN_UNSET)
		return E_NOT_CONFIG;
	*a = d->chn[chn].a;
	return 0;
}

int vd_enable(u32 dev, u32 chn)
{
	struct vdisp_dev *d;
	struct vchn *c;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (chn >= CHNS)
		return E_PARAM;
	c = &d->chn[chn];
	if (c->state == CHN_UNSET)	/* also every channel of a closed device */
		return E_NOT_CONFIG;
	if (d->out_set && (!fits(d, &c->a) || (chn < NORMAL && clashes(d, chn, &c->a))))
		return E_PARAM;
	if (chn < NORMAL)
		place_enable(d, chn, true);
	mi_sys_EnableChannel(d->sys, chn);
	mi_sys_EnableInputPort(d->sys, chn, 0, 0);
	mutex_lock(&d->lock);
	if (c->state != CHN_ON) {
		if (chn >= NORMAL)
			c->overlay_on = true;
		else
			d->enabled_mask |= 1u << chn;
		c->state = CHN_ON;
	}
	if (c->dump_in)
		dump_in_open(d, chn);
	mutex_unlock(&d->lock);
	return 0;
}

int vd_disable(u32 dev, u32 chn)
{
	struct vdisp_dev *d;
	struct vchn *c;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (chn >= CHNS)
		return E_PARAM;
	c = &d->chn[chn];
	if (c->state == CHN_UNSET)
		return E_NOT_CONFIG;
	mi_sys_DisableChannel(d->sys, chn);
	mi_sys_DisableInputPort(d->sys, chn, 0, 0);
	if (chn < NORMAL)
		place_enable(d, chn, false);
	mutex_lock(&d->lock);
	if (c->state == CHN_ON) {
		if (chn >= NORMAL) {
			c->overlay_on = false;
			overlays_drop(d, chn);
		}
		c->state = CHN_OFF;
		d->enabled_mask &= ~(1u << chn);
	}
	mutex_unlock(&d->lock);
	return 0;
}

int vd_start(u32 dev)
{
	struct vdisp_dev *d;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (d->state == DEV_CLOSED || !d->out_set)
		return E_NOT_CONFIG;
	if (d->state != DEV_STARTED) {
		frames_accept(d, true);
		d->state = DEV_STARTED;
	}
	sys_channels(d, true);
	mi_sys_EnableOutputPort(d->sys, 0, 0, 0);
	d->deadline_us = now_us();
	tick_on(d);
	return 0;
}

int vd_stop(u32 dev)
{
	struct vdisp_dev *d;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (d->state == DEV_CLOSED)
		return E_NOT_OPEN;
	if (d->state != DEV_STOPPED)		/* a device never started has its enabled channels in mi_sys too */
		sys_channels(d, false);
	if (d->state == DEV_STARTED) {
		frames_accept(d, false);
		dump_out_close(d);
		d->state = DEV_STOPPED;
	}
	mi_sys_DisableOutputPort(d->sys, 0, 0, 0);
	tick_off(d);
	return 0;
}

int vd_close(u32 dev)
{
	struct vdisp_dev *d;
	u32 c;
	int r = dev_of(dev, &d);

	if (r)
		return r;
	if (d->state == DEV_CLOSED) {
		pr_err("vdisp: device %u is not open\n", dev);
		return -1;
	}
	vd_stop(dev);
	if (d->state != DEV_OPEN && d->state != DEV_STOPPED)
		return E_NOT_STOPPED;
	for (c = 0; c < CHNS; c++) {
		if (d->chn[c].state == CHN_ON)
			return E_CHN_ON;
		if (d->chn[c].bound)
			return E_BOUND;
	}
	for (c = 0; c < CHNS; c++)
		d->chn[c].state = CHN_UNSET;
	d->state = DEV_CLOSING;
	while (frames_busy(d))
		msleep(1);
	for (c = 0; c < NORMAL; c++)
		mi_sys_SetInputPortUsrAllocator(d->sys, c, 0, 0, NULL);
	mutex_unlock(&api);
	mi_sys_UnRegisterDev(d->sys);
	mutex_lock(&api);
	d->sys = NULL;
	frames_drop(d);
	for (c = NORMAL; c < CHNS; c++)
		overlays_drop(d, c);
	for (c = 0; c < CHNS; c++)
		dump_in_close(d, c);
	WARN_ON(atomic_read(&d->allocators));
	d->enabled_mask = 0;	/* the output attribute stays, as the vendor's keeps it until Exit */
	d->state = DEV_CLOSED;
	return 0;
}

/* ---- /dev/mi_vdisp (spec §2.2) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	switch (nr) {
	case 0x0: return vd_init();
	case 0x1: return vd_exit();
	case 0x2: return vd_open(k[0]);
	case 0x3: return vd_close(k[0]);
	case 0x4: return vd_set_out(k[0], k[1], (struct u_out *)(k + 2));
	case 0x5: return vd_get_out(k[0], k[1], (struct u_out *)(k + 2));
	case 0x6: return vd_set_chn(k[0], k[1], (struct u_chn *)(k + 2));
	case 0x7: return vd_get_chn(k[0], k[1], (struct u_chn *)(k + 2));
	case 0x8: return vd_enable(k[0], k[1]);
	case 0x9: return vd_disable(k[0], k[1]);
	case 0xa: return vd_start(k[0]);
	case 0xb: return vd_stop(k[0]);
	}
	return -EIO;
}

#define PAYLOAD_MAX	0x28

static long vdisp_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	u32 k[PAYLOAD_MAX / 4] = { };
	struct wrap w;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0xb)
		return -EIO;
	if (arg) {
		if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
			return -EFAULT;
		if (w.len > _IOC_SIZE(cmd) || !(_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) ||
		    ((_IOC_DIR(cmd) & _IOC_WRITE) && !w.len))
			return -EINVAL;
		if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len))
			return -EFAULT;
	} else if (nr > 1) {
		return -EINVAL;		/* only Init and Exit go without a payload */
	}
	mutex_lock(&api);
	ret = dispatch(nr, k);
	mutex_unlock(&api);
	if (arg && (_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	return ret;
}

static int vdisp_open(struct inode *i, struct file *f)
{
	return (f->f_flags & O_ACCMODE) == O_RDWR ? 0 : -EACCES;
}

/* the close of any opener takes the whole module down, every device with it (spec §2.2) */
static int vdisp_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	vd_exit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations vdisp_fops = {
	.owner = THIS_MODULE,
	.open = vdisp_open,
	.unlocked_ioctl = vdisp_ioctl,
	.release = vdisp_release,
};

static struct miscdevice vdisp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_vdisp",
	.fops = &vdisp_fops,
	.mode = 0660,
};

/* ---- the module ---- */

static int __init microcam_vdisp_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || sizeof(struct dev_info) != 0x298);
	BUILD_BUG_ON(sizeof(struct buf_info) != 0x108 || sizeof(struct buf_conf) != 0x78 ||
		     sizeof(struct frame_data) != 0x68);
	BUILD_BUG_ON(sizeof(struct u_out) != 0x20 || sizeof(struct u_chn) != 0x14);
	BUILD_BUG_ON(offsetof(struct allocation_head, misys) != 0x130);
	vdisp_frame_init();
	vdisp_dir = proc_mkdir("mi_modules/mi_vdisp", NULL);
	if (!vdisp_dir)
		return -ENOENT;
	r = misc_register(&vdisp_misc);
	if (r) {
		proc_remove(vdisp_dir);
		return r;
	}
	pr_info("module [vdisp] init\n");
	return 0;
}

static void __exit microcam_vdisp_exit(void)
{
	u32 d, c;

	misc_deregister(&vdisp_misc);
	mutex_lock(&api);
	/* the module goes: what a caller left on is switched off first, so every device closes */
	for (d = 0; inited && d < DEVS; d++)
		if (devs[d].state != DEV_CLOSED)
			for (c = 0; c < CHNS; c++) {
				vd_disable(d, c);
				devs[d].chn[c].bound = false;
			}
	vd_exit();
	mutex_unlock(&api);
	proc_remove(vdisp_dir);
}

module_init(microcam_vdisp_init);
module_exit(microcam_vdisp_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: virtual-display compositor in place of mi_vdisp");
