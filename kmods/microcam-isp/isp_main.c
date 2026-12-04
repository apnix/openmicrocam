// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_isp: our image signal processor driver in place of the vendor mi_isp.ko of the YIZHAN 4K camera
 * (SigmaStar SSC8836 / Mercury6). The vendor's module: docs/firmware/components/mi-capture.md §4 («spec»).
 *
 * Interface: the vendor one. `/dev/mi_isp` takes the same 25 ioctls in the MI wrapper with the same payloads, checks and
 * MI error codes (spec §4.3), so libmi_isp and any program written for it work unchanged; the same 25 calls are
 * exported, with MI_ISP_PASS_SetEnqueueMsg. The one ISP device is an mi_sys device (module 0x21, 32 channels, one input
 * port, three output ports): mi_sys hands it a frame with up to three output buffers through the pre-process, enqueue,
 * barrier, check and dequeue callbacks, and each frame goes to mhal's ISP instances (spec §4.7;
 * isp-2-ispmid-mload-ispscl.md §3). The picture's settings travel as IQ API data: each Set / Get is handed to mhal as
 * it came (spec §4.6).
 *
 * It behaves as the vendor's module does on this chip (M6), its faults included but those
 * whose comment says how ours differs, and stands on the vendor's mhal and mi_sys alone. Not carried over: the debug_level / debug_file / debug_func files and the log lines they gate,
 * `/proc/isp/isp_debug` (it reads words and does nothing), the per-channel lock trace `debugmutex` prints, the MIU
 * write window over a named mhal allocation, whose switch nothing sets, and two device fields nothing reads.
 *
 * This file: the module, `/dev/mi_isp`, the device, the IQ API data and the functions for other kernel modules.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/fcntl.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include "isp.h"

MICROCAM_MEMZERO

/* ---- module parameters (spec §4.1) ---- */
bool use_hw_reset;		/* a pass reset closes the channels' inputs */
int drop_frames = 10;		/* the frames a new channel drops */
int max_chns = 16;		/* the channels a CMDQ task is sized for */
static unsigned int thread_priority = 98;
module_param_named(g_bUseHwReset, use_hw_reset, bool, 0644);
MODULE_PARM_DESC(g_bUseHwReset, "set isp default hw reset 0:not use, 1:use");
module_param_named(g_u32DefaultDropNum, drop_frames, int, 0644);
MODULE_PARM_DESC(g_u32DefaultDropNum, "isp Default drop frame num");
module_param_named(g_ispMaxChn, max_chns, int, 0644);
MODULE_PARM_DESC(g_ispMaxChn, "set isp max chn");
module_param_named(g_threadPriority, thread_priority, int, 0644);
MODULE_PARM_DESC(g_threadPriority, "set isp work thread priority");

/* ---- state ---- */
DEFINE_MUTEX(api);		/* the ioctls and the exported calls, one at a time (the device frame's) */
struct isp_dev dev;
struct rw_semaphore chn_locks[CHNS];	/* a channel's: the calls write, mi_sys's callbacks read; they outlive it */
struct proc_dir_entry *isp_dir;
u32 chip, chip_rev;		/* the platform's index in the MI table (M6: 5) and its revision */
u32 inits;			/* Init calls not yet undone */


u64 now_us(void)
{
	return ktime_to_us(ktime_get());
}

/* ---- mhal's memory: the device's private heap (spec §4.4) ---- */

int mem_alloc(u32 owner, const char *name, u32 size, u64 *pa)
{
	BUG_ON(!pa);
	if (owner)
		return E_PARAM;
	return mi_sys_PrivateDevChnHeapAlloc(dev.sys, 0, NULL, name ? name : "isp-mhal", size, pa, 0);
}

int mem_free(u32 owner, u64 pa)
{
	if (owner)
		return E_PARAM;
	return mi_sys_PrivateDevChnHeapFree(dev.sys, 0, pa);
}

static void *mem_vmap(u64 pa, u32 size, u8 cached)
{
	return mi_sys_Vmap(pa, size, cached);
}

static void mem_unvmap(void *va)
{
	BUG_ON(!va);
	mi_sys_UnVmap(va);
}

static void mem_flush(void *va, u32 size)
{
	BUG_ON(!va);
	mi_sys_VFlushInvCache(va, size);
}

