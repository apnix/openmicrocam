// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sdmmc — shared definitions of the host (sd_host.c), the controller (sd_ip.c) and the
 * SoC around it (sd_soc.c). The hardware: docs/firmware/components/kernel-drivers.md §5.1.
 */
#ifndef MICROCAM_SD_H
#define MICROCAM_SD_H

#include <linux/types.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/io.h>
#include <linux/mmc/host.h>
#include "sd_linux.h"

#define SD_IPS		3	/* SD IPs on the SoC: 0, 1 SDIO, 2 FCIE */

/* The RIU as the kernel maps it: bank b, 16-bit register r. */
#define RIU(b, r)	((void __iomem *)(0xFD000000UL + ((b) << 9) + ((r) << 2)))

/* An IP's bank 0 registers. */
enum {
	MIE_EVENT = 0x00, MIE_INT_EN = 0x01, MMA_PRI = 0x02, DMA_ADDR_L = 0x03, DMA_ADDR_H = 0x04,
	DMA_LEN_L = 0x05, DMA_LEN_H = 0x06, FUNC_CTL = 0x07, JOB_BLK_CNT = 0x08, BLK_SIZE = 0x09,
	CMD_RSP_SIZE = 0x0a, SD_MODE = 0x0b, SD_CTL = 0x0c, SD_STS = 0x0d, BOOT_MOD = 0x0e,
	DDR_MOD = 0x0f, SDIO_MOD = 0x11, CIFC = 0x20, SDIO_DET_EN = 0x2f, BOOT_CTL = 0x37,
	FCIE_RST = 0x3f,
};

/* MIE events. */
#define EV_DMA_END	BIT(0)
#define EV_CMD_END	BIT(1)
#define EV_SDIO		BIT(3)
#define EV_BUSY_END	BIT(4)
#define EV_JOB		(EV_DMA_END | EV_CMD_END | EV_BUSY_END)

/* A command's status: the controller's error bits (SD_STS 5:0, write 1 to clear), or one of ours. */
#define ERR_RD_CRC	BIT(0)
#define ERR_WR_CRC	BIT(1)
#define ERR_WR_TIMEOUT	BIT(2)
#define ERR_NO_RSP	BIT(3)
#define ERR_RSP_CRC	BIT(4)
#define ERR_RD_TIMEOUT	BIT(5)
#define ERR_STS		0x3f
#define ERR_IP		BIT(6)	/* the controller kept an old event or error */
#define ERR_BUSY	BIT(7)	/* the card held D0 low */
#define ERR_WAIT	BIT(8)	/* no end event in time */
#define ERR_ABORTED	BIT(9)	/* the card left while we waited */
#define ERR_NO_CARD	BIT(10)	/* the sysfs status of a slot with no card */

/* The register set a bus timing needs; the controller takes it at every command. */
struct sd_timing {
	u16 ddr_mode;			/* bank 0 DDR_MOD */
	u16 skew;			/* PLL 0x03: the TX phase, bits 15:12 */
	u16 emmc_test, eco, emmc_en;	/* PLL 0x1a, 0x1c, 0x68 */
	u16 skew_sum;			/* PLL 0x69: bit 11 = the upper 9 TX phases */
	u16 dqs_page, dqs;		/* PLL 0x6b, 0x6c: the DDR read strobe phase */
	u16 ddr_io, afifo, tx_bypass;	/* PLL 0x6d, 0x70, 0x71 */
};

/* One SD IP and what the board says about it. */
struct sd_ip {
	unsigned int n;
	void __iomem *reg;		/* bank 0 */
	void __iomem *pll;		/* its PLL bank 0 */
	struct mutex lock;
	wait_queue_head_t wq;
	u16 events;			/* MIE events the interrupt saw since the last clear */
	bool stop_wait;			/* the card left: waits end at once */
	u16 sdio_irq;			/* EV_SDIO while the SDIO card interrupt is on */
	bool sdio;			/* an SDIO card on this IP: the clock stays on */
	bool sdio_irq_off;		/* DT slot-sdio-dis-intr */
	u16 width;			/* SD_MODE bus width: 0, 2, 4 = 1, 4, 8 bits */
	u16 nrc_us;			/* the wait before a command at this clock */
	struct sd_timing t;
	unsigned int timing;		/* SD_BUS_* of t */

	/* the command in work, for the logs */
	u8 opcode;
	u32 arg;

	/* the board */
	bool sd30;			/* 1.8 V signalling and tuning */
	bool clk_phase;
	u8 tx_phase, rx_phase;
	bool pwr_high;			/* the power GPIO is active high */
	int drv_clk, drv_cmd, drv_data;	/* -1 = leave */
	struct sd_pads pads;
	u16 pm_clk, pm_gp;		/* the clock kept over a suspend */
};

extern struct sd_ip sd_ips[SD_IPS];

/* The bus timings with a register set of their own: up to 50 MHz SDR, SDR50 and faster, DDR50. */
enum { SD_BUS_DEFAULT, SD_BUS_SDR, SD_BUS_DDR };

/* What a command needs from the controller. */
struct sd_job {
	u8 rsp_bytes;			/* 0, 5 or 16 */
	u16 rsp_ctl;			/* SD_CTL: RSP_EN, RSPR2_EN */
	bool busy;			/* R1b: wait for D0 after the response */
	bool r3;			/* R3: no CRC, the CRC error the controller sets is cleared */
	int dir;			/* 0 none, 1 read, 2 write; data goes by ADMA */
	bool stop_clk;			/* the bus clock off after the command */
	u16 sdio_mode;			/* SDIO_MOD bits 1:0 */
};

/* sd_ip.c */
void sd_ip_reset(struct sd_ip *ip);
void sd_bus_clock(struct sd_ip *ip, bool on);
void sd_set_timing(struct sd_ip *ip, unsigned int timing);
void sd_set_nrc(struct sd_ip *ip, u32 hz);
void sd_send_token(struct sd_ip *ip, u8 opcode, u32 arg);
void sd_adma_job(struct sd_ip *ip, u16 blksz, u32 table);
u16 sd_run(struct sd_ip *ip, const struct sd_job *j);
void sd_read_rsp(struct sd_ip *ip, u8 *rsp, unsigned int n);
void sd_sdio_irq(struct sd_ip *ip, bool on);
void sd_abort(struct sd_ip *ip, bool on);
irqreturn_t sd_mie_irq(int irq, void *ip);
void sd_set_phase(struct sd_ip *ip, bool ddr, unsigned int p);
int sd_pick_phase(u32 pass, unsigned int n);
void sd_sleep(unsigned int ms);

/* sd_soc.c */
void sd_soc_start(struct sd_ip *ip);
u32 sd_soc_rate(struct sd_ip *ip, u32 hz);
void sd_soc_clock(struct sd_ip *ip, u32 hz);
void sd_soc_suspend(struct sd_ip *ip);
void sd_soc_resume(struct sd_ip *ip);
int sd_soc_vdd(struct sd_ip *ip, bool v18, unsigned int ms);
void sd_soc_drive(struct sd_ip *ip, unsigned int pad_order);
bool sd_soc_clk_cmd_tied(struct sd_ip *ip, unsigned int pad_order);
void sd_soc_power(struct sd_ip *ip, bool on);
bool sd_soc_cdz_low(struct sd_ip *ip);

#endif
