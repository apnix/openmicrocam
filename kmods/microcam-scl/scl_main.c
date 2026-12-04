// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_scl: our scaler driver in place of the vendor mi_scl.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/mi-capture.md §6 («spec»).
 *
 * Interface: the vendor one. `/dev/mi_scl` takes the same 15 ioctls in the MI wrapper with the same payloads, checks and
 * MI error codes (spec §6.3), so libmi_scl and any program written for it work unchanged; the same 15 calls and the five
 * `mi_scl_*` functions mi_vdec stands on are exported. Each of the four devices is an mi_sys device (module 0x22, 34
 * channels, one input port, six output ports): mi_sys hands it a frame with up to six output buffers through the
 * pre-process, enqueue, barrier, check and dequeue callbacks, and each frame is programmed into the task's CMDQ through
 * mhal's SCL calls (spec §6.5; mhal-scl-jpe-cmdq.md §3).
 *
 * It behaves as the vendor's module does on this chip (M6), its faults included, and stands on the vendor's mhal and
 * mi_sys alone. Not carried over: the debug_level / debug_file / debug_func files and the log lines they gate (as
 * microcam_jpd), `/proc/scl/scl_debug` (it reads words and does nothing), the per-channel lock trace `debugmutex`
 * prints, and the MIU write window over a task dump, whose switch nothing sets.
 *
 * This file: the module, `/dev/mi_scl`, the devices and the functions for other kernel modules.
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
#include <linux/string.h>
#include "scl.h"

MICROCAM_MEMZERO

/* ---- module parameters (spec §6.2) ---- */
int cmdq_size = 91136;		/* the CMDQ space a device's task asks for */
bool use_hw_reset = true;	/* reset the scaler after a CMDQ reset */
int read_more = 64;		/* a frame read ends this many pixels past the scaled area at least */
unsigned int thread_priority = 98;
module_param_named(u32CMDQ_SIZE, cmdq_size, int, 0644);
MODULE_PARM_DESC(u32CMDQ_SIZE, "SCL use cmdq size");
module_param_named(g_bUseHwReset, use_hw_reset, bool, 0644);
MODULE_PARM_DESC(g_bUseHwReset, "set SCL default hw reset 0:not use, 1:use");
module_param_named(g_HwIssueReadMorePoint, read_more, int, 0644);
MODULE_PARM_DESC(g_HwIssueReadMorePoint, "set SCL insize read more than points");
module_param_named(g_threadPriority, thread_priority, int, 0644);
MODULE_PARM_DESC(g_threadPriority, "set SCL work thread priority");

/* ---- state ---- */
DEFINE_MUTEX(api);		/* the ioctls and the exported calls, one at a time (the device frame's) */
struct scl_dev devs[DEVS];
struct scl_irq irqs[SOURCES];
struct proc_dir_entry *scl_dir;
u32 chip, chip_rev;		/* the platform's index in the MI table (M6: 5) and its revision */
u32 inits;			/* Init calls not yet undone */
u32 hw_used;			/* HW scalers the devices own */
static struct kmem_cache *frames;	/* the channels' frames for mhal */


u64 now_us(void)
{
	return ktime_to_us(ktime_get());
}

/* a format's line as a frame read takes it: the bytes a pixel has in the first plane, and the pixels a read DMA word
 * holds; a format SCL cannot read has neither */
static const struct { u8 bytes, word; } lines[F_P420 + 1] = {
	[F_YUYV] = { 2, 8 }, [F_UYVY] = { 2, 8 }, [F_YVYU] = { 2, 8 }, [F_VYUY] = { 2, 8 },
	[F_ARGB] = { 4, 4 }, [F_ABGR] = { 4, 4 }, [F_BGRA] = { 4, 4 },
	[F_SP422] = { 1, 0x10 }, [F_NV12] = { 1, 0x10 }, [F_NV21] = { 1, 0x10 },
	[F_P422] = { 1, 0x20 }, [F_P420] = { 1, 0x20 },
};