struct mhal_mem isp_mem = { mem_alloc, mem_free, mem_vmap, mem_unvmap, mem_flush };

/* ---- Init and DeInit: counted, every opener (spec §4.1) ---- */

static const char *const platforms[] = { "I5", "I6", "I2M", "I6E", "I6b0", "M6", "P3" };

int isp_init(void)
{
	const char *name;

	if (inits++)
		return 0;
	chip_rev = mc_chip_revision();
	name = mc_platform_name();
	for (chip = 0; chip < ARRAY_SIZE(platforms); chip++)
		if (!strncasecmp(platforms[chip], name, max(strlen(platforms[chip]), strlen(name))))
			break;
	pr_info("chipidx %d, revision %d \n", chip, chip_rev);
	dump_thread_start();
	return 0;
}

int isp_deinit(void)
{
	struct chnport cp;
	struct isp_chn *c;
	u32 n, p;

	if (!inits)
		return 0;
	if (--inits)
		return 0;
	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (!c)
			continue;
		cp = (struct chnport){ MOD_ISP, 0, n, 0 };
		mi_sys_UnBindChnPort(NULL, &cp);
		for (p = 0; p < PORTS; p++) {
			if (!c->ports[p].on)
				continue;
			cp.port = p;
			mi_sys_UnBindChnPort(&cp, NULL);
			port_disable(0, n, p);
		}
		if (c->started)
			chn_stop(0, n);
		chn_destroy(0, n);
	}
	if (dev.created)
		dev_destroy(0);
	dump_thread_stop();
	return 0;
}

/* ---- the device (spec §4.4) ---- */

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

static void iq_ways_free(void)
{
	u32 n;

	for (n = 0; n < CHNS; n++) {
		vfree(dev.iq_set[n].buf);
		vfree(dev.iq_get[n].buf);
		dev.iq_set[n].buf = dev.iq_get[n].buf = NULL;
	}
}

int dev_create(u32 id, u32 sensors)
{
	struct dev_info info = {
		.mod = MOD_ISP, .dev = 0, .in_ports = 1, .out_ports = PORTS, .chns = CHNS, .passes = 1,
		.priority = thread_priority,
		.in_pass = in_pass, .out_pass = out_pass,
	};

	if (id)
		return E_REFUSED;
	if (dev.created)
		return 0;
	info.pass[0] = isp_pass;
	dev.sys = mi_sys_RegisterDev(&info, &dev, &isp_dumps, isp_dir);
	if (!dev.sys)
		return E_NOTREADY;
	proc_register();
	if (!MHalVpeIspInit())
		pr_err("isp: MHalVpeIspInit failed\n");
	if (MHalVpeIspGetIrqNum(0, &dev.irq) != 1) {
		pr_err("isp: no interrupt number\n");
		goto fail;
	}
	if (request_irq(dev.irq, isp_isr, IRQF_SHARED, "ISP-IRQ", &dev)) {
		pr_err("isp: irq %d not requested\n", dev.irq);
		goto fail;
	}
	if (MHalVpeIspEnableIrq(0, 1, 1) != 1) {
		pr_err("isp: interrupt not enabled\n");
		free_irq(dev.irq, &dev);
		mi_sys_UnRegisterDev(dev.sys);
		dev.sys = NULL;
		return 3;
	}
	dev.irq_on = true;
	dev.created = true;
	dev.sensors = sensors;
	dev.depth = 0;
	return 0;
fail:
	mi_sys_UnRegisterDev(dev.sys);
	dev.sys = NULL;
	return E_NOTREADY;
}

int dev_destroy(u32 id)
{
	int r;

	if (id || !dev.created)
		return E_REFUSED;
	if (dev.chns)
		return E_REFUSED;
	if (MHalVpeIspEnableIrq(0, 1, 0) != 1) {
		pr_err("isp: interrupt not disabled\n");
		return 3;
	}
	dev.irq_on = false;
	if (dev.irq)
		free_irq(dev.irq, &dev);
	if (MHalVpeIspDeInit() != 1) {
		pr_err("isp: MHalVpeIspDeInit failed\n");
		return 3;
	}
	r = mi_sys_UnRegisterDev(dev.sys);
	if (r)
		pr_err("isp: unregister %d\n", r);
	iq_ways_free();
	dev.created = false;
	dev.sys = NULL;
	dev.sensors = dev.irq = dev.passes = 0;
	dev.starts = dev.dones = dev.tags = dev.last = 0;
	dev.realtime = false;
	dev.cmdq_now = NULL;
	dev.pts = 0;
	memset(dev.tag, 0, sizeof(dev.tag));
	dev.depth = 0;
	return r;
}

