/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include "frame.h"

static s32 rt_cmdq_id = -1;

enum { BATCH_SLOTS = 2, CQ_VSYNC = 1, CQ_DMA = 4, BATCH_FENCE = 2 };

struct frame_service_request {
	u32 size;
	u16 alignment;
	u8 reserved[10];
};

s32 MHAL_CMDQ_GetFreeId(void);
void MHAL_CMDQ_ReleaseId(s32 id);
struct cq_iface *MHAL_CMDQ_GetSysCmdqService(s32 id, struct frame_service_request *request, u8 direct);
void MHAL_CMDQ_ReleaseSysCmdqService(s32 id);

static struct isp_mid_batches *batches(void)
{
	BUILD_BUG_ON(ARRAY_SIZE(g_tIspMidHandler.batches.items) != BATCH_SLOTS);
	return &g_tIspMidHandler.batches;
}

static int cq_direct_write(void *writer, u32 addr, u16 value)
{
	struct cq_iface *cmdq = g_tIspMidHandler.target;

	return cmdq->write_reg(cmdq, addr, value);
}

static int cq_direct_write_mask(void *writer, u32 addr, u16 value, u16 mask)
{
	struct cq_iface *cmdq = g_tIspMidHandler.target;

	return cmdq->write_mask(cmdq, addr, value, mask);
}

static int cq_direct_write_list(void *writer, const struct cq_reg_masked *items, u16 count)
{
	struct cq_iface *cmdq = g_tIspMidHandler.target;

	return cmdq->write_mask_multi(cmdq, (struct cq_reg_masked *)items, count);
}

static int cq_direct_delay(void *writer, u32 delay)
{
	struct cq_iface *cmdq = g_tIspMidHandler.target;

	return cmdq->cmd_delay(cmdq, delay);
}

static int cq_direct_poll(void *writer, u32 addr, u16 value, u16 mask, u32 timeout)
{
	struct cq_iface *cmdq = g_tIspMidHandler.target;

	return cmdq->poll_bits(cmdq, addr, value, mask, 1);
}

static int append_writes(const struct cq_reg_masked *items, u32 count, bool multi)
{
	struct isp_mid_batches *b = batches();
	u32 slot = b->slot;
	u32 limit = b->item_bytes / sizeof(*items);
	struct cq_reg_masked *out;

	if (!b->pool)
		return 0;
	if (b->count[slot] + count > limit || (multi && b->count[slot] + count == limit)) {
		if (isp_mid_log_mask() & 2)
			printk("isp: command batch capacity exceeded\n");
		return 0;
	}

	out = isp_pool_buffer_cpu(b->items[slot]);
	memcpy(out + b->count[slot], items, count * sizeof(*items));
	b->count[slot] += count;
	b->pending[slot] = true;
	return 0;
}

int isp_cmdq_write_mask(void *writer, u32 addr, u16 value, u16 mask)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct cq_reg_masked item = { addr, value, mask };
	struct isp_channel *ch = frame_channel(mid, mid->active_channel);

	if (frame_channel_open(ch) && ch->index.enabled &&
	    ((addr >> 8) & 0xffff) != 0x130d &&
	    !isp_index_cmdq_write_mask(ch, addr, value, mask))
		return 0;
	return append_writes(&item, 1, false);
}

int isp_cmdq_write(void *writer, u32 addr, u16 value)
{
	return isp_cmdq_write_mask(writer, addr, value, 0xffff);
}

static int cq_batch_write_list(void *writer, const struct cq_reg_masked *items, u16 count)
{
	return append_writes(items, count, true);
}

void isp_frame_switch_cmdq(u32 mode)
{
	static const struct isp_mload_writer writers[] = {
		{ },
		{ cq_direct_write, cq_direct_write_mask, cq_direct_write_list,
		  cq_direct_poll, cq_direct_delay },
		{ isp_cmdq_write, isp_cmdq_write_mask, cq_batch_write_list },
	};
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	void *isp = DrvIsp_GetHandle();

	mid->writer = writers[mode < ARRAY_SIZE(writers) ? mode : 2];
	if (isp)
		DrvIsp_ChangeCmdqIF(isp, mode ? &mid->writer : NULL);
}