u32 stride_align(u32 fmt)
{
	return fmt < ARRAY_SIZE(lines) && lines[fmt].word ? lines[fmt].word : 1;
}

/* the pixels a line of `stride` bytes holds; 0 for a format SCL cannot read */
u32 line_pixels(u32 stride, u32 fmt)
{
	return fmt < ARRAY_SIZE(lines) && lines[fmt].bytes ? stride / lines[fmt].bytes : 0;
}

/* ---- mhal's memory: the module's heap (spec §6.2) ---- */

static int mem_alloc(const char *name, u32 size, u64 *pa)
{
	BUG_ON(!pa);
	return mi_sys_MMA_Alloc("mma_heap_name0", name ? "scl-mhal" : NULL, size, pa);
}

static int mem_free(u64 pa)
{
	return mi_sys_MMA_Free(pa);
}

static void *mem_vmap(u64 pa, u32 size, u8 cached)
{
	return mi_sys_Vmap(pa, size, cached);
}

static void mem_unmap(void *va)
{
	BUG_ON(!va);
	mi_sys_UnVmap(va);
}

static int mem_flush(void *va, u32 size)
{
	BUG_ON(!va);
	return mi_sys_VFlushInvCache(va, size);
}

static struct mhal_mem mem = { mem_alloc, mem_free, mem_vmap, mem_unmap, mem_flush };

/* ---- Init and DeInit: counted, every opener and mi_vdec (spec §6.2) ---- */

static const char *const platforms[] = { "I5", "I6", "I2M", "I6E", "I6b0", "M6", "P3" };

int scl_init(void)
{
	const char *name = mc_platform_name();
	u32 i;

	if (inits++)
		return 0;
	chip_rev = mc_chip_revision();
	for (chip = 0; chip < ARRAY_SIZE(platforms); chip++)
		if (!strncasecmp(platforms[chip], name, max(strlen(platforms[chip]), strlen(name))))
			break;
	pr_info("chipidx %d, revision %d \n", chip, chip_rev);
	for (i = 0; i < SOURCES; i++)
		irqs[i].dev = DEVS;
	frames = kmem_cache_create("mi_scl_internal_cachep", sizeof(struct mhal_frame) * MHAL_PORTS, 0, 0, NULL);
	dump_thread_start();
	if (!MHalVpeSclInit(&mem, 0))
		pr_err("scl: MHalVpeSclInit failed\n");
	return 0;
}

int scl_deinit(void)
{
	struct chnport cp;
	struct scl_chn *c;
	u32 d, n, p;

	if (!inits)
		return 0;
	if (--inits)
		return 0;
	for (d = 0; d < DEVS; d++) {
		for (n = 0; n < CHNS; n++) {
			c = devs[d].chns[n];
			if (!c)
				continue;
			cp = (struct chnport){ MOD_SCL, d, n, 0 };
			mi_sys_UnBindChnPort(NULL, &cp);
			mi_sys_UnBindChnPort(&cp, NULL);
			for (p = 0; p < PORTS; p++)
				if (c->ports[p].on)
					port_disable(d, n, p);
			if (c->started)
				chn_stop(d, n);
			chn_destroy(d, n);
		}
		while (devs[d].created && devs[d].users)
			dev_destroy(d);
	}
	dump_thread_stop();
	memset(irqs, 0, sizeof(irqs));
	kmem_cache_destroy(frames);
	frames = NULL;
	if (!MHalVpeSclDeInit())
		return 3;
	return 0;
}

struct mhal_frame *frame_alloc(void)
{
	return frames ? kmem_cache_zalloc(frames, GFP_KERNEL) : NULL;
}

void frame_free(struct mhal_frame *f)
{
	if (f)
		kmem_cache_free(frames, f);
}

/* ---- devices (spec §6.1, §6.4) ---- */

static int in_pass(void *mdev, struct chnport *cp, u32 *pass, u32 *id)
{
	if (!cp || !pass || !id)
		return E_NULL;
	*pass = 0;
	*id = 0;
	return 0;
}

