/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The border of our kernel modules with Linux: the kernel interfaces that differ between the camera's 4.9.227 and the
 * current kernel (7.3) are written here once, in the current kernel's terms; a module uses only those. A module
 * includes it after its kernel headers.
 */
#ifndef MICROCAM_LINUX_H
#define MICROCAM_LINUX_H

#include <linux/version.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/timer.h>
#include <linux/mm.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/fs_struct.h>
#include <linux/io.h>
#include <linux/sizes.h>

/* The DRAM as CamOs gives it: its size in bytes, its type (0 DDR3, 1 DDR4) and its bus width in bits. */
struct mc_dram {
	u32 size;
	u16 type, bus;
};

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

/* The camera's kernel exports no __memzero, which its string.h makes the inline copy_from_user call: one file of a
 * module that copies from user space says MICROCAM_MEMZERO at file scope. */
#define MICROCAM_MEMZERO	void __memzero(void *p, __kernel_size_t n) { (memset)(p, 0, n); }

/* A /proc file had a file's operations. */
#define proc_ops		file_operations
#define PROC_OPS(open_, read_, write_, lseek_, release_, ...) \
	{ .owner = THIS_MODULE, .open = open_, .read = read_, .write = write_, .llseek = lseek_, .release = release_, \
	  __VA_ARGS__ }
/* A /proc file whose opening does not hold its module, as some of the vendor's are. */
#define PROC_OPS_NO_OWNER(open_, read_, write_, lseek_, release_) \
	{ .open = open_, .read = read_, .write = write_, .llseek = lseek_, .release = release_ }
#define PROC_POLL(poll_)	.poll = poll_
#define pde_data		PDE_DATA
#define mc_proc_writable(ops)	((ops)->write != NULL)

/* A class was created for its owner module. */
#undef class_create
#define class_create(name) \
	({ static struct lock_class_key key_; __class_create(THIS_MODULE, name, &key_); })

/* A timer's function took an unsigned long: the timer itself is passed in it. */
#define timer_setup(timer, fn, flags) \
	__setup_timer(timer, (void (*)(unsigned long))(fn), (unsigned long)(timer), flags)
#define timer_container_of(var, timer, field)	container_of(timer, typeof(*(var)), field)
#define timer_delete		del_timer
#define timer_delete_sync	del_timer_sync

/* A file was read and written at a position passed by value. */
static inline ssize_t mc_kernel_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	int r = (kernel_read)(f, *pos, buf, n);

	if (r > 0)
		*pos += r;
	return r;
}
#define kernel_read(f, buf, n, pos)	mc_kernel_read(f, buf, n, pos)

static inline ssize_t mc_kernel_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	ssize_t r = (kernel_write)(f, buf, n, *pos);

	if (r > 0)
		*pos += r;
	return r;
}
#define kernel_write(f, buf, n, pos)	mc_kernel_write(f, buf, n, pos)

/* A user range was checked for a kind of access, which ARM never told apart. */
#undef access_ok
#define access_ok(addr, size)	(__range_ok(addr, size) == 0)

/* The address space's lock was its semaphore. */
#define mmap_read_lock(mm)	down_read(&(mm)->mmap_sem)
#define mmap_read_unlock(mm)	up_read(&(mm)->mmap_sem)
#define mmap_write_lock(mm)	down_write(&(mm)->mmap_sem)
#define mmap_write_unlock(mm)	up_write(&(mm)->mmap_sem)

/* The page frame behind a user address of a PFN mapping (VM_IO / VM_PFNMAP); the caller holds the mmap lock. */
static inline int mc_user_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long *pfn)
{
	return follow_pfn(vma, addr, pfn);
}

/* A task's state letter, from the states the kernel reports. */
static inline char task_state_to_char(struct task_struct *t)
{
	static const char letters[] = TASK_STATE_TO_CHAR_STR;
	unsigned long st = t->state & TASK_REPORT;
	unsigned int i = st ? __ffs(st) + 1 : 0;

	return i < sizeof(letters) - 1 ? letters[i] : '?';
}

/* A task's stack into the log. */
#define mc_show_stack(t)	show_stack(t, NULL)

