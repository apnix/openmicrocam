// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sdmmc — one SD IP: its reset, the bus timing it takes at every command, a command
 * with its ADMA data from start to end, the interrupt, and the tuning phase.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include "sd.h"

unsigned int gu32_sd_irq_count;
unsigned int gu32_sdio_int_count;
module_param(gu32_sd_irq_count, uint, 0444);
module_param(gu32_sdio_int_count, uint, 0444);

static void __iomem *reg(struct sd_ip *ip, unsigned int r)
{
	return ip->reg + (r << 2);
}

static void __iomem *pll(struct sd_ip *ip, unsigned int r)
{
	return ip->pll + (r << 2);
}

static u16 rd(struct sd_ip *ip, unsigned int r)
{
	return readw(reg(ip, r));
}

static void wr(struct sd_ip *ip, unsigned int r, u16 v)
{
	writew(v, reg(ip, r));
}

static void set_bits(struct sd_ip *ip, unsigned int r, u16 bits, bool on)
{
	wr(ip, r, on ? rd(ip, r) | bits : rd(ip, r) & ~bits);
}

/* Short waits spin, long ones sleep. */
void sd_sleep(unsigned int ms)
{
	if (ms >= 10)
		msleep(ms);
	else
		mdelay(ms);
}

/* FCIE_RST bit 0 is the reset, active low; bits 3:1 show it taken. */
static void reset_wait(struct sd_ip *ip, u16 want, const char *what)
{
	int n;

	for (n = 0; n <= 100000; n++) {
		if ((rd(ip, FCIE_RST) & 0x0e) == want)
			return;
		udelay(1);
	}
	pr_err("microcam_sdmmc: IP%u reset %s: no answer\n", ip->n, what);
}

void sd_ip_reset(struct sd_ip *ip)
{
	set_bits(ip, SD_CTL, BIT(6), false);
	set_bits(ip, FCIE_RST, BIT(0), false);
	reset_wait(ip, 0x0e, "on");
	set_bits(ip, FCIE_RST, BIT(0), true);
	reset_wait(ip, 0, "off");
	/* and the PLL bank's own reset */
	writew(readw(pll(ip, 0x6f)) & ~3, pll(ip, 0x6f));
	sd_sleep(1);
	writew(readw(pll(ip, 0x6f)) | 3, pll(ip, 0x6f));
}

void sd_bus_clock(struct sd_ip *ip, bool on)
{
	wr(ip, FUNC_CTL, BIT(2));		/* the SD function */
	set_bits(ip, SD_MODE, BIT(0), on);
}

/* The register set of an SD_BUS_* timing, with its phases at their start. */
void sd_set_timing(struct sd_ip *ip, unsigned int bus)
{
	static const struct sd_timing sets[] = {
		[SD_BUS_DEFAULT] = {
			.ddr_mode = 0x6400, .emmc_test = 0x0400, .skew_sum = 0x40, .tx_bypass = 0x3f,
		},
		[SD_BUS_SDR] = {
			.ddr_mode = 0x1000, .emmc_test = 0x19, .eco = 0x100, .emmc_en = 1,
			.skew_sum = 0x40, .dqs_page = 0x413, .afifo = 0xd00,
		},
		[SD_BUS_DDR] = {
			.ddr_mode = 0x180, .eco = 0x200, .emmc_en = 1, .skew_sum = 0x40,
			.dqs_page = 0x213, .ddr_io = 1, .tx_bypass = 0x3f,
		},
	};

	ip->t = sets[bus];
	ip->timing = bus;
}

/* The wait before a command: about 8 clocks. Below 100 kHz other than 0 the last value stays. */
void sd_set_nrc(struct sd_ip *ip, u32 hz)
{
	static const struct { u32 hz; u16 us; } steps[] = {
		{ 8000000, 1 }, { 4000000, 2 }, { 2000000, 4 }, { 1000000, 8 },
		{ 400000, 20 }, { 300000, 27 }, { 100000, 81 },
	};
	int i;

	if (!hz) {
		ip->nrc_us = 100;
		return;
	}
	for (i = 0; i < ARRAY_SIZE(steps); i++)
		if (hz >= steps[i].hz) {
			ip->nrc_us = steps[i].us;
			return;
		}
}

/* The command token in CIFC: start bit and index, then the argument from its top byte. */
void sd_send_token(struct sd_ip *ip, u8 opcode, u32 arg)
{
	ip->opcode = opcode;
	ip->arg = arg;
	wr(ip, CIFC, (0x40 | opcode) | (arg >> 24) << 8);
	wr(ip, CIFC + 1, ((arg >> 16) & 0xff) | (arg & 0xff00));
	wr(ip, CIFC + 2, arg & 0xff);
}

/* An ADMA job: the controller reads one 16-byte table entry at a time from table. */
void sd_adma_job(struct sd_ip *ip, u16 blksz, u32 table)
{
	wr(ip, DMA_ADDR_L, table & 0xffff);
	wr(ip, DMA_ADDR_H, table >> 16);
	wr(ip, DMA_LEN_L, 16);
	wr(ip, DMA_LEN_H, 0);
	wr(ip, JOB_BLK_CNT, 1);
	wr(ip, BLK_SIZE, blksz);
}