static int out_pass(void *mdev, struct chnport *cp, u32 *pass, u32 *id)
{
	if (!cp || !pass || !id)
		return E_NULL;
	*pass = 0;
	*id = cp->port;
	return 0;
}

/* the SRAM a device's realtime JPEG consumers need, summed over its scalers */
static int sram_conf(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep)
{
	struct scl_dev *d = &devs[dev];
	u32 i;

	*keep = d->sram_keep;
	for (i = 0; i < PORTS; i++)
		*size += d->sram[i];
	d->sram_need = *size != 0;
	*need = d->sram_need;
	return 0;
}

static int no_sram(void)
{
	return 0;
}

/* a pipe's interrupt source: its input and its default IRQ mode, per role bit */
static const struct { u32 pipe, sub, mode; } sources[SOURCES - 1] = {
	{ 0, 0, 1 },		/* the ISP, realtime */
	{ 1, 0, 2 },		/* the first frame-read DMA */
	{ 2, 0, 0x21 },		/* VIF, realtime */
	{ 1, 1, 2 },		/* the second frame-read DMA */
	{ 3, 0, 2 },		/* rotation */
};

static void irqs_up(struct scl_dev *d)
{
	struct scl_irq *q;
	u32 s;

	for (s = 0; s < SOURCES; s++) {
		if (!(d->roles & BIT(s)))
			continue;
		if (s >= ARRAY_SIZE(sources)) {
			pr_err("scl: source %d not supported\n", s);
			continue;
		}
		q = &irqs[s];
		q->q.pipe = sources[s].pipe;
		q->q.sub = sources[s].sub;
		q->q.on = 1;
		q->q.mode = d->irq_mode ? d->irq_mode : sources[s].mode;
		q->q.ports = d->ports;
		MHalVpeSclGetIrqNum(&q->irq, &q->q);
		q->dev = d->id;
		if (request_irq(q->irq, scl_isr, IRQF_SHARED | IRQF_ONESHOT, "SCL-IRQ", q)) {
			pr_err("scl: irq %d not requested\n", q->irq);
			continue;
		}
		q->requested = true;
		if (!MHalVpeSclEnableIrq(&q->q))
			pr_err("scl: MHalVpeSclEnableIrq failed\n");
	}
}

static void irqs_down(struct scl_dev *d)
{
	struct scl_irq *q;
	u32 s;

	for (s = 0; s < SOURCES; s++) {
		if (!(d->roles & BIT(s)))
			continue;
		q = &irqs[s];
		q->q.on = 0;
		if (!MHalVpeSclEnableIrq(&q->q)) {
			pr_err("scl: MHalVpeSclEnableIrq failed\n");
			continue;
		}
		if (q->requested)
			free_irq(q->irq, q);
		q->requested = false;
	}
}

static struct dev_info info_of(u32 dev)
{
	struct dev_info i = {
		.mod = MOD_SCL, .dev = dev, .in_ports = 1, .out_ports = PORTS, .chns = CHNS, .passes = 1,
		.priority = thread_priority,
		.in_pass = in_pass, .out_pass = out_pass,
		.sram = sram_conf, .sram_preempt = no_sram, .sram_move = no_sram,
	};

	i.pass[0] = scl_pass;
	if (devs[dev].cmdq)
		i.pass[0].tasks = 0x88;
	if (dev != 1 && dev != 3)
		i.pass[0].own_thread = NULL;
	return i;
}

