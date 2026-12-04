// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vif: our video-input driver in place of the vendor mi_vif.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/mi-capture.md §3 («spec»).
 *
 * Interface: the vendor one. `/dev/mi_vif` takes the same 16 ioctls in the MI wrapper with the same payloads, checks and
 * MI error codes (spec §3.3), so libmi_vif and any program written for it work unchanged; the same 16 calls are
 * exported. Four groups (receivers) of four devices, two output ports a device, eight hardware pipes the devices are put
 * on (spec §3.2, §3.9). Each master device is an mi_sys source (module 6, one channel, two output ports): mi_sys's
 * ASYNC thread polls it for the buffers its ports want, and the enqueue, barrier, check and dequeue callbacks put a
 * pipe under the device, set its ports up in mhal and hand frames on — a realtime port's one task a sensor frame, a DRAM
 * port's frames through mhal's queue (spec §3.5, §3.8). mhal's frame interrupts wake mi_sys (spec §3.10).
 *
 * It behaves as the vendor's module does on this chip (M6), its faults included but those whose comment says how ours differs,
 * and stands on the vendor's mhal and mi_sys alone. Not carried over, as in our other MI modules: the debug_level /
 * debug_file / debug_func files and the log lines they gate, the parameter g_u32DevDebugLevel and the prints it gates,
 * and the per-device lock trace.
 *
 * This file: the module, `/dev/mi_vif`, mhal's memory and the functions for other kernel modules.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/fcntl.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include "vif.h"

MICROCAM_MEMZERO

/* ---- module parameters (spec §3.1) ---- */
u32 want_pipe[DEVS] = { NONE };	/* the pipe each device wants, ≥ 8 any: set to «any» at load, so only a write after it counts */
bool use_reset = true;		/* a DRAM port's FIFO overflow starts the recovery */
bool fbc_mode = true;		/* 10- and 12-bit Bayer frames into DRAM go compressed */
bool support_irq = true;	/* without: usetimer's pulse runs on until switched off */
unsigned int thread_priority = 98;
module_param_array_named(g_u32DevNeedUsePipeId, want_pipe, uint, NULL, 0644);
MODULE_PARM_DESC(g_u32DevNeedUsePipeId, "set vif dev need use pipeid");
module_param_named(g_buseReset, use_reset, bool, 0644);
MODULE_PARM_DESC(g_buseReset, "0 use, 1 no use");
module_param_named(g_bFBCMode, fbc_mode, bool, 0644);
MODULE_PARM_DESC(g_bFBCMode, "0 (FBC OFF), 1 (FBC ON)");
module_param_named(g_bSupportIrq, support_irq, bool, 0644);
MODULE_PARM_DESC(g_bSupportIrq, "0 (vif not support irq), 1 (vif support irq)");
module_param_named(g_threadPriority, thread_priority, int, 0644);
MODULE_PARM_DESC(g_threadPriority, "set vif work thread priority");

/* ---- state ---- */
DEFINE_MUTEX(api);		/* the ioctls and the exported calls, one at a time (the device frame's) */
DEFINE_MUTEX(pipe_lock);	/* the pipe search */
struct vif_group groups[GROUPS];
struct vif_pipe pipes[PIPES];
struct proc_dir_entry *vif_dir;
u32 chip, chip_rev;		/* the platform's index in the MI table (M6: 5) and its revision */
bool port1_errata;
u16 fifo_full;
u32 fifo_full_dev;
static u8 openers;


u64 now_us(void)
{
	return ktime_to_us(ktime_get());
}

/*
 * An MI pixel format as mhal codes it, and its precision index (spec §3.4): YUV 4:2:2 as it is, precision 4; Bayer
 * 0x14 + bits·12 + order → 0x2a + order and the bits' index. ILLEGAL_PARAM for anything else, what was worked out by
 * then written.
 */
int pixel_to_mhal(u32 pixel, u32 *fmt, u32 *precision)
{
	u32 p;

	if (pixel == 0 || (pixel >= 0xe && pixel <= 0x10)) {
		*fmt = pixel;
		*precision = 4;
		return 0;
	}
	if (pixel < 0x14)
		return E_NOT_SUPPORT;
	p = pixel - 0x14;
	*fmt = 0x2a + p % 12;
	if (p / 12 > 4)
		return E_NOT_SUPPORT;
	*precision = p / 12;
	return 0;
}

