// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: memory (ifaces §7) — the MMA heaps the boot reserved, the MMU that gives the media blocks one
 * contiguous view of scattered pages, the allocations every buffer is, the allocators a port allocates through, the
 * private heaps, mapping and cache, the MIU write protection, the BDMA calls and the buffer geometry.
 *
 * Addresses: what modules and user space see are MIU (bus) addresses; the CPU reaches MIU m at miu_to_cpu(m). With the
 * MMU on, the heap's buffers live in its VA window at MIU 0x6000_0000 and up, page by page backed by the heap's
 * physical slices.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/hashtable.h>
#include <linux/semaphore.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/sort.h>
#include <asm/cacheflush.h>
#include "sys.h"

/* ---- the kernel's own (kernel-platform.md §10–§12) ---- */
unsigned char MDrv_MIU_Init(void);
unsigned short *MDrv_MIU_GetDefaultClientID_KernelProtect(void);
unsigned short *MDrv_MIU_GetClientID_KernelProtect(unsigned char miu);
unsigned char MDrv_MIU_Protect(unsigned char block, unsigned short *ids, u64 start, u64 end, unsigned char on);
unsigned char MDrv_MIU_SetAccessFromVpaOnly(unsigned char block, u64 start, u64 end, unsigned char on);
int MDrv_MIU_ClientIdToName(unsigned short id, char *name);
unsigned short *MDrv_MMU_GetClientID_KernelProtect(unsigned char miu);
unsigned char MDrv_MIU_Get_IDEnables_Value(unsigned char miu, unsigned char block, unsigned char idx);
int clientId_KernelProtectToName(unsigned short id, char *name);
extern unsigned char u8_MiuWhiteListNum;
int MDrv_MMU_SetPageSize(unsigned char mode);
int MDrv_MMU_SetRegion(unsigned short region, unsigned short replace);
int MDrv_MMU_Map(unsigned short va, unsigned short pa);
int MDrv_MMU_UnMap(unsigned short va);
void MDrv_MMU_CallbackFunc(void (*cb)(unsigned int, unsigned short, unsigned short, unsigned char));
int MDrv_MMU_Enable(unsigned char on);
int MDrv_MMU_Reset(void);
struct dma_fill { u64 pa; u32 len, pattern; };
struct dma_copy { u64 src, dst; u32 len; };
struct dma_blit { u64 src, dst; u32 src_line, dst_line, src_w, dst_w, len; };
int msys_dma_fill(struct dma_fill *c);
int msys_dma_copy(struct dma_copy *c);
int msys_dma_blit(struct dma_blit *c);
int MHAL_CMDQ_InitCmdqMmapInfo(void *info);
int MHAL_CMDQ_DeinitCmdqMmapInfo(void);

/* ---- module parameters of this part (ifaces §2.2) ---- */
static bool enable_mmu = true;
module_param_named(bEnableMmu, enable_mmu, bool, 0444);
MODULE_PARM_DESC(bEnableMmu, "enable/disable mmu");
static int entry_size;
module_param(entry_size, int, 0444);
MODULE_PARM_DESC(entry_size, "set mmu entry size");
static bool debug_mmu;
module_param_named(bDebugMmu, debug_mmu, bool, 0444);
MODULE_PARM_DESC(bDebugMmu, "enable/disable mmu debug");
bool mmu_pool;
module_param_named(bEnableMmuPool, mmu_pool, bool, 0444);
MODULE_PARM_DESC(bEnableMmuPool, "enable/disable mmu pool");
static bool enable_protect = true;
module_param_named(bEnableMiuProtect, enable_protect, bool, 0444);
MODULE_PARM_DESC(bEnableMiuProtect, "enable/disable miu protect");
static int cmdq_kib = 1024;
module_param_named(cmdQBufSize, cmdq_kib, int, 0444);
MODULE_PARM_DESC(cmdQBufSize, "set KBytes size of mma buf:\"CmdQ-Buffer\"");
char *default_config_path = "ABABABABABABABABABAB";
module_param(default_config_path, charp, 0444);
MODULE_PARM_DESC(default_config_path, "set config path");
EXPORT_SYMBOL(default_config_path);

bool mmu_on;

/* ======================================================================================================== */
/* addresses (ifaces §7.1)                                                                                   */
/* ======================================================================================================== */

u64 miu_to_cpu(u64 miu)
{
	if (miu == ~0ull)
		return miu;
	if (miu < 0x60000000ull)
		return miu + 0x20000000ull;
	if (miu < 0x80000000ull)
		return miu + 0x100000000ull;
	return miu + 0x180000000ull;
}

u64 cpu_to_miu(u64 cpu)
{
	if (cpu >> 32)
		return cpu - 0x100000000ull;
	if (cpu < 0x20000000ull) {
		log_err("cpu address 0x%llx below the MIU base\n", cpu);
		BUG();
	}
	return cpu - 0x20000000ull;
}

/* ======================================================================================================== */
/* what each device and channel holds of the heaps, by the tag its chunks carry (engine §4.3)                */
/* ======================================================================================================== */

struct charge {
	struct hlist_node node;
	u64 tag;
	s64 now, peak;
};

static DEFINE_HASHTABLE(charges, 6);
static DEFINE_MUTEX(charges_lock);

void mem_charge(u64 tag, s64 bytes)
{
	struct charge *c;

	if (tag >> 48 != 0x4D4E)
		return;
	mutex_lock(&charges_lock);
	hash_for_each_possible(charges, c, node, tag)
		if (c->tag == tag)
			goto found;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c) {
		mutex_unlock(&charges_lock);
		return;
	}
	c->tag = tag;
	hash_add(charges, &c->node, tag);
found:
	c->now += bytes;
	if (c->now > c->peak)
		c->peak = c->now;
	mutex_unlock(&charges_lock);
}

void mem_charged(u64 tag, u32 *now, u32 *peak)
{
	struct charge *c;

	*now = *peak = 0;
	mutex_lock(&charges_lock);
	hash_for_each_possible(charges, c, node, tag)
		if (c->tag == tag) {
			*now = c->now;
			*peak = c->peak;
		}
	mutex_unlock(&charges_lock);
}

/* a device goes: what was charged to it and its channels is forgotten */
void mem_charges_forget(struct sys_dev *d)
{
	struct charge *c;
	struct hlist_node *n;
	u64 dev = tag_of(d, -1);
	int b;

	mutex_lock(&charges_lock);
	hash_for_each_safe(charges, b, n, c, node)
		if ((c->tag & ~0xffffull) == (dev & ~0xffffull)) {
			hash_del(&c->node);
			kfree(c);
		}
	mutex_unlock(&charges_lock);
}

/* ======================================================================================================== */
/* chunks: one address range handed out best-fit                                                             */
/* ======================================================================================================== */

struct chunk {
	struct list_head node;
	u32 off, len;
	bool used;
	char owner[16], thread[16];
	u64 tag;
};

struct chunks {
	struct list_head list;
	u32 total, free_bytes, peak_used;
	u32 low_used;			/* the least in use after a release; ~0: none yet */
	u32 high_alarm, low_alarm;	/* debug_mem_peak: the use is printed once when the peak passes one */
	bool high_armed, low_armed;
	struct mutex lock;
};

static void peak_alarm(void);

static struct kmem_cache *chunk_cache;

static int chunks_init(struct chunks *m, u32 total)
{
	struct chunk *c = kmem_cache_zalloc(chunk_cache, GFP_KERNEL);

	if (!c)
		return E_NOMEM;
	INIT_LIST_HEAD(&m->list);
	mutex_init(&m->lock);
	m->total = m->free_bytes = total;
	m->peak_used = 0;
	m->low_used = ~0u;
	c->len = total;
	list_add(&c->node, &m->list);
	return 0;
}

static void chunks_destroy(struct chunks *m)
{
	struct chunk *c, *n;

	list_for_each_entry_safe(c, n, &m->list, node) {
		list_del(&c->node);
		kmem_cache_free(chunk_cache, c);
	}
}

/* the device and channel a chunk's tag names (engine §4.3): its module and the channel's process, else mi_sys and −1 */
static void chunk_owner(u64 tag, const char **mod, pid_t *pid)
{
	u32 lo = (u32)tag, hi = tag >> 32;
	uintptr_t dp = lo >> 16 | hi << 16;
	struct sys_dev *d;

	*mod = mod_names[9];
	*pid = -1;
	if ((hi & 0xffff0000) != 0x4D4E0000)
		return;
	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node) {
		if ((uintptr_t)d != dp)
			continue;
		*mod = mod_names[d->mod % MODULES];
		if (lo & 0x8000 && (lo & 0x7fff) >> 9 < d->nchn)
			*pid = d->chn[(lo & 0x7fff) >> 9].user_pid;
		break;
	}
	up_read(&devs_lock);
}

/* the chunk manager and its chunks, in the vendor's columns (offset: where the manager lies in its parent's space) */
static void chunks_dump(struct chunks *m, u32 offset, struct seq_file *s)
{
	struct chunk *c;
	const char *mod;
	char name[24];
	pid_t pid;

	mutex_lock(&m->lock);
	seq_puts(s, "chunk_mgr info:\n");
	seq_printf(s, "%20s%20s%20s%20s%20s%20s\n", "offset", "length", "avail", "used", "HighPeak", "LowPeak");
	seq_printf(s, "%20x%20x%20x%20x%20x%20x\n", offset, m->total, m->free_bytes, m->total - m->free_bytes,
		   m->peak_used, m->low_used == ~0u ? m->total - m->free_bytes : m->low_used);
	seq_puts(s, "\neach chunk info:\n");
	seq_printf(s, "%20s%20s%20s%20s%20s%20s\n", "offset", "length", "used_flag", "task_name", "pid", "Module");
	list_for_each_entry(c, &m->list, node) {
		chunk_owner(c->used ? c->tag : 0, &mod, &pid);
		snprintf(name, sizeof(name), "mi_%s", mod);
		seq_printf(s, "%20x%20x%20x%20s%20d%20s\n", c->off, c->len, c->used,
			   !c->used ? "NA" : c->owner[0] ? c->owner : c->thread, pid, name);
	}
	mutex_unlock(&m->lock);
}

/* the smallest free chunk that holds `size`; bottom-up takes its start, top-down its end */
static int chunk_take(struct chunks *m, u32 size, u32 *off, const char *owner, bool top, u64 tag)
{
	struct chunk *c, *best = NULL, *rest;
	bool alarm = false;

	*off = ~0u;
	if (!size)
		return E_PARAM;
	mutex_lock(&m->lock);
	if (size > m->free_bytes)
		goto full;
	list_for_each_entry(c, &m->list, node) {
		if (c->used || c->len < size)
			continue;
		if (!best || c->len < best->len || (c->len == best->len && top))
			best = c;
		if (c->len == size && !top)
			break;
	}
	if (!best)
		goto full;
	if (best->len > size) {
		rest = kmem_cache_zalloc(chunk_cache, GFP_KERNEL);
		if (!rest)
			goto full;
		if (top) {
			rest->off = best->off;
			rest->len = best->len - size;
			best->off += rest->len;
			list_add_tail(&rest->node, &best->node);
		} else {
			rest->off = best->off + size;
			rest->len = best->len - size;
			list_add(&rest->node, &best->node);
		}
		best->len = size;
	}
	best->used = true;
	best->tag = tag;
	strscpy(best->owner, owner ? owner : "", sizeof(best->owner));
	strscpy(best->thread, current->comm, sizeof(best->thread));
	m->free_bytes -= size;
	if (m->total - m->free_bytes > m->peak_used) {
		m->peak_used = m->total - m->free_bytes;
		if (m->high_armed && m->peak_used > m->high_alarm) {
			m->high_armed = false;
			alarm = true;
		}
	}
	*off = best->off;
	mutex_unlock(&m->lock);
	mem_charge(tag, size);
	if (alarm)
		peak_alarm();
	return 0;
full:
	mutex_unlock(&m->lock);
	log_wrn("no room for 0x%x (%s): 0x%x of 0x%x free\n", size, owner ? owner : "", m->free_bytes, m->total);
	return E_NOMEM;
}

static struct chunk *chunk_at(struct chunks *m, u32 off)
{
	struct chunk *c;

	list_for_each_entry(c, &m->list, node)
		if (c->off == off && c->used)
			return c;
	return NULL;
}

static u64 chunk_give(struct chunks *m, u32 off)
{
	struct chunk *c, *n;
	bool alarm = false;
	u32 len;
	u64 tag;

	mutex_lock(&m->lock);
	c = chunk_at(m, off);
	if (!c) {
		mutex_unlock(&m->lock);
		log_err("free of 0x%x: no such chunk\n", off);
		return 0;
	}
	tag = c->tag;
	len = c->len;
	c->used = false;
	m->free_bytes += c->len;
	if (m->total - m->free_bytes < m->low_used) {
		m->low_used = m->total - m->free_bytes;
		if (m->low_armed && m->low_used < m->low_alarm) {
			m->low_armed = false;
			alarm = true;
		}
	}
	if (c->node.next != &m->list) {
		n = list_next_entry(c, node);
		if (!n->used) {
			c->len += n->len;
			list_del(&n->node);
			kmem_cache_free(chunk_cache, n);
		}
	}
	if (c->node.prev != &m->list) {
		n = list_prev_entry(c, node);
		if (!n->used) {
			n->len += c->len;
			list_del(&c->node);
			kmem_cache_free(chunk_cache, c);
		}
	}
	mutex_unlock(&m->lock);
	mem_charge(tag, -(s64)len);
	if (alarm)
		peak_alarm();
	return tag;
}

static bool chunks_busy(struct chunks *m)
{
	struct chunk *c;
	bool busy = false;

	mutex_lock(&m->lock);
	list_for_each_entry(c, &m->list, node)
		busy |= c->used;
	mutex_unlock(&m->lock);
	return busy;
}

/* ======================================================================================================== */
/* heaps and the MMU (ifaces §7.2, §7.3)                                                                     */
/* ======================================================================================================== */

#define MMU_ENTRIES	1024
#define MMU_VA_START	0x60000000ull