/* ---- IQ API data (spec §4.6) ---- */

struct isp_api_hdr { u32 head, len, id, chn, dev, rsv; };

/* the IQ data buffers of a process: its user address, and the memory behind it */
struct iq_buf {
	struct list_head link;
	void __user *uva;
	void *va;
	u64 pa;
	u32 size;
};
static LIST_HEAD(iq_bufs);
static DEFINE_MUTEX(iq_bufs_lock);

static int iq_alloc(u32 size, u32 *uva)
{
	struct iq_buf *b = kzalloc(sizeof(*b), GFP_KERNEL);
	void *u = NULL;

	if (!b)
		return E_NOMEM;
	if (mi_sys_MMA_Alloc("mma_heap_name0", "IspApiDataBuf", size, &b->pa) || !b->pa)
		goto no_mma;
	if (mi_sys_Mmap(b->pa, size, &u, 0) || !u)
		goto no_user;
	b->va = mi_sys_Vmap(b->pa, size, 0);
	if (!b->va)
		goto no_kernel;
	b->uva = (void __user *)u;
	b->size = size;
	mutex_lock(&iq_bufs_lock);
	list_add(&b->link, &iq_bufs);
	mutex_unlock(&iq_bufs_lock);
	*uva = (u32)(uintptr_t)u;
	return 0;
no_kernel:
	mi_sys_Munmap(u, size);
no_user:
	mi_sys_MMA_Free(b->pa);
no_mma:
	kfree(b);
	return E_NOMEM;
}

static int iq_free(u32 uva)
{
	struct iq_buf *b;

	mutex_lock(&iq_bufs_lock);
	list_for_each_entry(b, &iq_bufs, link) {
		if (b->uva != (void __user *)(uintptr_t)uva)
			continue;
		mi_sys_UnVmap(b->va);
		mi_sys_Munmap((void *)b->uva, b->size);
		mi_sys_MMA_Free(b->pa);
		list_del(&b->link);
		kfree(b);
		break;
	}
	mutex_unlock(&iq_bufs_lock);
	return 0;
}

/* the kernel's view of the user data: an IQ data buffer the address starts and its size, or NULL */
static void *iq_mapped(void __user *data, u32 *size)
{
	struct iq_buf *b;
	void *va = NULL;

	mutex_lock(&iq_bufs_lock);
	list_for_each_entry(b, &iq_bufs, link)
		if (b->uva == data) {
			va = b->va;
			*size = b->size;
			break;
		}
	mutex_unlock(&iq_bufs_lock);
	return va;
}

/* the data of one IQ call in the channel's bounce buffer, as the user wrote it */
static void *iq_bounce(struct iq_way *w, void __user *data, u32 len)
{
	u32 left;

	if (!w->buf) {
		w->buf = vmalloc(IQ_BOUNCE);
		if (!w->buf)
			return NULL;
	}
	*(u32 *)w->buf = 0;
	left = copy_from_user(w->buf, data, len);
	if (left)
		memset(w->buf + len - left, 0, left);
	return w->buf;
}

static int iq_call(struct isp_api_hdr *h, void __user *data, bool set)
{
	struct iq_way *w;
	void *buf;
	u32 room = IQ_BOUNCE;
	int r;

	if (h->chn >= CHNS)
		return E_NOMEM;
	w = set ? &dev.iq_set[h->chn] : &dev.iq_get[h->chn];
	down(&w->lock);
	buf = iq_mapped(data, &room);
	/* data longer than the buffer it goes through is refused before anything is copied */
	if (h->len > room) {
		up(&w->lock);
		return E_PARAM;
	}
	if (!buf) {
		buf = iq_bounce(w, data, h->len);
		if (!buf) {
			up(&w->lock);
			return E_BUF;
		}
	}
	if (set) {
		r = MHalIspApiSet(h->dev, h->chn, h->id, h->len, buf);
	} else {
		r = MHalIspApiGet(h->dev, h->chn, h->id, h->len, buf);
		mi_sys_VFlushInvCache(buf, h->len);
		if (buf == w->buf && copy_to_user(data, buf, h->len))
			pr_err("isp: IQ data %x not given back\n", h->id);
	}
	up(&w->lock);
	return r;
}