/* a pixel format's name for the views */
const char *pixel_name(u32 pixel, char *buf)
{
	static const char *const bayer[] = { "RG", "GR", "BG", "GB", "R0", "G0", "B0", "G1", "G2", "I0", "G3", "I1" };
	static const char *const named[] = {
		[0] = "YUV422YUYV", [1] = "ARGB8888", [2] = "ABGR8888", [3] = "BGRA8888", [4] = "RGB565",
		[5] = "ARGB1555", [6] = "ARGB4444", [7] = "I2", [8] = "I4", [9] = "I8", [0xa] = "YUV422SP",
		[0xb] = "YUV420SP", [0xe] = "YUV422UYVY", [0xf] = "YUV422YVYU", [0x10] = "YUV422VYUY",
	};
	static const char *const bits[] = { "8BPP", "10BPP", "12BPP", "14BPP", "16BPP", "MAX" };
	u32 b;

	if (pixel < ARRAY_SIZE(named) && named[pixel])
		return strcpy(buf, named[pixel]);
	if (pixel == 0x54)
		return strcpy(buf, "MAX");
	b = (pixel - 0x14) / 12;
	sprintf(buf, "%s_%s", bayer[(pixel - 0x14) % 12], b < ARRAY_SIZE(bits) ? bits[b] : "ERROR");
	return buf;
}

/* ---- mhal's own buffers: the private heap of the device it names (spec §3.5) ---- */

static void *mem_owner(u32 dev)
{
	return dev < DEVS ? dev_of(dev)->sys : NULL;
}

static int mem_alloc(u32 dev, const char *owner, u32 size, u64 *pa)
{
	BUG_ON(!pa);
	return mi_sys_PrivateDevChnHeapAlloc(mem_owner(dev), 0, NULL, owner ? owner : "vif-mhal", size, pa, 0);
}

static int mem_free(u32 dev, u64 pa)
{
	return mi_sys_PrivateDevChnHeapFree(mem_owner(dev), 0, pa);
}

static void *mem_vmap(u64 pa, u32 size, u8 cached)
{
	return mi_sys_Vmap(pa, size, cached);
}

static void mem_vunmap(void *va)
{
	BUG_ON(!va);
	mi_sys_UnVmap(va);
}

static int mem_flush(void *va, u32 size)
{
	BUG_ON(!va);
	return mi_sys_VFlushInvCache(va, size);
}

struct vif_mem vif_mem = { mem_alloc, mem_free, mem_vmap, mem_vunmap, mem_flush };

/* ---- Init and DeInit: counted, every opener (spec §3.1) ---- */

static const char *const platforms[] = { "I5", "I6", "I2M", "I6E", "I6b0", "M6", "P3" };

int vif_init(void)
{
	const char *name;
	u32 i;

	if (openers++)
		return 0;
	memset(pipes, 0, sizeof(pipes));
	name = mc_platform_name();
	for (chip = 0; chip < ARRAY_SIZE(platforms); chip++)
		if (!strncasecmp(platforms[chip], name, max(strlen(platforms[chip]), strlen(name))))
			break;
	chip_rev = mc_chip_revision();
	pr_info("vif chipidx %d, version %d \n", chip, chip_rev);
	for (i = 0; i < PIPES; i++)
		pipes[i].owner = NONE;
	pipes[0].rank = 8;
	pipes[1].rank = 7;
	pipes[2].rank = 6;
	BUG_ON(MHal_VIF_Init());
	MHal_VIF_RegisterGetPtsCallback(mi_sys_GetCurPts);
	return 0;
}

/* the last opener's close: every device off, every group down, mhal's VIF down */
int vif_deinit(void)
{
	struct chnport cp = { MOD_VIF, 0, 0, 0 };
	u32 g, i, dev, p;

	if (!openers)
		return 0;
	if (--openers)
		return 0;
	for (g = 0; g < GROUPS; g++) {
		if (!groups[g].created)
			continue;
		for (i = GROUP_DEVS; i-- > 0;) {
			struct vif_dev *d = &groups[g].devs[i];

			if (!d->on)
				continue;
			dev = g * GROUP_DEVS + i;
			for (p = 0; p < PORTS; p++)
				if (d->ports[p].on) {
					cp.dev = dev;
					cp.port = p;
					mi_sys_UnBindChnPort(&cp, NULL);
					port_disable(dev, p);
				}
			dev_disable(dev);
		}
		group_destroy(g);
	}
	BUG_ON(MHal_VIF_Deinit());
	port1_errata = false;
	return 0;
}

