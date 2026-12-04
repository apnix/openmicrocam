// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: our MI core in place of the vendor mi_sys.ko of the YIZHAN 4K camera (SigmaStar SSC8836 / Mercury6).
 * The vendor's module: docs/firmware/components/mi_sys-1-engine.md («engine») and mi_sys-2-interfaces.md («ifaces»).
 *
 * Interface: the vendor one. Every MI kernel module registers its devices here and runs its frames through the
 * engine by the registration record and the pass callbacks of engine §2; the 154 exports the vendor's module has are
 * ours under the same names and signatures; `/dev/mi_sys` (through mi_common's device frame, ours or the vendor's)
 * takes the same 44 ioctls in the MI wrapper with the same payloads and MI error codes, and `/dev/mi_poll` serves the
 * poll fds. libmi_sys, the MI modules of the vendor's and ours, and their callers run on it unchanged.
 *
 * Inside, the engine is ours: its objects, queues and threads are laid out as this module needs them; only what a
 * caller sees is the vendor's — the layouts of engine §1.2 that modules read (BufInfo, BufConf, the task words, the
 * allocator objects) and the order and context of every callback.
 *
 * This file: the module, the life of the core (Init / Exit), `/dev/mi_sys`, the kernel-mode MI_SYS_* calls and the
 * exports that only wrap one call of another part.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/ktime.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include "sys.h"

MICROCAM_MEMZERO

/* ---- parameters (ifaces §2.2) ---- */
int debug_level = 2;
module_param(debug_level, int, 0644);
static char debug_file[256], debug_func[256];
module_param_string(debug_file, debug_file, sizeof(debug_file), 0644);
module_param_string(debug_func, debug_func, sizeof(debug_func), 0644);

DEFINE_MUTEX(api_lock);
struct sys_dev *sys_self;

const char *const mod_names[MODULES] = {
	"ive", "vdf", "venc", "rgn", "ai", "ao", "vif", "vpe", "vdec", "sys", "fb", "hdmi", "divp", "gfx", "vdisp",
	"disp", "os", "iae", "md", "od", "shadow", "warp", "uac", "ldc", "sd", "panel", "cipher", "sensor", "wlan", "ipu",
	"mipitx", "gyro", "jpd", "isp", "scl", "wbc",
};

const char sys_version[] = "OpenMicroCam microcam_sys";

static struct proc_dir_entry *own_dir, *pe_free;

/* mi_common's (ifaces §1.4) */
extern const struct proc_ops mi_device_number_ops, mi_device_version_ops, mi_device_debug_file_ops,
	mi_device_debug_func_ops;
struct proc_dir_entry *MI_DEVICE_GetProcModuleDir(void);

struct proc_dir_entry *sys_proc_root(void)
{
	return MI_DEVICE_GetProcModuleDir();
}

/* a module's procfs directory comes back unchanged: the module already holds it */
struct proc_dir_entry *MI_COMMON_RealGetSelfDir(struct proc_dir_entry *dir)
{
	return dir;
}
EXPORT_SYMBOL(MI_COMMON_RealGetSelfDir);

void sys_log(int level, const char *fmt, ...)
{
	va_list ap;

	if (level >= LOG_INFO && debug_level <= 4)
		return;
	if (level == LOG_WRN && debug_level < 2)
		return;
	va_start(ap, fmt);
	vprintk(fmt, ap);
	va_end(ap);
	/* enable_backtrace of mi_sys0: an error shows how it was reached */
	if (level == LOG_ERR && sys_backtrace)
		dump_stack();
}

u64 sys_mono_ns(void)
{
	return ktime_get_ns();
}

u64 sys_now_us(void)
{
	return div_u64(ktime_get_ns(), 1000);
}

/* ======================================================================================================== */
/* time (ifaces §3.2 0x07–0x09)                                                                              */
/* ======================================================================================================== */

static u64 pts_base, pts_mono;

static int get_cur_pts(u64 *pts)
{
	*pts = sys_now_us() - pts_mono + pts_base;
	return 0;
}

static int init_pts(u64 base)
{
	pts_base = base;
	pts_mono = sys_now_us();
	return 0;
}

int mi_sys_GetCurPts(u64 *pts)
{
	return get_cur_pts(pts);
}
EXPORT_SYMBOL(mi_sys_GetCurPts);

int mi_sys_MiPts2BootTimePts(u64 pts, u64 *out)
{
	*out = pts + pts_mono - pts_base;
	return 0;
}
EXPORT_SYMBOL(mi_sys_MiPts2BootTimePts);

void recode_timestamp(int line, const char *name);

int mi_sys_RecodeTimeStamp(int line, const char *name)
{
	recode_timestamp(line, name);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RecodeTimeStamp);

/* ======================================================================================================== */
/* the core's life (ifaces §2.3–§2.5)                                                                        */
/* ======================================================================================================== */

static int inits;
static DEFINE_MUTEX(life_lock);

int sys_init_count(void)
{
	mutex_lock(&life_lock);
	inits++;
	mutex_unlock(&life_lock);
	return 0;
}

/* the last Exit waits up to ten seconds for every other device to go; the core itself stays loaded */
int sys_exit_count(void)
{
	struct sys_dev *d;
	int i, others = 1;

	mutex_lock(&life_lock);
	if (inits > 1) {
		inits--;
		mutex_unlock(&life_lock);
		return 0;
	}
	for (i = 0; i < 100 && others; i++) {
		others = 0;
		down_read(&devs_lock);
		list_for_each_entry(d, &devs, node)
			others += d != sys_self;
		up_read(&devs_lock);
		if (others)
			msleep(100);
	}
	if (others) {
		mutex_unlock(&life_lock);
		return E_BUSY;
	}
	inits = 0;
	mutex_unlock(&life_lock);
	return 0;
}

int mi_sys_Init(void)
{
	return sys_init_count();
}
EXPORT_SYMBOL(mi_sys_Init);

