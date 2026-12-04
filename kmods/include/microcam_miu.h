/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * What the MIU's driver (microcam_miu, the stock kernel's MDrv_MIU_Info) says about the DRAM: the layout its callers
 * read.
 */
#ifndef MICROCAM_MIU_DRAM_H
#define MICROCAM_MIU_DRAM_H

#include <linux/types.h>

struct miu_dram_info {
	u32 size;		/* bytes */
	u32 dram_freq;		/* MHz */
	u32 miupll_freq;	/* MHz */
	u8 type;		/* 0 DDR3, 1 DDR4 */
	u8 data_rate;
	u8 bus_width;		/* bits */
	u8 ssc;			/* spread spectrum on */
};

int MDrv_MIU_Info(struct miu_dram_info *info);

#endif