/* ---- /dev/mi_vif (spec §3.3) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	switch (nr) {
	case 0x0: return group_create(k[0], (struct u_group *)(k + 1));
	case 0x1: return group_create_ext(k[0], (struct u_group *)(k + 1), (struct pad_mux *)(k + 8));
	case 0x2: return group_destroy(k[0]);
	case 0x3: return group_get(k[0], (struct u_group *)(k + 1));
	case 0x4: return dev_set(k[0], (struct u_dev *)(k + 1));
	case 0x5: return dev_get(k[0], (struct u_dev *)(k + 1));
	case 0x6: return dev_enable(k[0]);
	case 0x7: return dev_disable(k[0]);
	case 0x8: return dev_status(k[0], (struct u_status *)(k + 1));
	case 0x9: return port_set(k[0], k[1], (struct u_port *)(k + 2));
	case 0xa: return port_get(k[0], k[1], (struct u_port *)(k + 2));
	case 0xb: return port_enable(k[0], k[1]);
	case 0xc: return port_disable(k[0], k[1]);
	case 0xd: return dev_query(k[0], k[1], (struct u_stat *)(k + 2));
	case 0xe:		/* the callback tasks: a function the kernel runs in mhal's interrupt, for kernel code only */
	case 0xf: return E_NOT_SUPPORT;	/* (spec §3.12) */
	}
	return -EIO;
}

#define PAYLOAD_MAX	0x34	/* CreateDevGroupExt's */

static long vif_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0xf)
		return -EIO;
	if (!arg)
		return -EINVAL;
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
	ret = dispatch(nr, k);
	mutex_unlock(&api);
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

/* the device frame takes a file open for reading and writing only; each open is an Init, each close a DeInit */
static int vif_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	vif_init();
	mutex_unlock(&api);
	return 0;
}

static int vif_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	vif_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations vif_fops = {
	.owner = THIS_MODULE,
	.open = vif_open,
	.unlocked_ioctl = vif_ioctl,
	.release = vif_release,
};

static struct miscdevice vif_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_vif",
	.fops = &vif_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules: the ioctls' twins (spec §3.3) ---- */

#define LOCKED(call) ({ int __r; mutex_lock(&api); __r = (call); mutex_unlock(&api); __r; })

int MI_VIF_CreateDevGroup(u32 g, struct u_group *a)
{
	struct u_group c = *a;

	return LOCKED(group_create(g, &c));
}
EXPORT_SYMBOL(MI_VIF_CreateDevGroup);
int MI_VIF_CreateDevGroupExt(u32 g, struct u_group *a, struct pad_mux *m)
{
	struct u_group c = *a;

	return LOCKED(group_create_ext(g, &c, m));
}
EXPORT_SYMBOL(MI_VIF_CreateDevGroupExt);
int MI_VIF_DestroyDevGroup(u32 g) { return LOCKED(group_destroy(g)); }
EXPORT_SYMBOL(MI_VIF_DestroyDevGroup);
int MI_VIF_GetDevGroupAttr(u32 g, struct u_group *a) { return LOCKED(group_get(g, a)); }
EXPORT_SYMBOL(MI_VIF_GetDevGroupAttr);
int MI_VIF_SetDevAttr(u32 dev, struct u_dev *a) { return LOCKED(dev_set(dev, a)); }
EXPORT_SYMBOL(MI_VIF_SetDevAttr);
int MI_VIF_GetDevAttr(u32 dev, struct u_dev *a) { return LOCKED(dev_get(dev, a)); }
EXPORT_SYMBOL(MI_VIF_GetDevAttr);
int MI_VIF_EnableDev(u32 dev) { return LOCKED(dev_enable(dev)); }
EXPORT_SYMBOL(MI_VIF_EnableDev);
int MI_VIF_DisableDev(u32 dev) { return LOCKED(dev_disable(dev)); }
EXPORT_SYMBOL(MI_VIF_DisableDev);
int MI_VIF_GetDevStatus(u32 dev, struct u_status *s) { return LOCKED(dev_status(dev, s)); }
EXPORT_SYMBOL(MI_VIF_GetDevStatus);
int MI_VIF_SetOutputPortAttr(u32 dev, u32 port, struct u_port *a) { return LOCKED(port_set(dev, port, a)); }
EXPORT_SYMBOL(MI_VIF_SetOutputPortAttr);
int MI_VIF_GetOutputPortAttr(u32 dev, u32 port, struct u_port *a) { return LOCKED(port_get(dev, port, a)); }
EXPORT_SYMBOL(MI_VIF_GetOutputPortAttr);
int MI_VIF_EnableOutputPort(u32 dev, u32 port) { return LOCKED(port_enable(dev, port)); }
EXPORT_SYMBOL(MI_VIF_EnableOutputPort);
int MI_VIF_DisableOutputPort(u32 dev, u32 port) { return LOCKED(port_disable(dev, port)); }
EXPORT_SYMBOL(MI_VIF_DisableOutputPort);
int MI_VIF_Query(u32 dev, u32 port, struct u_stat *s) { return LOCKED(dev_query(dev, port, s)); }
EXPORT_SYMBOL(MI_VIF_Query);
int MI_VIF_CallBackTask_Register(u32 dev, struct u_callback *c)
{
	struct u_callback k = { c->mode, c->irq, c->fn, c->data_lo, c->data_hi };

	return LOCKED(callback_add(dev, &k));
}
EXPORT_SYMBOL(MI_VIF_CallBackTask_Register);
int MI_VIF_CallBackTask_UnRegister(u32 dev, struct u_callback *c)
{
	struct u_callback k = { c->mode, c->irq, c->fn, c->data_lo, c->data_hi };

	return LOCKED(callback_remove(dev, &k));
}
EXPORT_SYMBOL(MI_VIF_CallBackTask_UnRegister);