/* ---- /dev/mi_isp (spec §4.3) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	switch (nr) {
	case 0x00: return dev_create(k[0], k[1]);
	case 0x01: return dev_destroy(k[0]);
	case 0x02: return chn_create(k[0], k[1], (struct u_attr *)(k + 2));
	case 0x03: return chn_destroy(k[0], k[1]);
	case 0x04: return chn_set_crop(k[0], k[1], (struct u_rect *)(k + 2));
	case 0x05: return chn_get_crop(k[0], k[1], (struct u_rect *)(k + 2));
	case 0x06: return chn_set_param(k[0], k[1], (struct u_param *)(k + 2));
	case 0x07: return chn_get_param(k[0], k[1], (struct u_param *)(k + 2));
	case 0x08: return chn_start(k[0], k[1]);
	case 0x09: return chn_stop(k[0], k[1]);
	case 0x0a: return port_set(k[0], k[1], k[2], (struct u_out *)(k + 3));
	case 0x0b: return port_get(k[0], k[1], k[2], (struct u_out *)(k + 3));
	case 0x0c: return port_enable(k[0], k[1], k[2]);
	case 0x0d: return port_disable(k[0], k[1], k[2]);
	case 0x0e: k[1] = 0; return iq_alloc(k[0], &k[1]);
	case 0x0f: return iq_free(k[0]);
	case 0x10: return iq_call((struct isp_api_hdr *)k, (void __user *)(uintptr_t)k[6], true);
	case 0x11: return iq_call((struct isp_api_hdr *)k, (void __user *)(uintptr_t)k[6], false);
	/* a function run in the interrupt is for kernel code only, through the exported calls */
	case 0x12: return E_KERNEL_MODE;
	case 0x13: return E_KERNEL_MODE;
	case 0x14: return skip_frames(k[0], k[1], k[2]);
	case 0x15: return zoom_load(k[0], k[1], (void __user *)(uintptr_t)k[3], k[2]);
	case 0x16: return zoom_start(k[0], k[1], (struct u_zoom *)(k + 2));
	case 0x17: return zoom_stop(k[0], k[1]);
	case 0x18: return zoom_get(k[0], k[1], (struct u_zoom *)(k + 2));
	}
	return -EIO;
}

#define PAYLOAD_MAX	0x58	/* CreateChannel's */

static long isp_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0x18)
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
static int isp_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	isp_init();
	mutex_unlock(&api);
	return 0;
}

static int isp_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	isp_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations isp_fops = {
	.owner = THIS_MODULE,
	.open = isp_open,
	.unlocked_ioctl = isp_ioctl,
	.release = isp_release,
};

static struct miscdevice isp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_isp",
	.fops = &isp_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules: the ioctls' twins (spec §4.3) ---- */

#define LOCKED(call) ({ int __r; mutex_lock(&api); __r = (call); mutex_unlock(&api); __r; })