struct heap {
	struct list_head node;
	char name[32];
	u64 cpu;			/* CPU address of offset 0 (the heap's physical start) */
	u32 len;
	u64 bus;			/* MIU address of offset 0 in its own space: the VA window base with the MMU */
	bool mmu;
	struct chunks ch;
	struct sys_allocator alloc;	/* through which ports allocate from it */
	struct list_head privs;		/* private heaps carved from it */
	struct proc_dir_entry *proc;
	s32 vpa_block;
};

struct priv_heap {
	struct list_head node;		/* in the parent heap's list */
	struct list_head dev_node;	/* in its owner's */
	struct heap *parent;
	u32 parent_off;			/* where it lies in the parent's space */
	struct chunks ch;
	struct sys_dev *dev;		/* NULL: a named heap */
	s32 chn;			/* −1: the whole device */
	s32 port;			/* ≥ 0: an output port's pool */
	pid_t tgid;
	u32 gran;
	char name[32];
};

struct slice {
	struct list_head node;
	u32 pa;				/* MIU address of the physical page */
	s32 va;				/* VA page it backs, −1 none */
	bool stale;			/* still mapped from before (delayed unmap) */
};

static struct {
	struct heap *heap;
	u16 mode;
	u16 va_region, pa_region;	/* the MMU's region: where its window lies, and the memory it maps */
	u32 page;
	u32 nslices;
	u32 free_cnt;
	struct list_head free;
	struct slice slices[MMU_ENTRIES];
	atomic_t use[MMU_ENTRIES];
	struct slice *backing[MMU_ENTRIES];
	bool delay_unmap;
	u64 log_mask;			/* debug_mmu debug_log: the modules whose MMU allocations are logged */
	u32 guard_before, guard_after;
} mmu;

static LIST_HEAD(heaps);
static DEFINE_MUTEX(heaps_lock);
static struct heap *imi_heap;
static struct proc_dir_entry *mma_dir;

static const struct allocator_ops heap_ops;

static struct heap *default_heap(void)
{
	struct heap *h;

	list_for_each_entry(h, &heaps, node)
		if (h != imi_heap)
			return h;
	return NULL;
}

static struct heap *heap_named(const char *name)
{
	struct heap *h;

	if (!name || !*name)
		return default_heap();
	list_for_each_entry(h, &heaps, node)
		if (!strcmp(h->name, name))
			return h;
	return NULL;
}

static void mmu_fault(unsigned int status, unsigned short pa_entry, unsigned short client, unsigned char write)
{
	char name[40] = "";

	MDrv_MIU_ClientIdToName(client, name);
	pr_err("microcam_sys: mmu fault status 0x%x pa 0x%x client 0x%x (%s) %s\n",
	       status, pa_entry << (17 + mmu.mode), client, name, write ? "write" : "read");
}

/* the page size from the memory size, unless entry_size names it (ifaces §7.3) */
static u16 page_mode(u32 heap_len)
{
	struct boot_area lx;
	u64 total = 0;
	unsigned int i;

	for (i = 0; boot_linux(i, &lx); i++)
		total += lx.size;
	if (entry_size > 0) {
		if (entry_size * 1024 == 0x20000 && heap_len < 0x8000000)
			return 0;
		if (entry_size * 1024 == 0x40000 && heap_len < 0x10000000)
			return 1;
		if (entry_size * 1024 == 0x80000)
			return 2;
	}
	if (total <= 0x8000000)
		return 0;
	if (total <= 0x10000000)
		return 1;
	return 2;
}

/* the first heap that fits the MMU window gets the MMU: its buffers live in the window, backed page by page */
static bool mmu_take(struct heap *h)
{
	u64 miu = cpu_to_miu(h->cpu), end;
	u32 win, pa_idx, va_idx, page, i;
	u16 mode;

	if (!enable_mmu || mmu.heap || !strcmp(h->name, "imi_mma_heap") || !strcmp(h->name, "mma_heap_codec") ||
	    !strcmp(h->name, "mma_heap_ipu"))
		return false;
	mode = page_mode(h->len);
	page = 0x20000u << mode;
	win = page * MMU_ENTRIES;
	pa_idx = (miu >> (27 + mode)) & (0x1f >> mode);
	va_idx = (MMU_VA_START >> (27 + mode)) & (0x1f >> mode);
	if (pa_idx >= va_idx || miu + h->len > (u64)(pa_idx + 1) * win)
		return false;
	/* whole pages only */
	end = (h->cpu + h->len) & ~(u64)(page - 1);
	h->cpu = (h->cpu + page - 1) & ~(u64)(page - 1);
	h->len = end - h->cpu;
	miu = cpu_to_miu(h->cpu);
	MDrv_MMU_Reset();
	MDrv_MMU_SetPageSize(mode);
	if (MDrv_MMU_SetRegion(va_idx, pa_idx)) {
		BUG_ON(MDrv_MMU_SetRegion(pa_idx, pa_idx));
		va_idx = pa_idx;
	}
	MDrv_MMU_CallbackFunc(mmu_fault);
	mmu.va_region = va_idx;
	mmu.pa_region = pa_idx;
	mmu.mode = mode;
	mmu.page = page;
	mmu.nslices = h->len / page;
	INIT_LIST_HEAD(&mmu.free);
	mmu.free_cnt = 0;
	for (i = 0; i < MMU_ENTRIES; i++) {
		atomic_set(&mmu.use[i], 0);
		mmu.backing[i] = NULL;
		INIT_LIST_HEAD(&mmu.slices[i].node);
		mmu.slices[i].va = -1;
		mmu.slices[i].stale = false;
		if (i < mmu.nslices) {
			mmu.slices[i].pa = miu + (u64)i * page;
			list_add_tail(&mmu.slices[i].node, &mmu.free);
			mmu.free_cnt++;
		}
	}
	h->bus = (u64)va_idx * win;
	h->mmu = true;
	mmu.heap = h;
	MDrv_MMU_Enable(1);
	mmu_on = true;
	h->len = win;			/* the chunks cover the whole VA window */
	return true;
}

/* back the VA pages [first, last] of the window by free physical slices; then count their users */
static int mmu_back(u32 first, u32 last)
{
	u32 v, need = 0;

	for (v = first; v <= last; v++)
		if (!atomic_read(&mmu.use[v]))
			need++;
	if (need > mmu.free_cnt) {
		log_err("mmu: free %d < need %d\n", mmu.free_cnt, need);
		return E_NOMEM;
	}
	for (v = first; v <= last; v++) {
		if (!atomic_read(&mmu.use[v])) {
			struct slice *s = list_first_entry(&mmu.free, struct slice, node);
			u32 pa_entry = (s->pa >> (17 + mmu.mode)) & 0x3ff;

			list_del_init(&s->node);
			mmu.free_cnt--;
			if (s->stale)
				MDrv_MMU_UnMap(s->va);
			s->va = v;
			s->stale = false;
			MDrv_MMU_Map(v, pa_entry);
			mmu.backing[v] = s;
		}
		atomic_inc(&mmu.use[v]);
	}
	return 0;
}

static void mmu_unback(u32 first, u32 last)
{
	u32 v;

	for (v = first; v <= last; v++) {
		struct slice *s = mmu.backing[v];

		if (atomic_dec_return(&mmu.use[v]) || !s)
			continue;
		mmu.backing[v] = NULL;
		if (mmu.delay_unmap) {
			s->stale = true;
		} else {
			MDrv_MMU_UnMap(v);
			s->va = -1;
		}
		list_add_tail(&s->node, &mmu.free);
		mmu.free_cnt++;
	}
}

static int heap_proc_show(struct seq_file *s, void *v)
{
	struct heap *h = s->private;
	struct priv_heap *p;

	/* behind the MMU the chunks lie in an address space larger than the memory: the heap's length is its pages */
	u32 len = h->mmu ? mmu.page * mmu.nslices : h->len;

	seq_printf(s, "%20s%20s%20s%20s%20s%20s%20s%20s%20s\n", "mma heap name", "heap_base_cpu_bus_addr", "length",
		   "chunk_mgr_avail", "mmuEnable", "addsize_before", "addsize_after", "bMmuDelayUnmap", "free_entry_num");
	seq_printf(s, "%20s%20llx%20x%20x%20d%20x%20x%20x%20x\n", h->name, h->cpu, len,
		   len - (h->ch.total - h->ch.free_bytes), h->mmu, h->mmu ? mmu.guard_before : 0,
		   h->mmu ? mmu.guard_after : 0, h->mmu && mmu.delay_unmap, h->mmu ? mmu.free_cnt : 0);
	chunks_dump(&h->ch, 0, s);
	list_for_each_entry(p, &h->privs, node) {
		seq_printf(s, "%20s%20llx%20x%20x%20d%20x%20x%20x%20x\n", p->name, h->cpu + p->parent_off, p->ch.total,
			   p->ch.free_bytes, h->mmu, 0, 0, 0, 0);
		chunks_dump(&p->ch, p->parent_off, s);
	}
	return 0;
}

static int heap_proc_open(struct inode *i, struct file *f)
{
	return single_open(f, heap_proc_show, pde_data(i));
}

/* `<dir> <offset> <length>`: that range of the heap into <dir>/mma__<heap>__<offset>__<length>.bin */
static ssize_t heap_proc_write(struct file *f, const char __user *u, size_t n, loff_t *pos)
{
	struct heap *h = pde_data(file_inode(f));
	char buf[160], dir[96], path[200];
	u32 off, len;
	struct file *out;
	void *va;
	loff_t at = 0;

	if (n >= sizeof(buf) || copy_from_user(buf, u, n))
		return -EINVAL;
	buf[n] = 0;
	if (sscanf(buf, "%95s %x %x", dir, &off, &len) != 3 || !len || off + len > h->len) {
		pr_info("echo <dir> <offset> <length> > mi_sys_mma/%s\n", h->name);
		return n;
	}
	va = mem_vmap(h->bus + off, len, false);
	if (!va)
		return -ENOMEM;
	snprintf(path, sizeof(path), "%s/mma__%s__%x__%x.bin", dir, h->name, off, len);
	out = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (!IS_ERR(out)) {
		kernel_write(out, va, len, &at);
		filp_close(out, NULL);
	}
	mem_vunmap(va);
	return n;
}

static const struct proc_ops heap_proc_ops = PROC_OPS(heap_proc_open, seq_read, heap_proc_write, seq_lseek, single_release);

static int miu_krange_cut(u64 start, u32 len);
static int miu_krange_add(u64 start, u32 len);

static struct heap *heap_create(const char *name, u64 cpu, u32 len)
{
	struct heap *h;

	mutex_lock(&heaps_lock);
	list_for_each_entry(h, &heaps, node)
		if (!strcmp(h->name, name) && h->cpu == cpu && h->len == len) {
			mutex_unlock(&heaps_lock);
			return NULL;
		}
	mutex_unlock(&heaps_lock);
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return NULL;
	strscpy(h->name, name, sizeof(h->name));
	h->cpu = cpu;
	h->len = len;
	h->vpa_block = -1;
	INIT_LIST_HEAD(&h->privs);
	if (!mmu_take(h))
		h->bus = cpu_to_miu(h->cpu);
	if (chunks_init(&h->ch, h->len)) {
		kfree(h);
		return NULL;
	}
	generic_allocator_init(&h->alloc, (void *)&heap_ops);
	generic_allocator_on_ref(&h->alloc);
	mutex_lock(&heaps_lock);
	list_add_tail(&h->node, &heaps);
	mutex_unlock(&heaps_lock);
	if (mma_dir)
		h->proc = proc_create_data(h->name, 0444, mma_dir, &heap_proc_ops, h);
	return h;
}

static void heap_destroy(struct heap *h)
{
	mutex_lock(&heaps_lock);
	list_del(&h->node);
	mutex_unlock(&heaps_lock);
	if (h->proc)
		proc_remove(h->proc);
	chunks_destroy(&h->ch);
	kfree(h);
}

/* ======================================================================================================== */
/* allocations of the heaps                                                                                  */
/* ======================================================================================================== */

#define PLANES		4

struct mma_buf {
	struct sys_allocation a;	/* first: what the engine and the callers see */
	struct heap *heap;
	struct priv_heap *priv;		/* or carved from a private heap */
	u32 off[PLANES];		/* chunk offsets in the heap's (or the private heap's) space */
	u32 nplanes;
	u32 size;			/* per plane, rounded */
	u32 guard;			/* bytes in front of the buffer (MMU debug) */
	u64 pa;				/* MIU address of plane 0 */
	void *kva;
	void *uva;
	u32 map_len;
	struct hlist_node by_pa;
	u64 tag;
	u32 owner_kind;			/* handle kind it is recorded as: 3 MMA, 4 private, 0 none */
};

static DEFINE_HASHTABLE(bufs_by_pa, 8);
static DEFINE_SPINLOCK(bufs_lock);
static struct kmem_cache *buf_cache;

static struct mma_buf *buf_by_pa(u64 pa)
{
	struct mma_buf *b;
	unsigned long f;

	spin_lock_irqsave(&bufs_lock, f);
	hash_for_each_possible(bufs_by_pa, b, by_pa, pa)
		if (b->pa == pa) {
			spin_unlock_irqrestore(&bufs_lock, f);
			return b;
		}
	spin_unlock_irqrestore(&bufs_lock, f);
	return NULL;
}

/* the MIU address of offset `off` of a heap's own space */
static u64 heap_bus(struct heap *h, u32 off)
{
	return h->bus + off;
}

static void mma_buf_release(void *p)
{
	struct mma_buf *b = p;
	struct chunks *ch = b->priv ? &b->priv->ch : &b->heap->ch;
	unsigned long f;
	u32 i;

	if (b->uva)
		buf_unmap_user(&b->a);
	if (b->kva) {
		mc_mem_unmap(b->kva);
		b->kva = NULL;
	}
	spin_lock_irqsave(&bufs_lock, f);
	hash_del(&b->by_pa);
	spin_unlock_irqrestore(&bufs_lock, f);
	for (i = 0; i < b->nplanes; i++) {
		u32 off = b->off[i];
		u64 tag;

		if (b->priv)
			off -= b->priv->parent_off;
		tag = chunk_give(ch, off);
		if (b->heap->mmu) {
			u32 first = b->off[i] / mmu.page, last = (b->off[i] + b->size + b->guard - 1) / mmu.page;

			mmu_unback(first, last);
		}
		(void)tag;
	}
	kmem_cache_free(buf_cache, b);
}