/* The timing set, the bus width and two fixed PLL values, taken at every command. */
static void load_timing(struct sd_ip *ip)
{
	const struct sd_timing *t = &ip->t;

	wr(ip, DDR_MOD, t->ddr_mode);
	writew(t->skew, pll(ip, 0x03));
	writew(t->emmc_test, pll(ip, 0x1a));
	writew(t->eco, pll(ip, 0x1c));
	writew(t->emmc_en, pll(ip, 0x68));
	writew(t->skew_sum, pll(ip, 0x69));
	writew(ip->width >> 1, pll(ip, 0x6a));
	writew(t->dqs_page, pll(ip, 0x6b));
	writew(t->dqs, pll(ip, 0x6c));
	writew(t->ddr_io, pll(ip, 0x6d));
	writew(t->afifo, pll(ip, 0x70));
	writew(t->tx_bypass, pll(ip, 0x71));
	writew(0x3f, pll(ip, 0x73));
	writew(0x8000, pll(ip, 0x74));
}

/* Write-1-to-clear bits that must read back clear: up to four tries, none once the card left. */
static bool clear(struct sd_ip *ip, unsigned int r, u16 bits)
{
	int n;

	for (n = 0; n < 4 && !ip->stop_wait; n++) {
		wr(ip, r, bits);
		if (!(rd(ip, r) & bits))
			return true;
	}
	return false;
}

static bool clear_events(struct sd_ip *ip)
{
	ip->events = 0;
	return clear(ip, MIE_EVENT, EV_JOB | BIT(2) | BIT(5));
}

/* Up to ms + 10 ms for every bit of want. */
static bool wait_events(struct sd_ip *ip, u16 want, unsigned int ms)
{
	wait_event_timeout(ip->wq, (ip->events & want) == want || ip->stop_wait,
			   msecs_to_jiffies(ms + 10));
	return (ip->events & want) == want;
}

static void start(struct sd_ip *ip, bool data)
{
	if (data) {
		set_bits(ip, SD_CTL, BIT(3), true);		/* DTRX_EN */
		set_bits(ip, SD_CTL, BIT(3) | BIT(6), true);	/* and JOB_START */
	} else {
		set_bits(ip, SD_CTL, BIT(6), true);
	}
}

static u16 data_ctl(const struct sd_job *j)
{
	if (!j->dir)
		return 0;
	return BIT(5) | (j->dir == 2 ? BIT(4) : 0);		/* ADMA, and the write direction */
}

/*
 * What the controller needs before the start: the SD function and the bus width with the boot
 * modes off, the bus timing, then the command's response, data and SDIO kind.
 */
static void setup(struct sd_ip *ip, const struct sd_job *j)
{
	wr(ip, FUNC_CTL, BIT(2));
	wr(ip, SD_MODE, ip->width | BIT(0));
	set_bits(ip, BOOT_MOD, BIT(2), false);
	wr(ip, BOOT_CTL, rd(ip, BOOT_CTL) & ~7);
	wr(ip, MMA_PRI, 0x33);
	load_timing(ip);
	wr(ip, CMD_RSP_SIZE, 0x500 | j->rsp_bytes);
	wr(ip, SD_CTL, data_ctl(j) | j->rsp_ctl | BIT(9) | BIT(2));	/* ERR_DET, CMD_EN */
	wr(ip, SDIO_MOD, j->sdio_mode | BIT(3));
}

/*
 * A command and its data. A read starts with its data; a write's data goes after the response, in
 * a second job, when the response had no error.
 */
static u16 job(struct sd_ip *ip, const struct sd_job *j)
{
	bool read = j->dir == 1;

	setup(ip, j);
	udelay(ip->nrc_us);
	if (!clear(ip, SD_STS, ERR_STS) || !clear_events(ip))
		return ERR_IP;
	wr(ip, MIE_INT_EN, ip->sdio_irq | EV_JOB | (ip->sdio_irq_off ? 0 : EV_SDIO));
	start(ip, read);
	if (!wait_events(ip, read ? EV_CMD_END | EV_DMA_END : EV_CMD_END, read ? 2010 : 10))
		return ERR_WAIT;

	if (j->busy) {
		if (!clear_events(ip))
			return ERR_IP;
		set_bits(ip, SD_CTL, BIT(8), true);		/* BUSY_DET */
		if (!wait_events(ip, EV_BUSY_END, 1000))
			return ERR_BUSY;
	} else if (j->r3) {
		wr(ip, SD_STS, ERR_RSP_CRC);
	}

	if (j->dir == 2 && !(rd(ip, SD_STS) & ERR_STS)) {
		if (!clear(ip, SD_STS, ERR_STS) || !clear_events(ip))
			return ERR_IP;
		wr(ip, SD_CTL, data_ctl(j));
		start(ip, true);
		if (!wait_events(ip, EV_DMA_END, 3000))
			return ERR_WAIT;
	}
	return rd(ip, SD_STS) & ERR_STS;
}