int mi_sys_Exit(void)
{
	return sys_exit_count();
}
EXPORT_SYMBOL(mi_sys_Exit);

/* ======================================================================================================== */
/* /dev/mi_sys (ifaces §3)                                                                                   */
/* ======================================================================================================== */

struct mi_ctx {
	const char *name;
	u32 from;
	struct mutex *held;
	struct mi_client { void *obj; pid_t tgid, pid; } *client;
};

static pid_t caller_tgid(struct mi_ctx *c)
{
	return c->client ? c->client->tgid : (current->mm ? current->tgid : -1);
}

#define LOCKED(c)	do { mutex_lock(&api_lock); (c)->held = &api_lock; } while (0)
#define U32(p, off)	(*(u32 *)((u8 *)(p) + (off)))
#define U64(p, off)	(*(u64 *)((u8 *)(p) + (off)))
#define CP(p, off)	((struct chnport *)((u8 *)(p) + (off)))

static int io_init(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return sys_init_count();
}

static int io_exit(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return sys_exit_count();
}

static int io_bind(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return bind_ports(CP(p, 0), CP(p, 0x10), U32(p, 0x20), U32(p, 0x24), BIND_FRAME, 0);
}

static int io_bind2(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return bind_ports(CP(p, 0), CP(p, 0x10), U32(p, 0x20), U32(p, 0x24), U32(p, 0x28), U32(p, 0x2c));
}

static int io_unbind(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return unbind_ports(CP(p, 0), CP(p, 0x10));
}

static int io_bind_by_dest(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return get_bind_by_dest(CP(p, 0x10), CP(p, 0), &U32(p, 0x28));
}

static int io_version(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	memset(p, 0, 0x80);
	strscpy(p, sys_version, 0x80);
	return 0;
}

static int io_cur_pts(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return get_cur_pts(p);
}

static int io_init_pts(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return init_pts(U64(p, 0));
}

static int io_mmap(struct mi_ctx *c, void *p)
{
	void *va = NULL;
	int r;

	LOCKED(c);
	r = mem_map_user(U64(p, 0x10), U32(p, 4), *(u8 *)p, &va);
	U32(p, 8) = (u32)(uintptr_t)va;
	return r;
}

static int io_munmap(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return mem_unmap_user((void *)(uintptr_t)U32(p, 0), U32(p, 4));
}

/* the caller's virtual address to MIU: its page tables, walked */
static int va_to_pa(u32 va, u64 *pa)
{
	struct vm_area_struct *v;
	unsigned long pfn;
	int r = E_PARAM;

	if (!current->mm)
		return E_UNEXIST;
	mmap_write_lock(current->mm);
	v = find_vma(current->mm, va);
	if (v && va >= v->vm_start && !mc_user_pfn(v, va, &pfn)) {
		*pa = cpu_to_miu(((u64)pfn << PAGE_SHIFT) | (va & ~PAGE_MASK));
		r = 0;
	}
	mmap_write_unlock(current->mm);
	return r;
}

static int io_va2pa(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return va_to_pa(U32(p, 0), &U64(p, 8));
}

#define RIU_VA(a)	((void __iomem *)(uintptr_t)(((a) & ~3u) + 0xDE000000u))

static bool riu_ok(u32 a)
{
	return a >= mc_riu_phys() && a < mc_riu_phys() + mc_riu_size();
}

static int set_reg(u32 a, u16 v, u16 mask)
{
	if (!riu_ok(a))
		return E_FAILED;
	writew((readw(RIU_VA(a)) & ~mask) | (v & mask), RIU_VA(a));
	return 0;
}

static int get_reg(u32 a, u16 *v)
{
	if (!riu_ok(a))
		return E_FAILED;
	*v = readw(RIU_VA(a));
	return 0;
}

static int io_set_reg(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return set_reg(U32(p, 0), *(u16 *)((u8 *)p + 4), *(u16 *)((u8 *)p + 6));
}

static int io_get_reg(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return get_reg(U32(p, 0), (u16 *)((u8 *)p + 4));
}

static int set_chn_heap(u32 mod, u32 dev, u32 chn, const char *heap)
{
	struct sys_dev *d = dev_find(mod, dev);

	if (!d)
		return E_FAILED;
	if (chn >= d->nchn)
		return E_PARAM;
	if (d->chn_heap)
		return E_NOT_SUPPORT;
	if (mmu_on)
		log_wrn("microcam_sys: channel heap ignored while MMU is on\n");
	strscpy(d->chn[chn].heap, heap, sizeof(d->chn[chn].heap));
	return 0;
}

static int get_chn_heap(u32 mod, u32 dev, u32 chn, char *out, u32 len)
{
	struct sys_dev *d = dev_find(mod, dev);

	if (!d)
		return E_FAILED;
	if (chn >= d->nchn)
		return E_PARAM;
	strscpy(out, d->chn[chn].heap, min_t(u32, len, 0x40));
	return 0;
}

static int io_set_chn_heap(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	((char *)p)[0x4b] = 0;
	return set_chn_heap(U32(p, 0), U32(p, 4), U32(p, 8), (char *)p + 0xc);
}

static int io_get_chn_heap(struct mi_ctx *c, void *p)
{
	char name[0x40] = "";
	int r;

	LOCKED(c);
	r = get_chn_heap(U32(p, 0), U32(p, 4), U32(p, 8), name, U32(p, 0x4c));
	memcpy((char *)p + 0xc, name, 0x40);
	return r;
}

static int io_in_get(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_in_get(CP(p, 0), (struct buf_conf *)((u8 *)p + 0x10), (struct buf_info *)((u8 *)p + 0x88),
			   (s32 *)((u8 *)p + 0x190), U32(p, 0x194), U32(p, 0x198), caller_tgid(c));
}

static int io_in_put(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_in_put(U32(p, 0), (struct buf_info *)((u8 *)p + 8), *((u8 *)p + 0x110));
}