static int mma_buf_map_user(void *p, struct buf_info *info)
{
	return buf_map_user(p, info);
}

static void mma_buf_unmap_user(void *p)
{
	buf_unmap_user(p);
}

static int mma_buf_vmap(void *p, struct buf_info *info)
{
	return buf_map_kernel(p, info);
}

static void mma_buf_vunmap(void *p)
{
	struct mma_buf *b = p;

	if (b->kva) {
		mc_mem_unmap(b->kva);
		b->kva = NULL;
	}
}

static const struct allocation_ops mma_buf_ops = {
	.on_ref = generic_allocation_on_ref_fn, .on_unref = generic_allocation_on_unref_fn,
	.on_release = mma_buf_release, .map_user = mma_buf_map_user, .unmap_user = mma_buf_unmap_user,
	.vmap_kern = mma_buf_vmap, .vunmap_kern = mma_buf_vunmap,
};

static u32 chunk_module(u64 tag, const char *owner);

/* one allocation of `planes` × `size` bytes from a heap (or one of its private heaps), its info filled from `c` */
static struct mma_buf *heap_take(struct heap *h, struct priv_heap *ph, const char *owner, u32 size, u32 planes,
				 bool top, u64 tag, struct buf_conf *c, struct ext_conf *e)
{
	struct mma_buf *b;
	struct chunks *ch = ph ? &ph->ch : &h->ch;
	u64 pa[PLANES];
	u32 i, rounded, guard = 0, extra = 0;
	unsigned long f;

	if (!strcmp(h->name, "imi_mma_heap"))
		rounded = ALIGN(size, 0x100);
	else if (h->mmu && debug_mmu)
		rounded = ALIGN(size, mmu.page);
	else
		rounded = ALIGN(size, 0x1000);
	if (h->mmu && !ph) {
		guard = ALIGN(mmu.guard_before, 0x1000);
		extra = guard + ALIGN(mmu.guard_after, 0x1000);
		if (debug_mmu)
			extra += mmu.page;
	}
	b = kmem_cache_zalloc(buf_cache, GFP_KERNEL);
	if (!b)
		return NULL;
	b->heap = h;
	b->priv = ph;
	b->size = rounded;
	b->guard = guard;
	b->tag = tag;
	for (i = 0; i < planes; i++) {
		u32 off;

		if (chunk_take(ch, rounded + extra, &off, owner, top, tag))
			goto fail;
		if (ph)
			off += ph->parent_off;
		b->off[i] = off;
		b->nplanes = i + 1;
		if (h->mmu) {
			mutex_lock(&heaps_lock);
			if (mmu_back(off / mmu.page, (off + rounded + extra - 1) / mmu.page)) {
				mutex_unlock(&heaps_lock);
				chunk_give(ch, ph ? off - ph->parent_off : off);
				b->nplanes = i;
				goto fail;
			}
			mutex_unlock(&heaps_lock);
		}
		pa[i] = heap_bus(h, off + guard);
	}
	b->pa = pa[0];
	if (h->mmu && mmu.log_mask && mmu.log_mask & BIT_ULL(chunk_module(tag, owner ? owner : "")))
		pr_info("microcam_sys: mmu %s 0x%x x%u at 0x%llx for %s\n", h->name, rounded, planes, b->pa,
			owner ? owner : current->comm);
	generic_allocation_init(&b->a, (void *)&mma_buf_ops);
	if (c)
		fill_bufinfo_planes(&b->a.info, c, e, pa, planes);
	spin_lock_irqsave(&bufs_lock, f);
	hash_add(bufs_by_pa, &b->by_pa, b->pa);
	spin_unlock_irqrestore(&bufs_lock, f);
	return b;
fail:
	b->a.magic = 0;
	for (i = 0; i < b->nplanes; i++) {
		u32 off = ph ? b->off[i] - ph->parent_off : b->off[i];

		chunk_give(ch, off);
		if (h->mmu)
			mmu_unback(b->off[i] / mmu.page, (b->off[i] + rounded + extra - 1) / mmu.page);
	}
	kmem_cache_free(buf_cache, b);
	return NULL;
}

/* the heap's allocator: a port's buffer of the geometry `c` asks (engine §4.3) */
static struct sys_allocation *heap_alloc(void *al, const char *owner, struct buf_conf *c, struct ext_conf *e)
{
	struct heap *h = container_of(al, struct heap, alloc);
	struct sys_allocator *a = al;
	struct mma_buf *b;
	u32 planes = c->kind == BUF_MULTIPLANE ? max_t(u32, c->planes.n, 1) : 1;
	u32 size = buf_size(c, e, NULL, NULL);
	u64 tag = (u64)a->tag_hi << 32 | a->tag_lo;

	if (!size)
		return NULL;
	b = heap_take(h, NULL, owner, size, planes, false, tag, c, e);
	if (!b)
		return NULL;
	if (e && e->flag && c->kind == BUF_FRAME)
		clear_padding(&b->a.info, c, e);
	return &b->a;
}

static int heap_suit(void *a, struct buf_conf *c)
{
	return 0x7fffffff;
}

static int heap_alloc_ref(void *a)
{
	return generic_allocator_on_ref(a);
}

static int heap_alloc_unref(void *a)
{
	return generic_allocator_on_unref(a);
}

static void heap_alloc_released(void *a)
{
}

static const struct allocator_ops heap_ops = {
	.on_ref = heap_alloc_ref, .on_unref = heap_alloc_unref, .on_release = heap_alloc_released,
	.alloc = heap_alloc, .suit = heap_suit,
};

/* ---- the raw allocations of MI_SYS_MMA_Alloc and the modules (ifaces §3.3 0x1c, §6.1) ---- */

/* "a#b" names two things at once: the part before '#' is the owner, after it the heap */
static void split_name(const char *in, char *first, char *second, size_t n)
{
	const char *hash = in ? strchr(in, '#') : NULL;

	first[0] = second[0] = 0;
	if (!in)
		return;
	if (!hash) {
		strscpy(first, in, n);
		return;
	}
	strscpy(first, in, min_t(size_t, n, hash - in + 1));
	strscpy(second, hash + 1, n);
}

static int raw_take(struct heap *h, struct priv_heap *ph, const char *owner, u32 size, u64 *pa, bool top, u64 tag)
{
	struct buf_conf c = { .kind = BUF_RAW };
	struct mma_buf *b;

	c.raw.size = size;
	b = heap_take(h, ph, owner, size, 1, top, tag, &c, NULL);
	if (!b) {
		*pa = 0;
		return E_NOMEM;
	}
	b->a.info.raw.size = size;
	generic_allocation_on_ref(&b->a);
	*pa = b->pa;
	return 0;
}

int mma_alloc(const char *heap, const char *owner, u32 size, u64 *pa, u32 tag_lo, u32 tag_hi)
{
	char h1[32], h2[32], o1[32], o2[32];
	struct heap *h;
	int r;

	split_name(heap, h1, h2, sizeof(h1));
	split_name(owner, o1, o2, sizeof(o1));
	mutex_lock(&heaps_lock);
	h = heap_named(h2[0] ? h2 : h1);
	mutex_unlock(&heaps_lock);
	if (!h) {
		*pa = 0;
		return E_NOMEM;
	}
	r = raw_take(h, NULL, o1[0] ? o1 : "app-privAlloc", size, pa, false, (u64)tag_hi << 32 | tag_lo);
	/* a user allocation: its tag is the caller's process */
	if (!r && !tag_hi && tag_lo >= 2)
		mma_record_user(*pa, (pid_t)tag_lo, 3);
	return r;
}

int mma_free(u64 pa)
{
	struct mma_buf *b = buf_by_pa(pa);

	if (!b)
		return E_PARAM;
	generic_allocation_on_unref(&b->a);
	return 0;
}

int heap_exists(const char *name)
{
	struct heap *h;
	bool found = false;

	mutex_lock(&heaps_lock);
	list_for_each_entry(h, &heaps, node)
		found |= !strcmp(h->name, name);
	mutex_unlock(&heaps_lock);
	return found;
}

/* ---- the internal memory (engine §9) ---- */

static struct sys_dev *dev_of_tag(u64 tag)
{
	uintptr_t dp = (u32)tag >> 16 | (u32)(tag >> 32) << 16;
	struct sys_dev *d, *found = NULL;

	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node)
		if ((uintptr_t)d == dp)
			found = d;
	up_read(&devs_lock);
	return found;
}

/* a device's block: from the bottom when it may be moved later, else from the top, out of the movable ones' way */
int sram_alloc(struct sys_dev *d, u32 size, u64 *pa)
{
	bool top = d->sram_move && !d->sram_move(d, d->id);

	if (!imi_heap)
		return E_NOMEM;
	return raw_take(imi_heap, NULL, "SRAM", size, pa, top, tag_of(d, -1));
}

/* the last block whose device lets it move slides down into the free place before it: one gap less */
bool sram_compact(u64 *tag, u64 *from, u64 *to)
{
	struct chunks *m = imi_heap ? &imi_heap->ch : NULL;
	struct chunk *c, *prev, *next;
	struct mma_buf *b;
	struct sys_dev *d;
	unsigned long f;
	u32 old;

	if (!m)
		return false;
	mutex_lock(&m->lock);
	list_for_each_entry_reverse(c, &m->list, node) {
		if (!c->used || c->node.prev == &m->list)
			continue;
		prev = list_prev_entry(c, node);
		if (prev->used)
			continue;
		d = dev_of_tag(c->tag);
		if (!d || !d->sram_move || !d->sram_move(d, d->id))
			continue;
		old = c->off;
		c->off = prev->off;
		prev->off = c->off + c->len;
		list_move(&prev->node, &c->node);
		if (prev->node.next != &m->list) {
			next = list_next_entry(prev, node);
			if (!next->used) {
				prev->len += next->len;
				list_del(&next->node);
				kmem_cache_free(chunk_cache, next);
			}
		}
		*tag = c->tag;
		*from = heap_bus(imi_heap, old);
		*to = heap_bus(imi_heap, c->off);
		mutex_unlock(&m->lock);
		b = buf_by_pa(*from);
		if (b) {
			spin_lock_irqsave(&bufs_lock, f);
			hash_del(&b->by_pa);
			b->off[0] = c->off;
			b->pa = *to;
			b->a.info.raw.pa = *to;
			hash_add(bufs_by_pa, &b->by_pa, b->pa);
			spin_unlock_irqrestore(&bufs_lock, f);
		}
		return true;
	}
	mutex_unlock(&m->lock);
	return false;
}

/* a block changes its owner: the chunk's charge goes with it */
int mma_retag(u64 pa, u64 tag)
{
	struct mma_buf *b = buf_by_pa(pa);
	struct chunks *m;
	struct chunk *c;
	u32 off;

	if (!b)
		return E_PARAM;
	m = b->priv ? &b->priv->ch : &b->heap->ch;
	off = b->priv ? b->off[0] - b->priv->parent_off : b->off[0];
	mutex_lock(&m->lock);
	c = chunk_at(m, off);
	if (c) {
		mem_charge(c->tag, -(s64)c->len);
		c->tag = tag;
		mem_charge(tag, c->len);
	}
	mutex_unlock(&m->lock);
	b->tag = tag;
	return 0;
}

/* ======================================================================================================== */
/* private heaps (ifaces §7.5)                                                                               */
/* ======================================================================================================== */

static DEFINE_MUTEX(privs_lock);
static LIST_HEAD(named_privs);
static LIST_HEAD(dev_privs);

static struct priv_heap *priv_find(struct sys_dev *d, s32 chn, s32 port, const char *name)
{
	struct priv_heap *p;

	if (name && *name) {
		list_for_each_entry(p, &named_privs, dev_node)
			if (!strcmp(p->name, name))
				return p;
		return NULL;
	}
	list_for_each_entry(p, &dev_privs, dev_node)
		if (p->dev == d && p->chn == chn && p->port == port)
			return p;
	return NULL;
}

static int priv_create(struct sys_dev *d, s32 chn, s32 port, const char *heap, u32 size, const char *name,
		       struct priv_heap **out)
{
	struct heap *h;
	struct priv_heap *p;
	char owner[32];
	u32 off;

	mutex_lock(&heaps_lock);
	h = heap_named(heap);
	mutex_unlock(&heaps_lock);
	if (!h || !size)
		return E_PARAM;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return E_NOMEM;
	if (!d)
		strscpy(owner, name, sizeof(owner));
	else if (port >= 0)
		snprintf(owner, sizeof(owner), "mi_%s_C%dP%d_priMma", mod_names[d->mod % MODULES], chn, port);
	else if (chn >= 0)
		snprintf(owner, sizeof(owner), "mi_%s_chn%d_priMma", mod_names[d->mod % MODULES], chn);
	else
		snprintf(owner, sizeof(owner), "mi_%s_priMma", mod_names[d->mod % MODULES]);
	p->gran = name && *name ? 0x2000 : 0x1000;
	size = ALIGN(size + (name && *name ? 0x2000 : 0), 0x1000);
	if (chunk_take(&h->ch, size, &off, owner, true, 0)) {
		kfree(p);
		return E_NOMEM;
	}
	if (h->mmu && mmu_back(off / mmu.page, (off + size - 1) / mmu.page)) {
		chunk_give(&h->ch, off);
		kfree(p);
		return E_NOMEM;
	}
	p->parent = h;
	p->parent_off = off;
	p->dev = d;
	p->chn = chn;
	p->port = port;
	p->tgid = current->tgid;
	if (name)
		strscpy(p->name, name, sizeof(p->name));
	chunks_init(&p->ch, size);
	list_add_tail(&p->node, &h->privs);
	list_add_tail(&p->dev_node, name && *name ? &named_privs : &dev_privs);
	*out = p;
	return 0;
}

