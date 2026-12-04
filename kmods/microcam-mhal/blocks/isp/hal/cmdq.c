/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The debug fences and the CMDQ interrupt lines of the ISP [R isp-1-hal.md §6].
 * Writes go through the writer, so a CMDQ target receives them in its queue.
 */
#include <linux/module.h>
#include "hal.h"

/* Debug fence n is 1302.(0x70 + n); fence 10 has no register. */
#define FENCE_REG(n)	(0xe0 + 2 * (n))
#define FENCES		12

u16 isp_hal_read_debug_fence(struct isp_hal *hal, u32 id)
{
	if (id >= FENCES || id == 10)
		return 0;
	return hal->bank[ISP_SLOT_1302][FENCE_REG(id)];
}

void isp_hal_write_debug_fence(struct isp_hal *hal, u32 id, u16 value)
{
	if (id < FENCES && id != 10)
		isp_hal_write_mask(hal->bank[ISP_SLOT_1302], FENCE_REG(id), value, 0xffff);
}

int DrvIsp_SetDebugFenceID(void *isp, u32 id, u16 value)
{
	isp_hal_write_debug_fence(((struct isp_drv *)isp)->hal, id, value);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_SetDebugFenceID);

u16 DrvIsp_GetDebugFenceID(void *isp, u32 id)
{
	return isp_hal_read_debug_fence(((struct isp_drv *)isp)->hal, id);
}
EXPORT_SYMBOL(DrvIsp_GetDebugFenceID);

/*
 * Each CMDQ interrupt id bit is one bit of a register group: mask at +0, force at +2,
 * clear at +4, status at +6 (halfword offsets). Bits 4 and 5 have no group, only a
 * status to poll.
 */
enum { GRP_A, GRP_B, GRP_C, GRP_NONE };
static const struct {
	u8 group;
	u16 bit;
} cmdq_line[10] = {
	{ GRP_C, 0x0002 }, { GRP_C, 0x0080 }, { GRP_B, 0x8000 }, { GRP_B, 0x2000 },
	{ GRP_NONE, 0 }, { GRP_NONE, 0 }, { GRP_C, 0x8000 }, { GRP_A, 0x0020 },
	{ GRP_A, 0x8000 }, { GRP_A, 0x4000 },
};

static u16 *group_bank(struct isp_hal *hal, u32 group)
{
	return hal->bank[group == GRP_C ? ISP_SLOT_1303 : ISP_SLOT_1302];
}

static const u8 group_reg[3] = { 0xa0, 0xa8, 0xa0 };

/* The bits of id in each group. */
static void cmdq_bits(u32 id, u16 bits[3])
{
	u32 i;

	bits[GRP_A] = bits[GRP_B] = bits[GRP_C] = 0;
	for (i = 0; i < ARRAY_SIZE(cmdq_line); i++)
		if ((id & BIT(i)) && cmdq_line[i].group != GRP_NONE)
			bits[cmdq_line[i].group] |= cmdq_line[i].bit;
}

void isp_hal_ack_cmdq_irq(struct isp_hal *hal, u32 id)
{
	u16 bits[3];
	u32 g;

	cmdq_bits(id, bits);
	for (g = GRP_A; g <= GRP_C; g++)
		if (bits[g])
			isp_hal_write_mask(group_bank(hal, g), group_reg[g] + 4, bits[g], 0xffff);
}

/* mask = 1 masks every line of the three groups; 0 leaves only id's lines open. */
void isp_hal_mask_cmdq_irq(struct isp_hal *hal, u32 id, u32 mask)
{
	u16 bits[3];
	u32 g;

	cmdq_bits(id, bits);
	for (g = GRP_A; g <= GRP_C; g++)
		isp_hal_write_mask(group_bank(hal, g), group_reg[g], mask ? 0xffff : (u16)~bits[g], 0xffff);
	isp_hal_write_mask(hal->bank[ISP_SLOT_1303], 0xa8, 0xffff, 0xffff);
}

void isp_hal_force_cmdq_irq(struct isp_hal *hal, u32 id, u32 force)
{
	static const u16 touched[3] = { 0x380, 0x00c, 0x043 };
	u16 bits[3];
	u32 g;

	cmdq_bits(id, bits);
	for (g = GRP_A; g <= GRP_C; g++)
		if (id & touched[g])
			isp_hal_write_mask(group_bank(hal, g), group_reg[g] + 2, force ? bits[g] : 0, 0xffff);
	isp_hal_write_mask(hal->bank[ISP_SLOT_1303], 0xaa, 0, 0xffff);
}

