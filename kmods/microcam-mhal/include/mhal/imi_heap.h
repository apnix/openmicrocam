/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * IMI SRAM offset allocator (128 KiB, up to 17 segments).
 * Specification: docs/firmware/components/mhal-core.md §3.5.
 */
#ifndef MHAL_IMI_HEAP_H
#define MHAL_IMI_HEAP_H

#include <linux/types.h>

#define MHAL_IMI_HEAP_SIZE	0x20000U

int ImiHeapMalloc(u32 heap_id, u32 size, u32 *offset_out);
int ImiHeapFree(u32 heap_id, u32 offset);
u32 ImiHeapQueryMaxFree(u32 heap_id);

#endif /* MHAL_IMI_HEAP_H */