static int priv_destroy(struct priv_heap *p)
{
	if (chunks_busy(&p->ch))
		return E_BUSY;
	list_del(&p->node);
	list_del(&p->dev_node);
	chunk_give(&p->parent->ch, p->parent_off);
	if (p->parent->mmu)
		mmu_unback(p->parent_off / mmu.page, (p->parent_off + p->ch.total - 1) / mmu.page);
	chunks_destroy(&p->ch);
	kfree(p);
	return 0;
}

/*
 * The kernel form of a private-pool configuration (ifaces §7.5): +0 type, +4 u8 create, then by type —
 * 0 the VPE→VENC ring pool (+8 size, +0xc heap); 1 per channel / 2 per device (+8 module, +0xc dev, +0x10 chn,
 * +0x14 heap, +0x34 size); 3 per output port (+8 module, +0xc dev, +0x10 chn, +0x14 port, +0x18 heap, +0x38 size).
 */
int priv_pool_config(u32 *conf, u32 tag)
{
	u8 create = ((u8 *)conf)[4];
	struct sys_dev *d;
	struct priv_heap *p;
	const char *heap;
	char name[32] = "";
	s32 chn = -1, port = -1;
	u32 size;
	int r;

	if (mmu_on && tag == 0x4D495F53) {
		log_wrn("private pool is disabled by default with the mmu\n");
		return 0;
	}
	switch (conf[0]) {
	case 0:
		d = dev_find(MOD_SYS, 0);
		heap = (char *)&conf[3];
		size = conf[2];
		chn = 0;
		break;
	case 1:
	case 2:
		d = dev_find(conf[2], conf[3]);
		chn = conf[0] == 1 ? (s32)conf[4] : -1;
		heap = (char *)&conf[5];
		size = conf[13];
		break;
	case 3:
		d = dev_find(conf[2], conf[3]);
		chn = conf[4];
		port = conf[5];
		heap = (char *)&conf[6];
		size = conf[14];
		break;
	default:
		return E_PARAM;
	}
	if (create && !size)
		return E_PARAM;
	if (heap[0] && strchr(heap, '#')) {
		char pool[32];

		split_name(heap, pool, name, sizeof(pool));
		heap = pool[0] ? heap : NULL;
	}
	mutex_lock(&privs_lock);
	p = priv_find(name[0] ? NULL : d, chn, port, name);
	if (!create) {
		r = p ? priv_destroy(p) : 0;
	} else if (p) {
		r = 0;
	} else if (!d && !name[0]) {
		r = E_UNEXIST;
	} else {
		char h1[32] = "";

		if (heap && !strchr(heap, '#'))
			strscpy(h1, heap, sizeof(h1));
		else if (heap)
			split_name(heap, h1, name, sizeof(h1));
		r = priv_create(name[0] ? NULL : d, chn, port, h1, size, name, &p);
	}
	mutex_unlock(&privs_lock);
	return r;
}

/* a module's allocation from its private heap, else from the MMA heaps (ifaces §6.1) */
int priv_heap_alloc(struct sys_dev *d, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, bool top)
{
	/* the device (and channel) the memory is charged to (ifaces §7.5) */
	u32 tag_lo = (u32)(uintptr_t)d << 16 | (chn != (u32)-1 ? chn << 9 | 0x8000 : 0);
	u32 tag_hi = 0x4D4E0000 | (u32)(uintptr_t)d >> 16;
	struct priv_heap *p;
	int r = E_NOMEM;

	mutex_lock(&privs_lock);
	p = priv_find(NULL, 0, -1, heap);
	if (!p)
		p = priv_find(d, chn, -1, NULL);
	if (!p)
		p = priv_find(d, -1, -1, NULL);
	if (p)
		r = raw_take(p->parent, p, owner, ALIGN(size, p->gran), pa, top, (u64)tag_hi << 32 | tag_lo);
	mutex_unlock(&privs_lock);
	if (r)
		r = mma_alloc(NULL, owner, size, pa, tag_lo, tag_hi);
	return r;
}

int priv_heap_free(struct sys_dev *d, u32 chn, u64 pa)
{
	return mma_free(pa);
}

/* ======================================================================================================== */
/* the generic allocator and allocation (exported: mi_vdisp and microcam_canvas build their own on them)     */
/* ======================================================================================================== */

void generic_allocator_init(struct sys_allocator *a, const struct allocator_ops *ops)
{
	BUG_ON(!a || !ops || !ops->on_ref || !ops->on_unref || !ops->on_release || !ops->alloc || !ops->suit);
	atomic_set(&a->ref, 0);
	a->magic = MAGIC_ALLOCATOR;
	INIT_LIST_HEAD(&a->node);
	a->ops = ops;
}
EXPORT_SYMBOL(generic_allocator_init);

int generic_allocator_on_ref(struct sys_allocator *a)
{
	BUG_ON(!a || a->magic != MAGIC_ALLOCATOR);
	BUG_ON(atomic_inc_return(&a->ref) <= 0);
	return 0;
}
EXPORT_SYMBOL(generic_allocator_on_ref);

int generic_allocator_on_unref(struct sys_allocator *a)
{
	int left;

	BUG_ON(!a || a->magic != MAGIC_ALLOCATOR);
	left = atomic_dec_return(&a->ref);
	BUG_ON(left < 0);
	if (!left)
		a->ops->on_release(a);
	return 0;
}
EXPORT_SYMBOL(generic_allocator_on_unref);

void generic_allocation_init(struct sys_allocation *a, const struct allocation_ops *ops)
{
	BUG_ON(!a || !ops || !ops->on_ref || !ops->on_unref || !ops->on_release);
	a->magic = MAGIC_ALLOCATION;
	a->ops = *ops;
	atomic_set(&a->ref, 0);
}
EXPORT_SYMBOL(generic_allocation_init);

void generic_allocation_on_ref(struct sys_allocation *a)
{
	BUG_ON(!a || a->magic != MAGIC_ALLOCATION);
	BUG_ON(atomic_inc_return(&a->ref) <= 0);
}
EXPORT_SYMBOL(generic_allocation_on_ref);

void generic_allocation_on_unref(struct sys_allocation *a)
{
	int left;

	BUG_ON(!a || a->magic != MAGIC_ALLOCATION);
	left = atomic_dec_return(&a->ref);
	BUG_ON(left < 0);
	if (!left)
		a->ops.on_release(a);
}
EXPORT_SYMBOL(generic_allocation_on_unref);

void generic_allocation_on_ref_fn(void *a)
{
	generic_allocation_on_ref(a);
}

void generic_allocation_on_unref_fn(void *a)
{
	generic_allocation_on_unref(a);
}

void allocator_ref(struct sys_allocator *a)
{
	if (a)
		a->ops->on_ref(a);
}

void allocator_unref(struct sys_allocator *a)
{
	if (a)
		a->ops->on_unref(a);
}

/* a channel allocates from the heap SetChnMMAConf named for it, else from the default heap */
struct sys_allocator *default_allocator(struct sys_chn *c)
{
	struct heap *h;

	mutex_lock(&heaps_lock);
	h = c && c->heap[0] ? heap_named(c->heap) : NULL;
	if (!h)
		h = default_heap();
	mutex_unlock(&heaps_lock);
	return h ? &h->alloc : NULL;
}

/* ======================================================================================================== */
/* custom allocators (ifaces §7.6): a caller's alloc / free over its own memory                              */
/* ======================================================================================================== */

struct cust_ops {			/* 0x34 bytes */
	u64 (*alloc)(u32 *size, void *priv, const char *owner);		/* a CPU address, 0 none */
	void (*free)(u64 cpu, void *priv);
	void *rsv8;
	void (*destroy)(void *priv);
	void (*pre_conf)(struct buf_conf *org, struct buf_conf *use, struct ext_conf *e, void *priv);
	void (*post_conf)(struct buf_conf *org, struct buf_conf *use, struct ext_conf *e, struct sys_allocation *a,
			  void *priv);
	void (*pre_free)(struct sys_allocation *a, void *priv);
	int (*map_user)(u64 cpu, u32 size, void *priv);
	int (*unmap_user)(u64 cpu, u32 size, void *priv);
	int (*vmap)(u64 cpu, u32 size, void *priv);
	int (*vunmap)(u64 cpu, u32 size, void *priv);
	void *dump, *exec;
};

struct cust {
	struct sys_allocator a;		/* what callers hold */
	struct cust_ops ops;
	void *priv;
	struct mutex lock;
	char name[64];
	struct proc_dir_entry *proc;
};

struct cust_buf {
	struct sys_allocation a;
	struct cust *c;
	u64 cpu;
	u32 size;
	void *kva, *uva;
};

static void cust_buf_release(void *p)
{
	struct cust_buf *b = p;
	struct cust *c = b->c;

	if (b->uva) {
		mc_mem_unmap_user(b->uva, b->size);
		b->uva = NULL;
	}
	if (b->kva) {
		mc_mem_unmap(b->kva);
		b->kva = NULL;
	}
	if (c->ops.pre_free)
		c->ops.pre_free(&b->a, c->priv);
	mutex_lock(&c->lock);
	c->ops.free(b->cpu, c->priv);
	mutex_unlock(&c->lock);
	allocator_unref(&c->a);
	kfree(b);
}

static int cust_buf_map_user(void *p, struct buf_info *info)
{
	return buf_map_user(p, info);
}

static void cust_buf_unmap_user(void *p)
{
	buf_unmap_user(p);
}

static int cust_buf_vmap(void *p, struct buf_info *info)
{
	return buf_map_kernel(p, info);
}

static void cust_buf_vunmap(void *p)
{
	struct cust_buf *b = p;

	if (b->kva) {
		mc_mem_unmap(b->kva);
		b->kva = NULL;
	}
}

static const struct allocation_ops cust_buf_ops = {
	.on_ref = generic_allocation_on_ref_fn, .on_unref = generic_allocation_on_unref_fn,
	.on_release = cust_buf_release, .map_user = cust_buf_map_user, .unmap_user = cust_buf_unmap_user,
	.vmap_kern = cust_buf_vmap, .vunmap_kern = cust_buf_vunmap,
};

static struct sys_allocation *cust_alloc(void *al, const char *owner, struct buf_conf *org, struct ext_conf *e)
{
	struct cust *c = container_of((struct sys_allocator *)al, struct cust, a);
	struct buf_conf use = *org;
	struct cust_buf *b;
	u32 size;
	u64 cpu, pa[1];

	if (c->ops.pre_conf)
		c->ops.pre_conf(org, &use, e, c->priv);
	size = buf_size(&use, e, NULL, NULL);
	BUG_ON(!size);
	mutex_lock(&c->lock);
	cpu = c->ops.alloc(&size, c->priv, owner);
	if (!cpu) {
		mutex_unlock(&c->lock);
		return NULL;
	}
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b) {
		c->ops.free(cpu, c->priv);
		mutex_unlock(&c->lock);
		return NULL;
	}
	mutex_unlock(&c->lock);
	b->c = c;
	b->cpu = cpu;
	b->size = size;
	generic_allocation_init(&b->a, &cust_buf_ops);
	pa[0] = cpu_to_miu(cpu);
	fill_bufinfo_planes(&b->a.info, &use, e, pa, 1);
	if (c->ops.post_conf)
		c->ops.post_conf(org, &use, e, &b->a, c->priv);
	allocator_ref(&c->a);
	return &b->a;
}

static int cust_ref(void *a)
{
	return generic_allocator_on_ref(a);
}

static int cust_unref(void *a)
{
	return generic_allocator_on_unref(a);
}

static void cust_released(void *a)
{
	struct cust *c = container_of((struct sys_allocator *)a, struct cust, a);

	if (c->proc)
		proc_remove(c->proc);
	if (c->ops.destroy)
		c->ops.destroy(c->priv);
	kfree(c);
}

static const struct allocator_ops cust_allocator_ops = {
	.on_ref = cust_ref, .on_unref = cust_unref, .on_release = cust_released, .alloc = cust_alloc, .suit = heap_suit,
};

struct sys_allocator *mi_sys_cust_allocator_create(const char *name, struct cust_ops *ops, void *priv)
{
	struct cust *c;

	BUG_ON(!ops || !ops->alloc || !ops->free);
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return NULL;
	generic_allocator_init(&c->a, &cust_allocator_ops);
	c->ops = *ops;
	c->priv = priv;
	if (!c->ops.map_user || !c->ops.unmap_user)
		c->ops.map_user = NULL, c->ops.unmap_user = NULL;
	if (!c->ops.vmap || !c->ops.vunmap)
		c->ops.vmap = NULL, c->ops.vunmap = NULL;
	mutex_init(&c->lock);
	if (name)
		strscpy(c->name, name, sizeof(c->name));
	generic_allocator_on_ref(&c->a);
	return &c->a;
}
EXPORT_SYMBOL(mi_sys_cust_allocator_create);

/* ---- the HW_RING heap: one ring of lines every frame of the bind is written into (engine §3.1, §8.4) ---- */

struct ring_heap {
	u32 lines;			/* the ring's height */
	u32 asked;			/* the bind parameter */
	u32 next_line;			/* where the next frame starts */
	u64 pa;				/* the ring's memory, 0 none */
	u32 size;
	atomic_t users;
};

static void ring_pre_conf(struct buf_conf *org, struct buf_conf *use, struct ext_conf *e, void *priv)
{
	struct ring_heap *r = priv;
	u32 align = e->luma_align ? e->luma_align : 2, h = org->frame.h;

	BUG_ON(org->kind != BUF_FRAME);
	*use = *org;
	if (r->asked < h) {
		r->lines = align * DIV_ROUND_UP(h, align) / (h / r->asked);
		if (h % r->lines)
			log_wrn("ring lines %u do not divide the frame height %u\n", r->lines, h);
	} else if (r->asked != h) {
		r->lines = r->asked;
	} else {
		r->lines = align * DIV_ROUND_UP(h, align);
	}
	use->frame.h = r->lines;
}

