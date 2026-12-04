/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/spinlock.h>

#include "capture.h"

/* The pad map is shared by the MHal and SNR interfaces. */
static DEFINE_SPINLOCK(pad_lock);

int DrvVif_SetUseDefaultPadMap(u8 on)
{
	WRITE_ONCE(vif.default_pad_map, on);
	return 0;
}
EXPORT_SYMBOL(DrvVif_SetUseDefaultPadMap);

u8 DrvVif_IsUseDefaultPadMap(void)
{
	return READ_ONCE(vif.default_pad_map);
}
EXPORT_SYMBOL(DrvVif_IsUseDefaultPadMap);

int DrvVif_SetDev2SNRPadMap(u32 group, u32 dev, u32 pad, u32 plane)
{
	unsigned long flags;

	if (group >= VIF_GROUPS)
		return 0;
	spin_lock_irqsave(&pad_lock, flags);
	vif.group[group].pad = pad;
	vif.group[group].plane[channel_slot(dev)] = plane;
	spin_unlock_irqrestore(&pad_lock, flags);
	return 0;
}
EXPORT_SYMBOL(DrvVif_SetDev2SNRPadMap);

int DrvVif_GetDev2SNRPadID(u32 group, u32 dev, u8 *pad, u8 *plane)
{
	unsigned long flags;

	if (!pad || !plane)
		return -1;
	if (group >= VIF_GROUPS) {
		*pad = 0;
		*plane = 0;
		return 0;
	}

	spin_lock_irqsave(&pad_lock, flags);
	*pad = vif.group[group].pad;
	*plane = *pad == VIF_UNROUTED ? VIF_UNROUTED :
		 vif.group[group].plane[channel_slot(dev)];
	spin_unlock_irqrestore(&pad_lock, flags);
	return *pad == VIF_UNROUTED ? -2 : 0;
}
EXPORT_SYMBOL(DrvVif_GetDev2SNRPadID);

int MHal_VIF_SetVIFDev2SensorPadMux(u32 group, const struct vif_pad_mux *map)
{
	unsigned long flags;
	u32 i;

	if (!map)
		return -1;

	spin_lock_irqsave(&pad_lock, flags);
	WRITE_ONCE(vif.default_pad_map, 0);
	if (group < VIF_GROUPS) {
		vif.group[group].pad = map->pad;
		for (i = 0; i < ARRAY_SIZE(vif.group[group].plane); i++)
			vif.group[group].plane[i] = map->plane[i];
	}
	spin_unlock_irqrestore(&pad_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_SetVIFDev2SensorPadMux);

int MHal_VIF_GetVIFDev2SensorPadMux(u32 group, struct vif_pad_mux *map)
{
	unsigned long flags;
	u32 i;

	if (!map)
		return -1;
	spin_lock_irqsave(&pad_lock, flags);
	map->pad = group < VIF_GROUPS ? vif.group[group].pad : 0;
	memset(map->reserved, 0, sizeof(map->reserved));
	for (i = 0; i < ARRAY_SIZE(map->plane); i++) {
		if (group < VIF_GROUPS)
			map->plane[i] = map->pad == VIF_UNROUTED ?
					VIF_UNROUTED : vif.group[group].plane[i];
		else
			map->plane[i] = 0;
	}
	spin_unlock_irqrestore(&pad_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_GetVIFDev2SensorPadMux);

u32 DrvVif_ChnID2DevID(u32 ch)
{
	return ch < VIF_CHNS ? ch : 0;
}
EXPORT_SYMBOL(DrvVif_ChnID2DevID);

u32 DrvVif_ChnID2PhyChn(u32 ch)
{
	return ch <= VIF_CHNS ? ch : 0;
}
EXPORT_SYMBOL(DrvVif_ChnID2PhyChn);

int DrvVif_GetDevIDBySNRPadID(u32 pad, u32 plane)
{
	static const u8 base_device[] = { 0, 8, 4, 12 };

	return pad < ARRAY_SIZE(base_device) ? base_device[pad] : VIF_UNROUTED;
}
EXPORT_SYMBOL(DrvVif_GetDevIDBySNRPadID);

int DrvVif_SNRPad2GroupID(u32 pad, u8 *group, u8 *mode)
{
	unsigned long flags;
	u32 g;
	int ret = -1;

	if (!group)
		return -1;
	*group = VIF_UNROUTED;
	if (mode)
		*mode = VIF_UNROUTED;
	spin_lock_irqsave(&pad_lock, flags);
	for (g = 0; g < VIF_GROUPS; g++) {
		if (vif.group[g].pad == pad) {
			*group = g;
			if (mode)
				*mode = vif.group[g].plane[0];
			ret = 0;
			break;
		}
	}
	spin_unlock_irqrestore(&pad_lock, flags);
	return ret;
}
EXPORT_SYMBOL(DrvVif_SNRPad2GroupID);

int DrvVif_Dev2GroupID(u32 dev, u8 *group)
{
	if (dev >= VIF_CHNS || !group)
		return -1;
	*group = dev / 4;
	return 0;
}
EXPORT_SYMBOL(DrvVif_Dev2GroupID);

int HalVif_DevID2GroupID(u32 dev, u32 *group)
{
	if (dev >= VIF_CHNS || !group)
		return -1;
	*group = dev / 4;
	return 0;
}
EXPORT_SYMBOL(HalVif_DevID2GroupID);

int DrvVif_Group2DevID(u32 group, u8 *dev)
{
	if (group >= VIF_GROUPS || !dev)
		return -1;
	*dev = 4 * group;
	return 0;
}
EXPORT_SYMBOL(DrvVif_Group2DevID);

int DrvVif_Dev2ChnID(u32 dev, u8 *ch)
{
	if (dev >= VIF_CHNS || !ch)
		return -1;
	*ch = dev;
	return 0;
}
EXPORT_SYMBOL(DrvVif_Dev2ChnID);

u32 DrvVif_GetHdrMode(u32 group)
{
	return group < VIF_GROUPS ? READ_ONCE(vif.group[group].hdr) : 0;
}
EXPORT_SYMBOL(DrvVif_GetHdrMode);

u32 DrvVif_GetPhyChnStatus(u32 ch)
{
	if (ch == VIF_UNROUTED)
		return 0;
	return ch < VIF_CHNS ? READ_ONCE(vif.channel[ch].active) : VIF_UNROUTED;
}
EXPORT_SYMBOL(DrvVif_GetPhyChnStatus);