static int io_out_get(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_out_get(CP(p, 0), (struct buf_info *)((u8 *)p + 0x10), (s32 *)((u8 *)p + 0x118), U32(p, 0x120),
			    caller_tgid(c));
}

static int io_out_put(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_out_put(U32(p, 0));
}

static int io_set_depth(struct mi_ctx *c, void *p)
{
	struct sys_out *o;

	LOCKED(c);
	o = out_by_chnport(CP(p, 0));
	return o ? set_depth(o, U32(p, 0x10), U32(p, 0x14)) : E_PARAM;
}

static int io_get_depth(struct mi_ctx *c, void *p)
{
	struct sys_out *o;

	LOCKED(c);
	o = out_by_chnport(CP(p, 0));
	if (!o)
		return E_PARAM;
	U32(p, 0x10) = o->user_depth;
	U32(p, 0x14) = o->quota;
	return 0;
}

static int io_get_fd(struct mi_ctx *c, void *p)
{
	struct sys_out *o;

	LOCKED(c);
	o = out_by_chnport(CP(p, 0));
	return o ? poll_get(o, &U32(p, 0x10)) : E_PARAM;
}

int poll_close(int fd);

static int io_close_fd(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return poll_close(U32(p, 0));
}

static int io_port_fd_get(struct mi_ctx *c, void *p)
{
	struct sys_out *o;

	LOCKED(c);
	o = out_by_chnport(CP(p, 0));
	if (!o || o->fd < 0)
		return E_UNEXIST;
	U32(p, 0x10) = o->fd;
	return 0;
}

static int io_port_fd_set(struct mi_ctx *c, void *p)
{
	struct sys_out *o;

	LOCKED(c);
	o = out_by_chnport(CP(p, 0));
	if (!o)
		return E_PARAM;
	o->fd = U32(p, 0x10);
	return 0;
}

static int io_inject(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_inject(U32(p, 0), CP(p, 4));
}

/* "a#b" heap names: the part after '#' is the heap */
static int mma_alloc_user(char *heap, u32 size, u64 *pa, pid_t tgid)
{
	heap[0x1f] = 0;
	return mma_alloc(heap[0] ? heap : NULL, "app-mmaAlloc", size, pa, (u32)tgid, 0) ? E_NOMEM : 0;
}

static int io_mma_alloc(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return mma_alloc_user(p, U32(p, 0x24), &U64(p, 0x28), caller_tgid(c));
}

static int io_mma_free(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_mma_free(U64(p, 0));
}

static int io_flush(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return mem_flush((void *)(uintptr_t)U32(p, 0), U32(p, 4));
}

int msys_read_uuid(u64 *uuid);

static int io_uuid(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return msys_read_uuid(p) ? E_FAILED : 0;
}

/* the user form of a private-pool configuration to the kernel form (ifaces §7.5) */
static int priv_pool_user(void *p, u32 tag)
{
	u32 k[16] = { };
	u32 type = U32(p, 0);

	k[0] = type;
	((u8 *)k)[4] = *((u8 *)p + 8);
	switch (type) {
	case 0:
		k[2] = U32(p, 0x18);
		memcpy(&k[3], (u8 *)p + 0x1c, 0x20);
		break;
	case 1:
	case 2:
		k[2] = U32(p, 4);
		k[3] = U32(p, 0xc);
		k[4] = U32(p, 0x10);
		memcpy(&k[5], (u8 *)p + 0x1c, 0x20);
		k[13] = U32(p, 0x18);
		break;
	case 3:
		k[2] = U32(p, 4);
		k[3] = U32(p, 0xc);
		k[4] = U32(p, 0x10);
		k[5] = U32(p, 0x14);
		memcpy(&k[6], (u8 *)p + 0x1c, 0x20);
		k[14] = U32(p, 0x18);
		break;
	default:
		return E_PARAM;
	}
	return priv_pool_config(k, tag);
}

static int io_priv_pool(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return priv_pool_user(p, 0x4D495F53);
}

static int io_memset(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return bdma_fill(U64(p, 0), U32(p, 0xc), U32(p, 8));
}

static int io_memcpy(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return bdma_copy(U64(p, 0), U64(p, 8), U32(p, 0x10));
}

static int io_fill(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return bdma_fill_frame(p, U32(p, 0x68), (struct rect16 *)((u8 *)p + 0x6c));
}

static int io_blit(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return bdma_blit_frame(p, (struct rect16 *)((u8 *)p + 0x68), (struct frame_data *)((u8 *)p + 0x70),
			       (struct rect16 *)((u8 *)p + 0xd8));
}

static int dev_chn_alloc(char *name, u32 size, u64 *pa, u32 mod, u32 dev, u32 chn, u8 top)
{
	struct sys_dev *d = dev_find(mod, dev);
	char owner[32], heap[32];
	char *hash;

	name[0x1f] = 0;
	hash = strchr(name, '#');
	if (hash) {
		strscpy(owner, name, min_t(size_t, sizeof(owner), hash - name + 1));
		strscpy(heap, hash + 1, sizeof(heap));
	} else {
		strscpy(owner, name, sizeof(owner));
		heap[0] = 0;
	}
	if (!d)
		return E_FAILED;
	return priv_heap_alloc(d, chn, heap[0] ? heap : NULL, owner[0] ? owner : "app-privAlloc", size, pa, top);
}

static int io_priv_alloc(struct mi_ctx *c, void *p)
{
	int r;

	LOCKED(c);
	U32(p, 0x20) = 0;
	r = dev_chn_alloc(p, U32(p, 0x24), &U64(p, 0x28), U32(p, 0x30), U32(p, 0x34), U32(p, 0x38), *((u8 *)p + 0x3c));
	if (!r)
		mma_record_user(U64(p, 0x28), caller_tgid(c), 4);
	return r;
}

static int io_priv_free(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_mma_free(U64(p, 0));
}

