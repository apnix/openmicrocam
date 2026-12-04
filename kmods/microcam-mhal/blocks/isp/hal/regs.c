/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * ISP register writes [R isp-1-hal.md §2.2]. With a writer installed, a write goes to it
 * as a RIU address (bank byte offset / 2 + register). Without one it is a CPU store.
 * Reads always use the bank.
 */
#include <linux/bitops.h>
#include <linux/module.h>
#include "hal.h"

static u32 riu_address(const u16 *bank, u32 reg)
{
	return (isp_hal_riu_offset(bank) >> 1) + reg;
}

/* The position of the lowest bit of a 16-bit mask; 16 for an empty one. */
u32 isp_hal_field_shift(u32 mask)
{
	mask &= 0xffff;
	return mask ? __ffs(mask) : 16;
}

void isp_hal_write(struct isp_hal *hal, u16 *bank, u32 reg, u16 value)
{
	const struct isp_mload_writer *out = hal->writer;

	if (out) {
		out->write((void *)out, riu_address(bank, reg), value);
		return;
	}
	bank[reg] = value;
}

/* field is the value of the field; it moves into the bits mask selects. */
void isp_hal_write_mask(u16 *bank, u32 reg, u32 field, u32 mask)
{
	struct isp_hal *hal = isp_hal_current;
	u32 value = field << isp_hal_field_shift(mask);

	if (hal && hal->writer) {
		hal->writer->write_mask((void *)hal->writer, riu_address(bank, reg),
					value & 0xffff, mask);
		return;
	}
	bank[reg] = (bank[reg] & ~mask) | (value & mask);
}

/* Copy fields {reg, mask} from a bank image into the bank. */
void isp_hal_write_indexed_fields(u16 *bank, const u16 *image, const u16 (*fields)[2], u32 count)
{
	u32 i;

	if (!bank || !image)
		return;
	for (i = 0; i < count; i++) {
		u32 reg = fields[i][0], mask = fields[i][1];

		isp_hal_write_mask(bank, reg, (image[reg] >> isp_hal_field_shift(mask)) & 0xffff, mask);
	}
}

/* Write fields {reg, mask, value}. */
void isp_hal_write_field_table(u16 *bank, const u16 (*fields)[3], u32 count)
{
	u32 i;

	if (!bank)
		return;
	for (i = 0; i < count; i++)
		isp_hal_write_mask(bank, fields[i][0], fields[i][2], fields[i][1]);
}

/* address is bank * 0x100 + register, the form of the debug consoles. */
static u16 *riu_cpu(u32 address)
{
	return (u16 *)((u8 *)isp_hal_riu_base() + ((address << 1) & 0x1fffffe));
}

int isp_hal_write_riu(u32 address, u16 value)
{
	*riu_cpu(address) = value;
	return 0;
}

u16 isp_hal_read_riu(u32 address)
{
	return *riu_cpu(address);
}

const struct isp_mload_writer *isp_hal_swap_writer(struct isp_hal *hal,
						   const struct isp_mload_writer *writer)
{
	const struct isp_mload_writer *old = hal->writer;

	hal->writer = writer;
	return old;
}

void DrvIsp_ChangeCmdqIF(void *isp, const struct isp_mload_writer *writer)
{
	struct isp_drv *drv = isp;

	isp_hal_swap_writer(drv->hal, writer);
}
EXPORT_SYMBOL(DrvIsp_ChangeCmdqIF);