static void ring_post_conf(struct buf_conf *org, struct buf_conf *use, struct ext_conf *e, struct sys_allocation *a,
			   void *priv)
{
	struct ring_heap *r = priv;
	u32 align = e->luma_align ? e->luma_align : 2;

	a->info.frame.layout = LAYOUT_RING;
	a->info.frame.ring_start = r->next_line;
	a->info.frame.ring_h = org->frame.h;
	BUG_ON(r->next_line >= r->lines);
	r->next_line = align * DIV_ROUND_UP(r->next_line + org->frame.h, align) % r->lines;
}

static u64 ring_alloc(u32 *size, void *priv, const char *owner)
{
	struct ring_heap *r = priv;

	if (r->pa && r->size != *size) {
		mma_free(r->pa);
		r->pa = 0;
	}
	if (!r->pa) {
		if (priv_heap_alloc(sys_self, 0, NULL, "RingHeapAlloc", *size, &r->pa, false))
			return 0;
		r->size = *size;
	}
	atomic_inc(&r->users);
	return miu_to_cpu(r->pa);
}

static void ring_free(u64 cpu, void *priv)
{
	struct ring_heap *r = priv;

	BUG_ON(atomic_dec_return(&r->users) < 0);
}

static void ring_destroy(void *priv)
{
	struct ring_heap *r = priv;

	if (r->pa)
		mma_free(r->pa);
	kfree(r);
}

struct sys_allocator *ring_allocator_create(u32 param)
{
	static atomic_t seq = ATOMIC_INIT(0);
	struct cust_ops ops = { .alloc = ring_alloc, .free = ring_free, .destroy = ring_destroy,
				.pre_conf = ring_pre_conf, .post_conf = ring_post_conf };
	struct sys_allocator *a;
	struct ring_heap *r;
	char name[32];

	if (param < 1 || param > 0xfff)
		return NULL;
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return NULL;
	r->lines = r->asked = param;
	snprintf(name, sizeof(name), "HWRING%04x_%d", atomic_inc_return(&seq), param);
	a = mi_sys_cust_allocator_create(name, &ops, r);
	if (!a)
		kfree(r);
	return a;
}

/* ---- the direct-buffer wrapper: buffers that exist already travel as mi_sys buffers (ifaces §7.6) ---- */

static u64 wrap_alloc(u32 *size, void *priv, const char *owner)
{
	static u64 placeholder;

	if (!placeholder && priv_heap_alloc(sys_self, 0, NULL, "DirectHeapAlloc", 0x1000, &placeholder, false))
		return 0;
	return miu_to_cpu(placeholder);
}

static void wrap_free(u64 cpu, void *priv)
{
}

static struct sys_allocator *direct_wrap;

struct sys_allocator *direct_allocator(void)
{
	struct cust_ops ops = { .alloc = wrap_alloc, .free = wrap_free };

	if (!direct_wrap)
		direct_wrap = mi_sys_cust_allocator_create("mi_sys_directbufwrapper_heap", &ops, NULL);
	return direct_wrap;
}

/* ---- the META buffers: 128 records of 256 bytes in one block (ifaces §7.6) ---- */

#define META_RECS	128
#define META_REC	0x100

static struct {
	struct sys_allocator a;
	u64 pa;
	void *va;
	unsigned long used[BITS_TO_LONGS(META_RECS)];
	spinlock_t lock;
} meta;

struct meta_buf {
	struct sys_allocation a;
	u32 idx;
};

static void meta_buf_release(void *p)
{
	struct meta_buf *b = p;
	unsigned long f;

	spin_lock_irqsave(&meta.lock, f);
	clear_bit(b->idx, meta.used);
	spin_unlock_irqrestore(&meta.lock, f);
	kfree(b);
}

static const struct allocation_ops meta_buf_ops = {
	.on_ref = generic_allocation_on_ref_fn, .on_unref = generic_allocation_on_unref_fn,
	.on_release = meta_buf_release,
};

static struct sys_allocation *meta_alloc(void *al, const char *owner, struct buf_conf *c, struct ext_conf *e)
{
	struct meta_buf *b;
	unsigned long f;
	u32 i;

	if (c->kind != BUF_META || c->raw.size > META_REC)
		return NULL;
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return NULL;
	spin_lock_irqsave(&meta.lock, f);
	i = find_first_zero_bit(meta.used, META_RECS);
	if (i < META_RECS)
		set_bit(i, meta.used);
	spin_unlock_irqrestore(&meta.lock, f);
	if (i >= META_RECS) {
		kfree(b);
		return NULL;
	}
	b->idx = i;
	generic_allocation_init(&b->a, &meta_buf_ops);
	b->a.info.kind = BUF_META;
	b->a.info.pts = c->target_pts;
	b->a.info.meta.pa = meta.pa + i * META_REC;
	b->a.info.meta.va = (u32)(uintptr_t)meta.va + i * META_REC;
	b->a.info.meta.size = c->raw.size;
	return &b->a;
}

static const struct allocator_ops meta_ops = {
	.on_ref = heap_alloc_ref, .on_unref = heap_alloc_unref, .on_release = heap_alloc_released,
	.alloc = meta_alloc, .suit = heap_suit,
};

struct sys_allocator *meta_allocator(void)
{
	if (!meta.va) {
		if (mma_alloc(NULL, "metaData", META_RECS * META_REC, &meta.pa, 0, 0))
			return NULL;
		meta.va = mem_vmap(meta.pa, META_RECS * META_REC, true);
		if (!meta.va) {
			mma_free(meta.pa);
			return NULL;
		}
		spin_lock_init(&meta.lock);
		generic_allocator_init(&meta.a, &meta_ops);
		generic_allocator_on_ref(&meta.a);
	}
	return &meta.a;
}

/* ======================================================================================================== */
/* mapping and cache (ifaces §7.4)                                                                           */
/* ======================================================================================================== */

void *mem_vmap(u64 pa, u32 size, bool cached)
{
	return mc_mem_map(miu_to_cpu(pa), ALIGN(size, 0x1000), cached);
}

void mem_vunmap(void *va)
{
	mc_mem_unmap(va);
}

/* the CPU's view of the heaps: each boot MMA reservation, and the MMU's window */
static bool heap_memory(u64 cpu, u32 size)
{
	struct boot_area b;
	unsigned int i;

	for (i = 0; boot_heap(i, &b); i++)
		if (cpu >= b.start && cpu + size <= b.start + b.size)
			return true;
	return mmu_on && cpu >= miu_to_cpu(mmu.heap->bus) && cpu + size <= miu_to_cpu(mmu.heap->bus) + mmu.heap->len;
}

/* a range user space may map: the heaps, or not the kernel's RAM */
static bool mappable(u64 cpu, u32 size)
{
	return heap_memory(cpu, size) || !pfn_valid(cpu >> PAGE_SHIFT);
}

/*
 * A heap's memory written by the CPU reaches a device, and a device's write reaches the CPU, once the range's lines are
 * cleaned and invalidated and the MIU's write pipe is drained. Any address gets it, heap or not; a
 * user address with no process behind it (a kernel thread) has no lines of its own and gets nothing.
 */
int mem_flush(void *va, u32 size)
{
	if (!va || !size)
		return E_PARAM;
	if ((unsigned long)va < TASK_SIZE) {
		unsigned int ua;

		if (!current->mm)
			return 0;
		/* a kernel with user access off outside its uaccess sections (7.3's LPAE: TTBR0 PAN) faults on the user
		 * address unless it is let through */
		ua = uaccess_save_and_enable();
		__cpuc_flush_dcache_area(va, size);
		uaccess_restore(ua);
	} else {
		__cpuc_flush_dcache_area(va, size);
	}
	mc_miu_flush();
	return 0;
}

int mem_map_user(u64 pa, u32 size, bool cached, void **va)
{
	u64 cpu = miu_to_cpu(pa);

	*va = NULL;
	if (!size || (!debug_mmu && (pa & 0xfff)))
		return E_PARAM;
	size = ALIGN(size, 0x1000);
	if (!mappable(cpu, size))
		return E_PARAM;
	*va = mc_mem_map_user(cpu, size, cached);
	return *va ? 0 : E_FAILED;
}

int mem_unmap_user(void *va, u32 size)
{
	mc_mem_unmap_user(va, size);
	return 0;
}

/* the size a buffer's planes span from plane 0 */
static u32 span_of(struct buf_info *b)
{
	switch (b->kind) {
	case BUF_RAW:
		return b->raw.size;
	case BUF_META:
		return b->meta.size;
	case BUF_FRAME:
		return b->frame.size;
	default:
		return 0;
	}
}

static void set_vas(struct buf_info *b, void *va)
{
	u32 base = (u32)(uintptr_t)va;
	int i;

	switch (b->kind) {
	case BUF_RAW:
		b->raw.va = base;
		break;
	case BUF_META:
		b->meta.va = base;
		break;
	case BUF_FRAME:
		for (i = 0; i < 3; i++)
			b->frame.va[i] = b->frame.pa[i] ? base + (u32)(b->frame.pa[i] - b->frame.pa[0]) : 0;
		break;
	}
}

/* the allocator that made an allocation, known by its release: the port's wrapper keeps the allocator's aside */
static void *allocator_release(struct sys_allocation *a)
{
	return a->port ? a->own_release : a->ops.on_release;
}

static void **map_slot(struct sys_allocation *a, bool user)
{
	void *rel = allocator_release(a);

	if (rel == mma_buf_release)
		return user ? &((struct mma_buf *)a)->uva : &((struct mma_buf *)a)->kva;
	if (rel == cust_buf_release)
		return user ? &((struct cust_buf *)a)->uva : &((struct cust_buf *)a)->kva;
	return NULL;
}

/* Another module's allocation maps itself: its map_user and vmap_kern take the allocation alone and answer the
 * address of plane 0, or NULL (the vendor's contract, mi_vdisp's allocations); the planes' addresses follow it. */
static int foreign_map(struct sys_allocation *a, void *op, struct buf_info *b)
{
	void *va = op ? ((void *(*)(struct sys_allocation *))op)(a) : NULL;

	if (!va)
		return E_FAILED;
	set_vas(b, va);
	return 0;
}

int buf_map_kernel(struct sys_allocation *a, struct buf_info *b)
{
	void **slot = map_slot(a, false);
	u64 pa = b->kind == BUF_RAW ? b->raw.pa : b->kind == BUF_META ? b->meta.pa : b->frame.pa[0];
	u32 len = span_of(b);

	if (b->kind == BUF_FRAME && b->frame.layout == LAYOUT_REALTIME)
		return E_FAILED;
	if (!slot)
		return foreign_map(a, (void *)a->ops.vmap_kern, b);
	if (!*slot) {
		*slot = mem_vmap(pa, len, true);
		if (!*slot)
			return E_FAILED;
		if (allocator_release(a) == mma_buf_release)
			((struct mma_buf *)a)->map_len = ALIGN(len, 0x1000);
	}
	set_vas(b, *slot);
	return 0;
}

int buf_map_user(struct sys_allocation *a, struct buf_info *b)
{
	void **slot = map_slot(a, true);
	u64 pa = b->kind == BUF_RAW ? b->raw.pa : b->kind == BUF_META ? b->meta.pa : b->frame.pa[0];
	u32 len = span_of(b);
	int r;

	if (b->kind == BUF_FRAME && b->frame.layout == LAYOUT_REALTIME) {
		log_err("microcam_sys: cannot map realtime frame to user space\n");
		return E_FAILED;
	}
	if (!slot)
		return foreign_map(a, (void *)a->ops.map_user, b);
	if (!*slot) {
		r = mem_map_user(pa & ~0xfffull, len + (pa & 0xfff), true, slot);
		if (r)
			return r;
		*slot = (u8 *)*slot + (pa & 0xfff);
	}
	set_vas(b, *slot);
	return 0;
}

void buf_unmap_user(struct sys_allocation *a)
{
	void **slot = map_slot(a, true);

	if (!slot || !*slot)
		return;
	mc_mem_unmap_user((void *)((uintptr_t)*slot & ~0xfffu), ALIGN(span_of(&a->info), 0x1000));
	*slot = NULL;
}

/* ======================================================================================================== */
/* buffer geometry (engine §4.2)                                                                             */
/* ======================================================================================================== */

struct planes_geo { u32 off[3], stride[3], total; };

static u32 al(u32 x, u32 a)
{
	return a ? (x + a - 1) / a * a : x;
}