static int set_low_latency(struct chnport *cp, u8 on, u32 param)
{
	struct sys_out *o = out_by_chnport(cp);

	if (!o)
		return E_PARAM;
	if (!on) {
		o->lowlat = 0;
		o->lowlat_param = 0;
	} else if (param) {
		o->lowlat = on;
		o->lowlat_param = param;
	}
	return 0;
}

static int io_low_latency(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return set_low_latency(CP(p, 0), *((u8 *)p + 0x10), U32(p, 0x14));
}

static int io_dup(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_dup(U32(p, 0), (s32 *)((u8 *)p + 4));
}

static int io_picture_set(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_picture_set(U32(p, 0), (struct buf_info *)((u8 *)p + 8), U32(p, 0x110));
}

static int io_picture_on(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_picture_enable(U32(p, 0));
}

static int io_picture_off(struct mi_ctx *c, void *p)
{
	LOCKED(c);
	return user_picture_disable(U32(p, 0));
}

typedef int (*io_fn)(struct mi_ctx *c, void *p);

static io_fn ioctls[0x2c] = {
	io_init, io_exit, io_bind, io_bind2, io_unbind, io_bind_by_dest, io_version, io_cur_pts,
	io_init_pts, io_init_pts, io_mmap, io_munmap, io_va2pa, io_set_reg, io_get_reg, io_set_chn_heap,
	io_get_chn_heap, io_in_get, io_in_put, io_out_get, io_out_put, io_set_depth, io_get_depth, io_get_fd,
	io_close_fd, io_port_fd_get, io_port_fd_set, io_inject, io_mma_alloc, io_mma_free, io_flush, io_uuid,
	io_priv_pool, io_memset, io_memcpy, io_fill, io_blit, io_priv_alloc, io_priv_free, io_low_latency,
	io_dup, io_picture_set, io_picture_on, io_picture_off,
};

/* the object mi_common's device frame takes (ifaces §1.2) */
struct mi_obj {
	struct list_head node;
	u32 rsv;
	const char *name;
	u32 minor;
	void *dev;
	io_fn *calls;
	int ncalls;
	void (*connected)(void *client);
	void (*disconnected)(void *client);
	int (*resume)(void);
	int (*suspend)(void);
	struct mutex *lock;
};

static DEFINE_MUTEX(obj_lock);

static void process_in(void *client)
{
	sys_init_count();
}

static void process_out(void *client)
{
	struct mi_client *c = client;

	handles_free_process(c->tgid);
	sys_exit_count();
}

static int sys_resume(void)
{
	return sys_resume_mem();
}

static int sys_suspend(void)
{
	sys_suspend_mem();
	return 0;
}

static struct mi_obj sys_obj = {
	.name = "sys", .calls = ioctls, .ncalls = ARRAY_SIZE(ioctls), .connected = process_in,
	.disconnected = process_out, .resume = sys_resume, .suspend = sys_suspend, .lock = &obj_lock,
};

int MI_DEVICE_Register(struct mi_obj *o);
void MI_DEVICE_Unregister(struct mi_obj *o);

/* ======================================================================================================== */
/* the kernel-mode MI_SYS_* calls (ifaces §3.4): the same work as the ioctls, for a caller in the kernel     */
/* ======================================================================================================== */

#define KCALL(body) ({ int __r; mutex_lock(&api_lock); __r = (body); mutex_unlock(&api_lock); __r; })

int MI_SYS_Init(u16 soc) { return sys_init_count(); }
EXPORT_SYMBOL(MI_SYS_Init);
int MI_SYS_Exit(u16 soc) { return sys_exit_count(); }
EXPORT_SYMBOL(MI_SYS_Exit);

int MI_SYS_BindChnPort(u16 soc, struct chnport *s, struct chnport *d, u32 sf, u32 df)
{
	return KCALL(bind_ports(s, d, sf, df, BIND_FRAME, 0));
}
EXPORT_SYMBOL(MI_SYS_BindChnPort);

int MI_SYS_BindChnPort2(u16 soc, struct chnport *s, struct chnport *d, u32 sf, u32 df, u32 type, u32 param)
{
	return KCALL(bind_ports(s, d, sf, df, type, param));
}
EXPORT_SYMBOL(MI_SYS_BindChnPort2);

int MI_SYS_UnBindChnPort(u16 soc, struct chnport *s, struct chnport *d)
{
	return KCALL(unbind_ports(s, d));
}
EXPORT_SYMBOL(MI_SYS_UnBindChnPort);

int MI_SYS_GetBindbyDest(u16 soc, struct chnport *d, struct chnport *s, u32 *type)
{
	return KCALL(get_bind_by_dest(d, s, type));
}
EXPORT_SYMBOL(MI_SYS_GetBindbyDest);

int MI_SYS_GetVersion(u16 soc, char *v)
{
	memset(v, 0, 0x80);
	strscpy(v, sys_version, 0x80);
	return 0;
}
EXPORT_SYMBOL(MI_SYS_GetVersion);

int MI_SYS_GetCurPts(u16 soc, u64 *pts) { return get_cur_pts(pts); }
EXPORT_SYMBOL(MI_SYS_GetCurPts);
int MI_SYS_InitPtsBase(u16 soc, u64 pts) { return init_pts(pts); }
EXPORT_SYMBOL(MI_SYS_InitPtsBase);
int MI_SYS_SyncPts(u16 soc, u64 pts) { return init_pts(pts); }
EXPORT_SYMBOL(MI_SYS_SyncPts);
int MI_SYS_SetReg(u16 soc, u32 a, u16 v, u16 m) { return set_reg(a, v, m); }
EXPORT_SYMBOL(MI_SYS_SetReg);
int MI_SYS_GetReg(u16 soc, u32 a, u16 *v) { return get_reg(a, v); }
EXPORT_SYMBOL(MI_SYS_GetReg);
int MI_SYS_ReadUuid(u16 soc, u64 *u) { return msys_read_uuid(u) ? E_FAILED : 0; }
EXPORT_SYMBOL(MI_SYS_ReadUuid);
int MI_SYS_Va2Pa(void *va, u64 *pa) { return va_to_pa((u32)(uintptr_t)va, pa); }
EXPORT_SYMBOL(MI_SYS_Va2Pa);

