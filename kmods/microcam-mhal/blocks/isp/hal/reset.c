/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ISP's IP resets [R isp-1-hal.md §5.3]. Every reset bit of the top is active low and
 * pulsed with direct byte stores, past any writer. Debug fence 10 is 0 while a reset runs
 * and 0x5A5A after it.
 */
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <microcam_linux.h>
#include "hal.h"


#define FENCE_RESET	0x7a		/* 1302: debug fence 10 */
#define FENCE_RESET_DONE 0x5a5a
#define RESET_STICKY	BIT(15)		/* a request kept for one more run */
#define RESET_ALL	BIT(0)
#define RESET_EXT_WDMA	BIT(5)
#define RESET_WDMA	BIT(7)
#define RESET_PIPES(f)	(((f) >> 8) & 0xf)
#define ROUTES		8		/* 1303.10-17: a WDMA route each */
#define WDMA_BUSY	BIT(9)		/* 1302.48 */
#define FORCE_TRIES	1000000000
#define LOG_RESET	0x1		/* isp_mid_log_mask bit */

static volatile u8 *reg_byte(u16 *bank, u32 reg, u32 bit)
{
	return (volatile u8 *)&bank[2 * reg] + bit / 8;
}

static void bit_write(u16 *bank, u32 reg, u32 bit, bool set)
{
	volatile u8 *b = reg_byte(bank, reg, bit);
	u8 m = BIT(bit % 8);

	*b = set ? *b | m : *b & ~m;
}

static bool bit_read(u16 *bank, u32 reg, u32 bit)
{
	return *reg_byte(bank, reg, bit) & BIT(bit % 8);
}

static void reg_write(u16 *bank, u32 reg, u16 value)
{
	*reg_byte(bank, reg, 0) = value & 0xff;
	*reg_byte(bank, reg, 8) = value >> 8;
}

/* One active-low pulse over several bits of the top: all of them low, then all high. */
struct top_bit { u8 reg, bit; };

static void top_pulse(struct isp_hal *hal, const struct top_bit *bits, u32 count)
{
	u16 *top = hal->bank[ISP_SLOT_1302];
	u32 i;

	for (i = 0; i < count; i++)
		bit_write(top, bits[i].reg, bits[i].bit, false);
	for (i = 0; i < count; i++)
		bit_write(top, bits[i].reg, bits[i].bit, true);
}

static void bit_pulse(u16 *bank, u32 reg, u32 bit)
{
	bit_write(bank, reg, bit, false);
	bit_write(bank, reg, bit, true);
}

/* The resets that are a pulse alone, by request bit: 1302.08 the engines, 1302.09 the interfaces. */
static const struct {
	u16 flag;
	u8 count;
	struct top_bit bits[3];
} pulses[] = {
	{ BIT(1), 2, { { 0x08, 0 }, { 0x09, 1 } } },			/* channel 1 */
	{ BIT(2), 1, { { 0x08, 1 } } },					/* 3DNR */
	{ BIT(3), 1, { { 0x08, 2 } } },					/* rotation */
	{ BIT(4), 3, { { 0x08, 3 }, { 0x09, 3 }, { 0x09, 4 } } },	/* RDMA, WDMA groups */
};

/* The async FIFO of VIF group k: bit 8 + k; group 2 takes SW interface 2 with it. */
static const struct {
	u8 count;
	struct top_bit bits[2];
} fifos[4] = {
	{ 1, { { 0x09, 8 } } },
	{ 1, { { 0x09, 9 } } },
	{ 2, { { 0x09, 2 }, { 0x09, 10 } } },
	{ 1, { { 0x09, 11 } } },
};

/* The external YUV WDMA off (130C.20[15]) while 1302.0C[15] is held at 1. */
static void ext_wdma_off(struct isp_hal *hal)
{
	u16 *top = hal->bank[ISP_SLOT_1302];
	bool held = bit_read(top, 0x0c, 15);

	bit_write(top, 0x0c, 15, true);
	bit_write(hal->bank[ISP_SLOT_130C], 0x20, 15, false);
	bit_write(top, 0x0c, 15, held);
}

/* After the ISP reset the CMDQ interrupt lines of ids 1 and 4 are forced, the rest of group B masked. */
static void reset_all(struct isp_hal *hal)
{
	static const struct top_bit isp_and_swif0[] = { { 0x08, 0 }, { 0x09, 0 } };

	ext_wdma_off(hal);
	top_pulse(hal, isp_and_swif0, ARRAY_SIZE(isp_and_swif0));
	reg_write(hal->bank[ISP_SLOT_1303], 0x51, 0x0002);
	reg_write(hal->bank[ISP_SLOT_1302], 0x54, 0x7fff);
	reg_write(hal->bank[ISP_SLOT_1302], 0x55, 0x8000);
}