static int frame_geo(struct frame_conf *f, struct ext_conf *e, struct planes_geo *g)
{
	u32 A = e && e->stride_align ? e->stride_align : 2, H = e && e->luma_align ? e->luma_align : 1;
	u32 C = e && e->chroma_align ? e->chroma_align : 1, w = f->w, h = f->h, s, L;

	memset(g, 0, sizeof(*g));
	switch (f->fmt) {
	case 0: case 0xe: case 0xf: case 0x10:
		s = al(2 * al(w, 2), A);
		g->stride[0] = s;
		g->total = s * al(h, H);
		break;
	case 1: case 2: case 3: case 0x53:
		s = al(4 * w, A);
		g->stride[0] = s;
		g->total = s * al(h, H);
		break;
	case 4: case 5: case 6:
		s = al(2 * w, A);
		g->stride[0] = s;
		g->total = s * al(h, H);
		break;
	case 7: case 8: case 9:
		s = al(f->fmt == 7 ? DIV_ROUND_UP(w, 4) : f->fmt == 8 ? DIV_ROUND_UP(w, 2) : w, A);
		g->stride[0] = s;
		g->total = s * al(h, H);
		break;
	case 0xa:
		s = al(w, A);
		g->stride[0] = g->stride[1] = s;
		g->off[1] = s * al(h, H);
		g->total = 2 * g->off[1];
		break;
	case 0xb: case 0xc:
		s = al(w, A);
		L = al(al(h, 2), H);
		g->stride[0] = g->stride[1] = s;
		g->off[1] = s * L;
		g->total = s * (L + al(L / 2, C));
		break;
	case 0xd:
		s = al(3 * w / 2, A);
		g->stride[0] = s;
		g->total = s * al(h, H);
		break;
	case 0x11:
		s = al(al(w, 2), A);
		L = al(h, H);
		g->stride[0] = s;
		g->stride[1] = g->stride[2] = s / 2;
		g->off[1] = s * L;
		g->off[2] = g->off[1] + s / 2 * L;
		g->total = s * (L + al(L, C));
		break;
	case 0x12:
		s = al(al(w, 2), A);
		L = al(al(h, 2), H);
		g->stride[0] = s;
		g->stride[1] = g->stride[2] = s / 2;
		g->off[1] = s * L;
		g->off[2] = g->off[1] + g->off[1] / 4;
		g->total = s * (L + al(L / 2, C));
		break;
	case 0x13:
		s = al(w, A);
		L = al(al(h, 2), H);
		g->stride[0] = g->stride[1] = s;
		g->off[1] = s * L;
		g->total = (s + al(s / 2, C)) * L;
		break;
	default:
		if (f->fmt >= 0x14 && f->fmt <= 0x1f) {
			s = min_t(u32, al(w, 16), 0xfff0);
		} else if (f->fmt >= 0x20 && f->fmt <= 0x2b) {
			s = f->compress == 4 ? al(w, A) : min_t(u32, 80 * DIV_ROUND_UP(w, 64), 0xfff0);
		} else if (f->fmt >= 0x2c && f->fmt <= 0x37) {
			s = f->compress == 4 ? al(w, A) : min_t(u32, 48 * DIV_ROUND_UP(w, 32), 0xfff0);
		} else if (f->fmt >= 0x38 && f->fmt <= 0x4f) {
			s = min_t(u32, al(2 * w, 16), 0xfff0);
		} else {
			log_err("pixel format %u has no size\n", f->fmt);
			return E_PARAM;
		}
		g->stride[0] = s;
		g->total = s * al(h, H);
	}
	return 0;
}

u32 buf_size(struct buf_conf *c, struct ext_conf *e, u32 *offset, u32 *stride)
{
	struct planes_geo g;

	switch (c->kind) {
	case BUF_RAW:
	case BUF_META:
		return c->raw.size;
	case BUF_FRAME:
		if (c->direct)
			return c->existing.size;
		return frame_geo(&c->frame, e, &g) ? 0 : g.total;
	case BUF_MULTIPLANE:
		return frame_geo(&c->planes.frame, e, &g) ? 0 : g.total;
	case BUF_FBC:
		return c->fbc.size;
	}
	return 0;
}

/* the buffer's info from its configuration and the planes' addresses (`pa` per plane of a MULTIPLANE buffer) */
void fill_bufinfo_planes(struct buf_info *b, struct buf_conf *c, struct ext_conf *e, u64 *pa, u32 planes)
{
	struct planes_geo g;
	u32 i;

	memset(b, 0, sizeof(*b));
	b->kind = c->kind;
	b->pts = c->target_pts;
	switch (c->kind) {
	case BUF_FRAME:
		b->frame.fmt = c->frame.fmt;
		b->frame.compress = c->frame.compress;
		b->frame.scan = c->frame.scan;
		b->frame.layout = LAYOUT_NORMAL;
		b->frame.w = c->frame.w;
		b->frame.h = c->frame.h;
		if (c->direct) {
			for (i = 0; i < 3; i++) {
				b->frame.pa[i] = c->existing.pa[i];
				b->frame.va[i] = c->existing.va[i];
				b->frame.stride[i] = c->existing.stride[i];
			}
			b->frame.size = c->existing.size;
			return;
		}
		b->frame.crop_w = c->frame.w;
		b->frame.crop_h = c->frame.h;
		frame_geo(&c->frame, e, &g);
		for (i = 0; i < 3; i++)
			if (g.stride[i] && (i == 0 || g.stride[i - 1])) {
				b->frame.pa[i] = pa[0] + g.off[i];
				b->frame.stride[i] = g.stride[i];
			}
		b->frame.size = g.total;
		return;
	case BUF_MULTIPLANE:
		frame_geo(&c->planes.frame, e, &g);
		b->planes.n = c->planes.n;
		for (i = 0; i < planes; i++) {
			struct sub_plane *p = &b->planes.p[i];

			p->fmt = c->planes.frame.fmt;
			p->compress = c->planes.frame.compress;
			p->w = c->planes.frame.w;
			p->h = c->planes.frame.h;
			p->size = g.total;
			if (g.stride[0]) {
				p->pa[0] = pa[i] + g.off[0];
				p->stride[0] = g.stride[0];
				if (g.stride[1]) {
					p->pa[1] = pa[i] + g.off[1];
					p->stride[1] = g.stride[1];
				}
			}
		}
		return;
	case BUF_FBC:
		b->pts = c->target_pts;
		memcpy(&b->fbc, &c->fbc, sizeof(c->fbc));
		return;
	default:
		/* RAW and META: the size asked for and the address; no mapping yet */
		b->raw.size = c->raw.size;
		b->raw.pa = pa[0];
		return;
	}
}

void fill_bufinfo(struct buf_info *b, struct buf_conf *c, struct ext_conf *e, u64 pa, bool contiguous)
{
	fill_bufinfo_planes(b, c, e, &pa, 1);
}

/* the padding around a frame's picture, out to the aligned stride and lines, set to 0 (engine §4.2) */
void clear_padding(struct buf_info *b, struct buf_conf *c, struct ext_conf *e)
{
	struct planes_geo g;
	u32 bpp1, rows, lines, i;

	if (b->kind != BUF_FRAME || frame_geo(&c->frame, e, &g))
		return;
	switch (c->frame.fmt) {
	case 0: case 4: case 5: case 6: case 0xe: case 0xf: case 0x10:
		bpp1 = 2;
		break;
	case 1: case 2: case 3:
		bpp1 = 4;
		break;
	case 0xa: case 0xb: case 0xc:
		bpp1 = 1;
		break;
	default:
		return;
	}
	for (i = 0; i < 2 && g.stride[i]; i++) {
		u32 row = c->frame.w * bpp1, stride = g.stride[i];
		u64 pa = b->frame.pa[i];

		rows = i ? (c->frame.fmt == 0xa ? c->frame.h : c->frame.h / 2) : c->frame.h;
		lines = (i ? g.total - g.off[1] : (g.off[1] ? g.off[1] : g.total)) / stride;
		if (row < stride && rows) {
			u8 *va = mem_vmap(pa, stride * rows, false);
			u32 y;

			if (va) {
				for (y = 0; y < rows; y++)
					memset(va + y * stride + row, 0, stride - row);
				mem_vunmap(va);
			}
		}
		if (lines > rows)
			bdma_fill(pa + (u64)stride * rows, stride * (lines - rows), 0);
	}
}

/* ======================================================================================================== */
/* MIU write protection (ifaces §7.7)                                                                        */
/* ======================================================================================================== */

#define MIUS		3
#define BLOCKS		5

struct krange {
	struct list_head node;
	u8 block;
	u64 start;
	u32 len;
	unsigned short ids[16];		/* the clients it lets write, applied again at resume */
};

#define MMU_BLOCK	0x10		/* blocks 0x10–0x13 guard ranges of the MMU's address space */

static struct {
	bool block_used[0x20];		/* 0–4 the kernel's and the modules' windows, 0x10–0x13 the MMU's */
	struct list_head ranges;
	u32 nranges;
	struct mutex lock;
} miu[MIUS];

static bool kprotect = true;		/* false once miuprotect.txt was read: the switch the vendor's has */
static unsigned short *protect_ids;
static unsigned short file_ids[16];

/* the ranges are CPU (ARM bus) addresses, the form the MIU driver takes */
static u32 miu_of(u64 addr)
{
	return addr < 0x20000000ull ? 0xff : 0;
}

static int free_block(u32 m)
{
	int b;

	for (b = 0; b < BLOCKS; b++)
		if (!miu[m].block_used[b])
			return b;
	pr_err("microcam_sys: no free MIU protect block on miu %u\n", m);
	return -1;
}

static int krange_new(u32 m, u64 start, u32 len)
{
	struct krange *k;
	int b = free_block(m);

	if (b < 0)
		return E_UNEXIST;
	k = kzalloc(sizeof(*k), GFP_KERNEL);
	if (!k)
		return E_NOBUF;
	k->block = b;
	k->start = start;
	k->len = len;
	memcpy(k->ids, protect_ids, sizeof(k->ids));
	MDrv_MIU_Protect(b, protect_ids, start, start + len, 1);
	miu[m].block_used[b] = true;
	list_add_tail(&k->node, &miu[m].ranges);
	miu[m].nranges++;
	return 0;
}

static void krange_drop(u32 m, struct krange *k)
{
	MDrv_MIU_Protect(k->block, protect_ids, k->start, k->start + k->len, 0);
	miu[m].block_used[k->block] = false;
	list_del(&k->node);
	miu[m].nranges--;
	kfree(k);
}

/* an MMA heap leaves the protected kernel ranges: the range holding it is cut in two or shortened */
static int miu_krange_cut(u64 start, u32 len)
{
	u32 m = miu_of(start);
	struct krange *k;
	int r = 0;

	if (!kprotect || !len || m >= MIUS)
		return 0;
	mutex_lock(&miu[m].lock);
	list_for_each_entry(k, &miu[m].ranges, node) {
		u64 end = start + len, kend = k->start + k->len;

		if (start < k->start || end > kend)
			continue;
		MDrv_MIU_Protect(k->block, protect_ids, k->start, kend, 0);
		if (start == k->start && end == kend) {
			miu[m].block_used[k->block] = false;
			list_del(&k->node);
			miu[m].nranges--;
			kfree(k);
		} else if (start == k->start) {
			k->start = end;
			k->len = kend - end;
			MDrv_MIU_Protect(k->block, protect_ids, k->start, kend, 1);
		} else if (end == kend) {
			k->len = start - k->start;
			MDrv_MIU_Protect(k->block, protect_ids, k->start, start, 1);
		} else {
			k->len = start - k->start;
			MDrv_MIU_Protect(k->block, protect_ids, k->start, start, 1);
			r = krange_new(m, end, kend - end);
		}
		break;
	}
	mutex_unlock(&miu[m].lock);
	return r;
}

/* … and comes back to them when the heap goes */
static int miu_krange_add(u64 start, u32 len)
{
	u32 m = miu_of(start);
	int r;

	if (!kprotect || !len || m >= MIUS)
		return 0;
	mutex_lock(&miu[m].lock);
	r = krange_new(m, start, len);
	mutex_unlock(&miu[m].lock);
	return r;
}

static int read_protect_file(void)
{
	char path[128], *buf, *p, *tok, *end;
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	int i = 0;

	if (!strcmp(default_config_path, "ABABABABABABABABABAB"))
		snprintf(path, sizeof(path), "/config/miuprotect.txt");
	else
		snprintf(path, sizeof(path), "%smiuprotect.txt", default_config_path);
	f = filp_open(path, O_RDONLY, 0644);
	if (IS_ERR(f)) {
		if (debug_level > 4)
			pr_info("microcam_sys: %s absent, using default MIU protect list\n", path);
		return E_FAILED;
	}
	buf = kzalloc(101, GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return E_FAILED;
	}
	n = kernel_read(f, buf, 100, &pos);
	filp_close(f, NULL);
	if (!n) {
		if (debug_level)
			pr_info("microcam_sys: %s is empty\n", path);
		kfree(buf);
		return E_FAILED;
	}
	p = buf;
	while (i < 16 && (tok = strsep(&p, ",")))
		file_ids[i++] = simple_strtoul(tok, &end, 0);
	kfree(buf);
	return 0;
}

/* ifaces §7.7: the file present switches the kernel-range protection off, as the vendor's does */
static void miu_protect_init(void)
{
	struct boot_area lx;
	unsigned int i;
	int m;

	for (m = 0; m < MIUS; m++) {
		INIT_LIST_HEAD(&miu[m].ranges);
		mutex_init(&miu[m].lock);
	}
	if (!read_protect_file()) {
		protect_ids = file_ids;
		kprotect = false;
	} else {
		protect_ids = MDrv_MIU_GetDefaultClientID_KernelProtect();
		kprotect = true;
	}
	if (!enable_protect)
		return;
	if (!kprotect) {
		if (debug_level > 1)
			pr_warn("microcam_sys: LX MIU protection off (miuprotect.txt present)\n");
		return;
	}
	for (i = 0; boot_linux(i, &lx); i++)
		krange_new(0, lx.start, lx.size);
}

static void miu_protect_exit(void)
{
	int m;

	if (!kprotect) {
		if (debug_level > 1)
			pr_warn("microcam_sys: LX MIU protection was off\n");
		return;
	}
	for (m = 0; m < MIUS; m++) {
		mutex_lock(&miu[m].lock);
		while (!list_empty(&miu[m].ranges))
			krange_drop(m, list_first_entry(&miu[m].ranges, struct krange, node));
		mutex_unlock(&miu[m].lock);
	}
}

/* a module's own write window: its client ids as "a,b,c", MIU `m`, block `blk` (isp, scl) */
int miu_protect_add(u8 m, u8 blk, const char *clients, u32 start, u32 end, u8 on)
{
	unsigned short ids[16] = { 0 };
	char list[128], *p = list, *tok, *e;
	struct krange *k;
	int i = 0, r = 0;

	if (blk >= 0x20 || !clients || m > 2)
		return -4;
	strscpy(list, clients, sizeof(list));
	while (i < 16 && (tok = strsep(&p, ","))) {
		ids[i] = simple_strtoul(tok, &e, 0);
		pr_info("au8SetProId[%d]:0x%x\n", i, ids[i]);
		i++;
	}
	pr_info("miu_number:%d,start:0x%x,end:0x%x,block_id,flag:%d\n", m, start, end, blk);
	mutex_lock(&miu[m].lock);
	if (!on) {
		if (!miu[m].block_used[blk]) {
			r = -2;
			goto out;
		}
		list_for_each_entry(k, &miu[m].ranges, node)
			if (k->block == blk)
				break;
		if (&k->node == &miu[m].ranges) {
			r = -3;
			goto out;
		}
		if (!MDrv_MIU_Protect(blk, ids, k->start, k->start + k->len, 0)) {
			r = -3;
			goto out;
		}
		list_del(&k->node);
		kfree(k);
		miu[m].nranges--;
		miu[m].block_used[blk] = false;
	} else {
		u32 s = ALIGN(start, 0x2000), t = end & ~0x1fffu;

		if (miu[m].block_used[blk]) {
			r = -1;
			goto out;
		}
		if (!MDrv_MIU_Protect(blk, ids, s, t, 1)) {
			r = -3;
			goto out;
		}
		k = kzalloc(sizeof(*k), GFP_KERNEL);
		if (!k) {
			r = -5;
			goto out;
		}
		k->block = blk;
		k->start = s;
		k->len = t - s;
		memcpy(k->ids, ids, sizeof(k->ids));
		list_add(&k->node, &miu[m].ranges);
		miu[m].nranges++;
		miu[m].block_used[blk] = true;
	}
out:
	mutex_unlock(&miu[m].lock);
	return r;
}