int MI_SYS_Mmap(u64 pa, u32 size, void **va, u8 cached)
{
	return mem_map_user(pa, size, cached, va);
}
EXPORT_SYMBOL(MI_SYS_Mmap);

int MI_SYS_Munmap(void *va, u32 size) { return mem_unmap_user(va, size); }
EXPORT_SYMBOL(MI_SYS_Munmap);
int MI_SYS_FlushInvCache(void *va, u32 len) { return mem_flush(va, len); }
EXPORT_SYMBOL(MI_SYS_FlushInvCache);

int MI_SYS_SetChnMMAConf(u16 soc, u32 mod, u32 dev, u32 chn, char *heap)
{
	return KCALL(set_chn_heap(mod, dev, chn, heap));
}
EXPORT_SYMBOL(MI_SYS_SetChnMMAConf);

int MI_SYS_GetChnMMAConf(u16 soc, u32 mod, u32 dev, u32 chn, char *buf, u32 len)
{
	return KCALL(get_chn_heap(mod, dev, chn, buf, len));
}
EXPORT_SYMBOL(MI_SYS_GetChnMMAConf);

int MI_SYS_ChnInputPortGetBuf(struct chnport *cp, struct buf_conf *c, struct buf_info *b, s32 *h, s32 ms)
{
	return KCALL(user_in_get(cp, c, b, h, ms, MAP_VA, current->mm ? current->tgid : -1));
}
EXPORT_SYMBOL(MI_SYS_ChnInputPortGetBuf);

int MI_SYS_ChnInputPortPutBuf(s32 h, struct buf_info *b, u8 drop)
{
	return KCALL(user_in_put(h, b, drop));
}
EXPORT_SYMBOL(MI_SYS_ChnInputPortPutBuf);

int MI_SYS_ChnOutputPortGetBuf(struct chnport *cp, struct buf_info *b, s32 *h)
{
	return KCALL(out_kernel_get(cp, b, h, 0xA0000000));
}
EXPORT_SYMBOL(MI_SYS_ChnOutputPortGetBuf);

int MI_SYS_ChnOutputPortPutBuf(s32 h) { return KCALL(user_out_put(h)); }
EXPORT_SYMBOL(MI_SYS_ChnOutputPortPutBuf);
int MI_SYS_ChnPortInjectBuf(s32 h, struct chnport *d) { return KCALL(user_inject(h, d)); }
EXPORT_SYMBOL(MI_SYS_ChnPortInjectBuf);

int MI_SYS_SetChnOutputPortDepth(u16 soc, struct chnport *cp, u32 user, u32 queue)
{
	struct sys_out *o = out_by_chnport(cp);

	return o ? KCALL(set_depth(o, user, queue)) : E_PARAM;
}
EXPORT_SYMBOL(MI_SYS_SetChnOutputPortDepth);

int MI_SYS_GetChnOutputPortDepth(u16 soc, struct chnport *cp, u32 *user, u32 *queue)
{
	struct sys_out *o = out_by_chnport(cp);

	if (!o)
		return E_PARAM;
	if (user)
		*user = o->user_depth;
	if (queue)
		*queue = o->quota;
	return 0;
}
EXPORT_SYMBOL(MI_SYS_GetChnOutputPortDepth);

int MI_SYS_MMA_Alloc(u16 soc, char *heap, u32 size, u64 *pa)
{
	char h[0x20] = "";

	if (heap)
		strscpy(h, heap, sizeof(h));
	return KCALL(mma_alloc_user(h, size, pa, current->mm ? current->tgid : -1));
}
EXPORT_SYMBOL(MI_SYS_MMA_Alloc);

int MI_SYS_MMA_Free(u16 soc, u64 pa) { return KCALL(user_mma_free(pa)); }
EXPORT_SYMBOL(MI_SYS_MMA_Free);
int MI_SYS_MemsetPa(u16 soc, u64 pa, u32 v, u32 len) { return bdma_fill(pa, len, v); }
EXPORT_SYMBOL(MI_SYS_MemsetPa);
int MI_SYS_MemcpyPa(u16 soc, u64 d, u64 s, u32 len) { return bdma_copy(d, s, len); }
EXPORT_SYMBOL(MI_SYS_MemcpyPa);
int MI_SYS_BufFillPa(u16 soc, struct frame_data *f, u32 v, struct rect16 *r) { return bdma_fill_frame(f, v, r); }
EXPORT_SYMBOL(MI_SYS_BufFillPa);

int MI_SYS_BufBlitPa(u16 soc, struct frame_data *d, struct rect16 *dr, struct frame_data *s, struct rect16 *sr)
{
	return bdma_blit_frame(d, dr, s, sr);
}
EXPORT_SYMBOL(MI_SYS_BufBlitPa);

int MI_SYS_ConfigPrivateMMAPool(u16 soc, void *c)
{
	u8 k[0x3c] = { };

	/* the user union to the flat ioctl form first, as libmi_sys does, then on */
	U32(k, 0) = U32(c, 0);
	k[8] = *((u8 *)c + 4);
	switch (U32(c, 0)) {
	case 0:
		U32(k, 0x18) = U32(c, 8);
		memcpy(k + 0x1c, (u8 *)c + 0xc, 0x1f);
		break;
	case 1:
	case 2:
		U32(k, 4) = U32(c, 8);
		U32(k, 0xc) = U32(c, 0xc);
		U32(k, 0x10) = U32(c, 0x10);
		memcpy(k + 0x1c, (u8 *)c + 0x14, 0x1f);
		U32(k, 0x18) = U32(c, 0x34);
		break;
	case 3:
		U32(k, 4) = U32(c, 8);
		U32(k, 0xc) = U32(c, 0xc);
		U32(k, 0x10) = U32(c, 0x10);
		U32(k, 0x14) = U32(c, 0x14);
		memcpy(k + 0x1c, (u8 *)c + 0x18, 0x20);
		U32(k, 0x18) = U32(c, 0x38);
		break;
	default:
		return E_FAILED;
	}
	return KCALL(priv_pool_user(k, 0x4D495F53));
}
EXPORT_SYMBOL(MI_SYS_ConfigPrivateMMAPool);

