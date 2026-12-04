/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MHAL_VIF_IF_H
#define MHAL_VIF_IF_H

#include <linux/types.h>
#include <mhal/isrcb.h>

/* The calls SNR and ISP make into VIF directly. */
u32 DrvVif_ChnID2DevID(u32 ch);
int DrvVif_Dev2ChnID(u32 dev, u8 *ch);
int DrvVif_Dev2GroupID(u32 dev, u8 *group);
int DrvVif_Group2DevID(u32 group, u8 *dev);
int DrvVif_SNRPad2GroupID(u32 pad, u8 *group, u8 *mode);
int DrvVif_GetDevIDBySNRPadID(u32 pad, u32 plane);
int DrvVif_GetDev2SNRPadID(u32 group, u32 dev, u8 *pad, u8 *plane);
int DrvVif_SetDev2SNRPadMap(u32 group, u32 dev, u32 pad, u32 plane);

int DrvVif_SetIOPad(u32 pad, u32 bus, u32 cfg);
int DrvVif_SensorReset(u32 pad, u32 level);
int DrvVif_SensorPdwn(u32 pad, u32 level);
int DrvVif_SetMclk(u32 pad, u32 on, u32 khz);
int DrvVif_QueryMCLK(u32 pad, u32 khz);

int DrvVif_IntGet(u32 ch, u32 *counts);
int DrvVif_GetStreamMask(u32 dev);
int DrvVif_InputMask(u32 ch, u32 on, u32 user);
int DrvVif_InputMaskFrameSync(u32 ch, u32 on, u32 user);
void DrvVif_TriggerMaskChange(u32 ch);

int DrvVif_GetVifChnByPipe(u32 pipe, u32 *ch);
u8 DrvVif_GetSensorInputFmt(u32 ch);
int DrvVif_GetWdmaInputFmt(u32 ring);
/* ARM32 r0:r1. -1 returns zero. Other values select by the low nibble. */
u64 DrvVif_GetSensorFrmCnt64(int ch);

#endif