/* A kernel thread's policy and priority were set by the call that checks the caller's rights. */
static inline int mc_setattr(struct task_struct *t, const struct sched_attr *a)
{
	struct sched_param sp = { .sched_priority = a->sched_priority };

	return sched_setscheduler(t, a->sched_policy, &sp);
}
#define sched_setattr_nocheck(t, a)	mc_setattr(t, a)

/* A platform driver's remove returned an int, which the driver core never read. */
#define platform_remove_t	int
#define PLATFORM_REMOVED	0

/* mi_sys's device by (module, dev): the stock mi_sys, which a 4.9 boot may run, exports it not, so it is found by
 * name; ours exports it. */
#include <linux/kallsyms.h>
#define mc_sys_dev_lookup() \
	((void *(*)(u32, u32, u32, u32))kallsyms_lookup_name("_MI_SYS_IMPL_GetModDevInfoById"))

/* NEON intrinsics: the compiler's own header, whose fixed-width types agreed with the kernel's. */
#define MC_NEON_INTRINSICS	<arm_neon.h>

/* The unaligned accessors were the architecture's. */
#define MC_UNALIGNED		<asm/unaligned.h>

/* A member's size had its older name. */
#define sizeof_field(t, m)	FIELD_SIZEOF(t, m)

/* The raw monotonic clock had its older name. */
#define ktime_get_raw_ts64	getrawmonotonic64

/* A wait for code running with preemption or interrupts off had its own call; our modules wait so only for such
 * code (interrupt handlers), never for rcu_read_lock readers. */
#define synchronize_rcu()	synchronize_sched()

/* A kernel thread shared init's file system state, so it found a path where init does. */
#define scoped_with_init_fs()	if (1)

/* The platform's name, the chip's revision and the RIU window came from the vendor kernel's chip operations. */
const char *Chip_Get_Platform_Name(void);
u32 CamOsChipRevision(void);
phys_addr_t Chip_Get_RIU_Phys(void);
unsigned long Chip_Get_RIU_Size(void);
#define mc_platform_name()	Chip_Get_Platform_Name()
#define mc_chip_revision()	CamOsChipRevision()
#define mc_riu_phys()		Chip_Get_RIU_Phys()
#define mc_riu_size()		Chip_Get_RIU_Size()

/* The chip's id and package, and the DRAM, came from the vendor kernel's chip operations and its CamOs. */
u32 CamOsChipId(void);
u32 Chip_Get_Package_Type(void);
int CamOsDramInfo(struct mc_dram *dram);
#define mc_chip_id()		CamOsChipId()
#define mc_package_type()	Chip_Get_Package_Type()
#define mc_dram_info(dram)	CamOsDramInfo(dram)

/* A physical range was mapped into the kernel or into the calling process by the vendor's CamOs layer. */
void *CamOsMemMap(u64 pa, u32 size, u8 cached);
void CamOsMemUnmap(void *va, u32 size);
void *CamOsMemFromUserModeMap(u64 pa, u32 size, u8 cached);
void CamOsMemFromUserModeUnmap(void *va, u32 size);
#define mc_mem_map(pa, size, cached)		CamOsMemMap(pa, size, cached)
#define mc_mem_unmap(va)			CamOsMemUnmap(va, 0)
#define mc_mem_map_user(pa, size, cached)	CamOsMemFromUserModeMap(pa, size, cached)
#define mc_mem_unmap_user(va, size)		CamOsMemFromUserModeUnmap(va, size)

/* mhal takes mi_sys's flush of the heaps' memory: the stock mhal, which a 4.9 boot may run, has no such call, so it is
 * found by name. */
#define mc_mhal_flush_setter() \
	((void (*)(int (*)(void *, u32)))kallsyms_lookup_name("MHAL_CMDQ_SetMemFlush"))

/* mhal's flush until mi_sys hands its own, which the stock mi_sys never does: the vendor's flush of a CPU range. */
void CamOsMemFlush(void *va, u32 size);
#define mc_mhal_flush_unhanded(va, size)	CamOsMemFlush(va, size)

/* A call the stock module did not export: its export list stays the stock's, and the callers find it by name. */
#define MC_EXPORT_NEW(sym)

