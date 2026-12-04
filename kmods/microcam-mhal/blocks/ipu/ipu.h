/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * IPU / DLA hardware abstraction block for SigmaStar SSC8836 / Mercury6.
 * Specification: docs/firmware/components/ipu-host.md §2.
 */
#ifndef MHAL_IPU_H
#define MHAL_IPU_H

#include <linux/types.h>

/* Physical register window for the IPU / DLA subsystem (8 MiB). */
#define MHAL_IPU_PHYS_BASE	0x18000000UL
#define MHAL_IPU_MAP_SIZE	0x00800000UL

/* Fixed firmware memory layout shared with ipu_firmware.bin and mi_ipu. */
#define MHAL_IPU_FW_CODE_BASE	0x20000000U
#define MHAL_IPU_FW_CODE_SIZE	0x0007D000U
#define MHAL_IPU_FW_DATA_START	0x2007D000U
#define MHAL_IPU_FW_DATA_SIZE	0x00070800U
#define MHAL_IPU_FW_DATA_END	0x200ED800U
#define MHAL_IPU_FW_HEAP_SIZE	0x00400000U

struct mhal_ipu_opp {
	u32 freq_mhz;
	u32 volt_mv;
};

/* 48-byte firmware launch descriptor passed from mi_ipu to MDRV_IPU_Init. */
struct mhal_ipu_init_cfg {
	u64 fw_miu_addr;
	u64 heap_start;
	u64 heap_end;
	u64 code_base;
	u64 data_base;
	u32 code_size;
	u32 data_size;
};

/* Exported driver interface (23 symbols, imported by mi_ipu.ko). */
void MDRV_IPU_MappingIO(void);
void *MDRV_IPU_Get_CCIF_Base(void);
void *MDRV_IPU_Get_CCIF_Ctrl(void);
void *MDRV_IPU_Get_CCIF_TxPkg(void);
void *MDRV_IPU_Get_CCIF_TxWord(void);
u32 MDRV_IPU_Get_FirmwareDataStart(void);
u32 MDRV_IPU_Get_FirmwareDataEnd(void);
u32 MDRV_IPU_Get_MappingOffset(void);
void MDRV_IPU_Get_Firmware_Info(u32 info_out[3]);
void MDRV_IPU_Get_Full_Fw_Info(struct mhal_ipu_init_cfg *cfg_out,
			       void __iomem **pc_reg_out,
			       void __iomem **branch_reg_out);
int MDRV_IPU_Init(struct mhal_ipu_init_cfg *cfg);
int MDRV_IPU_Shutdown_RISCV_IPU(void);
void MDRV_IPU_Set_OPP_TB(const struct mhal_ipu_opp *table, u32 count);
int MDRV_IPU_ClkInit(void);
void MDRV_IPU_ClkDeinit(void);
int MDRV_IPU_Get_Clk_Rate(void);
int MDRV_IPU_Scaling_Freq(u32 freq_mhz);
int MDRV_IPU_Show_Freq(char *buf);
char *MDRV_IPU_Get_Hal_Ver(char *buf, u32 len);
int MDRV_IPU_GET_DLAPowerSts(void);
void MDRV_IPU_DLA_PowerOn(void);
void MDRV_IPU_DLA_PowerOff(void);
int MDRV_IPU_clr_irq(void);

#endif /* MHAL_IPU_H */
