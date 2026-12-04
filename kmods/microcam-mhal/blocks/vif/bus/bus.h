/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_VIF_BUS_H
#define MICROCAM_VIF_BUS_H

#include "../vif.h"

enum {
	CHANNELS_PER_GROUP = VIF_CHNS / VIF_GROUPS,
	FIRST_CHANNEL_BANK = 0x1304,
	PAD_TOP = 0x103c,
};

static inline u32 channel_group(u32 ch)
{
	return ch / CHANNELS_PER_GROUP;
}

static inline u32 channel_reg_bank(u32 ch)
{
	return FIRST_CHANNEL_BANK + channel_group(ch);
}

void vif_bus_read_pads(struct device_node *node);

#endif