static void select_target(struct isp_mid_abi *mid, struct cq_iface *cmdq, u32 batch)
{
	mid->target = cmdq;
	mid->batch_mode = batch;
	isp_frame_switch_cmdq(batch ? 2 : !!cmdq);
}

struct cq_iface *isp_frame_use_cmdq(struct cq_iface *cmdq, u32 batch)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct cq_iface *old;

	mutex_lock(&mid->process_lock.lock);
	old = mid->target;
	select_target(mid, cmdq, batch);
	mutex_unlock(&mid->process_lock.lock);
	return old;
}

void isp_frame_write_mask(struct cq_iface *cmdq, u32 bank, u32 reg, u16 value, u16 mask)
{
	u32 addr = bank * 0x100 + reg * 2;
	void __iomem *base, *target;

	if (cmdq) {
		cmdq->write_mask(cmdq, addr, value, mask);
		return;
	}

	base = isp_mid_riu_base();
	if (base) {
		target = base + addr * 2;
		writel_relaxed((readw_relaxed(target) & ~mask) | (value & mask), target);
	}
}

int isp_cmdq_wait_event(struct cq_iface *cmdq, u32 event_id)
{
	void *isp = DrvIsp_GetHandle();
	u32 trigger = DrvIsp_GetIspCmdqTrigBusId(isp, event_id);

	DrvIsp_ForceCmdqIrq(isp, event_id, 0);
	DrvIsp_MaskCmdqIrq(isp, event_id, 0);
	cmdq->add_wait(cmdq, trigger == U32_MAX ? 0x19 : trigger);
	DrvIsp_ForceCmdqIrq(isp, event_id, 0);
	DrvIsp_MaskCmdqIrq(isp, event_id, 1);
	return 0;
}

int isp_cmdq_acquire(void)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct frame_service_request request = { .alignment = 0x20 };
	s32 id;

	if (mid->service)
		return 0;

	request.size = DrvIsp_GetCmdqBuffSizePerFrame() * 4;
	id = MHAL_CMDQ_GetFreeId();
	rt_cmdq_id = id;
	if (id >= 0) {
		mid->service = MHAL_CMDQ_GetSysCmdqService(id, &request, 0);
		if (mid->service)
			return 0;
		MHAL_CMDQ_ReleaseId(id);
	}
	rt_cmdq_id = -1;
	panic("isp: command engine unavailable");
	return -1;
}

void isp_cmdq_release(void)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	s32 id = rt_cmdq_id;

	if (!mid->service)
		return;

	MHAL_CMDQ_ReleaseSysCmdqService(id);
	MHAL_CMDQ_ReleaseId(id);
	mid->service = NULL;
	rt_cmdq_id = -1;
}

static void reset_batch_irqs(bool mask_vsync)
{
	void *isp = DrvIsp_GetHandle();

	DrvIsp_ForceCmdqIrq(isp, CQ_VSYNC, 0);
	DrvIsp_ForceCmdqIrq(isp, CQ_DMA, 0);
	DrvIsp_ClrCmdqIrq(isp, CQ_VSYNC);
	DrvIsp_ClrCmdqIrq(isp, CQ_DMA);
	DrvIsp_MaskCmdqIrq(isp, CQ_VSYNC, mask_vsync);
}

int isp_cmdq_alloc_buffer(const struct isp_open_attr *attr, struct isp_channel *active)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct isp_mid_batches *b = batches();
	const struct isp_mem_ops *ops;
	u32 dev, i;
	void *base;
	u32 pa, miu, bytes;

	if (!attr || !active)
		return -1;

	ops = attr->memory;
	isp_index_cmdq_start(ops, active);
	if (b->miu || b->pool)
		return -1;

	dev = active->owner;
	bytes = DrvIsp_GetCmdqBuffSizePerFrame();
	if (isp_mid_alloc_dma(dev, ops, "ISP_CMDQ", bytes * BATCH_SLOTS, &pa, &base, &miu, 1))
		goto failed;
	memset(base, 0, bytes * BATCH_SLOTS);
	b->pool = isp_pool_create(BATCH_SLOTS, bytes, pa, base, miu);
	if (!b->pool)
		goto free_batch;

	b->base = base;
	b->pa = pa;
	b->miu = miu;
	b->bytes = bytes * BATCH_SLOTS;
	b->item_bytes = bytes;
	b->slot = BATCH_SLOTS - 1;
	for (i = 0; i < BATCH_SLOTS; i++) {
		b->items[i] = isp_pool_take(b->pool);
		b->count[i] = 0;
		b->pending[i] = false;
	}

	if (!isp_mid_is_frame_mode(active->mode)) {
		reset_batch_irqs(false);
		select_target(mid, NULL, true);
		isp_frame_batch_fence = 0;
	}

	return 0;