int MI_SYS_ChnInputPortSetUserPicture(s32 h, struct buf_info *b, u32 *fps)
{
	return KCALL(user_picture_set(h, b, *fps));
}
EXPORT_SYMBOL(MI_SYS_ChnInputPortSetUserPicture);

int MI_SYS_EnableUserPicture(s32 h) { return KCALL(user_picture_enable(h)); }
EXPORT_SYMBOL(MI_SYS_EnableUserPicture);
int MI_SYS_DisableUserPicture(s32 h) { return KCALL(user_picture_disable(h)); }
EXPORT_SYMBOL(MI_SYS_DisableUserPicture);

/* poll fds do not exist in the kernel */
int MI_SYS_GetFd(struct chnport *cp, s32 *fd)
{
	*fd = -1;
	return E_FAILED;
}
EXPORT_SYMBOL(MI_SYS_GetFd);

int MI_SYS_CloseFd(s32 fd) { return KCALL(poll_close(fd)); }
EXPORT_SYMBOL(MI_SYS_CloseFd);

/* ======================================================================================================== */
/* exports that wrap one call of another part (ifaces §6)                                                    */
/* ======================================================================================================== */

int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *pa)
{
	return mma_alloc(heap, owner, size, pa, 0, 0);
}
EXPORT_SYMBOL(mi_sys_MMA_Alloc);

int mi_sys_MMA_Free(u64 pa) { return mma_free(pa); }
EXPORT_SYMBOL(mi_sys_MMA_Free);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached) { return mem_vmap(pa, size, cached); }
EXPORT_SYMBOL(mi_sys_Vmap);
void mi_sys_UnVmap(void *va) { mem_vunmap(va); }
EXPORT_SYMBOL(mi_sys_UnVmap);
int mi_sys_VFlushInvCache(void *va, u32 size) { return mem_flush(va, size); }
EXPORT_SYMBOL(mi_sys_VFlushInvCache);
int mi_sys_Mmap(u64 pa, u32 size, void **va, u8 cached) { return mem_map_user(pa, size, cached, va); }
EXPORT_SYMBOL(mi_sys_Mmap);
int mi_sys_Munmap(void *va, u32 size) { return mem_unmap_user(va, size); }
EXPORT_SYMBOL(mi_sys_Munmap);
u64 mi_sys_Miu2Cpu_BusAddr(u64 miu) { return miu_to_cpu(miu); }
EXPORT_SYMBOL(mi_sys_Miu2Cpu_BusAddr);
u64 mi_sys_Cpu2Miu_BusAddr(u64 cpu) { return cpu_to_miu(cpu); }
EXPORT_SYMBOL(mi_sys_Cpu2Miu_BusAddr);
int mi_sys_MemcpyPa(u64 d, u64 s, u32 len) { return bdma_copy(d, s, len); }
EXPORT_SYMBOL(mi_sys_MemcpyPa);
int mi_sys_MemsetPa(u64 pa, u32 v, u32 len) { return bdma_fill(pa, len, v); }
EXPORT_SYMBOL(mi_sys_MemsetPa);
int mi_sys_BufFillPa(struct frame_data *f, u32 v, struct rect16 *r) { return bdma_fill_frame(f, v, r); }
EXPORT_SYMBOL(mi_sys_BufFillPa);

int mi_sys_BufBlitPa(struct frame_data *d, struct rect16 *dr, struct frame_data *s, struct rect16 *sr)
{
	return bdma_blit_frame(d, dr, s, sr);
}
EXPORT_SYMBOL(mi_sys_BufBlitPa);

int mi_sys_SetMiuProtect(u8 miu, u8 blk, const char *ids, u32 start, u32 end, u8 on)
{
	return miu_protect_add(miu, blk, ids, start, end, on);
}
EXPORT_SYMBOL(mi_sys_SetMiuProtect);

int mi_sys_setMiuProtectMMa(const char *heap, u32 *ids, u32 n, u8 on)
{
	return mmaheap_protect(heap, ids, n, on);
}
EXPORT_SYMBOL(mi_sys_setMiuProtectMMa);

int mi_sys_IsMmuMma(u8 *on)
{
	*on = mmu_on;
	return 0;
}
EXPORT_SYMBOL(mi_sys_IsMmuMma);

int mi_sys_GetChnMMAConf(u32 mod, u32 dev, u32 chn, char *buf, u32 len)
{
	return get_chn_heap(mod, dev, chn, buf, len);
}
EXPORT_SYMBOL(mi_sys_GetChnMMAConf);

/* the codec / IPU heap by name; on M6 one that does not exist is not made (ifaces §6.1) */
int heap_exists(const char *name);

/*
 * The heap a codec (VENC, VDEC) or the NPU (IPU) keeps its memory in: an MMA heap of that name when the boot made one;
 * else on M6, with a size, a named private pool of that size carved for it (its blocks then live there, and the MIU
 * window the module asks for guards exactly them).
 */
int mi_sys_GetModuleMMaHeapName(struct sys_dev *d, char *name, u32 len, u32 size)
{
	const char *want, *plat = mc_platform_name();
	u32 conf[14] = { 2, 0, MOD_SYS, 0 };
	int r;

	BUG_ON(!name || !d || d->mod >= MODULES);
	if (d->mod == MOD_VENC || d->mod == MOD_VDEC)
		want = "mma_heap_codec";
	else if (d->mod == 0x1d)
		want = "mma_heap_ipu";
	else
		BUG();
	if (heap_exists(want)) {
		strscpy(name, want, len);
		return 0;
	}
	if (!size || !plat || strcmp(plat, "M6"))
		return E_FAILED;
	strscpy(name, want, len);
	((u8 *)conf)[4] = size != ~0u;
	snprintf((char *)&conf[5], 0x20, "#%s", want);
	conf[13] = size;
	r = priv_pool_config(conf, 0);
	return r == E(0x04) ? 0 : r;
}
EXPORT_SYMBOL(mi_sys_GetModuleMMaHeapName);