int dev_create(u32 dev, u32 ports)
{
	struct scl_dev *d;
	struct dev_info info;

	if (dev >= DEVS)
		return E_REFUSED;
	d = &devs[dev];
	if (ports < 1 || ports > 0xfffe)
		return E_REFUSED;
	if (dev == ROT_DEV && ports != 0x20)
		return E_REFUSED;
	if (d->created) {
		if (ports != d->ports)
			return E_PARAM;
		pr_info("MI_SCL Dev%d have Create\n", dev);
		d->users++;
		return 0;
	}
	if (ports & hw_used)
		return E_PARAM;
	info = info_of(dev);
	d->sys = mi_sys_RegisterDev(&info, d, &scl_dumps, scl_dir);
	if (!d->sys)
		return E_REGISTER;
	proc_register(d);
	d->created = true;
	d->id = dev;
	d->roles = dev == 2 ? 4 : dev == 3 ? 0x18 : dev == 1 ? 2 : 1;
	d->ports = ports;
	hw_used |= ports;
	d->depth = 4;
	irqs_up(d);
	if (dev == ROT_DEV) {
		struct chnport cp = { MOD_SCL, ROT_DEV, ROT_CHN_SCALE, 0 };

		chn_create(ROT_DEV, ROT_CHN_SCALE);
		chn_start(ROT_DEV, ROT_CHN_SCALE);
		port_enable(ROT_DEV, ROT_CHN_SCALE, 0);
		mi_sys_SetChnOutputPortDepth(&cp, 1, 2);
		chn_create(ROT_DEV, ROT_CHN_VDEC);
		chn_start(ROT_DEV, ROT_CHN_VDEC);
		port_enable(ROT_DEV, ROT_CHN_VDEC, 0);
		cp.chn = ROT_CHN_VDEC;
		mi_sys_SetChnOutputPortDepth(&cp, 1, 2);
	}
	d->users++;
	return 0;
}

int dev_destroy(u32 dev)
{
	struct scl_dev *d;
	int r;

	if (dev >= DEVS || !devs[dev].created)
		return E_PARAM;
	d = &devs[dev];
	if (--d->users) {
		pr_info("MI_SCL Dev%d refcnt %d not destroy\n", dev, d->users);
		return 0;
	}
	if (dev == ROT_DEV) {
		port_disable(ROT_DEV, ROT_CHN_SCALE, 0);
		chn_stop(ROT_DEV, ROT_CHN_SCALE);
		chn_destroy(ROT_DEV, ROT_CHN_SCALE);
		port_disable(ROT_DEV, ROT_CHN_VDEC, 0);
		chn_stop(ROT_DEV, ROT_CHN_VDEC);
		chn_destroy(ROT_DEV, ROT_CHN_VDEC);
	}
	irqs_down(d);
	r = mi_sys_UnRegisterDev(d->sys);
	if (r)
		pr_err("scl: dev %d unregister %d\n", dev, r);
	hw_used &= ~d->ports;
	d->created = false;
	d->users = 0;
	d->sys = NULL;
	d->roles = 0;
	d->ports = 0;
	d->cmdq_now = NULL;
	memset(d->tags, 0, sizeof(d->tags));
	d->depth = 0;
	d->sram_need = d->sram_keep = false;
	d->jpd_binds = 0;
	memset(d->sram, 0, sizeof(d->sram));
	return r;
}

/* the defaults a device starts with (spec §6.10) */
static void devs_reset(void)
{
	u32 i;

	for (i = 0; i < DEVS; i++) {
		devs[i].cmdq = true;
		devs[i].cmdq_size = 0x20000;
		devs[i].irq_mode = 0;
		devs[i].autosync_seq = ~0u;
		devs[i].autosync_port = ~0u;
	}
}

/* ---- /dev/mi_scl (spec §6.3) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	switch (nr) {
	case 0x0: return dev_create(k[0], k[1]);
	case 0x1: return dev_destroy(k[0]);
	case 0x2: return chn_create(k[0], k[1]);
	case 0x3: return chn_destroy(k[0], k[1]);
	case 0x4: return chn_set_crop(k[0], k[1], (struct u_rect *)(k + 2));
	case 0x5: return chn_get_crop(k[0], k[1], (struct u_rect *)(k + 2));
	case 0x6: return chn_set_param(k[0], k[1], k[2]);
	case 0x7: return chn_get_param(k[0], k[1], &k[2]);
	case 0x8: return chn_start(k[0], k[1]);
	case 0x9: return chn_stop(k[0], k[1]);
	case 0xa: return port_set(k[0], k[1], k[2], (struct u_out *)(k + 3));
	case 0xb: return port_get(k[0], k[1], k[2], (struct u_out *)(k + 3));
	case 0xc: return port_enable(k[0], k[1], k[2]);
	case 0xd: return port_disable(k[0], k[1], k[2]);
	case 0xe: return stretch((struct u_direct *)k, (struct u_rect *)(k + 0xc), (struct u_direct *)(k + 0xe));
	}
	return -EIO;
}

#define PAYLOAD_MAX	0x70	/* StretchBuf's */