int MI_ISP_CreateDevice(u32 d, u32 *attr) { return attr ? LOCKED(dev_create(d, *attr)) : E_NULL; }
EXPORT_SYMBOL(MI_ISP_CreateDevice);
int MI_ISP_DestoryDevice(u32 d) { return LOCKED(dev_destroy(d)); }
EXPORT_SYMBOL(MI_ISP_DestoryDevice);
int MI_ISP_CreateChannel(u32 d, u32 chn, struct u_attr *a) { return LOCKED(chn_create(d, chn, a)); }
EXPORT_SYMBOL(MI_ISP_CreateChannel);
int MI_ISP_DestroyChannel(u32 d, u32 chn) { return LOCKED(chn_destroy(d, chn)); }
EXPORT_SYMBOL(MI_ISP_DestroyChannel);
int MI_ISP_SetInputPortCrop(u32 d, u32 chn, struct u_rect *r) { return LOCKED(chn_set_crop(d, chn, r)); }
EXPORT_SYMBOL(MI_ISP_SetInputPortCrop);
int MI_ISP_GetInputPortCrop(u32 d, u32 chn, struct u_rect *r) { return LOCKED(chn_get_crop(d, chn, r)); }
EXPORT_SYMBOL(MI_ISP_GetInputPortCrop);
int MI_ISP_SetChnParam(u32 d, u32 chn, struct u_param *p) { return LOCKED(chn_set_param(d, chn, p)); }
EXPORT_SYMBOL(MI_ISP_SetChnParam);
int MI_ISP_GetChnParam(u32 d, u32 chn, struct u_param *p) { return LOCKED(chn_get_param(d, chn, p)); }
EXPORT_SYMBOL(MI_ISP_GetChnParam);
int MI_ISP_StartChannel(u32 d, u32 chn) { return LOCKED(chn_start(d, chn)); }
EXPORT_SYMBOL(MI_ISP_StartChannel);
int MI_ISP_StopChannel(u32 d, u32 chn) { return LOCKED(chn_stop(d, chn)); }
EXPORT_SYMBOL(MI_ISP_StopChannel);
int MI_ISP_SetOutputPortParam(u32 d, u32 chn, u32 port, struct u_out *o) { return LOCKED(port_set(d, chn, port, o)); }
EXPORT_SYMBOL(MI_ISP_SetOutputPortParam);
int MI_ISP_GetOutputPortParam(u32 d, u32 chn, u32 port, struct u_out *o) { return LOCKED(port_get(d, chn, port, o)); }
EXPORT_SYMBOL(MI_ISP_GetOutputPortParam);
int MI_ISP_EnableOutputPort(u32 d, u32 chn, u32 port) { return LOCKED(port_enable(d, chn, port)); }
EXPORT_SYMBOL(MI_ISP_EnableOutputPort);
int MI_ISP_DisableOutputPort(u32 d, u32 chn, u32 port) { return LOCKED(port_disable(d, chn, port)); }
EXPORT_SYMBOL(MI_ISP_DisableOutputPort);
int MI_ISP_Alloc_IQDataBuf(u32 size, u32 *uva) { *uva = 0; return LOCKED(iq_alloc(size, uva)); }
EXPORT_SYMBOL(MI_ISP_Alloc_IQDataBuf);
int MI_ISP_Free_IQDataBuf(u32 uva) { return LOCKED(iq_free(uva)); }
EXPORT_SYMBOL(MI_ISP_Free_IQDataBuf);
int MI_ISP_SetIQApiData(struct isp_api_hdr *h, void __user *data) { return LOCKED(iq_call(h, data, true)); }
EXPORT_SYMBOL(MI_ISP_SetIQApiData);
int MI_ISP_GetIQApiData(struct isp_api_hdr *h, void __user *data) { return LOCKED(iq_call(h, data, false)); }
EXPORT_SYMBOL(MI_ISP_GetIQApiData);
int MI_ISP_CallBackTask_Register(u32 d, struct u_callback *cb) { return LOCKED(callback_add(d, cb)); }
EXPORT_SYMBOL(MI_ISP_CallBackTask_Register);
int MI_ISP_CallBackTask_Unregister(u32 d, struct u_callback *cb) { return LOCKED(callback_remove(d, cb)); }
EXPORT_SYMBOL(MI_ISP_CallBackTask_Unregister);
int MI_ISP_SkipFrame(u32 d, u32 chn, u32 n) { return LOCKED(skip_frames(d, chn, n)); }
EXPORT_SYMBOL(MI_ISP_SkipFrame);
int MI_ISP_LoadPortZoomTable(u32 d, u32 chn, u32 *t) { return LOCKED(zoom_load(d, chn, (void __user *)(uintptr_t)t[1], t[0])); }
EXPORT_SYMBOL(MI_ISP_LoadPortZoomTable);
int MI_ISP_StartPortZoom(u32 d, u32 chn, struct u_zoom *z) { return LOCKED(zoom_start(d, chn, z)); }
EXPORT_SYMBOL(MI_ISP_StartPortZoom);
int MI_ISP_StopPortZoom(u32 d, u32 chn) { return LOCKED(zoom_stop(d, chn)); }
EXPORT_SYMBOL(MI_ISP_StopPortZoom);
int MI_ISP_GetPortCurZoomAttr(u32 d, u32 chn, struct u_zoom *z) { return LOCKED(zoom_get(d, chn, z)); }
EXPORT_SYMBOL(MI_ISP_GetPortCurZoomAttr);