static void wait_wdma_idle(struct isp_hal *hal)
{
	while (hal->bank[ISP_SLOT_1302][2 * 0x48] & WDMA_BUSY)
		;
}

/*
 * The WDMA groups a recovery of these VIF pipes resets: for each route on the pipes, its
 * YUV-to-Bayer unit and its 1342.46 bit are pulsed; the route's own group is 0 or 1 by the
 * route, and a set 1342.46 bit adds group 2 or 3.
 */
static u32 wdma_groups(struct isp_hal *hal, u32 pipes)
{
	u16 *route = hal->bank[ISP_SLOT_1303];
	u16 *y2b = hal->bank[ISP_SLOT_1342];
	u32 k, groups = 0;

	for (k = 0; k < ROUTES; k++) {
		u8 r = *reg_byte(route, 0x10 + k, 0);
		u32 half = k / 4;

		if ((r & BIT(2)) || BIT(r & 3) != pipes)
			continue;
		if (*reg_byte(hal->bank[ISP_SLOT_1309_Y2B + k], 0, 0) & BIT(0))
			bit_pulse(y2b, 0x45, k);
		groups |= BIT(half);
		if (bit_read(y2b, 0x46, k)) {
			bit_pulse(y2b, 0x46, k);
			groups |= BIT(2 + half);
		}
	}
	if (mc_chip_revision() == 1 && (groups & BIT(0)))
		groups = 0xf;
	return groups;
}

static void wdma_recover(struct isp_hal *hal, u32 pipes)
{
	u16 *top = hal->bank[ISP_SLOT_1302];
	u32 g, groups;

	if (!pipes) {
		wait_wdma_idle(hal);
		bit_pulse(top, 0x09, 3);
		return;
	}
	groups = wdma_groups(hal, pipes);
	for (g = 0; g < 4; g++) {
		if (!(groups & BIT(g)))
			continue;
		if (g == 0)
			wait_wdma_idle(hal);
		bit_pulse(top, 0x09, 3 + g);
		reg_write(top, FENCE_RESET, FENCE_RESET_DONE);
		printk("isp: WDMA group %u reset\n", g);
	}
}

int isp_hal_reset_blocks(struct isp_hal *hal, u32 flags)
{
	u16 *top = hal->bank[ISP_SLOT_1302];
	u32 i;

	reg_write(top, FENCE_RESET, 0);
	if (flags & RESET_ALL)
		reset_all(hal);
	for (i = 0; i < ARRAY_SIZE(pulses); i++)
		if (flags & pulses[i].flag)
			top_pulse(hal, pulses[i].bits, pulses[i].count);
	if (flags & RESET_EXT_WDMA)
		ext_wdma_off(hal);
	if (flags & RESET_WDMA)
		wdma_recover(hal, RESET_PIPES(flags));
	for (i = 0; i < ARRAY_SIZE(fifos); i++) {
		if (!(RESET_PIPES(flags) & BIT(i)))
			continue;
		top_pulse(hal, fifos[i].bits, fifos[i].count);
		bit_write(top, 0x18, i, true);
	}
	reg_write(top, FENCE_RESET, FENCE_RESET_DONE);
	printk("isp: IP reset %#x\n", flags);
	return 0;
}

/* Run a request word; a sticky one stays, without its sticky bit, for one more run. */
int isp_hal_read_reset_request(struct isp_hal *hal, u32 *request)
{
	if (!hal)
		return -1;
	if (!*request)
		return 0;
	isp_hal_reset_blocks(hal, *request & ~RESET_STICKY);
	*request = (*request & RESET_STICKY) ? *request & ~RESET_STICKY : 0;
	isp_irq_state.reset_done = 1;
	return 0;
}

/* The ISR runs the request at its next ISP_IDLE; without one in time it runs here. */
int isp_drv_reset_blocks(void *isp, u32 flags)
{
	struct isp_hal *hal = isp ? ((struct isp_drv *)isp)->hal : NULL;
	u32 tries;

	if (!hal)
		return -1;
	if (isp_mid_log_mask() & LOG_RESET)
		printk("isp: reset %#x requested\n", flags);
	isp_irq_reset_flags = flags & 0x7fff;
	isp_hal_write_reset_status(0);
	for (tries = 1; !isp_hal_read_reset_status() && tries < FORCE_TRIES; tries++)
		;
	if (isp_mid_log_mask() & LOG_RESET)
		printk("isp: reset waited %u polls, status %u\n", tries, isp_hal_read_reset_status());
	if (tries == FORCE_TRIES)
		isp_hal_read_reset_request(hal, &isp_irq_reset_flags);
	return 0;
}
