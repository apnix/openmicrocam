// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Register I/O and CMDQ command-batching layer for the RGN mhal block
 * on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Drives either direct RIU 16-bit accesses (VA 0xFD00_0000 + addr24 * 2)
 * or per-channel masked-write batches of up to 32 entries, handed to an
 * installed 0x98-byte CMDQ interface table.
 *
 * Specification: docs/firmware/components/rgn-gop.md §4.3.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/mutex.h>

#include <mhal/cmdq_if.h>
#include <mhal/core.h>
#include "rgn_priv.h"

struct rgn_cmdq_slot {
	struct cq_iface iface;
	struct cq_reg_masked batch[RGN_CMDQ_BATCH_CAP];
	u16 count;
};

struct rgn_bus_ctx {
	struct mutex lock;
	bool ready;		/* from the first user's start to the last user's stop */
	struct rgn_cmdq_slot slots[RGN_CMDQ_SLOTS];
};

static struct rgn_bus_ctx rgn_bus = {
	.lock = __MUTEX_INITIALIZER(rgn_bus.lock),
};

u32 rgn_active_bits;

static inline void __iomem *rgn_riu_addr(u32 addr24)
{
	return (void __iomem *)(MHAL_RIU_VIRT_BASE + (addr24 << 1));
}

/*
 * A write goes to a channel's batch when the block is started and the consumer's table holds the
 * function of that kind of write: write_reg for a whole word, write_mask for a masked one. The batch
 * itself goes out through write_mask_multi.
 */
static bool queued_whole(u32 ch)
{
	return rgn_bus.ready && ch < RGN_CMDQ_SLOTS && rgn_bus.slots[ch].iface.write_reg;
}

static bool queued_masked(u32 ch)
{
	return rgn_bus.ready && ch < RGN_CMDQ_SLOTS && rgn_bus.slots[ch].iface.write_mask;
}

static void send_batch_locked(struct rgn_cmdq_slot *slot)
{
	if (slot->iface.write_mask_multi)
		slot->iface.write_mask_multi(&slot->iface, slot->batch,
					     slot->count);
	slot->count = 0;
}

static void queue_write_locked(u32 ch, u32 addr24, u16 val, u16 mask)
{
	struct rgn_cmdq_slot *slot = &rgn_bus.slots[ch];

	/* A full batch goes out ahead of the next write, keeping the order. */
	if (slot->count >= RGN_CMDQ_BATCH_CAP)
		send_batch_locked(slot);

	slot->batch[slot->count].addr = addr24;
	slot->batch[slot->count].value = val;
	slot->batch[slot->count].mask = mask;
	slot->count++;
}

void rgn_bus_init(void)
{
	mutex_lock(&rgn_bus.lock);
	memset(rgn_bus.slots, 0, sizeof(rgn_bus.slots));
	rgn_bus.ready = true;
	mutex_unlock(&rgn_bus.lock);
}

void rgn_bus_deinit(void)
{
	mutex_lock(&rgn_bus.lock);
	memset(rgn_bus.slots, 0, sizeof(rgn_bus.slots));
	rgn_bus.ready = false;
	mutex_unlock(&rgn_bus.lock);
}

void rgn_bus_flush(void)
{
	u32 ch;

	mutex_lock(&rgn_bus.lock);
	for (ch = 0; ch < RGN_CMDQ_SLOTS; ch++) {
		if (rgn_bus.slots[ch].count)
			send_batch_locked(&rgn_bus.slots[ch]);
	}
	mutex_unlock(&rgn_bus.lock);
}

/* ---- Exported register and CMDQ interface ---- */

u16 HalRgnRead2Byte(u32 addr24)
{
	return readw(rgn_riu_addr(addr24));
}
EXPORT_SYMBOL(HalRgnRead2Byte);

void HalRgnWrite2Byte(u32 addr24, u16 val, u32 cmdq_ch)
{
	mutex_lock(&rgn_bus.lock);
	if (queued_whole(cmdq_ch))
		queue_write_locked(cmdq_ch, addr24, val, 0xFFFFU);
	else
		writew(val, rgn_riu_addr(addr24));
	mutex_unlock(&rgn_bus.lock);
}
EXPORT_SYMBOL(HalRgnWrite2Byte);

void HalRgnWrite2ByteMsk(u32 addr24, u16 val, u16 mask, u32 cmdq_ch)
{
	mutex_lock(&rgn_bus.lock);
	if (queued_masked(cmdq_ch)) {
		queue_write_locked(cmdq_ch, addr24, val, mask);
	} else {
		void __iomem *reg = rgn_riu_addr(addr24);
		u16 cur = readw(reg);

		writew((u16)((cur & ~mask) | (val & mask)), reg);
	}
	mutex_unlock(&rgn_bus.lock);
}
EXPORT_SYMBOL(HalRgnWrite2ByteMsk);

/* A NULL table empties the slot only where a table with write_mask was installed. */
int MHAL_RGN_SetupCmdQ(void *iface, u32 ch)
{
	struct cq_iface *installed;

	if (ch >= RGN_CMDQ_SLOTS)
		return -1;

	mutex_lock(&rgn_bus.lock);
	installed = &rgn_bus.slots[ch].iface;
	if (iface)
		memcpy(installed, iface, sizeof(*installed));
	else if (installed->write_mask)
		memset(installed, 0, sizeof(*installed));
	mutex_unlock(&rgn_bus.lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_RGN_SetupCmdQ);
