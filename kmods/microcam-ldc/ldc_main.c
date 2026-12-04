// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ldc: our lens-correction driver in place of the vendor's mi_ldc.ko on the YIZHAN 4K camera
 * (SigmaStar SSC8836 / Mercury6). The vendor's module: docs/firmware/components/ldc-1-stack.md («spec»).
 *
 * Interface: the vendor one. `/dev/mi_ldc` takes the same 11 ioctls in the MI wrapper with the same payloads and
 * MI codes (spec §2.4), so libmi_ldc and any program written for it work unchanged; the module's 22 kernel exports
 * are there too. Device 0 is an mi_sys device (module 0x17, 16 channels, one input and one output port, one pass on
 * its own thread). A channel's configuration — a view JSON, the text options, a file of them, or a container of
 * ready tables — becomes one table per view (gen/, our generator; its tables equal the vendor's byte for byte),
 * and each input frame runs through the LDC engine block by block over mhal's LDC calls, into the task's CMDQ.
 *
 * Not carried over: the debug_level / debug_file / debug_func files and the log lines they gate (as the other
 * modules of ours), and the per-channel lock trace (proc `debug` keeps its word).
 *
 * This file: the module, `/dev/mi_ldc`, the device, the interrupt and the kernel exports.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/fcntl.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include "ldc.h"

MICROCAM_MEMZERO

/* ---- module parameters (spec §2.1) ---- */
u32 cmdq_size = 0x60000;		/* the CMDQ a task asks for; 0: the engine is programmed directly */
unsigned int thread_priority = 0x46;
module_param_named(CMDQBUFFSIZE, cmdq_size, uint, 0644);
MODULE_PARM_DESC(CMDQBUFFSIZE, "set Ldc cmdq buffer size");
module_param(thread_priority, uint, 0644);
MODULE_PARM_DESC(thread_priority, "set ldc work thread priority");

DEFINE_MUTEX(api);
struct ldc_dev dev0;
struct proc_dir_entry *ldc_dir;
static u32 inits;

u64 now_us(void)
{
	return ktime_to_us(ktime_get());
}

/* ---- the interrupt: a block done (spec §2.3) ---- */

irqreturn_t ldc_isr(int irq, void *data)
{
	struct ldc_dev *d = data;

	if (MHAL_LDC_IsrProc(d->hal))
		return IRQ_HANDLED;
	d->isr++;
	d->since++;
	if (!cmdq_size) {		/* programmed directly: the task waits for this block */
		d->frame_done = true;
		wake_up(&d->wait);
	}
	/* mi_sys looks at the tasks once a frame's blocks are done; through a CMDQ a frame's count is not kept (0),
	 * so every block wakes it (spec §2.3) */
	if (d->since >= d->frame_blocks) {
		d->since = 0;
		d->wakeups++;
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	}
	return IRQ_HANDLED;
}

/* ---- the device (spec §2.3) ---- */

static int in_pass(void *mdev, struct chnport *cp, u32 *pass, u32 *id)
{
	*pass = 0;
	*id = 0;
	return 0;
}

static int no_sram(void)
{
	return 0;
}

static int sram_none(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep)
{
	*need = 0;
	*keep = 0;
	return 0;
}

int dev_create(u32 dev)
{
	struct dev_info info = {
		.mod = MOD_LDC, .dev = 0, .in_ports = 1, .out_ports = 1, .chns = CHNS, .passes = 1,
		.priority = thread_priority, .in_pass = in_pass, .out_pass = in_pass,
		.sram = sram_none, .sram_preempt = no_sram, .sram_move = no_sram,
	};
	struct mhal_cfg cfg = { 0xc, 1 };
	struct ldc_dev *d = &dev0;
	int r;

	if (!inits)
		return E_FAILED;
	if (dev != 0)
		return E_DEVID;
	if (d->created) {
		pr_info("ldc: device %u exists already\n", dev);
		return 0;
	}
	info.pass[0] = ldc_pass;
	d->sys = mi_sys_RegisterDev(&info, d, &ldc_dumps, ldc_dir);
	if (!d->sys) {
		pr_err("ldc: mi_sys refused the device\n");
		return E_FAILED;
	}
	if (MHAL_LDC_CreateDevice(0, &d->hal)) {
		pr_err("ldc: mhal refused LDC device %u\n", dev);
		goto unregister;
	}
	if (MHAL_LDC_GetDevConfig(d->hal, 1, &cfg))
		goto hal;
	d->cmdq_len = cfg.out;
	cfg.out = 0;
	if (MHAL_LDC_GetDevConfig(d->hal, 0, &cfg))
		goto hal;
	d->irq = cfg.out;
	init_waitqueue_head(&d->wait);
	r = request_irq(d->irq, ldc_isr, IRQF_SHARED, "_LdcIsr", d);
	if (r) {
		pr_err("ldc: irq %d not requested (%d)\n", d->irq, r);
		goto hal;
	}
	d->irq_on = true;
	d->created = true;
	proc_register();
	return 0;
hal:
	MHAL_LDC_DestroyDevice(d->hal);
unregister:
	mi_sys_UnRegisterDev(d->sys);
	d->sys = NULL;
	d->hal = NULL;
	return E_FAILED;
}

int dev_destroy(u32 dev)
{
	struct ldc_dev *d = &dev0;
	u32 i;

	if (dev != 0)
		return E_DEVID;
	if (!d->created)
		return 0;
	for (i = 0; i < CHNS; i++)
		if (d->chns[i])
			chn_destroy(0, i);
	if (d->irq_on)
		free_irq(d->irq, d);
	d->irq_on = false;
	MHAL_LDC_DestroyDevice(d->hal);
	if (mi_sys_UnRegisterDev(d->sys))
		pr_err("ldc: mi_sys kept device %u\n", dev);
	memset(d, 0, sizeof(*d));
	return 0;
}

/* Init and DeInit: every open and close; the last close takes the device and its channels down (spec §2.2) */
static void ldc_init(void)
{
	inits++;
}

static void ldc_deinit(void)
{
	if (!inits) {
		pr_warn("ldc: a close beyond the opens, nothing to take down\n");
		return;
	}
	if (--inits)
		return;
	if (dev0.created)
		dev_destroy(0);
}

/* ---- /dev/mi_ldc (spec §2.4) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	switch (nr) {
	case 0x0: return dev_create(k[0]);
	case 0x1: return dev_destroy(k[0]);
	case 0x2: return chn_create(k[0], k[1], (struct u_attr *)(k + 2), true);
	case 0x3: return chn_destroy(k[0], k[1]);
	case 0x4: return port_get(k[0], k[1], (struct u_port *)(k + 2));
	case 0x5: return port_set(k[0], k[1], (struct u_port *)(k + 2));
	case 0x6: return chn_start(k[0], k[1]);
	case 0x7: return chn_stop(k[0], k[1]);
	case 0x8: return chn_set_param(k[0], k[1], (struct u_param *)(k + 2), true);
	case 0x9: return E_BUSY;	/* the LUT task: the vendor's module answers only this (spec §6.7) */
	case 0xa: return chn_get_attr(k[0], k[1], (struct u_attr *)(k + 2));
	}
	return -EIO;
}