/*
 * Run a job. The status: 0, the controller's error bits or one of ours. A controller that did not
 * end its job, or a card that left, is reset for the next command.
 */
u16 sd_run(struct sd_ip *ip, const struct sd_job *j)
{
	u16 st = job(ip, j);

	if (st && ip->stop_wait) {
		st = ERR_ABORTED;
		sd_ip_reset(ip);
	} else if (st & (ERR_IP | ERR_BUSY | ERR_WAIT)) {
		pr_err("microcam_sdmmc: IP%u CMD%u arg %08x: error %04x, SD_STS %04x, MIE_EVENT %04x\n",
		       ip->n, ip->opcode, ip->arg, st, rd(ip, SD_STS), rd(ip, MIE_EVENT));
		sd_ip_reset(ip);
	}
	if (j->stop_clk && !ip->sdio)
		set_bits(ip, SD_MODE, BIT(0), false);
	return st;
}

/* The response's n bytes from CIFC, at most 16. */
void sd_read_rsp(struct sd_ip *ip, u8 *rsp, unsigned int n)
{
	unsigned int i;

	memset(rsp, 0, 16);
	for (i = 0; i < min(n, 16u); i++)
		rsp[i] = readb(reg(ip, CIFC + i / 2) + (i & 1));
}

void sd_sdio_irq(struct sd_ip *ip, bool on)
{
	if (on)
		wr(ip, MIE_EVENT, EV_SDIO);
	ip->sdio_irq = on ? EV_SDIO : 0;
	set_bits(ip, MIE_INT_EN, EV_SDIO, on);
}

/* While on, a wait ends at once and a command ends ERR_ABORTED. */
void sd_abort(struct sd_ip *ip, bool on)
{
	ip->stop_wait = on;
	if (on)
		wake_up(&ip->wq);
}

/*
 * The MIE interrupt: the SDIO card's interrupt goes to the mmc core; the job events are kept for
 * the waiting command and cleared, BUSY_DET is turned off once the card let D0 go. Nothing is kept
 * while FUNC_CTL bit 0 gives the IP to the eMMC function.
 */
irqreturn_t sd_mie_irq(int irq, void *dev_id)
{
	struct mmc_host *mmc = dev_id;
	struct sd_ip *ip = *(struct sd_ip **)mmc_priv(mmc);
	irqreturn_t ret = IRQ_NONE;
	u16 ev;

	gu32_sd_irq_count++;
	if ((rd(ip, MIE_EVENT) & EV_SDIO) && ip->sdio_irq) {
		wr(ip, MIE_EVENT, EV_SDIO);
		mmc_signal_sdio_irq(mmc);
		gu32_sdio_int_count++;
		ret = IRQ_HANDLED;
	}
	if (rd(ip, FUNC_CTL) & BIT(0))
		return ret;
	ev = rd(ip, MIE_EVENT);
	ip->events |= ev;
	wr(ip, MIE_EVENT, ev & rd(ip, MIE_INT_EN) & EV_JOB);
	if (ip->events & EV_BUSY_END) {
		set_bits(ip, SD_CTL, BIT(8), false);
		set_bits(ip, MIE_INT_EN, EV_BUSY_END, false);
	}
	wake_up(&ip->wq);
	return IRQ_HANDLED;
}

/*
 * The sampling phase the next command uses: SDR, 18 TX phases (9 per SKEW_SUM half); DDR, the
 * read strobe's 7.
 */
void sd_set_phase(struct sd_ip *ip, bool ddr, unsigned int p)
{
	if (ddr) {
		ip->t.dqs = (p + 1) & 7;
	} else {
		ip->t.skew = (p % 9) << 12;
		ip->t.skew_sum = p < 9 ? 0x40 : 0x840;
	}
}

/*
 * The phase to keep, of n, from the bit map of those that passed: the longest run of passing
 * phases, a run may go on from the last phase to phase 0; of runs as long, the one that starts
 * first. The phase kept is half the run's length after its start, one phase earlier when bit 1 of
 * the length is clear. -1 when none passed.
 */
int sd_pick_phase(u32 pass, unsigned int n)
{
	u32 all = (1u << n) - 1;
	int best = -1, best_len = 0;
	unsigned int s, len, at;

	pass &= all;
	if (!pass)
		return -1;
	for (s = 0; s < n; s++) {
		bool after_pass = s ? pass & BIT(s - 1) : pass != all && (pass & BIT(n - 1));

		if (!(pass & BIT(s)) || after_pass)
			continue;
		for (len = 0; len < n && pass & BIT((s + len) % n); len++)
			;
		if (len > best_len) {
			best = s;
			best_len = len;
		}
	}
	at = best_len / 2;
	if (!(best_len & 2) && at)
		at--;
	return (best + at) % n;
}