/* A DMA master reads what a CPU wrote once the MIU's write pipe is drained, by the vendor kernel's own call. */
void Chip_Flush_MIU_Pipe(void);
#define mc_miu_flush()		Chip_Flush_MIU_Pipe()

/* The DMA API, asked without a device, gave the physical address; a DMA master sees the DRAM through the MIU,
 * 0x20000000 lower. */
#define mc_dma_dev(dev)		NULL
#define mc_dma_to_miu(a)	((u32)(a) - 0x20000000)

/* A switch case falling through was said in a comment. */
#define fallthrough		__attribute__((__fallthrough__))

/* Memory of any size: kmalloc first, without retrying for a large block, then vmalloc; kvfree frees either. */
#include <linux/slab.h>
#include <linux/vmalloc.h>
static inline void *kvzalloc(size_t n, gfp_t gfp)
{
	void *p = kzalloc(n, gfp | __GFP_NOWARN | (n > PAGE_SIZE ? __GFP_NORETRY : 0));

	return p ? p : vzalloc(n);
}

static inline void *kvcalloc(size_t n, size_t size, gfp_t gfp)
{
	return size && n > SIZE_MAX / size ? NULL : kvzalloc(n * size, gfp);
}

#else

#include <uapi/linux/sched/types.h>
#include <linux/sched/debug.h>

#define MICROCAM_MEMZERO
#define PROC_OPS(open_, read_, write_, lseek_, release_, ...) \
	{ .proc_open = open_, .proc_read = read_, .proc_write = write_, .proc_lseek = lseek_, .proc_release = release_, \
	  __VA_ARGS__ }
#define PROC_POLL(poll_)	.proc_poll = poll_
#define PROC_OPS_NO_OWNER	PROC_OPS
#define mc_proc_writable(ops)	((ops)->proc_write != NULL)

static inline int mc_user_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long *pfn)
{
	struct follow_pfnmap_args a = { .vma = vma, .address = addr };
	int r = follow_pfnmap_start(&a);

	if (r)
		return r;
	*pfn = a.pfn;
	follow_pfnmap_end(&a);
	return 0;
}

#define mc_show_stack(t)	sched_show_task(t)

#define platform_remove_t	void
#define PLATFORM_REMOVED

/* mi_sys's device by (module, dev): only ours runs here, and it exports it. */
void *_MI_SYS_IMPL_GetModDevInfoById(u32 mod, u32 dev, u32 rsv0, u32 rsv1);
#define mc_sys_dev_lookup()	_MI_SYS_IMPL_GetModDevInfoById

/* mhal takes mi_sys's flush of the heaps' memory: only ours runs here, and it hands the flush at its start, before
 * any of mhal's buffers is used. */
void MHAL_CMDQ_SetMemFlush(int (*flush)(void *va, u32 size));
#define mc_mhal_flush_setter()	MHAL_CMDQ_SetMemFlush
#define mc_mhal_flush_unhanded(va, size)	WARN_ONCE(1, "mhal: a flush before mi_sys handed its own\n")
#define MC_EXPORT_NEW(sym)	EXPORT_SYMBOL(sym)

/* NEON intrinsics through the kernel's header, which makes the compiler's fixed-width types the kernel's. */
#define MC_NEON_INTRINSICS	<asm/neon-intrinsics.h>

#define MC_UNALIGNED		"linux/unaligned.h"	/* <linux/…> would expand the macro linux */

/* log10 in 8.24 fixed point is the kernel's: a module that exports its own (the vendor's interface) does so only on
 * the camera's 4.9, which has none. */
#include <linux/int_log.h>
#define MC_KERNEL_INTLOG10

#include <linux/sched/task.h>

#include <linux/of.h>
#include <linux/vmalloc.h>
#include <linux/anon_inodes.h>
#include <linux/mman.h>
#include <linux/file.h>

/* Mercury6 by its device tree's machine; "M6" is the name the vendor's modules compare. */
static inline const char *mc_platform_name(void)
{
	return of_machine_is_compatible("sstar,mercury6") ? "M6" : "";
}

/* The chip's revision is its register 001E.67 bits 15:8, plus one; the machine maps the RIU where 4.9 did. */
#define MC_RIU_PHYS	0x1f000000
#define MC_RIU_VIRT	0xfd000000
static inline u32 mc_chip_revision(void)
{
	return (readw((void __iomem *)(MC_RIU_VIRT + (0x1e << 9) + (0x67 << 2))) >> 8) + 1;
}

