// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: the boot memory, a border with Linux. The stock 4.9.227 kernel keeps it as what its boot parameters
 * filled (LX_MEM=, mma_heap=, mmap_reserved=; kernel-platform.md §11.2, §11.3); on the current kernel (7.3) the device
 * tree holds it and our built-in mercury6-bootmem answers.
 * boot_heap: the i-th media heap the boot reserved and nobody gave back; false past the last.
 * boot_linux: the i-th range of the memory Linux was given; false past the last.
 * boot_release: a heap (`heap`) or another boot reservation back to Linux's page allocator: the pages freed, 0 when it
 * holds nothing (went back before; 4.9: the boot found it no place), -ENOENT for no such name, -EINVAL for a heap Linux
 * cannot map (7.3: "no-map").
 */
#include <linux/version.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/string.h>
#include "sys_boot.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

struct boot_mma {		/* 56 bytes, kernel-platform.md §11.3 */
	u32 miu, size;
	char name[32];
	u32 max_start_off, max_end_off;
	u64 start;		/* UNPLACED until the boot found it a place */
};
#define UNPLACED	0xFFFFFFFFull
extern struct boot_mma mma_config[], mmap_reserved_config[];
extern int mstar_driver_boot_mma_buffer_num, mstar_driver_boot_mmap_reserved_buffer_num;
extern phys_addr_t lx_mem_addr, lx_mem2_addr, lx_mem3_addr;
extern unsigned long lx_mem_size, lx_mem2_size, lx_mem3_size;	/* ~0: no such range */

/* memory the boot set aside and still holds: a reservation given back has start 0 */
static bool kept(const struct boot_mma *b)
{
	return b->size && b->start && b->start != UNPLACED;
}

static struct boot_mma *held(struct boot_mma *b, int n, unsigned int i)
{
	for (; n > 0; b++, n--)
		if (kept(b) && !i--)
			return b;
	return NULL;
}

bool boot_heap(unsigned int i, struct boot_area *a)
{
	struct boot_mma *b = held(mma_config, mstar_driver_boot_mma_buffer_num, i);

	if (!b)
		return false;
	*a = (struct boot_area){ b->name, b->start, b->size };
	return true;
}

bool boot_linux(unsigned int i, struct boot_area *a)
{
	const phys_addr_t start[] = { lx_mem_addr, lx_mem2_addr, lx_mem3_addr };
	const unsigned long size[] = { lx_mem_size, lx_mem2_size, lx_mem3_size };
	unsigned int k;

	for (k = 0; k < ARRAY_SIZE(size); k++)
		if (size[k] != ~0ul && !i--) {
			*a = (struct boot_area){ NULL, start[k], size[k] };
			return true;
		}
	return false;
}

long boot_release(const char *name, bool heap)
{
	struct boot_mma *b = heap ? mma_config : mmap_reserved_config;
	int n = heap ? mstar_driver_boot_mma_buffer_num : mstar_driver_boot_mmap_reserved_buffer_num;
	long freed;

	for (; n > 0 && strcmp(b->name, name); b++, n--)
		;
	if (!n)
		return -ENOENT;
	if (!kept(b))
		return 0;
	freed = free_reserved_area(phys_to_virt(b->start), phys_to_virt(b->start + b->size), -1, b->name);
	b->start = 0;
	b->size = 0;
	return freed;
}

#else
#include <soc/mstar/mercury6-bootmem.h>

/* the i-th reservation of that kind still held */
static const struct mc_bootmem_area *held(bool heap, unsigned int i)
{
	const struct mc_bootmem_area *m;
	unsigned int k;

	for (k = 0; (m = mc_bootmem_area(k)); k++)
		if (m->heap == heap && m->size && !i--)
			return m;
	return NULL;
}

bool boot_heap(unsigned int i, struct boot_area *a)
{
	const struct mc_bootmem_area *m = held(true, i);

	if (!m)
		return false;
	*a = (struct boot_area){ m->name, m->start, m->size };
	return true;
}

bool boot_linux(unsigned int i, struct boot_area *a)
{
	phys_addr_t start, size;

	if (mc_bootmem_linux(i, &start, &size))
		return false;
	*a = (struct boot_area){ NULL, start, size };
	return true;
}

long boot_release(const char *name, bool heap)
{
	const struct mc_bootmem_area *m;
	unsigned int k;

	for (k = 0; (m = mc_bootmem_area(k)); k++)
		if (m->heap == heap && !strcmp(m->name, name))
			return mc_bootmem_release(name);
	return -ENOENT;
}

#endif