/* ---- the views (ifaces §10.1) ---- */

static void whitelist(struct seq_file *s, unsigned short *ids, u32 miu_idx, int block)
{
	char name[40];
	u32 i;

	seq_printf(s, "%15s%40s\n", "clientId", "name");
	for (i = 0; i < u8_MiuWhiteListNum; i++) {
		if (block >= 0 && !MDrv_MIU_Get_IDEnables_Value(miu_idx, block, i))
			continue;
		memset(name, 0, sizeof(name));
		seq_printf(s, "%15d", ids ? ids[i] : 0);
		seq_printf(s, "%40s\n", ids && clientId_KernelProtectToName(ids[i], name) != -1 ? name : "error");
	}
}

/* mi_global_info's two lists: the clients that may write the kernel's memory, and the MMU heap's */
int miu_whitelists(struct seq_file *s)
{
	seq_puts(s, "\n\nKernelProtect IP white list:\n");
	whitelist(s, MDrv_MIU_GetClientID_KernelProtect(0), 0, -1);
	seq_puts(s, "\n\nMmuProtect IP white list:\n");
	whitelist(s, MDrv_MMU_GetClientID_KernelProtect(0), 0, -1);
	seq_puts(s, "\n");
	return 0;
}

/* miu_protect: the kernel's ranges, then per MIU each protect block, its range and the clients it lets write */
int miu_protect_status(struct seq_file *s)
{
	static const char *const lx[] = { "LX", "LX2", "LX3" };
	struct boot_area a;
	u32 seen[3], nseen = 0, i, j;
	struct krange *k;

	if (!enable_protect)
		return 0;
	seq_puts(s, "===================  start miu_protect_info  ================================\n");
	if (!kprotect)
		seq_puts(s, "Miu protect Mma Heap disabled\n");
	for (i = 0; i < ARRAY_SIZE(lx) && boot_linux(i, &a); i++) {
		u32 m = miu_of(a.start);

		seq_printf(s, "%s :\n", lx[i]);
		seq_printf(s, "cpu_start_addr:0x%lx    size:0x%lx\n", (unsigned long)a.start, (unsigned long)a.size);
		for (j = 0; j < nseen && seen[j] != m; j++)
			;
		if (j == nseen)
			seen[nseen++] = m;
	}
	seq_puts(s, "\n\nmiu_index   miuBlockIndex   start_cpu_bus_pa   length\n");
	for (i = 0; i < nseen; i++) {
		u32 m = seen[i];
		bool any = false;

		if (m >= MIUS) {
			seq_printf(s, "%d  NA NA NA\n", m);
			continue;
		}
		for (j = 0; j < BLOCKS; j++)
			any |= miu[m].block_used[j];
		if (!any && list_empty(&miu[m].ranges)) {
			seq_printf(s, "%d  NA NA NA\n", m);
			continue;
		}
		mutex_lock(&miu[m].lock);
		list_for_each_entry(k, &miu[m].ranges, node) {
			seq_printf(s, "0x%x                0x%02x       0x%llx        0x%x\n", m, k->block, k->start, k->len);
			seq_puts(s, "\n");
			if (k->block < 0x10) {
				seq_puts(s, "    KernelProtect IP white list:\n");
				whitelist(s, MDrv_MIU_GetClientID_KernelProtect(m), m, k->block);
			} else {
				seq_puts(s, "    MmuProtect IP white list:\n");
				whitelist(s, MDrv_MMU_GetClientID_KernelProtect(m), m, k->block);
			}
			seq_puts(s, "\n");
		}
		mutex_unlock(&miu[m].lock);
	}
	return 0;
}

bool miu_protect_enabled(void)
{
	return enable_protect;
}

int miu_protect_mma(u8 idx, u64 start, u64 end, u8 on)
{
	return 0;
}

/*
 * mi_sys_setMiuProtectMMa(name, ids, n, on): a write window over a heap, or over the chunk of that name a heap holds
 * (a named private pool: venc's mma_heap_codec); behind the MMU the window is the chunk's place in the MMU's address
 * space, guarded by one of the MMU's blocks. A window already there is kept; turning one off finds its block.
 */
int mmaheap_protect(const char *name, u32 *ids, u32 n, u8 on)
{
	char list[128] = "";
	struct heap *h;
	struct chunk *c;
	u64 start = 0;
	u32 len = 0, m, i, s0, s1;
	bool behind_mmu = false;
	struct krange *k;
	int blk = 0xff;

	if (!enable_protect || !name)
		return 0;
	mutex_lock(&heaps_lock);
	list_for_each_entry(h, &heaps, node) {
		if (!strcmp(h->name, name)) {
			start = h->cpu;
			len = h->mmu ? mmu.page * mmu.nslices : h->len;
			break;
		}
		mutex_lock(&h->ch.lock);
		list_for_each_entry(c, &h->ch.list, node)
			if (c->used && !strcmp(c->owner, name)) {
				start = h->mmu ? h->bus + 0x20000000ull + c->off : h->cpu + c->off;
				behind_mmu = h->mmu;
				len = c->len;
				break;
			}
		mutex_unlock(&h->ch.lock);
		if (len)
			break;
	}
	mutex_unlock(&heaps_lock);
	if (!len || !start)
		return E_FAILED;
	m = miu_of(start);
	for (i = 0; i < n; i++) {
		size_t l = strlen(list);

		snprintf(list + l, sizeof(list) - l, i ? ",%u" : "%u", ids[i]);
	}
	s0 = ALIGN((u32)start, 0x2000);
	s1 = ((u32)start + len) & ~0x1fffu;
	if (m < MIUS) {
		mutex_lock(&miu[m].lock);
		list_for_each_entry(k, &miu[m].ranges, node)
			if (k->start == s0 && k->len == s1 - s0) {
				blk = k->block;
				break;
			}
		mutex_unlock(&miu[m].lock);
		if (blk != 0xff && on)
			return 0;
		if (blk == 0xff && on) {
			int first = behind_mmu ? MMU_BLOCK : 0, last = behind_mmu ? MMU_BLOCK + 4 : BLOCKS;

			for (blk = first; blk < last && miu[m].block_used[blk]; blk++)
				;
			if (blk == last)
				blk = 0xff;
		}
	}
	return miu_protect_add(m, blk, list, (u32)start, (u32)start + len, on);
}

/* ======================================================================================================== */
/* BDMA (ifaces §7.8)                                                                                        */
/* ======================================================================================================== */

int bdma_fill(u64 pa, u32 len, u32 val)
{
	struct dma_fill c = { .pa = pa, .len = len, .pattern = val };

	BUG_ON(!pa || !len);
	return msys_dma_fill(&c) ? E_FAILED : 0;
}

int bdma_copy(u64 dst, u64 src, u32 len)
{
	struct dma_copy c = { .src = src, .dst = dst, .len = len };

	BUG_ON(!dst || !src || !len);
	return msys_dma_copy(&c) ? E_FAILED : 0;
}

/* a rectangle of one plane: whole lines at once, else lines through a filled scratch block */
static int fill_rect(u64 base, u32 stride, u32 x_bytes, u32 y, u32 w_bytes, u32 h, u32 pattern)
{
	u64 start = base + (u64)y * stride + x_bytes, tmp;
	struct dma_blit b;
	int r;

	if (!w_bytes || !h)
		return 0;
	if (w_bytes == stride)
		return bdma_fill(start, w_bytes * h, pattern);
	if (mma_alloc(NULL, "SYS DMA", w_bytes * h, &tmp, 0, 0))
		return E_NOBUF;
	r = bdma_fill(tmp, w_bytes * h, pattern);
	if (!r) {
		b = (struct dma_blit){ .src = tmp, .dst = start, .src_line = w_bytes, .dst_line = stride,
				       .src_w = w_bytes, .dst_w = w_bytes, .len = w_bytes * h };
		r = msys_dma_blit(&b) ? E_FAILED : 0;
	}
	mma_free(tmp);
	return r;
}

static u32 rep8(u32 v)
{
	v &= 0xff;
	return v | v << 8 | v << 16 | v << 24;
}

static u32 rep16(u32 v)
{
	v &= 0xffff;
	return v | v << 16;
}

int bdma_fill_frame(struct frame_data *f, u32 val, struct rect16 *r)
{
	u32 x = r->x, y = r->y, w = r->w, h = r->h;
	int e = 0;

	if (x >= f->w || y >= f->h)
		return 0;
	w = min_t(u32, w, f->w - x);
	h = min_t(u32, h, f->h - y);
	switch (f->fmt) {
	case 0: case 4: case 5: case 6:
		return fill_rect(f->pa[0], f->stride[0], 2 * x, y, 2 * w, h, val);
	case 1:
		return fill_rect(f->pa[0], f->stride[0], 4 * x, y, 4 * w, h, val);
	case 7:
		return fill_rect(f->pa[0], f->stride[0], x / 4, y, DIV_ROUND_UP(w, 4), h, rep8(val));
	case 8:
		return fill_rect(f->pa[0], f->stride[0], x / 2, y, DIV_ROUND_UP(w, 2), h, rep8(val));
	case 9:
		return fill_rect(f->pa[0], f->stride[0], x, y, w, h, rep8(val));
	case 0xa:
		e = fill_rect(f->pa[0], f->stride[0], x, y, w, h, rep8(val >> 16));
		return e ? e : fill_rect(f->pa[1], f->stride[1], x, y, w, h, rep16(val));
	case 0xb:
		/* NV12: Y is bits 8-15 of the colour; each UV pair is bits 16-23, then bits 0-7 */
		e = fill_rect(f->pa[0], f->stride[0], x, y, w, h, rep8(val >> 8));
		return e ? e : fill_rect(f->pa[1], f->stride[1], x & ~1u, y / 2, w, h / 2,
					 rep16((val >> 16 & 0xff) | (val & 0xff) << 8));
	case 0x50: case 0x51:
		return fill_rect(f->pa[0], f->stride[0], 3 * x, y, 3 * w, h, val);
	}
	return E_PARAM;
}

static int bytes_per_px(u32 fmt, u32 compress, u32 *num, u32 *den, u32 *planes)
{
	*planes = 1;
	*den = 1;
	switch (fmt) {
	case 0: case 4: case 5: case 6:
		*num = 2;
		return 0;
	case 1:
		*num = 4;
		return 0;
	case 7:
		*num = 1, *den = 4;
		return 0;
	case 8:
		*num = 1, *den = 2;
		return 0;
	case 9:
		*num = 1;
		return 0;
	case 0xa: case 0xb:
		*num = 1;
		*planes = 2;
		return 0;
	case 0x50: case 0x51:
		*num = 3;
		return 0;
	}
	if (fmt >= 0x14 && fmt <= 0x1f) {
		*num = 1;
		return 0;
	}
	if (fmt >= 0x20 && fmt <= 0x2b) {
		*num = 5, *den = 4;
		return 0;
	}
	if (fmt >= 0x2c && fmt <= 0x37) {
		*num = 3, *den = 2;
		return 0;
	}
	if (fmt >= 0x38 && fmt <= 0x4f && compress == 4) {
		*num = 2;
		return 0;
	}
	return E_PARAM;
}

int bdma_blit_frame(struct frame_data *d, struct rect16 *dr, struct frame_data *s, struct rect16 *sr)
{
	u32 num, den, planes, p, w, h;
	int r;

	if (d->fmt != s->fmt || bytes_per_px(d->fmt, d->compress, &num, &den, &planes))
		return E_PARAM;
	if (sr->x >= s->w || sr->y >= s->h || dr->x >= d->w || dr->y >= d->h)
		return 0;
	w = min3((u32)sr->w, (u32)s->w - sr->x, (u32)d->w - dr->x);
	h = min3((u32)sr->h, (u32)s->h - sr->y, (u32)d->h - dr->y);
	for (p = 0; p < planes; p++) {
		u32 ph = p ? h / 2 : h, sy = p ? sr->y / 2 : sr->y, dy = p ? dr->y / 2 : dr->y;
		u32 row = w * num / den;
		u64 src = s->pa[p] + (u64)sy * s->stride[p] + sr->x * num / den;
		u64 dst = d->pa[p] + (u64)dy * d->stride[p] + dr->x * num / den;

		if (row == s->stride[p] && row == d->stride[p]) {
			r = bdma_copy(dst, src, row * ph);
		} else {
			struct dma_blit b = { .src = src, .dst = dst, .src_line = s->stride[p], .dst_line = d->stride[p],
					      .src_w = row, .dst_w = row, .len = row * ph };

			r = msys_dma_blit(&b) ? E_FAILED : 0;
		}
		if (r)
			return r;
	}
	return 0;
}

/* ======================================================================================================== */
/* the CMDQ buffer and the part's life (ifaces §2.3 step 6–7, §7.9)                                         */
/* ======================================================================================================== */

static u64 cmdq_pa;
static void *cmdq_va;
/* mhal's cache flush is this file's mem_flush, handed with the CMDQ buffer; a mhal without the call
 * flushes by itself */
static void (*set_flush)(int (*flush)(void *va, u32 size));