static long scl_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0xe)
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
static int scl_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	scl_init();
	mutex_unlock(&api);
	return 0;
}

static int scl_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	scl_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations scl_fops = {
	.owner = THIS_MODULE,
	.open = scl_open,
	.unlocked_ioctl = scl_ioctl,
	.release = scl_release,
};

static struct miscdevice scl_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_scl",
	.fops = &scl_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules: the ioctls' twins and mi_vdec's five (spec §6.8) ---- */

#define LOCKED(call) ({ int __r; mutex_lock(&api); __r = (call); mutex_unlock(&api); __r; })

int MI_SCL_CreateDevice(u32 dev, u32 *attr) { return LOCKED(dev_create(dev, attr[0])); }
EXPORT_SYMBOL(MI_SCL_CreateDevice);
int MI_SCL_DestroyDevice(u32 dev) { return LOCKED(dev_destroy(dev)); }
EXPORT_SYMBOL(MI_SCL_DestroyDevice);
int MI_SCL_CreateChannel(u32 dev, u32 chn, u32 *attr) { return LOCKED(chn_create(dev, chn)); }
EXPORT_SYMBOL(MI_SCL_CreateChannel);
int MI_SCL_DestroyChannel(u32 dev, u32 chn) { return LOCKED(chn_destroy(dev, chn)); }
EXPORT_SYMBOL(MI_SCL_DestroyChannel);
int MI_SCL_SetInputPortCrop(u32 dev, u32 chn, struct u_rect *r) { return LOCKED(chn_set_crop(dev, chn, r)); }
EXPORT_SYMBOL(MI_SCL_SetInputPortCrop);
int MI_SCL_GetInputPortCrop(u32 dev, u32 chn, struct u_rect *r) { return LOCKED(chn_get_crop(dev, chn, r)); }
EXPORT_SYMBOL(MI_SCL_GetInputPortCrop);
int MI_SCL_SetChnParam(u32 dev, u32 chn, u32 *rot) { return LOCKED(chn_set_param(dev, chn, *rot)); }
EXPORT_SYMBOL(MI_SCL_SetChnParam);
int MI_SCL_GetChnParam(u32 dev, u32 chn, u32 *rot) { return LOCKED(chn_get_param(dev, chn, rot)); }
EXPORT_SYMBOL(MI_SCL_GetChnParam);
int MI_SCL_StartChannel(u32 dev, u32 chn) { return LOCKED(chn_start(dev, chn)); }
EXPORT_SYMBOL(MI_SCL_StartChannel);
int MI_SCL_StopChannel(u32 dev, u32 chn) { return LOCKED(chn_stop(dev, chn)); }
EXPORT_SYMBOL(MI_SCL_StopChannel);
int MI_SCL_SetOutputPortParam(u32 dev, u32 chn, u32 port, struct u_out *o) { return LOCKED(port_set(dev, chn, port, o)); }
EXPORT_SYMBOL(MI_SCL_SetOutputPortParam);
int MI_SCL_GetOutputPortParam(u32 dev, u32 chn, u32 port, struct u_out *o) { return LOCKED(port_get(dev, chn, port, o)); }
EXPORT_SYMBOL(MI_SCL_GetOutputPortParam);
int MI_SCL_EnableOutputPort(u32 dev, u32 chn, u32 port) { return LOCKED(port_enable(dev, chn, port)); }
EXPORT_SYMBOL(MI_SCL_EnableOutputPort);
int MI_SCL_DisableOutputPort(u32 dev, u32 chn, u32 port) { return LOCKED(port_disable(dev, chn, port)); }
EXPORT_SYMBOL(MI_SCL_DisableOutputPort);
int MI_SCL_StretchBuf(struct u_direct *src, struct u_rect *crop, struct u_direct *dst, u32 filter)
{
	return LOCKED(stretch(src, crop, dst));
}
EXPORT_SYMBOL(MI_SCL_StretchBuf);