int mi_sys_PrivateDevChnHeapAlloc(struct sys_dev *d, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa,
				  u8 top)
{
	return priv_heap_alloc(d, chn, heap, owner, size, pa, top);
}
EXPORT_SYMBOL(mi_sys_PrivateDevChnHeapAlloc);

int mi_sys_PrivateDevChnHeapFree(struct sys_dev *d, u32 chn, u64 pa)
{
	return priv_heap_free(d, chn, pa);
}
EXPORT_SYMBOL(mi_sys_PrivateDevChnHeapFree);

/* the boot logo's reservation back to the kernel (fbdev; `logo2free`) */
int mi_sys_FreeMMAPReservedArea(const char *name)
{
	if (!name)
		return E_NULL_PTR;
	return boot_release(name, false) == -ENOENT ? E_UNEXIST : 0;
}
EXPORT_SYMBOL(mi_sys_FreeMMAPReservedArea);

struct mm_struct *mi_sys_GetCur_UserMapCtx(void)
{
	return current->mm;
}
EXPORT_SYMBOL(mi_sys_GetCur_UserMapCtx);

int mi_sys_Read_Uuid(u64 *u)
{
	return msys_read_uuid(u) ? E_FAILED : 0;
}
EXPORT_SYMBOL(mi_sys_Read_Uuid);

void mi_sys_ProductHashGuard(void)
{
}
EXPORT_SYMBOL(mi_sys_ProductHashGuard);

/* an allocation from the channel's heap, no buffer reference */
struct sys_allocation *mi_sys_AllocMMALowLevelBufAllocation(struct sys_dev *d, u32 chn, struct buf_conf *c)
{
	struct sys_allocator *a = default_allocator(chn < d->nchn ? &d->chn[chn] : NULL);
	struct ext_conf e = { 2, 1, 1, 0 };

	return a ? a->ops->alloc(a, "AllocMMALowLevelBuf", c, &e) : NULL;
}
EXPORT_SYMBOL(mi_sys_AllocMMALowLevelBufAllocation);

int mi_sys_ChnOutputPortGetBufPa(struct chnport *cp, struct buf_info *b, s32 *h, u32 flags)
{
	return out_kernel_get(cp, b, h, flags);
}
EXPORT_SYMBOL(mi_sys_ChnOutputPortGetBufPa);

int mi_sys_ChnOutputPortPutBuf(s32 h) { return user_out_put(h); }
EXPORT_SYMBOL(mi_sys_ChnOutputPortPutBuf);
int mi_sys_ChnOutputPortPutBufPa(s32 h) { return user_out_put(h); }
EXPORT_SYMBOL(mi_sys_ChnOutputPortPutBufPa);

int mi_sys_MmapBufToMultiUserVirAddr(void *h, struct buf_info *b, s32 *token, u32 a4, u8 flush)
{
	return map_buf_multi(h, b, token, a4, flush);
}
EXPORT_SYMBOL(mi_sys_MmapBufToMultiUserVirAddr);

struct buf_info *mi_sys_UnmapBufToMultiUserVirAddr(void *h, s32 token, struct buf_info **b, u32 a4)
{
	struct buf_info *r = unmap_buf_multi(h, token, a4);

	if (b)
		*b = r;
	return r;
}
EXPORT_SYMBOL(mi_sys_UnmapBufToMultiUserVirAddr);

/*
 * /proc/mi_modules/mi_sys/reserve_2_free: `mmaheap2free` gives the boot MMA heaps back to the kernel once the core has
 * no device left; `logo2free <name>` frees one boot reservation (the boot logo's frame buffer). The file shows the last
 * command; what happened goes to the kernel log.
 */
static char free_cmd[256];

static int mma_heap2free(char **args, u32 *pages)
{
	struct sys_dev *d;
	int r = 0;

	mutex_lock(&life_lock);
	down_read(&devs_lock);
	if (inits >= 1 && !list_empty(&devs)) {
		list_for_each_entry(d, &devs, node)
			pr_info("pstModDev:%d not exit! Cannot free mma memory.\n", d->mod);
		r = E_NOT_FREE;
	}
	up_read(&devs_lock);
	if (!r)
		r = mma_heaps_free(pages);
	mutex_unlock(&life_lock);
	return r;
}

static int logo2free(char **args, u32 *pages)
{
	return mi_sys_FreeMMAPReservedArea(args[0]);
}

static ssize_t free_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	static const struct { const char *name; u32 nargs; int (*fn)(char **args, u32 *pages); } cmds[] = {
		{ "mmaheap2free", 0, mma_heap2free }, { "logo2free", 1, logo2free },
	};
	char raw[256] = "", *p = free_cmd, *cmd, *args[1] = { };
	size_t len = min_t(size_t, n, sizeof(raw)), i, j;
	u32 pages = 0, k, got;

	if (copy_from_user(raw, u, len))
		return -EFAULT;
	raw[sizeof(raw) - 1] = 0;
	/* runs of spaces become one, none at either end */
	for (i = j = 0; raw[i] && j < sizeof(free_cmd) - 1; i++)
		if (raw[i] != ' ' || (j && free_cmd[j - 1] != ' '))
			free_cmd[j++] = raw[i];
	while (j && (free_cmd[j - 1] == ' ' || free_cmd[j - 1] == '\n'))
		j--;
	free_cmd[j] = 0;
	cmd = strsep(&p, " ");
	pr_info("cmd:%s.\n", cmd);
	for (k = 0; cmd && k < ARRAY_SIZE(cmds); k++) {
		if (strncmp(cmd, cmds[k].name, strlen(cmds[k].name)))
			continue;
		for (got = 0; got < cmds[k].nargs && (args[got] = strsep(&p, " ")); got++)
			pr_info("arg[%d]:%s.\n", got, args[got]);
		if (got < cmds[k].nargs)
			break;
		cmds[k].fn(args, &pages);
		pr_info("free mem page num:0x%x.\n", pages);
		return n;
	}
	pr_info("Please echo vaild cmd: [mmaheap2free], [logo2free memName].\n");
	return n;
}