/* The chip's id is its register 001E.00 bits 7:0. */
static inline u32 mc_chip_id(void)
{
	return readw((void __iomem *)(MC_RIU_VIRT + (0x1e << 9))) & 0xff;
}

/* Mercury6 comes in one package: its own kernel's chip operation names none and answers 0. */
static inline u32 mc_package_type(void)
{
	return 0;
}

/* The DRAM from the MIU's driver (microcam_miu). */
#include <microcam_miu.h>
static inline int mc_dram_info(struct mc_dram *dram)
{
	struct miu_dram_info info;

	MDrv_MIU_Info(&info);
	*dram = (struct mc_dram){ .size = info.size, .type = info.type, .bus = info.bus_width };
	return 0;
}

static inline phys_addr_t mc_riu_phys(void)
{
	return MC_RIU_PHYS;
}

static inline unsigned long mc_riu_size(void)
{
	return SZ_4M;
}

/* A physical range mapped into the kernel, cached or write-combined: RAM pages once more, other memory (the media
 * heap's MIU window above 4 GiB) as the kernel's memory or write-combined; both unmapped by vunmap. */
static inline void *mc_mem_map(phys_addr_t pa, size_t size, bool cached)
{
	unsigned long first = PHYS_PFN(pa), n = PFN_UP(offset_in_page(pa) + size), i;
	struct page **pages;
	void *va;

	if (!size)
		return NULL;
	if (!pfn_valid(first) && !pfn_valid(first + n - 1))
		return memremap(pa, size, cached ? MEMREMAP_WB : MEMREMAP_WC);
	if (!pfn_valid(first) || !pfn_valid(first + n - 1))
		return NULL;
	pages = kvmalloc_array(n, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for (i = 0; i < n; i++)
		pages[i] = pfn_to_page(first + i);
	va = vmap(pages, n, VM_MAP, cached ? PAGE_KERNEL : pgprot_writecombine(PAGE_KERNEL));
	kvfree(pages);
	return va ? va + offset_in_page(pa) : NULL;
}

static inline void mc_mem_unmap(void *va)
{
	vunmap((void *)((unsigned long)va & PAGE_MASK));
}

/* A physical range mapped into the calling process: an anonymous file whose mmap puts the frames in place. */
struct mc_user_map {
	unsigned long pfn;
	bool cached;
};

static inline int mc_user_map_mmap(struct file *f, struct vm_area_struct *vma)
{
	const struct mc_user_map *m = f->private_data;

	if (!m->cached)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	return remap_pfn_range(vma, vma->vm_start, m->pfn, vma->vm_end - vma->vm_start, vma->vm_page_prot);
}

static inline void *mc_mem_map_user(phys_addr_t pa, size_t size, bool cached)
{
	static const struct file_operations ops = { .owner = THIS_MODULE, .mmap = mc_user_map_mmap };
	struct mc_user_map m = { PHYS_PFN(pa), cached };
	unsigned long va;
	struct file *f;

	if (!size)
		return NULL;
	f = anon_inode_getfile("microcam-mem", &ops, &m, O_RDWR);
	if (IS_ERR(f))
		return NULL;
	va = vm_mmap(f, 0, PAGE_ALIGN(offset_in_page(pa) + size), PROT_READ | PROT_WRITE, MAP_SHARED, 0);
	f->private_data = NULL;		/* m is read only by the mmap above */
	fput(f);
	return IS_ERR_VALUE(va) ? NULL : (void *)(va + offset_in_page(pa));
}

static inline void mc_mem_unmap_user(void *va, size_t size)
{
	unsigned long a = (unsigned long)va;

	vm_munmap(a & PAGE_MASK, PAGE_ALIGN(offset_in_page(a) + size));
}

/* The heavy barrier drains the MIU's write pipe (the platform's soc_mb, mach-mstar). */
#define mc_miu_flush()		mb()

/* The device's own DMA API: the soc bus's dma-ranges give the MIU address. */
#define mc_dma_dev(dev)		(dev)
#define mc_dma_to_miu(a)	((u32)(a))

#endif

#endif
