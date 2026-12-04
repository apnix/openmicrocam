/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Frame-mode context ring buffer [R isp-2 §8]: the frame contexts in flight from
 * ContextSwitch to isp_fmode_frame_done. The writer owns put, the reader get; the
 * count of filled slots is the atomic between them.
 */
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/atomic.h>
#include <microcam_linux.h>
#include "fmode.h"

struct isp_frame_ring {
	u8 *slots;
	u32 slot_size, slot_count;
	u32 put, get;
	atomic_t filled;
};

static void *ring_slot(struct isp_frame_ring *ring, u32 i)
{
	return ring->slots + i * ring->slot_size;
}

static u32 ring_after(const struct isp_frame_ring *ring, u32 i)
{
	return i + 1 < ring->slot_count ? i + 1 : 0;
}

/* A ring of slot_count slots of slot_size bytes, all empty; NULL without memory. */
void *isp_fmode_ring_init(u32 slot_size, u32 slot_count)
{
	struct isp_frame_ring *ring = kvcalloc(1, sizeof(*ring), GFP_KERNEL);

	if (!ring)
		return NULL;
	ring->slots = kvcalloc(slot_count, slot_size, GFP_KERNEL);
	if (!ring->slots) {
		kvfree(ring);
		return NULL;
	}
	ring->slot_size = slot_size;
	ring->slot_count = slot_count;
	return ring;
}

void isp_fmode_ring_free(void *handle)
{
	struct isp_frame_ring *ring = handle;

	if (ring) {
		kvfree(ring->slots);
		kvfree(ring);
	}
}

void isp_fmode_ring_flush(void *handle)
{
	struct isp_frame_ring *ring = handle;

	if (ring) {
		ring->put = ring->get = 0;
		atomic_set(&ring->filled, 0);
	}
}

s32 isp_fmode_ring_status(void *handle)
{
	struct isp_frame_ring *ring = handle;

	return ring ? atomic_read(&ring->filled) : 0;
}

/* Copies elem in; the filled count after, or -1 when full. */
s32 isp_fmode_ring_push(void *handle, const void *elem)
{
	struct isp_frame_ring *ring = handle;

	if (!ring || atomic_read(&ring->filled) >= (s32)ring->slot_count)
		return -1;
	memcpy(ring_slot(ring, ring->put), elem, ring->slot_size);
	ring->put = ring_after(ring, ring->put);
	return atomic_inc_return(&ring->filled);
}

/* Copies the oldest out; the filled count after, or -1 when empty. */
s32 isp_fmode_ring_pop(void *handle, void *elem)
{
	struct isp_frame_ring *ring = handle;

	if (!ring || atomic_read(&ring->filled) <= 0)
		return -1;
	memcpy(elem, ring_slot(ring, ring->get), ring->slot_size);
	ring->get = ring_after(ring, ring->get);
	return atomic_dec_return(&ring->filled);
}