/*
 * Queue a wait for the lowest line of id on the writer. Lines 4 and 5 wait on 1303.60[1]
 * and on 130D.0A[1] going low; an id without a line waits on nothing (mask 0).
 */
int isp_hal_wait_cmdq_irq(struct isp_hal *hal, u32 id, u32 time)
{
	const struct isp_mload_writer *out = hal->writer;
	u32 line = id ? __ffs(id) : 32, reg = 0;
	u16 *bank = hal->bank[ISP_SLOT_1302];
	u16 bit = 0, value;

	if (line < ARRAY_SIZE(cmdq_line) && cmdq_line[line].group != GRP_NONE) {
		bank = group_bank(hal, cmdq_line[line].group);
		reg = group_reg[cmdq_line[line].group] + 6;
		bit = cmdq_line[line].bit;
	} else if (line == 4) {
		bank = hal->bank[ISP_SLOT_1303];
		reg = 0xc0;
		bit = 2;
	} else if (line == 5) {
		bank = hal->bank[ISP_SLOT_130D];
		reg = 0x14;
		bit = 2;
	}
	value = line == 5 ? 0 : bit;
	if (!out)
		return 0;
	return out->poll((void *)out, (isp_hal_riu_offset(bank) >> 1) + reg, value, bit, time);
}

int DrvIsp_PollCmdqIrq(void *isp, u32 id, u32 timeout_ns)
{
	return isp_hal_wait_cmdq_irq(((struct isp_drv *)isp)->hal, id, timeout_ns);
}
EXPORT_SYMBOL(DrvIsp_PollCmdqIrq);

void DrvIsp_ClrCmdqIrq(void *isp, u32 id)
{
	isp_hal_ack_cmdq_irq(((struct isp_drv *)isp)->hal, id);
}
EXPORT_SYMBOL(DrvIsp_ClrCmdqIrq);

void DrvIsp_MaskCmdqIrq(void *isp, u32 id, u32 mask)
{
	isp_hal_mask_cmdq_irq(((struct isp_drv *)isp)->hal, id, mask);
}
EXPORT_SYMBOL(DrvIsp_MaskCmdqIrq);

void DrvIsp_ForceCmdqIrq(void *isp, u32 id, u32 force)
{
	isp_hal_force_cmdq_irq(((struct isp_drv *)isp)->hal, id, force);
}
EXPORT_SYMBOL(DrvIsp_ForceCmdqIrq);


/* The trigger bus of id's lowest line: 0x19 for groups A and B, else 0x1e. */
u32 isp_hal_cmdq_trigger_bus(struct isp_hal *hal, u32 id)
{
	u32 line = id ? __ffs(id) : 32;

	if (line < ARRAY_SIZE(cmdq_line) &&
	    (cmdq_line[line].group == GRP_A || cmdq_line[line].group == GRP_B))
		return 0x19;
	return 0x1e;
}

u32 DrvIsp_GetIspCmdqTrigBusId(void *isp, u32 id)
{
	return isp_hal_cmdq_trigger_bus(((struct isp_drv *)isp)->hal, id);
}
EXPORT_SYMBOL(DrvIsp_GetIspCmdqTrigBusId);

/* Bytes of CMDQ buffer one frame may fill. */
u32 isp_hal_frame_cmdq_bytes(void)
{
	return 0x8000;
}

u32 DrvIsp_GetCmdqBuffSizePerFrame(void)
{
	return isp_hal_frame_cmdq_bytes();
}
EXPORT_SYMBOL(DrvIsp_GetCmdqBuffSizePerFrame);

/* The VPE fence the CMDQ engine keeps at 1120.78 [R isp-1-hal.md §6]. */
u16 isp_hal_vpe_fence(void)
{
	return isp_hal_read_riu(0x1120f0);
}

u16 DrvIsp_GetVpeCmdqFenceId(void)
{
	return isp_hal_vpe_fence();
}
EXPORT_SYMBOL(DrvIsp_GetVpeCmdqFenceId);
