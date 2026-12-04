/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The buffer pool: equal slices of one DMA area, taken round-robin from the slot after the last start. */
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include "mid.h"

struct mid_pool *isp_pool_create(u32 count, u32 size, u32 pa, void *va, u32 miu)
{
	u32 bytes = sizeof(struct mid_pool) + count * sizeof(struct mid_buf);
	struct mid_pool *pool = kvzalloc(bytes, GFP_KERNEL);
	u32 i;

	if (!pool)
		return NULL;
	memset(pool, 0, bytes);
	pool->count = count;
	pool->size = size;
	for (i = 0; i < count; i++) {
		pool->buf[i].pa = pa + i * size;
		pool->buf[i].va = (u8 *)va + i * size;
		pool->buf[i].miu = miu + i * size;
	}
	return pool;
}

void isp_pool_destroy(struct mid_pool *pool)
{
	kvfree(pool);
}

/* The search starts at pool->next; pool->next itself moves one slot, whichever slot was free. */
struct mid_buf *isp_pool_take(struct mid_pool *pool)
{
	u32 start = pool->next, n;
	struct mid_buf *buf;

	for (n = start; n < start + pool->count; n++) {
		buf = &pool->buf[n % pool->count];
		if (buf->busy)
			continue;
		buf->busy = 1;
		pool->next = (start + 1) % pool->count;
		if (++pool->used > pool->peak)
			pool->peak = pool->used;
		return buf;
	}
	return NULL;
}

int isp_pool_return(struct mid_pool *pool, struct mid_buf *buf)
{
	if (!buf)
		return -1;
	buf->busy = 0;
	if (pool->used)
		pool->used--;
	return 0;
}

u32 isp_pool_buffer_size(const struct mid_pool *pool)
{
	return pool ? pool->size : 0;
}

u32 isp_pool_high_water(const struct mid_pool *pool)
{
	return pool ? pool->peak : 0;
}

void *isp_pool_buffer_cpu(const struct mid_buf *buf)
{
	return buf->va;
}

u32 isp_pool_buffer_miu(const struct mid_buf *buf)
{
	return buf->miu;
}
