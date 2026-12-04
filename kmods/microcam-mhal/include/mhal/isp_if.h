/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_IF_H
#define MICROCAM_MHAL_ISP_IF_H

#include <linux/types.h>

struct cq_reg_masked;
struct isp_mem_ops;
struct isp_mload;
struct ispscl;

/* [R] isp-2-ispmid-mload-ispscl.md §§7.2, 12.2 and MloadRegW.
 * The address is bank * 0x100 + register * 2. The CPU offset is twice it.
 * For write_mask, value is already in the position selected by mask.
 * In RAM batch mode poll and delay are NULL. The CMDQ service uses cq_iface.
 */
struct isp_mload_writer {
	int (*write)(void *target, u32 addr, u16 value);
	int (*write_mask)(void *target, u32 addr, u16 value, u16 mask);
	int (*write_multi)(void *target, const struct cq_reg_masked *writes, u16 count);
	int (*poll)(void *target, u32 addr, u16 value, u16 mask, u32 timeout);
	int (*delay)(void *target, u32 ns);
};

struct ispscl_yuv2b_cfg {
	u32 input_w, input_h, crop_x, crop_y, crop_w, crop_h, output_w, output_h;
	u32 bayer;
	u8 swap_yc, swap_uv, reserved[2];
};

int DrvIspScl_Yuv2B_Settle(struct ispscl *scl, u32 unit, const struct ispscl_yuv2b_cfg *cfg, int enable);
int DrvIspScl_Yuv2B_Config(struct ispscl *scl, u32 unit, const struct ispscl_yuv2b_cfg *cfg);
int DrvIspScl_Yuv2B_Enable(struct ispscl *scl, u32 unit, u32 enable);
int DrvIspScl_Yuv2B_H_DN(struct ispscl *scl, u32 pipe, int halve, u32 swap_yc);
int DrvIspScl_Yuv2B_H_DN_Status(struct ispscl *scl, u32 pipe);
int DrvIspScl_Yuv2B_SetRunningMode(struct ispscl *scl, u32 pipe, u32 frame_mode);
int DrvIspScl_YuvPipe_Settle(struct ispscl *scl, u32 width, u32 height, int enable);
void DrvIspScl_Isr(struct ispscl *scl);
void IspScl_RegisterIsr(unsigned int irq);

struct isp_mload *IspMLoadInit(u32 owner);
void IspMLoadDeInit(struct isp_mload *mload);
void IspMLoadReleaseModule(void);
int IspMLoadNextFrame(struct isp_mload *mload);
int IspMLoadFreeFrame(struct isp_mload *mload, u32 slot);
int IspMLoadSetMemAllocator(const struct isp_mem_ops *ops);
const struct isp_mload_writer *IspMLoadChangeCmdqIF(struct isp_mload *mload,
						   const struct isp_mload_writer *writer);
int IspMLoadTableSet(struct isp_mload *mload, u32 sram_id, const void *data);
void *IspMLoadTableGet(struct isp_mload *mload, u32 sram_id);
int IspMLoadApply(struct isp_mload *mload);
int SclMLoadApply(struct isp_mload *mload);
u32 IspMLoadGetWdrSize(void);
u32 IspMLoadGetMaxShdId(void);
u32 IspMLoadGetSize(u32 sram_id);
int IspMLoadConvertIDs(u32 shadow_id);
void *IspMLoadConvertBuffAddr(u32 sram_id, void *base);
int IspMloadCombieSet(struct isp_mload *mload, void *shadow,
		     const struct isp_mload_writer *writer, u32 flags);
void MloadRegW(const struct isp_mload_writer *writer, u32 bank, u32 reg, u16 value, u16 mask);
void MloadWarperInit(void);

#endif