/* MHAL_CMDQ_Mmap_Info_t (mhal-scl-jpe-cmdq.md §2.2) */
struct cmdq_mmap { u32 miu; u32 addr; void *va; u32 size; };

static int cmdq_buffer_init(void)
{
	struct cmdq_mmap info = { };
	u32 size = cmdq_kib * 1024;

	if (mma_alloc(NULL, "CMDMEM", size, &cmdq_pa, 0, 0))
		return E_NOMEM;
	cmdq_va = mem_vmap(cmdq_pa, size, false);
	if (!cmdq_va) {
		mma_free(cmdq_pa);
		return E_NOMEM;
	}
	memset(cmdq_va, 0, size);
	info.addr = (u32)cmdq_pa;
	info.size = size;
	info.va = cmdq_va;
	MHAL_CMDQ_InitCmdqMmapInfo(&info);
	set_flush = mc_mhal_flush_setter();
	if (set_flush)
		set_flush(mem_flush);
	return 0;
}

static void cmdq_buffer_exit(void)
{
	if (set_flush)
		set_flush(NULL);
	MHAL_CMDQ_DeinitCmdqMmapInfo();
	if (cmdq_va)
		mem_vunmap(cmdq_va);
	if (cmdq_pa)
		mma_free(cmdq_pa);
	cmdq_va = NULL;
	cmdq_pa = 0;
}

struct proc_dir_entry *mma_proc_dir(void)
{
	return mma_dir;
}

/* ---- the views that read every heap's chunks (ifaces §10.1) ---- */

/* the chunks charged to `tag`, of every heap and private heap: a device's or channel's own buffers */
static void chunks_of_tag(struct dbg h, struct chunks *m, u64 tag)
{
	struct chunk *c;

	mutex_lock(&m->lock);
	list_for_each_entry(c, &m->list, node)
		if (c->used && c->tag == tag)
			h.print(h, "%20x%20x%20x%20s\n", c->off, c->len, 1, c->owner[0] ? c->owner : c->thread);
	mutex_unlock(&m->lock);
}

int mem_dump_chunks(struct dbg h, u64 tag)
{
	struct heap *hp;
	struct priv_heap *p;

	h.print(h, "%20s%20s%20s%20s\n", "offset", "length", "used_flag", "task_name");
	mutex_lock(&heaps_lock);
	list_for_each_entry(hp, &heaps, node) {
		chunks_of_tag(h, &hp->ch, tag);
		list_for_each_entry(p, &hp->privs, node)
			chunks_of_tag(h, &p->ch, tag);
	}
	mutex_unlock(&heaps_lock);
	return 0;
}

/* the module a chunk is charged to: by its tag; an untagged one by the heap its name says, else mi_sys */
static u32 chunk_module(u64 tag, const char *owner)
{
	uintptr_t dp = (u32)tag >> 16 | (u32)(tag >> 32) << 16;
	struct sys_dev *d;
	u32 mod = MOD_SYS;

	if (!tag) {
		if (!strncmp(owner, "mma_heap_codec", 14))
			return MOD_VENC;
		if (!strncmp(owner, "mma_heap_ipu", 12))
			return 0x1d;
		return MOD_SYS;
	}
	down_read(&devs_lock);
	list_for_each_entry(d, &devs, node)
		if ((uintptr_t)d == dp)
			mod = d->mod;
	up_read(&devs_lock);
	return mod;
}

struct stat_row {
	char name[16];
	u32 len, mod;
	u64 tag;
};

/* by module, then by the name's length, then by the name */
static int row_order(const void *a, const void *b)
{
	const struct stat_row *x = a, *y = b;
	size_t lx = strlen(x->name), ly = strlen(y->name);

	if (x->mod != y->mod)
		return x->mod < y->mod ? -1 : 1;
	if (lx != ly)
		return lx < ly ? -1 : 1;
	return strcmp(x->name, y->name);
}

/* mem_stat: per module, the chunks of the MMA heaps (not the internal memory) it holds, by name, and the sums */
int mem_stat(struct dbg h)
{
	struct stat_row *rows = NULL;
	struct heap *hp;
	struct chunk *c;
	u32 n = 0, max = 0, i;
	u64 sum = 0, all = 0;

	mutex_lock(&heaps_lock);
	list_for_each_entry(hp, &heaps, node)
		if (hp != imi_heap) {
			mutex_lock(&hp->ch.lock);
			list_for_each_entry(c, &hp->ch.list, node)
				max += c->used;
			mutex_unlock(&hp->ch.lock);
		}
	if (max)
		rows = kcalloc(max, sizeof(*rows), GFP_KERNEL);
	list_for_each_entry(hp, &heaps, node) {
		if (hp == imi_heap || !rows)
			continue;
		mutex_lock(&hp->ch.lock);
		list_for_each_entry(c, &hp->ch.list, node)
			if (c->used && n < max) {
				strscpy(rows[n].name, c->owner[0] ? c->owner : c->thread, sizeof(rows[n].name));
				rows[n].len = c->len;
				rows[n].tag = c->tag;
				n++;
			}
		mutex_unlock(&hp->ch.lock);
	}
	mutex_unlock(&heaps_lock);
	for (i = 0; i < n; i++)
		rows[i].mod = chunk_module(rows[i].tag, rows[i].name);
	sort(rows, n, sizeof(*rows), row_order, NULL);
	for (i = 0; i < n; i++) {
		if (!i || rows[i].mod != rows[i - 1].mod) {
			char m[16];

			snprintf(m, sizeof(m), "mi_%s", mod_names[rows[i].mod % MODULES]);
			h.print(h, "%20s\n", m);
			sum = 0;
		}
		h.print(h, "%40s%20x\n", rows[i].name, rows[i].len);
		sum += rows[i].len;
		all += rows[i].len;
		if (i + 1 == n || rows[i + 1].mod != rows[i].mod)
			h.print(h, "%40s%20llx\n", "TotalSize", sum);
	}
	h.print(h, "%40s%20llx\n", "AllTotalSize", all);
	kfree(rows);
	return 0;
}

static int kprint(struct dbg h, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vprintk(fmt, ap);
	va_end(ap);
	return n;
}

/* a heap's peak passed what debug_mem_peak set: the use, once, in the kernel log */
static void peak_alarm(void)
{
	struct dbg h = { kprint, NULL };

	mem_stat(h);
}

/* debug_mem_peak <heap> <low> <high>: the heap's peaks counted again, each printed once when it passes its mark */
int mem_peak_rearm(const char *name, u32 low, u32 high)
{
	struct heap *hp;
	int r = E_UNEXIST;

	mutex_lock(&heaps_lock);
	list_for_each_entry(hp, &heaps, node) {
		if (strcmp(hp->name, name))
			continue;
		mutex_lock(&hp->ch.lock);
		hp->ch.peak_used = 0;
		hp->ch.low_used = 0;
		if (low) {
			hp->ch.low_alarm = low;
			hp->ch.low_armed = true;
		}
		if (high) {
			hp->ch.high_alarm = high;
			hp->ch.high_armed = true;
		}
		mutex_unlock(&hp->ch.lock);
		r = 0;
		break;
	}
	mutex_unlock(&heaps_lock);
	return r;
}

/* debug_mmu: the guard bytes before and after each buffer of the MMU heap, the delayed unmap, the allocation log */
int mem_mmu_debug(const char *what, u32 val)
{
	if (!strcmp(what, "addsize_before"))
		mmu.guard_before = val;
	else if (!strcmp(what, "addsize_after"))
		mmu.guard_after = val;
	else if (!strcmp(what, "delay_unmap"))
		mmu.delay_unmap = val;
	else
		return E_PARAM;
	return 0;
}

void mem_mmu_log(u64 mask)
{
	mmu.log_mask = mask;
}

int mem_dump_heaps(struct seq_file *s)
{
	struct heap *h;

	mutex_lock(&heaps_lock);
	list_for_each_entry(h, &heaps, node)
		seq_printf(s, "heap %-16s cpu 0x%llx len 0x%x free 0x%x peak 0x%x%s\n", h->name, h->cpu, h->len,
			   h->ch.free_bytes, h->ch.peak_used, h->mmu ? " mmu" : "");
	mutex_unlock(&heaps_lock);
	return 0;
}

/*
 * mmaheap2free: every boot MMA reservation goes back to the kernel's page allocator (only once the core has no device,
 * the caller checks that). A heap still holding a buffer is kept: its memory is in use.
 */
int mma_heaps_free(u32 *pages)
{
	struct heap *h, *found;
	struct boot_area b;
	unsigned int i = 0;
	long freed;

	*pages = 0;
	while (boot_heap(i, &b)) {
		mutex_lock(&heaps_lock);
		found = NULL;
		list_for_each_entry(h, &heaps, node)
			if (!strcmp(h->name, b.name))
				found = h;
		if (found && chunks_busy(&found->ch)) {
			mutex_unlock(&heaps_lock);
			pr_info("%s still holds buffers: not freed\n", b.name);
			i++;
			continue;
		}
		freed = boot_release(b.name, true);
		if (freed < 0) {
			mutex_unlock(&heaps_lock);
			pr_info("%s: not freed (%ld)\n", b.name, freed);
			i++;
			continue;
		}
		if (found) {
			list_del(&found->node);
			if (found->proc)
				proc_remove(found->proc);
			chunks_destroy(&found->ch);
			if (found->mmu) {
				mmu.heap = NULL;
				mmu_on = false;
			}
			kfree(found);
		}
		mutex_unlock(&heaps_lock);
		miu_krange_add(b.start, b.size);
		pr_info("free %s memory[0x%llx @ 0x%llx] back to kernel,return pages freed:0x%lx.\n", b.name, b.size,
			b.start, freed);
		*pages += freed;
	}
	return 0;
}

/* ---- suspend and resume (ifaces §2.5) ---- */

/* the MMU heap's memory leaves its VPA-only guard while the system sleeps */
void sys_suspend_mem(void)
{
	struct heap *h = mmu.heap;

	if (mmu_on && h && h->vpa_block >= 0)
		MDrv_MIU_SetAccessFromVpaOnly(h->vpa_block, h->cpu, h->cpu + mmu.nslices * mmu.page, 0);
}

/* after sleep: the MIU again, its write protection, the MMU with every page in use mapped back, the VPA guard */
int sys_resume_mem(void)
{
	struct heap *h = mmu.heap;
	struct krange *k;
	u32 m, v;

	if (!MDrv_MIU_Init())
		return E_FAILED;
	for (m = 0; kprotect && m < MIUS; m++) {
		mutex_lock(&miu[m].lock);
		/* a window that does not come back stays off; the rest of the resume goes on */
		list_for_each_entry(k, &miu[m].ranges, node)
			MDrv_MIU_Protect(k->block, k->ids, k->start, k->start + k->len, 1);
		mutex_unlock(&miu[m].lock);
	}
	if (!mmu_on || !h)
		return 0;
	mutex_lock(&heaps_lock);
	MDrv_MMU_Reset();
	MDrv_MMU_SetPageSize(mmu.mode);
	if (MDrv_MMU_SetRegion(mmu.va_region, mmu.pa_region) && MDrv_MMU_SetRegion(mmu.pa_region, mmu.pa_region)) {
		mutex_unlock(&heaps_lock);
		return E_FAILED;
	}
	MDrv_MMU_CallbackFunc(mmu_fault);
	MDrv_MMU_Enable(1);
	for (v = 0; v < MMU_ENTRIES; v++)
		if (atomic_read(&mmu.use[v]) && mmu.backing[v])
			MDrv_MMU_Map(v, (mmu.backing[v]->pa >> (17 + mmu.mode)) & 0x3ff);
	mutex_unlock(&heaps_lock);
	if (h->vpa_block >= 0)
		MDrv_MIU_SetAccessFromVpaOnly(h->vpa_block, h->cpu, h->cpu + mmu.nslices * mmu.page, 1);
	return 0;
}

int sysmem_init(void)
{
	struct boot_area b;
	struct heap *h;
	unsigned int i;

	chunk_cache = kmem_cache_create("mi_sys_chunk", sizeof(struct chunk), 0, 0, NULL);
	buf_cache = kmem_cache_create("mi_sys_mma_alloc", sizeof(struct mma_buf), 0, 0, NULL);
	if (!chunk_cache || !buf_cache)
		return E_NOMEM;
	if (!MDrv_MIU_Init())
		return E_FAILED;
	mma_dir = proc_mkdir("mi_sys_mma", sys_proc_root());
	miu_protect_init();
	for (i = 0; boot_heap(i, &b); i++) {
		h = heap_create(b.name, b.start, b.size);
		if (!h)
			continue;
		miu_krange_cut(b.start, b.size);
		if (h->mmu && enable_protect) {
			int blk = free_block(0);

			if (blk >= 0 && MDrv_MIU_SetAccessFromVpaOnly(blk, h->cpu, h->cpu + mmu.nslices * mmu.page, 1) == 1) {
				miu[0].block_used[blk] = true;
				h->vpa_block = blk;
			}
		}
	}
	imi_heap = heap_create("imi_mma_heap", 0x20000000ull + 0x0, 0x43800);
	if (imi_heap)
		pr_info("microcam_sys: imi_mma_heap at 0x%llx size 0x%x\n", imi_heap->cpu, imi_heap->len);
	return cmdq_buffer_init();
}

void sysmem_exit(void)
{
	struct heap *h, *n;

	cmdq_buffer_exit();
	list_for_each_entry_safe(h, n, &heaps, node) {
		if (h != imi_heap)
			miu_krange_add(h->cpu, h->mmu ? mmu.nslices * mmu.page : h->len);
		if (h->vpa_block >= 0) {
			MDrv_MIU_SetAccessFromVpaOnly(h->vpa_block, h->cpu, h->cpu + mmu.nslices * mmu.page, 0);
			miu[0].block_used[h->vpa_block] = false;
		}
		heap_destroy(h);
	}
	mmu_on = false;
	mmu.heap = NULL;
	miu_protect_exit();
	if (mma_dir)
		proc_remove(mma_dir);
	kmem_cache_destroy(buf_cache);
	kmem_cache_destroy(chunk_cache);
}
