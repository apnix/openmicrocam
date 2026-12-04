/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Core definitions for microcam-mhal (mhal.ko) on SigmaStar SSC8836 / Mercury6.
 */
#ifndef MHAL_CORE_H
#define MHAL_CORE_H

#include <linux/types.h>
#include <linux/io.h>
#include <linux/string.h>

/* The Mercury6 4.9.227 kernel exports memset, not the ARM __memzero shortcut. */
#undef memset

/* RIU peripheral bus: bank B, 16-bit register R sits at base + B*0x200 + R*4; R from 0x80 on reaches the next bank. */
#define MHAL_RIU_PHYS_BASE	0x1F000000UL
#define MHAL_RIU_VIRT_BASE	0xFD000000UL
#define MHAL_RIU_MAP_SIZE	0x00800000UL

static inline u32 mhal_riu_offset(u16 bank, u8 reg16)
{
	return ((u32)bank << 9) + ((u32)reg16 << 2);
}

static inline void __iomem *mhal_riu_ptr(void __iomem *base, u16 bank, u8 reg16)
{
	return base + mhal_riu_offset(bank, reg16);
}

static inline void __iomem *mhal_riu_direct(u16 bank, u8 reg16)
{
	return (void __iomem *)(MHAL_RIU_VIRT_BASE + mhal_riu_offset(bank, reg16));
}

/* Platform kernel exports (Mercury6 4.9.227 BSP built-ins). */
struct class;
extern struct class *msys_get_sysfs_class(void);
extern int get_core_voltage(const char *name, int *voltage_mv);
extern int set_core_voltage(const char *name, int demander, int voltage_mv);

/* The flush of memory mhal shares with a device: mi_sys's, when it handed one (blocks/cmdq), else the kernel's. */
void mhal_mem_flush(void *va, u32 size);

/* The CPU sees the DRAM at MHAL_MIU_CPU, the MIU (and every DMA master behind it) at 0. */
#define MHAL_MIU_CPU		0x20000000U
static inline u32 mhal_phys_to_miu(u32 pa)
{
	return pa >= MHAL_MIU_CPU ? pa - MHAL_MIU_CPU : pa;
}

/* The blocks' own DMA buffers, from msys's DMEM (core/dmem.c): uncached, found again by CPU or MIU address. */
int mhal_dmem_alloc(const char *name, u32 size, void **va, u32 *pa, u32 *miu);
int mhal_dmem_free(void *va);
void *mhal_dmem_va(u32 miu);

/* Each part's start and stop, called by the module's load and unload (core/module.c); each block defines its own. */
int mstar_csi_init(void);
void mstar_csi_exit(void);
int DrvVif_Init(void);
int DrvVif_Deinit(void);
int mstar_sensorif_init_driver(void);
void mstar_sensorif_exit_driver(void);
int _DrvSclVpeModuleInit(void);
void _DrvSclVpeModuleDeInit(void);
int isp_hal_driver_start(void);
void isp_hal_driver_stop(void);
int IspScl_Driver_Init(void);
void IspScl_Driver_Exit(void);
int isp_mid_driver_start(void);
void isp_mid_driver_stop(void);
int mload_init(void);
void mload_cleanup(void);
int DrvJPDModuleInit(void);
void DrvJPDModuleExit(void);
int _DrvHdmitxModuleInit(void);
void _DrvHdmitxModuleDeInit(void);
int pnl_module_init(void);
void pnl_module_exit(void);
void mipitx_module_exit(void);
int _DrvDispModuleInit(void);
void _DrvDispModuleDeInit(void);
int drv_venc_init(void);
void drv_venc_exit(void);
int DRV_LDC_Init_KernelModule(void);
int DRV_LDC_DeInit_KernelModule(void);
int _DrvGeModuleInit(void);
void DrvGeModuleExit(void);
void _DrvMipiTxCsiModuleInit(void);
void RgnSysfsInit(void);
void RgnSysfsDeInit(void);
void DRV_DIVP_PROC_Init(void);
void DRV_DIVP_PROC_DeInit(void);

#endif /* MHAL_CORE_H */