/* the word an input port's sideband carries for VIF: the ISP takes realtime tasks (spec §3.8, §4.7) */
void MI_ISP_PASS_SetEnqueueMsg(u32 d, u32 chn, u32 on)
{
	mi_sys_SetInputPortSidebandMsg(dev.sys, chn, 0, 0, 0x8000000000000000ull | (on != 0));
}
EXPORT_SYMBOL(MI_ISP_PASS_SetEnqueueMsg);

/* ---- the module ---- */

static int __init microcam_isp_init(void)
{
	u32 n;
	int r;

	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, in_check) != 0x1c ||
		     offsetof(struct pass, own_thread) != 0x30 || offsetof(struct pass, in_caps) != 0x40 ||
		     offsetof(struct pass, unbind_in_after) != 0x54 || offsetof(struct pass, unbind_out_after) != 0x64 ||
		     offsetof(struct pass, in_ports) != 0x6c || offsetof(struct pass, tasks) != 0x8c ||
		     offsetof(struct pass, reset) != 0x94);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, in_pass) != 0x24 ||
		     offsetof(struct dev_info, pass) != 0x38);
	BUILD_BUG_ON(offsetof(struct buf_info, layout) != 0x34 || offsetof(struct buf_info, pa) != 0x48 ||
		     offsetof(struct buf_info, size) != 0x6c || offsetof(struct buf_info, crop_x) != 0x7c ||
		     offsetof(struct buf_info, drop) != 0x1c);
	BUILD_BUG_ON(sizeof(struct buf_part) != 0x38 || offsetof(struct buf_part, w) != 0x10 ||
		     offsetof(struct buf_part, pa) != 0x20 || offsetof(struct buf_part, stride) != 0x30);
	BUILD_BUG_ON(sizeof(struct buf_conf) != 0x78 || offsetof(struct buf_conf, w) != 0x18 ||
		     offsetof(struct buf_conf, fmt) != 0x20 || offsetof(struct pre_meta, conf) != 0x18);
	BUILD_BUG_ON(sizeof(struct mhal_in) != 0x44 || offsetof(struct mhal_in, input) != 0x18 ||
		     offsetof(struct mhal_in, not_scl) != 0x30 || offsetof(struct mhal_in, rot) != 0x3c);
	BUILD_BUG_ON(sizeof(struct mhal_dma) != 0x48 || offsetof(struct mhal_dma, meta) != 0x30 ||
		     offsetof(struct mhal_dma, x) != 0x3a || offsetof(struct mhal_desc, meta) != 0x28 ||
		     offsetof(struct mhal_desc, dma) != 0x78 || sizeof(struct mhal_early) != 0x48);
	BUILD_BUG_ON(sizeof(struct u_attr) != 0x50 || sizeof(struct u_param) != 0x10 || sizeof(struct u_out) != 0xc ||
		     sizeof(struct zoom_entry) != 10 || sizeof(struct u_callback) != 0x18);
	for (n = 0; n < CHNS; n++) {
		init_rwsem(&chn_locks[n]);
		sema_init(&dev.iq_set[n].lock, 1);
		sema_init(&dev.iq_get[n].lock, 1);
	}
	for (n = 0; n < 2; n++) {
		INIT_LIST_HEAD(&dev.cb[n]);
		spin_lock_init(&dev.cb_lock[n]);
	}
	init_waitqueue_head(&dev.done);
	isp_dir = proc_mkdir("mi_modules/mi_isp", NULL);
	if (!isp_dir)
		return -ENOENT;
	r = misc_register(&isp_misc);
	if (r) {
		proc_remove(isp_dir);
		return r;
	}
	return 0;
}

static void __exit microcam_isp_exit(void)
{
	struct callback *e, *t;
	u32 n;

	misc_deregister(&isp_misc);
	mutex_lock(&api);
	while (inits)
		isp_deinit();
	mutex_unlock(&api);
	for (n = 0; n < 2; n++)
		list_for_each_entry_safe(e, t, &dev.cb[n], link)
			kfree(e);
	proc_remove(isp_dir);
}

module_init(microcam_isp_init);
module_exit(microcam_isp_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: image signal processor driver in place of mi_isp");
