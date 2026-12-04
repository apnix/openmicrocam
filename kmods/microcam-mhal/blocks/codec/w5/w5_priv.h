/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Part "w5", private: the host registers it drives and the helpers its files share. */
#ifndef CODEC_W5_PRIV_H
#define CODEC_W5_PRIV_H

#include "../include/w5.h"

/* host control block (mainline wave5-regdefine names) */
#define H_PO_CONF		0x000
#define H_VCPU_PC		0x004
#define H_FIO_CTRL		0x020	/* the FIO address and direction; bit 31: done */
#define H_FIO_DATA		0x024
#define H_VINT_REASON_USR	0x030
#define H_VINT_REASON_CLR	0x034
#define H_HOST_INT_REQ		0x038
#define H_VINT_CLEAR		0x03c
#define H_INT_STS		0x044
#define H_VINT_ENABLE		0x048
#define H_VINT_REASON		0x04c
#define H_RESET_REQ		0x050
#define H_RESET_STATUS		0x054
#define H_REMAP_CTRL		0x060
#define H_REMAP_VADDR		0x064
#define H_REMAP_PADDR		0x068
#define H_REMAP_CORE_START	0x06c
#define H_BUSY			0x070
#define H_CONFIG0		0x098
#define H_CONFIG1		0x09c
/* command window */
#define H_COMMAND		0x100
#define H_QUERY_OPTION		0x104
#define H_RET_SUCCESS		0x108
#define H_RET_FAIL_REASON	0x10c
#define H_INSTANCE_INFO		0x110
#define H_CMD_FIRST		0x100
#define H_CMD_END		0x200

/* firmware commands (§4.3) */
#define CMD_INIT_VPU		0x0001
#define CMD_WAKEUP_VPU		0x0002
#define CMD_SLEEP_VPU		0x0004
#define CMD_QUERY		0x4000
#define QUERY_GET_VPU_INFO	0

/* FIO addresses: the bus-quiet controls and their status words */
#define FIO_GDI_CTRL		0x88f0
#define FIO_GDI_STATUS		0x88f4
#define FIO_VCORE0_CTRL		0x8e10
#define FIO_VCORE0_STATUS	0x8e14
#define FIO_VCORE1_CTRL		0x9e10
#define FIO_VCORE1_STATUS	0x9e14
#define FIO_VCPU_CTRL		0xfe10
#define FIO_VCPU_STATUS		0xfe14
#define FIO_VCPU_REMAP_OFF	0xfe0c

/* window.c */
u32  w5_fio_rd(u32 addr);
void w5_fio_wr(u32 addr, u32 v);
int  w5_wait_zero(u32 off);		/* until the register reads 0, at most W5_WAIT_MS; W5_OK or W5_TIMEOUT */
int  w5_wait_fio(u32 addr, u32 want);	/* the same for an FIO word */
void w5_delay_ms(u32 ms);
u32  w5_ms(void);
void w5_lock(unsigned long *flags);
void w5_unlock(unsigned long flags);
int  w5_start(u32 cmd, u32 opt, u32 trigger, u32 *reason);	/* the issue without the instance word */

#define W5_WAIT_MS		10000

#endif
