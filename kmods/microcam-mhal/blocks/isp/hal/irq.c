/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ISP interrupt controller [R isp-1-hal.md §4.1–§4.2, §4.6]: seven groups, each four
 * registers at 1302.(0x28 + 4g): mask (1 = masked), force, clear (write 1) and status.
 * A group narrower than 16 bits shares its register: an 11- or 12-bit group is written
 * as a low byte and the low bits of the high byte, the 7-bit group keeps bit 7. These
 * writes are CPU stores even while a CMDQ writer is installed.
 */
#include <linux/module.h>
#include "hal.h"

enum { INT_MASK, INT_FORCE, INT_CLEAR, INT_STATUS };
#define INT_GROUPS 7

static const u8 int_width[INT_GROUPS] = { 16, 16, 11, 12, 16, 12, 7 };

/* The masks loaded at power on (isp-1-hal.md §4.2). */
static const u16 int_masks[INT_GROUPS] = {
	0x2a3f, 0xa2ff, 0xff06, 0xf074, 0xfb64, 0xfb6d, 0xff87,
};

/* "Mask all" as the hardware gets it: group 3 keeps bits 8–10 clear [R isp_hal_mask_all_irqs]. */
static const u16 int_all[INT_GROUPS] = {
	0xffff, 0xffff, 0x00ff, 0x0fff, 0xffff, 0x0fff, 0x007f,
};

static volatile u8 *int_reg(struct isp_hal *hal, u32 group, u32 which)
{
	return (volatile u8 *)hal->bank[0] + (0x28 + 4 * group + which) * 4;
}

static u32 int_get(struct isp_hal *hal, u32 group, u32 which)
{
	volatile u8 *r = int_reg(hal, group, which);
	u32 width = int_width[group];

	if (width == 16)
		return *(volatile u16 *)r;
	if (width < 8)
		return r[0] & 0x7f;
	return r[0] | (r[1] & ((1u << (width - 8)) - 1)) << 8;
}

static void int_put(struct isp_hal *hal, u32 group, u32 which, u32 value)
{
	volatile u8 *r = int_reg(hal, group, which);
	u32 width = int_width[group], high;

	if (width == 16) {
		*(volatile u16 *)r = value;
		return;
	}
	if (width < 8) {
		r[0] = (r[0] & 0x80) | (value & 0x7f);
		return;
	}
	high = (1u << (width - 8)) - 1;
	r[0] = value;
	r[1] = (r[1] & ~high) | ((value >> 8) & high);
}

/* bytes: "mask all" reaches the 16-bit groups as two byte stores [R isp_hal_mask_all_irqs]. */
static void int_load(struct isp_hal *hal, const u16 *mask, bool bytes)
{
	u32 g;

	for (g = 0; g < INT_GROUPS; g++) {
		if (bytes && int_width[g] == 16) {
			volatile u8 *r = int_reg(hal, g, INT_MASK);

			r[0] = mask[g];
			r[1] = mask[g] >> 8;
			continue;
		}
		int_put(hal, g, INT_MASK, mask[g]);
	}
	/* Acknowledge every source the power-on table leaves open. */
	for (g = 0; g < INT_GROUPS; g++)
		int_put(hal, g, INT_CLEAR, ~int_masks[g]);
}

void isp_hal_unmask_default_irqs(struct isp_hal *hal)
{
	int_load(hal, int_masks, false);
}

void isp_hal_mask_all_irqs(struct isp_hal *hal)
{
	int_load(hal, int_all, true);
}

void isp_drv_mask_all_irqs(struct isp_drv *drv)
{
	isp_hal_mask_all_irqs(drv->hal);
}

static u32 int_status(struct isp_hal *hal, u32 group)
{
	return int_get(hal, group, INT_STATUS) & ~int_get(hal, group, INT_MASK);
}

u32 isp_hal_irq_status1(struct isp_hal *hal) { return int_status(hal, 0); }
u32 isp_hal_irq_status2(struct isp_hal *hal) { return int_status(hal, 1); }
u32 isp_hal_irq_status3(struct isp_hal *hal) { return int_status(hal, 2); }
u32 isp_hal_irq_status4(struct isp_hal *hal) { return int_status(hal, 3); }
u32 isp_hal_irq_status5(struct isp_hal *hal) { return int_status(hal, 4); }
u32 isp_hal_irq_status6(struct isp_hal *hal) { return int_status(hal, 5); }
u32 isp_hal_irq_status7(struct isp_hal *hal) { return int_status(hal, 6); }