free_batch:
	isp_mid_free_dma(dev, miu, base, bytes * BATCH_SLOTS);
failed:
	isp_index_cmdq_stop(active);
	panic("isp: command batch allocation failed");
	return -1;
}

int isp_cmdq_free_buffer(struct isp_channel *ch)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct isp_mid_batches *b = batches();

	if (!ch)
		return -1;

	isp_index_cmdq_stop(ch);
	if (b->pool)
		isp_pool_destroy(b->pool);
	if (b->base)
		isp_mid_free_dma(ch->owner, b->miu, b->base, b->bytes);
	memset(b, 0, sizeof(*b));
	if (!isp_mid_is_frame_mode(ch->mode)) {
		reset_batch_irqs(true);
		select_target(mid, NULL, false);
	}
	return 0;
}

int isp_cmdq_next_buffer(struct isp_channel *ch)
{
	struct isp_mid_batches *b = batches();
	void *item;
	u32 previous, next, count;

	if (!ch || !b->pool)
		return -1;

	previous = b->slot;
	next = previous ^ 1;
	item = isp_pool_take(b->pool);
	if (!item) {
		isp_pool_return(b->pool, b->items[next]);
		item = isp_pool_take(b->pool);
		if (!item)
			return -1;
	}
	b->slot = next;
	b->items[next] = item;
	count = b->pending[previous] ? b->count[previous] : 0;
	b->pending[next] = count != 0;
	b->count[next] = count;
	if (count)
		memcpy(isp_pool_buffer_cpu(item), isp_pool_buffer_cpu(b->items[previous]),
		       count * sizeof(struct cq_reg_masked));
	return 0;
}

int isp_cmdq_end_batch(struct isp_channel *ch)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct isp_mid_batches *b = batches();
	struct cq_iface *cmdq = mid->service;
	u32 slot = b->slot, count = b->count[slot];
	void *isp;

	if (!ch || !b->pool)
		return -1;

	if (isp_mid_is_frame_mode(ch->mode)) {
		cmdq = mid->target;
		isp_index_cmdq_start_slave(cmdq, ch);
		if (count)
			cmdq->write_mask_multi(cmdq, isp_pool_buffer_cpu(b->items[slot]), count);
		isp_index_cmdq_wait_slave(cmdq, ch);
	} else if (cmdq) {
		struct cq_iface *saved = mid->target;

		isp = DrvIsp_GetHandle();
		mid->target = cmdq;
		isp_frame_switch_cmdq(1);
		DrvIsp_ClrCmdqIrq(isp, CQ_VSYNC);
		isp_cmdq_wait_event(cmdq, CQ_VSYNC);
		DrvIsp_ClrCmdqIrq(isp, CQ_VSYNC);
		DrvIsp_MaskCmdqIrq(isp, CQ_DMA, 0);
		cmdq->write_mask_multi(cmdq, isp_pool_buffer_cpu(b->items[slot]), count);
		DrvIsp_SetDebugFenceID(isp, BATCH_FENCE, ++isp_frame_batch_fence);
		cmdq->kick_off(cmdq);
		mid->target = saved;
		isp_frame_switch_cmdq(2);
	} else {
		b->pending[slot] = true;
		b->pending[slot ^ 1] = false;
		mid->largest_batch = max(mid->largest_batch, count);
		return 0;
	}
	b->pending[slot] = false;
	b->count[slot] = 0;
	mid->largest_batch = max(mid->largest_batch, count);
	return 0;
}

int isp_cmdq_reset_buffer(void)
{
	struct cq_iface *cmdq = g_tIspMidHandler.service;

	if (!cmdq)
		return 0;

	DrvIsp_ResetIp(DrvIsp_GetHandle(), 1);
	cmdq->clear_trigger(cmdq);
	cmdq->abort_buf(cmdq);
	cmdq->reset_eng(cmdq);
	cmdq->clear_trigger(cmdq);
	return 0;
}
