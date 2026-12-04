/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include "frame.h"

enum {
	INDEX_BANK_START = 0x1300, INDEX_BANK_END = 0x134f, INDEX_REGS = 0x80,
	INDEX_WRITE = 0x10000000, INDEX_PRESENT = 0x80000000,
	INDEX_CMD_LIMIT = 3000, INDEX_TAG = 0x1302fa, INDEX_TOGGLE = 0x1302fc,
	INDEX_FENCE = 0x1302fe, INDEX_PREV_TOGGLE = 0x1302f8,
	INDEX_DIRECT = 0, INDEX_PROVIDER = 2,	/* where the command list came from */
};

struct index_cmd {
	u16 preserve, value;
	u32 op;
};


static u16 isp_frame_index_toggle = 0x5a5a;
static u16 isp_frame_index_fence;

s32 MHAL_CMDQ_GetFreeId(void);
void MHAL_CMDQ_ReleaseId(s32 id);
struct cq_iface *MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode(s32 id, u8 direct);
void MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode(s32 id);
s32 MHAL_CMDQ_HostControlSlave(struct cq_iface *cmdq, void *va, u32 pa, u32 count, s32 id);
s32 MHAL_CMDQ_HostAddWaitSlaveIdle(struct cq_iface *cmdq, s32 id);

static struct slave_service *index_service(void)
{
	return &g_tIspMidHandler.index_service;
}

int isp_index_cmdq_start(const struct isp_mem_ops *ops, struct isp_channel *ch)
{
	struct index_mode *index;
	void *va = NULL;
	u32 pa = 0, miu = 0;
	int error;
	char tag[16];

	if (!ch)
		return -1;

	index = (&ch->index);
	index->starts = 0;
	if (!index->positions)
		index->positions = kvcalloc((INDEX_BANK_END - INDEX_BANK_START + 1) * INDEX_REGS, sizeof(u32), GFP_KERNEL);

	if (index->commands)
		return 0;

	index->count = 0;
	index->bytes = INDEX_CMD_LIMIT * sizeof(*index->commands);
	if (ops) {
		error = isp_mid_alloc_dma(ch->owner, ops, "ISP_IDX_CMDQ",
					     index->bytes, &pa, &va, &miu, 1);
		index->allocator = INDEX_PROVIDER;
	} else {
		snprintf(tag, sizeof(tag), "IspCmdqIdx%.2d", ch->sensor);
		error = mhal_dmem_alloc(tag, index->bytes, &va, &pa, &miu);
		index->allocator = INDEX_DIRECT;
	}
	if (!error && va && pa && miu) {
		index->va = va;
		index->pa = pa;
		index->miu = miu;
		index->commands = va;
		memset(va, 0, index->bytes);
	}
	return 0;
}

int isp_index_cmdq_stop(struct isp_channel *ch)
{
	struct index_mode *index;

	if (!ch)
		return -1;

	index = (&ch->index);
	if (index->positions)
		kvfree(index->positions);
	if (index->commands) {
		if (index->allocator == INDEX_PROVIDER)
			isp_mid_free_dma(ch->owner, index->miu, index->va, index->bytes);
		else
			mhal_dmem_free(index->commands);
	}
	index->positions = NULL;
	index->commands = NULL;
	index->va = NULL;
	index->pa = index->miu = index->count = 0;
	return 0;
}