#define PAYLOAD_MAX	0xa8

static long ldc_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0xa)
		return -EIO;
	if (!arg)
		return -EINVAL;
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) || ((_IOC_DIR(cmd) & _IOC_WRITE) && !w.len))
		return -EINVAL;
	k = kzalloc(PAYLOAD_MAX, GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(k);
		return -EFAULT;
	}
	mutex_lock(&api);
	ret = dispatch(nr, k);
	mutex_unlock(&api);
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

static int ldc_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	ldc_init();
	mutex_unlock(&api);
	return 0;
}

static int ldc_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	ldc_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations ldc_fops = {
	.owner = THIS_MODULE,
	.open = ldc_open,
	.unlocked_ioctl = ldc_ioctl,
	.release = ldc_release,
};

static struct miscdevice ldc_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_ldc",
	.fops = &ldc_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules (spec §1.2, §5.5); nothing on the camera imports them ---- */

#define LOCKED(call) ({ int __r; mutex_lock(&api); __r = (call); mutex_unlock(&api); __r; })

int MI_LDC_IMPL_Init(void) { return LOCKED((ldc_init(), 0)); }
EXPORT_SYMBOL(MI_LDC_IMPL_Init);
int MI_LDC_IMPL_DeInit(void) { return LOCKED((ldc_deinit(), 0)); }
EXPORT_SYMBOL(MI_LDC_IMPL_DeInit);
int MI_LDC_IMPL_InitExternal(void) { return MI_LDC_IMPL_Init(); }
EXPORT_SYMBOL(MI_LDC_IMPL_InitExternal);
int MI_LDC_IMPL_DeInitExternal(void) { return MI_LDC_IMPL_DeInit(); }
EXPORT_SYMBOL(MI_LDC_IMPL_DeInitExternal);
int MI_LDC_IMPL_CreateDevice(u32 dev, void *attr) { return LOCKED(dev_create(dev)); }
EXPORT_SYMBOL(MI_LDC_IMPL_CreateDevice);
int MI_LDC_IMPL_CreateDeviceExternal(u32 dev, void *attr) { return LOCKED(dev_create(0)); }
EXPORT_SYMBOL(MI_LDC_IMPL_CreateDeviceExternal);
int MI_LDC_IMPL_DestroyDevice(u32 dev) { return LOCKED(dev_destroy(dev)); }
EXPORT_SYMBOL(MI_LDC_IMPL_DestroyDevice);
int MI_LDC_IMPL_DestroyDeviceExternal(u32 dev) { return LOCKED(dev_destroy(0)); }
EXPORT_SYMBOL(MI_LDC_IMPL_DestroyDeviceExternal);
int MI_LDC_IMPL_CreateChannel(u32 dev, u32 chn, struct u_attr *a) { return LOCKED(chn_create(dev, chn, a, false)); }
EXPORT_SYMBOL(MI_LDC_IMPL_CreateChannel);
int MI_LDC_IMPL_CreateChannelV3(u32 dev, u32 chn, struct u_attr *a) { return LOCKED(chn_create(dev, chn, a, false)); }
EXPORT_SYMBOL(MI_LDC_IMPL_CreateChannelV3);
int MI_LDC_IMPL_CreateChannelExternal(u32 dev, u32 chn, struct u_attr *a) { return LOCKED(chn_create(0, chn, a, false)); }
EXPORT_SYMBOL(MI_LDC_IMPL_CreateChannelExternal);
int MI_LDC_IMPL_DestroyChannel(u32 dev, u32 chn) { return LOCKED(chn_destroy(dev, chn)); }
EXPORT_SYMBOL(MI_LDC_IMPL_DestroyChannel);
int MI_LDC_IMPL_DestroyChannelExternal(u32 dev, u32 chn) { return LOCKED(chn_destroy(0, chn)); }
EXPORT_SYMBOL(MI_LDC_IMPL_DestroyChannelExternal);
int MI_LDC_IMPL_StartChannelExternal(u32 dev, u32 chn) { return LOCKED(chn_start(0, chn)); }
EXPORT_SYMBOL(MI_LDC_IMPL_StartChannelExternal);
int MI_LDC_IMPL_StopChannelExternal(u32 dev, u32 chn) { return LOCKED(chn_stop(0, chn)); }
EXPORT_SYMBOL(MI_LDC_IMPL_StopChannelExternal);
int MI_LDC_IMPL_SetChnParam(u32 dev, u32 chn, struct u_param *p) { return LOCKED(chn_set_param(dev, chn, p, false)); }
EXPORT_SYMBOL(MI_LDC_IMPL_SetChnParam);
int MI_LDC_IMPL_GetChnAttr(u32 dev, u32 chn, struct u_attr *a) { return LOCKED(chn_get_attr(dev, chn, a)); }
EXPORT_SYMBOL(MI_LDC_IMPL_GetChnAttr);
int MI_LDC_IMPL_SetOutputPortAttr(u32 dev, u32 chn, struct u_port *p) { return LOCKED(port_set(dev, chn, p)); }
EXPORT_SYMBOL(MI_LDC_IMPL_SetOutputPortAttr);
int MI_LDC_IMPL_GetOutputPortAttr(u32 dev, u32 chn, struct u_port *p) { return LOCKED(port_get(dev, chn, p)); }
EXPORT_SYMBOL(MI_LDC_IMPL_GetOutputPortAttr);

