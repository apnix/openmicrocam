// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * First-fit offset allocator over 128 KiB of IMI SRAM, backed by a compact
 * sorted array of up to 17 contiguous segments.
 * Specification: docs/firmware/components/mhal-core.md §3.5.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/mutex.h>

#include <mhal/core.h>
#include <mhal/imi_heap.h>

#define IMI_MAX_SEGMENTS	17U

struct imi_seg {
	u32 start;
	u32 size;
	bool in_use;
};

struct imi_arena {
	struct imi_seg segs[IMI_MAX_SEGMENTS];
	u32 count;
	bool initialized;
};

static struct imi_arena imi;
static DEFINE_MUTEX(imi_arena_lock);

static void arena_bootstrap(void)
{
	if (imi.initialized)
		return;
	imi.segs[0].start = 0;
	imi.segs[0].size = MHAL_IMI_HEAP_SIZE;
	imi.segs[0].in_use = false;
	imi.count = 1;
	imi.initialized = true;
}

static void arena_merge_adjacent_free(void)
{
	u32 dst = 0;
	u32 src;

	for (src = 0; src < imi.count; src++) {
		if (dst > 0 && !imi.segs[dst - 1].in_use && !imi.segs[src].in_use) {
			imi.segs[dst - 1].size += imi.segs[src].size;
		} else {
			if (dst != src)
				imi.segs[dst] = imi.segs[src];
			dst++;
		}
	}
	imi.count = dst;
}

static int arena_split_and_claim(u32 idx, u32 bytes, u32 *offset_out)
{
	struct imi_seg *seg = &imi.segs[idx];

	if (seg->size == bytes) {
		seg->in_use = true;
		*offset_out = seg->start;
		return 0;
	}

	if (imi.count >= IMI_MAX_SEGMENTS) {
		pr_warn("mhal-imi: segment table full (%u entries)\n",
			IMI_MAX_SEGMENTS);
		return -2;
	}

	memmove(&imi.segs[idx + 2], &imi.segs[idx + 1],
		(imi.count - idx - 1) * sizeof(imi.segs[0]));
	imi.segs[idx + 1].start = seg->start + bytes;
	imi.segs[idx + 1].size = seg->size - bytes;
	imi.segs[idx + 1].in_use = false;

	seg->size = bytes;
	seg->in_use = true;
	imi.count++;

	*offset_out = seg->start;
	return 0;
}

int ImiHeapMalloc(u32 heap_id, u32 size, u32 *offset_out)
{
	u32 i;
	int rc = -1;

	if (!offset_out)
		return -1;
	if (heap_id != 0) {
		*offset_out = 0;
		return -1;
	}

	mutex_lock(&imi_arena_lock);
	arena_bootstrap();

	if (size == 0) {
		*offset_out = 0;
		goto done;
	}

	for (i = 0; i < imi.count; i++) {
		if (!imi.segs[i].in_use && imi.segs[i].size >= size) {
			rc = arena_split_and_claim(i, size, offset_out);
			goto done;
		}
	}

	*offset_out = 0;
done:
	mutex_unlock(&imi_arena_lock);
	return rc;
}
EXPORT_SYMBOL(ImiHeapMalloc);

int ImiHeapFree(u32 heap_id, u32 offset)
{
	u32 i;
	int rc = -4;

	if (heap_id != 0)
		return -4;

	mutex_lock(&imi_arena_lock);
	arena_bootstrap();

	/* segments do not overlap, so one starts at offset at most */
	for (i = 0; i < imi.count; i++) {
		if (imi.segs[i].start != offset)
			continue;
		if (imi.segs[i].in_use) {
			imi.segs[i].in_use = false;
			arena_merge_adjacent_free();
			rc = 0;
		}
		break;
	}

	mutex_unlock(&imi_arena_lock);
	return rc;
}
EXPORT_SYMBOL(ImiHeapFree);

u32 ImiHeapQueryMaxFree(u32 heap_id)
{
	u32 i;
	u32 widest = 0;

	if (heap_id != 0)
		return 0;

	mutex_lock(&imi_arena_lock);
	arena_bootstrap();

	for (i = 0; i < imi.count; i++) {
		if (!imi.segs[i].in_use && imi.segs[i].size > widest)
			widest = imi.segs[i].size;
	}

	mutex_unlock(&imi_arena_lock);
	return widest;
}
EXPORT_SYMBOL(ImiHeapQueryMaxFree);
