/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The register handle [R isp-1-hal.md §2.1, §9]: a CPU pointer per slot to a bank, or to a
 * block of registers inside one, in the RIU window. Bank B starts at 0x200 * (B - 0x1300)
 * past the ISP's first bank, register r at 4 * r.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include "hal.h"

#define RIU_ISP_BANKS	0x260000	/* bank 0x1300 in the RIU window */
#define LOG_HAL		0x1		/* isp_mid_log_mask bit */

/* Slot by slot: the bank and the first register of the block the slot points at. */
static const struct { u16 bank; u8 reg; } slots[ISP_HAL_BANKS] = {
	{ 0x1302 }, { 0x1303 }, { 0x1311 }, { 0x1312 }, { 0x1313 }, { 0x1316 },
	{ 0x1317 }, { 0x1318 }, { 0x1319 }, { 0x131a }, { 0x131b }, { 0x131c },
	{ 0x131d }, { 0x131e }, { 0x1320 }, { 0x1321 }, { 0x1322 }, { 0x1325 },
	{ 0x1326 }, { 0x1327 }, { 0x1328 }, { 0x1329 }, { 0x132a }, { 0x132b },
	{ 0x132c }, { 0x132d }, { 0x1330 }, { 0x1331 }, { 0x133d }, { 0x1342 },
	{ 0x1333 }, { 0x1334 }, { 0x1335 }, { 0x1338 }, { 0x1339 }, { 0x133a },
	{ 0x133e },
	/* the WDMA groups 0 and 1: four WDMAs and the group common at .78 each; the RDMAs */
	{ 0x1308 }, { 0x1308, 0x20 }, { 0x1308, 0x40 }, { 0x1308, 0x60 }, { 0x1308, 0x78 },
	{ 0x130a }, { 0x130a, 0x20 },
	{ 0x130b }, { 0x130b, 0x20 }, { 0x130b, 0x40 }, { 0x130b, 0x60 }, { 0x130b, 0x78 },
	/* the WDMA groups 2 and 3 */
	{ 0x1348 }, { 0x1348, 0x20 }, { 0x1348, 0x40 }, { 0x1348, 0x60 }, { 0x1348, 0x78 },
	{ 0x1349 }, { 0x1349, 0x20 }, { 0x1349, 0x40 }, { 0x1349, 0x60 }, { 0x1349, 0x78 },
	{ 0x130c }, { 0x130e }, { 0x130f }, { 0x134a }, { 0x134b }, { 0x130d }, { 0x1310 },
	{ 0x134c }, { 0x134c, 0x40 }, { 0x134d }, { 0x134d, 0x40 },
	{ 0x134e }, { 0x134e, 0x40 }, { 0x134f }, { 0x134f, 0x40 },
	/* the eight YUV-to-Bayer units */
	{ 0x1309 }, { 0x1309, 0x10 }, { 0x1309, 0x20 }, { 0x1309, 0x30 },
	{ 0x1309, 0x40 }, { 0x1309, 0x50 }, { 0x1309, 0x60 }, { 0x1309, 0x70 },
};

/* Without memory the context keeps no handle; the answer is 0 either way. */
int isp_hal_alloc(struct isp_drv *drv)
{
	struct isp_hal *hal = kvzalloc(sizeof(*hal), GFP_KERNEL);
	u8 *riu;
	u32 i;

	if (!hal)
		return 0;
	riu = isp_hal_riu_base();
	for (i = 0; i < ISP_HAL_BANKS; i++)
		hal->bank[i] = (u16 *)(riu + RIU_ISP_BANKS + 0x200 * (slots[i].bank - 0x1300) +
				       4 * slots[i].reg);
	if (isp_mid_log_mask() & LOG_HAL) {
		printk("isp: RIU at %p\n", riu);
		printk("isp: bank 1302 at %p\n", hal->bank[ISP_SLOT_1302]);
	}
	hal->writer = NULL;
	hal->stats_va = 0;
	drv->hal = hal;
	isp_hal_current = hal;
	return 0;
}