/* ---- the module ---- */

static int __init microcam_vif_init(void)
{
	int r, i;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, out_enqueue) != 0x14 ||
		     offsetof(struct pass, out_check) != 0x24 || offsetof(struct pass, out_poll) != 0x2c ||
		     offsetof(struct pass, out_caps) != 0x44 || offsetof(struct pass, unbind_in_after) != 0x54 ||
		     offsetof(struct pass, unbind_out_after) != 0x64 || offsetof(struct pass, tasks) != 0x8c);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, priority) != 0x1c ||
		     offsetof(struct dev_info, pass) != 0x38);
	BUILD_BUG_ON(offsetof(struct buf_info, f.fmt) != 0x24 || offsetof(struct buf_info, f.layout) != 0x34 ||
		     offsetof(struct buf_info, f.pa) != 0x48 || offsetof(struct buf_info, f.stride) != 0x60 ||
		     offsetof(struct buf_info, f.size) != 0x6c || offsetof(struct buf_info, f.crop_x) != 0x7c ||
		     offsetof(struct buf_info, m.planes) != 0x20 || offsetof(struct buf_info, m.p) != 0x28);
	BUILD_BUG_ON(sizeof(struct sub_plane) != 0x38 || offsetof(struct sub_plane, pa) != 0x20 ||
		     offsetof(struct sub_plane, stride) != 0x30);
	BUILD_BUG_ON(sizeof(struct buf_conf) != 0x78 || offsetof(struct buf_conf, f.w) != 0x18 ||
		     offsetof(struct buf_conf, f.fmt) != 0x20 || offsetof(struct buf_conf, m.w) != 0x1c ||
		     offsetof(struct buf_conf, m.compress) != 0x28 || offsetof(struct poll_meta, conf) != 0x18);
	BUILD_BUG_ON(sizeof(struct mhal_group) != 0x30 || sizeof(struct mhal_dev) != 0x28 ||
		     sizeof(struct mhal_port) != 0x28 || sizeof(struct ring_elem) != 0x58 ||
		     offsetof(struct ring_elem, pts) != 0x30 || offsetof(struct ring_elem, error) != 0x54 ||
		     sizeof(struct port_stat) != 0x34);
	BUILD_BUG_ON(sizeof(struct u_group) != 0x1c || sizeof(struct u_dev) != 0x14 || sizeof(struct u_port) != 0x14 ||
		     sizeof(struct u_stat) != 0x1c || sizeof(struct u_status) != 0x14 ||
		     offsetof(struct u_callback, link) != 0x14 || sizeof(struct pad_mux) != 0x14);
	/* the parameter is set to «any pipe» as the module comes in, whatever insmod gave it (spec §3.1) */
	for (i = 0; i < DEVS; i++) {
		struct vif_dev *d = dev_of(i);

		want_pipe[i] = ~0u;
		INIT_LIST_HEAD(&d->on_start);
		INIT_LIST_HEAD(&d->on_end);
		INIT_LIST_HEAD(&d->on_line);
		spin_lock_init(&d->start_lock);
		spin_lock_init(&d->end_lock);
		spin_lock_init(&d->line_lock);
		timer_setup(&d->timer, tick, 0);
		init_rwsem(&d->lock);
	}
	vif_dir = proc_mkdir("mi_modules/mi_vif", NULL);
	if (!vif_dir)
		return -ENOENT;
	r = misc_register(&vif_misc);
	if (r) {
		proc_remove(vif_dir);
		return r;
	}
	return 0;
}

static void __exit microcam_vif_exit(void)
{
	int i;

	misc_deregister(&vif_misc);
	mutex_lock(&api);
	while (openers)
		vif_deinit();
	mutex_unlock(&api);
	for (i = 0; i < DEVS; i++)
		timer_delete_sync(&dev_of(i)->timer);
	proc_remove(vif_dir);
}

module_init(microcam_vif_init);
module_exit(microcam_vif_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: video input driver in place of mi_vif");