/* mi_vdec's: the calls without the lock the ioctls take (spec §6.8) */
int mi_scl_Init(void) { return scl_init(); }
EXPORT_SYMBOL(mi_scl_Init);
int mi_scl_DeInit(void) { return scl_deinit(); }
EXPORT_SYMBOL(mi_scl_DeInit);
int mi_scl_CreateDevice(u32 dev, u32 *attr) { return dev_create(dev, attr[0]); }
EXPORT_SYMBOL(mi_scl_CreateDevice);
int mi_scl_DestroyDevice(u32 dev) { return dev_destroy(dev); }
EXPORT_SYMBOL(mi_scl_DestroyDevice);
int mi_scl_StretchBufByVdec(u32 *src, struct u_rect *crop, u32 *dst, int (*done)(void *buf, u32 result))
{
	return stretch_vdec(src, crop, dst, done);
}
EXPORT_SYMBOL(mi_scl_StretchBufByVdec);

/* ---- the module ---- */

static int __init microcam_scl_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, in_check) != 0x1c ||
		     offsetof(struct pass, own_thread) != 0x30 || offsetof(struct pass, in_caps) != 0x40 ||
		     offsetof(struct pass, unbind_in_after) != 0x54 || offsetof(struct pass, unbind_out_after) != 0x64 ||
		     offsetof(struct pass, in_ports) != 0x6c || offsetof(struct pass, tasks) != 0x8c ||
		     offsetof(struct pass, reset) != 0x94);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, in_pass) != 0x24 ||
		     offsetof(struct dev_info, sram) != 0x2c || offsetof(struct dev_info, pass) != 0x38);
	BUILD_BUG_ON(offsetof(struct buf_info, layout) != 0x34 || offsetof(struct buf_info, pa) != 0x48 ||
		     offsetof(struct buf_info, size) != 0x6c || offsetof(struct buf_info, gradient) != 0x78 ||
		     offsetof(struct buf_info, crop_x) != 0x7c || offsetof(struct buf_info, drop) != 0x1c);
	BUILD_BUG_ON(sizeof(struct buf_conf) != 0x78 || offsetof(struct buf_conf, w) != 0x18 ||
		     offsetof(struct buf_conf, fmt) != 0x20 || offsetof(struct pre_meta, conf) != 0x18);
	BUILD_BUG_ON(sizeof(struct mhal_frame) != 0x68 || offsetof(struct mhal_frame, ring_end) != 0x28 ||
		     offsetof(struct mhal_frame, ring_h) != 0x58 || offsetof(struct mhal_frame, on) != 0x60);
	BUILD_BUG_ON(sizeof(struct mhal_crop) != 0x10 || sizeof(struct mhal_dma) != 0x14 ||
		     sizeof(struct mhal_size) != 0x10 || sizeof(struct mhal_flip) != 8 ||
		     offsetof(struct mhal_irq, on) != 0x18 || sizeof(struct mhal_attach) != 0x10);
	BUILD_BUG_ON(sizeof(struct u_out) != 0x18 || sizeof(struct u_direct) != 0x30 ||
		     sizeof(struct rgn_cmd) != 0x30 || offsetof(struct rgn_cmd, idx) != 0x2c);
	devs_reset();
	scl_dir = proc_mkdir("mi_modules/mi_scl", NULL);
	if (!scl_dir)
		return -ENOENT;
	r = misc_register(&scl_misc);
	if (r) {
		proc_remove(scl_dir);
		return r;
	}
	return 0;
}

static void __exit microcam_scl_exit(void)
{
	misc_deregister(&scl_misc);
	mutex_lock(&api);
	while (inits)
		scl_deinit();
	mutex_unlock(&api);
	proc_remove(scl_dir);
}

module_init(microcam_scl_init);
module_exit(microcam_scl_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: scaler driver in place of mi_scl");