/*
 * Acknowledge: drop the bits from force, write them to clear. The interrupt decode calls
 * the next group's acknowledge without loading the handle again, so each returns it.
 */
static struct isp_hal *int_ack(struct isp_hal *hal, u32 group, u32 bits)
{
	int_put(hal, group, INT_FORCE, int_get(hal, group, INT_FORCE) & ~bits);
	int_put(hal, group, INT_CLEAR, int_get(hal, group, INT_CLEAR) | bits);
	return hal;
}

struct isp_hal *isp_hal_ack_irq1(struct isp_hal *hal, u32 bits) { return int_ack(hal, 0, bits & 0xffff); }
struct isp_hal *isp_hal_ack_irq2(struct isp_hal *hal, u32 bits) { return int_ack(hal, 1, bits & 0xffff); }
struct isp_hal *isp_hal_ack_irq3(struct isp_hal *hal, u32 bits) { return int_ack(hal, 2, bits & 0xffff); }
struct isp_hal *isp_hal_ack_irq4(struct isp_hal *hal, u32 bits) { return int_ack(hal, 3, bits & 0xffff); }
struct isp_hal *isp_hal_ack_irq5(struct isp_hal *hal, u32 bits) { return int_ack(hal, 4, bits & 0xffff); }
struct isp_hal *isp_hal_ack_irq6(struct isp_hal *hal, u32 bits) { return int_ack(hal, 5, bits & 0xffff); }
struct isp_hal *isp_hal_ack_irq7(struct isp_hal *hal, u32 bits) { return int_ack(hal, 6, bits & 0xff); }

/* group counts from 0; on opens the bits, off masks them. */
void isp_hal_set_irq_mask(struct isp_hal *hal, u32 group, u16 bits, u32 on)
{
	u32 mask;

	if (group >= INT_GROUPS)
		return;
	mask = int_get(hal, group, INT_MASK);
	int_put(hal, group, INT_MASK, on ? mask & ~bits : mask | bits);
}

void isp_hal_read_irq_bits(struct isp_hal *hal, u32 group, u32 bits, u32 *out)
{
	*out = group < INT_GROUPS ? bits & int_status(hal, group) : 0;
}

#define INT1_FIFO_FULL	0x00c0	/* P0, P1 */
#define INT1_IDLE	0x0400
#define INT1_VSYNC	0x1000
#define INT2_ROT_ERROR	0x0800
#define FENCE_CTX_SWITCH 11	/* the frame-mode context switch leaves 0x5a5a */

/* mi_isp's mode 1 is the only one: ISP_IDLE in group 1. */
void isp_hal_set_event_irq(struct isp_hal *hal, u32 mode, u32 on)
{
	if (hal && mode == 1)
		isp_hal_set_irq_mask(hal, 0, INT1_IDLE, on);
}

/* The code mi_isp gets [R §4.6]: 4 frame start, 1 idle, 2 error or context switch. */
int isp_hal_read_event_irq(struct isp_hal *hal, u32 mode, u32 *code)
{
	u32 idle = 0, s1, s2;

	if (!hal)
		return -1;
	*code = 0;
	if (mode != 1)
		return -1;
	isp_hal_read_irq_bits(hal, 0, INT1_IDLE, &idle);
	if (idle)
		*code = 4;
	if (!isp_dma_output_is_420())
		return 0;
	s1 = isp_hal_irq_status1(hal);
	s2 = isp_hal_irq_status2(hal);
	if (idle)
		*code = 1;
	if (s1 & INT1_VSYNC)
		*code = 4;
	if (((s1 & INT1_FIFO_FULL) || (s2 & INT2_ROT_ERROR)) &&
	    !isp_irq_state.fence6)	/* sampled at the previous interrupt */
		*code = 2;
	if (isp_hal_read_debug_fence(hal, FENCE_CTX_SWITCH) == 0x5a5a) {
		isp_hal_write_debug_fence(hal, FENCE_CTX_SWITCH, 0);
		*code = 2;
	}
	return 0;
}

int DrvIsp_EnableIrq(void *isp, u32 mode, u32 on)
{
	struct isp_drv *drv = isp;

	if (!drv)
		return -1;
	isp_hal_set_event_irq(drv->hal, mode, on);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_EnableIrq);

int DrvIsp_CheckIrq(void *isp, u32 mode, u32 *code)
{
	struct isp_drv *drv = isp;
	int ret;

	if (!drv)
		return -1;
	*code = 0;
	ret = isp_hal_read_event_irq(drv->hal, mode, code);
	isp_drv_handle_irq(drv);
	return ret;
}
EXPORT_SYMBOL(DrvIsp_CheckIrq);