/* the view-0 table's input rectangle (spec §5.5) */
int MI_LDC_IMPL_GetInputRect(u32 dev, u32 chn, u16 *rect)
{
	struct ldc_chn *c;
	struct slot *s;
	int r = E_FAILED;

	mutex_lock(&api);
	c = chn_of(chn);
	s = c ? slot_newest(c) : NULL;
	if (s && s->view[0].va) {
		memcpy(rect, (u8 *)s->view[0].va + 0x34, 8);
		r = 0;
	}
	mutex_unlock(&api);
	return r;
}
EXPORT_SYMBOL(MI_LDC_IMPL_GetInputRect);

/* ready tables from a kernel caller: {pa, size, va} per view (spec §5.4, §5.5) */
int MI_LDC_IMPL_SetBatchViewConfig(u32 dev, u32 chn, struct mem *tables, u32 n)
{
	struct ldc_chn *c;
	int r = E_CHN;

	mutex_lock(&api);
	c = chn_of(chn);
	if (c)
		r = views_install(c, tables, n, false);
	mutex_unlock(&api);
	return r;
}
EXPORT_SYMBOL(MI_LDC_IMPL_SetBatchViewConfig);

int MI_LDC_IMPL_SetConfig(u32 dev, u32 chn, struct mem *table)
{
	return MI_LDC_IMPL_SetBatchViewConfig(dev, chn, table, 1);
}
EXPORT_SYMBOL(MI_LDC_IMPL_SetConfig);