static int free_show(struct seq_file *s, void *v)
{
	seq_printf(s, "%s\n", free_cmd);
	return 0;
}

static int free_open(struct inode *i, struct file *f)
{
	return single_open(f, free_show, NULL);
}

const struct proc_ops mi_device_mma_heap_file_ops = PROC_OPS(free_open, seq_read, free_write, seq_lseek, single_release);
EXPORT_SYMBOL(mi_device_mma_heap_file_ops);

/* ======================================================================================================== */
/* the module                                                                                                */
/* ======================================================================================================== */

static void check_layouts(void)
{
	BUILD_BUG_ON(sizeof(struct buf_info) != 0x108);
	BUILD_BUG_ON(sizeof(struct buf_conf) != 0x78);
	BUILD_BUG_ON(offsetof(struct buf_info, frame.pa) != 0x48);
	BUILD_BUG_ON(offsetof(struct buf_info, frame.size) != 0x6c);
	BUILD_BUG_ON(offsetof(struct buf_info, frame.crop_x) != 0x7c);
	BUILD_BUG_ON(offsetof(struct buf_info, raw.content) != 0x34);
	BUILD_BUG_ON(offsetof(struct buf_info, raw.seq) != 0x40);
	BUILD_BUG_ON(offsetof(struct buf_info, planes.p[1]) != 0x60);
	BUILD_BUG_ON(sizeof(struct frame_data) != 0x68);
	BUILD_BUG_ON(offsetof(struct buf_conf, existing.pa) != 0x38);
	BUILD_BUG_ON(offsetof(struct buf_conf, existing.size) != 0x58);
	BUILD_BUG_ON(offsetof(struct buf_conf, planes.frame) != 0x1c);
	BUILD_BUG_ON(sizeof(struct pass_ops) != 0x98);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298);
	BUILD_BUG_ON(offsetof(struct in_info, fence) != 0x4c);
	BUILD_BUG_ON(offsetof(struct in_info, sram) != 0x58);
	BUILD_BUG_ON(offsetof(struct out_info, buf) != 0x34);
	BUILD_BUG_ON(offsetof(struct out_info, fence) != 0x54);
	BUILD_BUG_ON(offsetof(struct out_info, rewind) != 0x56);
	BUILD_BUG_ON(offsetof(struct out_info, lowlat_due) != 0x68);
	BUILD_BUG_ON(offsetof(struct out_info, sram) != 0x70);
	BUILD_BUG_ON(sizeof(struct pre_meta) != 0x3d8);
	BUILD_BUG_ON(offsetof(struct direct_rec, out) != 0x858);
	BUILD_BUG_ON(sizeof(struct direct_rec) != 0xc78);
	BUILD_BUG_ON(sizeof(struct sys_allocator) != 0x20);
	BUILD_BUG_ON(offsetof(struct sys_allocation, info) != 0x28);
	BUILD_BUG_ON(offsetof(struct sys_allocation, own_release) != 0x130);
	BUILD_BUG_ON(sizeof(struct ring_content) != 0x50);
	BUILD_BUG_ON(sizeof(struct ring_config) != 0x20);
}

int ring_init(void);
void ring_exit(void);

static struct dev_info self_info = { .mod = MOD_SYS, .dev = 0, .passes = 1, .chns = 0 };

static int __init sys_init(void)
{
	int r;

	check_layouts();
	own_dir = proc_mkdir("mi_sys", sys_proc_root());
	if (own_dir) {
		proc_create_data("debug_level", 0640, own_dir, &mi_device_number_ops, &debug_level);
		proc_create_data("debug_file", 0640, own_dir, &mi_device_debug_file_ops, debug_file);
		proc_create_data("debug_func", 0640, own_dir, &mi_device_debug_func_ops, debug_func);
		proc_create_data("module_version_file", 0640, own_dir, &mi_device_version_ops, (void *)sys_version);
	}
	r = poll_dev_init();
	if (r)
		goto fail;
	r = handles_init() ?: graph_init() ?: work_init() ?: ring_init();
	if (r)
		goto fail;
	r = sysmem_init();
	if (r)
		goto fail;
	config_load();
	log_init();
	proc_init();
	pe_free = own_dir ? proc_create("reserve_2_free", 0640, own_dir, &mi_device_mma_heap_file_ops) : NULL;
	sys_self = mi_sys_RegisterDev(&self_info, NULL, NULL, own_dir);
	if (sys_self)
		sys_proc_self_commands(sys_self);
	inits = 1;
	r = MI_DEVICE_Register(&sys_obj);
	if (r)
		goto fail;
	pr_info("microcam_sys: up, mmu %s\n", mmu_on ? "on" : "off");
	return 0;
fail:
	pr_err("microcam_sys: load failed (%d)\n", r);
	return r < 0 && r > -4096 ? r : -EIO;
}

static void __exit sys_exit(void)
{
	MI_DEVICE_Unregister(&sys_obj);
	if (sys_self)
		mi_sys_UnRegisterDev(sys_self);
	if (pe_free)
		proc_remove(pe_free);
	proc_exit();
	log_exit();
	config_unload();
	graph_exit();
	sysmem_exit();
	ring_exit();
	work_exit();
	handles_exit();
	poll_dev_exit();
	if (own_dir)
		proc_remove(own_dir);
}

module_init(sys_init);
module_exit(sys_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("OpenMicroCam: the MI core in place of mi_sys.ko");
