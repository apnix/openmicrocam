/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DMA memory for the ISP parts. Every allocation goes through the memory ops the
 * opener handed over (copied into g_tIspMidHandler); the CameraMem* set is the
 * direct-memory fallback with the same shape.
 */
#include "mid.h"

int isp_mid_alloc_memory(u32 owner, const char *name, u32 size, u64 *addr)
{
	void *va;
	u32 pa, miu;
	int rc = mhal_dmem_alloc(name, size, &va, &pa, &miu);

	*addr = miu;
	return rc ? -1 : 0;
}

int isp_mid_free_memory(u32 owner, u64 addr)
{
	return mhal_dmem_free(mhal_dmem_va((u32)addr)) ? -1 : 0;
}

void *isp_mid_map_memory(u64 addr, u32 size, u8 cached)
{
	return mhal_dmem_va((u32)addr);
}

void isp_mid_unmap_memory(void *va)
{
}

void isp_mid_flush_cache(void *va, u32 size)
{
	mhal_mem_flush(va, size);
}

/*
 * Allocate and map one buffer. The provider's address is returned as MIU; @phys gets
 * the CPU physical address unless the provider already speaks physical (@phys_given).
 */
int isp_mid_alloc_dma(u32 owner, u32 phys_given, const char *name, u32 size,
			 u32 *phys, void **va, u32 *miu, u8 cached)
{
	const struct isp_mem_ops *ops = &g_tIspMidHandler.memory;
	u64 addr;
	void *map;
	int rc = ops->alloc(owner, name, size, &addr);

	if (rc) {
		mid_log(2, "isp: no DMA memory for %s (%u bytes): %d\n", name, size, rc);
		return -1;
	}
	map = ops->map(addr, size, cached);
	if (!map) {
		mid_log(2, "isp: %s at %llx does not map\n", name, addr);
		ops->free(owner, addr);
		return -1;
	}
	*va = map;
	*miu = (u32)addr;
	*phys = phys_given ? (u32)addr : (u32)addr + MHAL_MIU_CPU;
	mid_log(1, "isp: %s %u bytes at va %p miu %x pa %x%s\n", name, size, map, *miu, *phys,
		cached ? " cached" : "");
	return 0;
}

int isp_mid_free_dma(u32 owner, u32 miu, void *va, u32 size)
{
	const struct isp_mem_ops *ops = &g_tIspMidHandler.memory;

	ops->flush(va, size);
	ops->unmap(va);
	ops->free(owner, miu);
	return 0;
}