/* ---- the module ---- */

static int __init microcam_ldc_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || sizeof(struct dev_info) != 0x298);
	BUILD_BUG_ON(sizeof(struct u_attr) != LDC_ATTR_SIZE || sizeof(struct u_param) != LDC_PARAM_SIZE);
	BUILD_BUG_ON(sizeof(struct mhal_frame) != 0x40 || sizeof(struct mhal_block) != 0x38 ||
		     sizeof(struct mhal_wdma) != 0x38);
	BUILD_BUG_ON(offsetof(struct buf_info, pa) != 0x48 || offsetof(struct buf_info, stride) != 0x60 ||
		     offsetof(struct buf_info, crop_x) != 0x7c);
	ldc_dir = proc_mkdir("mi_modules/mi_ldc", NULL);
	if (!ldc_dir)
		return -ENOENT;
	r = misc_register(&ldc_misc);
	if (r) {
		proc_remove(ldc_dir);
		return r;
	}
	pr_info("module [ldc] init\n");
	return 0;
}

static void __exit microcam_ldc_exit(void)
{
	misc_deregister(&ldc_misc);
	mutex_lock(&api);
	if (dev0.created)
		dev_destroy(0);
	inits = 0;
	mutex_unlock(&api);
	proc_remove(ldc_dir);
}

module_init(microcam_ldc_init);
module_exit(microcam_ldc_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: lens-correction driver in place of mi_ldc");