int isp_index_cmdq_write_mask(struct isp_channel *ch, u32 addr, u16 value, u16 mask)
{
	struct index_mode *index;
	struct index_cmd *cmd;
	u32 bank = (addr >> 8) & 0xffff;
	u32 reg = (addr >> 1) & (INDEX_REGS - 1);
	u32 *position;

	if (!ch)
		return -1;

	index = (&ch->index);
	if (!index->commands || !index->positions)
		return 0;
	if (bank < INDEX_BANK_START || bank > INDEX_BANK_END)
		return -1;

	position = &index->positions[(bank - INDEX_BANK_START) * INDEX_REGS + reg];
	if (*position) {
		cmd = &index->commands[*position & ~INDEX_PRESENT];
		cmd->value = (cmd->value & ~cmd->preserve & ~mask) | (value & mask);
		cmd->preserve &= ~mask;
	} else {
		if (index->count >= index->bytes / sizeof(*cmd))
			return -1;
		cmd = &index->commands[index->count];
		*cmd = (struct index_cmd){ ~mask, value, INDEX_WRITE | (bank << 7) | reg };
		*position = INDEX_PRESENT | index->count++;
	}
	return 0;
}

int isp_index_cmdq_enable(u16 id, struct isp_channel *ch, u32 enable)
{
	struct index_mode *index;

	if (!ch)
		return -1;

	index = (&ch->index);
	index->enabled = (isp_skip_flags & 0x1000) || !index->positions ||
			 !index->commands ? 0 : enable;
	if (index->enabled)
		isp_index_cmdq_write_mask(ch, INDEX_TAG, 0xa500 | id, 0xffff);
	return 0;
}

void isp_index_cmdq_start_slave(struct cq_iface *cmdq, struct isp_channel *ch)
{
	struct index_mode *index = (&ch->index);
	struct slave_service *slave = index_service();
	u16 prev = isp_frame_index_toggle;
	u32 address;

	if (!index->enabled)
		return;

	isp_frame_index_toggle = ~prev;
	isp_index_cmdq_write_mask(ch, INDEX_TOGGLE, ~prev, 0xffff);
	isp_index_cmdq_write_mask(ch, INDEX_FENCE, ++isp_frame_index_fence, 0xffff);
	isp_index_cmdq_write_mask(ch, INDEX_PREV_TOGGLE, prev, 0xffff);
	if (!slave->interface || !index->count || !index->va || !index->pa)
		return;

	address = index->pa;
	if (index->allocator == INDEX_PROVIDER) {
		g_tIspMidHandler.memory.flush(index->va, index->bytes);
		address += 0x20000000;
	} else {
		mc_miu_flush();
	}
	MHAL_CMDQ_HostControlSlave(cmdq, index->va, address, index->count, slave->id);
}

void isp_index_cmdq_wait_slave(struct cq_iface *cmdq, struct isp_channel *ch)
{
	struct index_mode *index = (&ch->index);
	struct slave_service *slave = index_service();

	if (index->enabled && index->count && slave->interface)
		MHAL_CMDQ_HostAddWaitSlaveIdle(cmdq, slave->id);
}

void isp_index_cmdq_dump(u32 id)
{
	struct isp_channel *ch = frame_channel(&g_tIspMidHandler, id);
	struct index_mode *index;
	u32 i;

	if (!frame_channel_open(ch))
		return;
	index = (&ch->index);
	printk("isp: channel %u index list (%u commands)\n", id, index->count);
	for (i = 0; i < index->count; i++) {
		const struct index_cmd *cmd = &index->commands[i];

		printk("  %u %08x %04x %04x\n", i, cmd->op, cmd->value, cmd->preserve);
	}
}

int isp_index_cmdq_acquire(void)
{
	struct slave_service *slave = index_service();

	if (slave->interface)
		return 0;

	slave->id = MHAL_CMDQ_GetFreeId();
	if (slave->id < 0)
		return -1;

	slave->interface = MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode(slave->id, 0);
	if (slave->interface)
		return 0;

	MHAL_CMDQ_ReleaseId(slave->id);
	slave->id = -1;
	return -1;
}

void isp_index_cmdq_release(void)
{
	struct slave_service *slave = index_service();

	if (!slave->interface)
		return;

	MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode(slave->id);
	slave->interface = NULL;
	if (slave->id >= 0)
		MHAL_CMDQ_ReleaseId(slave->id);
	slave->id = -1;
}
