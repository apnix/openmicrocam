// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sdmmc — the SD host of the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6),
 * in place of its stock kdrv_sdmmc.ko: the platform driver "ms_sdmmc" for DT "sstar,sdmmc", one
 * mmc host for each DT slot over the kernel's mmc core, card detect by GPIO interrupt, and the
 * per-slot control files. Specification: docs/firmware/components/kernel-drivers.md §5.1.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/irq.h>
#include <linux/clk.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/mmc/card.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/sd.h>
#include <linux/mmc/sdio.h>
#include "sd.h"

MICROCAM_MEMZERO

#define SLOTS		3
#define ADMA_BYTES	2048

/* One ADMA table entry. */
struct adma_entry {
	u8 flags;		/* bit 0: the last; bits 2:1: the MIU */
	u8 rsv;
	u16 blocks;
	u32 addr;		/* MIU address */
	u32 len;
	u32 rsv2;
} __packed;

struct sd_slot {
	struct sd_ip *ip;	/* first: the interrupt finds it at mmc_priv() */
	struct mmc_host *mmc;
	unsigned int n, pad_order;
	unsigned int mie_irq, cdz_irq;
	bool cdz_irq_on, cdz_stop, fake_cdz, sdio, one_bit, removable;
	u32 max_clk, pwr_on_ms, pwr_off_ms;
	struct clk *clk;
	struct device *dma_dev;	/* the device the DMA API maps for */
	struct adma_entry *adma;
	dma_addr_t adma_pa;
	struct work_struct hotplug;

	/* the ios as last set */
	u32 asked_hz, hz;
	u8 power;

	/* the control files */
	u32 shown_hz;
	u32 status;
	int last_rw;
};

struct sd_host {
	struct sd_slot *slot[SLOTS];
};

static struct sd_slot *slots[SLOTS];
static unsigned int nslots;
static bool rev_cdz;

static bool card_in(struct sd_slot *s)
{
	return s->fake_cdz || (sd_soc_cdz_low(s->ip) != rev_cdz);
}

/* --- requests --- */

static void mmc_resp(u32 *w, const u8 *b, bool long_rsp)
{
	int i;

	for (i = 0; i < (long_rsp ? 4 : 1); i++)
		w[i] = b[1 + 4 * i] << 24 | b[2 + 4 * i] << 16 | b[3 + 4 * i] << 8 |
		       (i < 3 ? b[4 + 4 * i] : 0);
}

/* An SDIO write to the CCCR's I/O abort register: it ends the transfer in work. */
static bool sdio_abort(struct mmc_command *c)
{
	bool write = c->arg >> 31, fn0 = !((c->arg >> 28) & 7);

	return c->opcode == SD_IO_RW_DIRECT && write && fn0 &&
	       ((c->arg >> 9) & 0x1ffff) == SDIO_CCCR_ABORT;
}

static void job_of(struct sd_slot *s, struct mmc_command *c, int dir, unsigned int blocks,
		   bool stop_clk, struct sd_job *j)
{
	memset(j, 0, sizeof(*j));
	j->dir = dir;
	j->stop_clk = stop_clk;
	switch (mmc_resp_type(c)) {
	case MMC_RSP_NONE:
		break;
	case MMC_RSP_R2:
		j->rsp_bytes = 16;
		j->rsp_ctl = BIT(1) | BIT(0);
		break;
	case MMC_RSP_R3:
		j->r3 = true;
		fallthrough;
	default:
		j->rsp_bytes = 5;
		j->rsp_ctl = BIT(1);
		j->busy = mmc_resp_type(c) == MMC_RSP_R1B;
	}
	/* an SDIO card is told the transfer's kind: 2 one block, 3 more, 1 an abort */
	if (s->ip->sdio) {
		if (dir)
			j->sdio_mode = blocks == 1 ? 2 : 3;
		else if (c->opcode == MMC_STOP_TRANSMISSION || sdio_abort(c))
			j->sdio_mode = 1;
	}
}

/*
 * Commands whose errors are a normal answer while the core finds out what card is in the slot
 * (MMC, SD or SDIO, its bus test and its status); their errors are not logged. An SDIO slot's
 * card is known: its CMD8 and its I/O reset and abort.
 */
static bool quiet(struct sd_slot *s, struct mmc_command *c)
{
	if (s->sdio)
		return c->opcode == SD_SEND_IF_COND ||
		       (c->opcode == SD_IO_RW_DIRECT && (c->arg == 0xc00 || c->arg == 0x80000c08));
	return c->opcode < 64 && (BIT_ULL(c->opcode) & (BIT_ULL(MMC_SEND_OP_COND) |
		BIT_ULL(SD_IO_SEND_OP_COND) | BIT_ULL(SD_SEND_IF_COND) | BIT_ULL(MMC_SEND_STATUS) |
		BIT_ULL(MMC_BUS_TEST_W) | BIT_ULL(SD_IO_RW_DIRECT) | BIT_ULL(MMC_APP_CMD)));
}

static int command_errno(u16 status)
{
	if (!status)
		return 0;
	if (status & ERR_ABORTED)
		return -ENOMEDIUM;
	if (status & (ERR_WR_TIMEOUT | ERR_NO_RSP | ERR_RD_TIMEOUT | ERR_IP | ERR_BUSY | ERR_WAIT))
		return -ETIMEDOUT;
	if (status & (ERR_RD_CRC | ERR_WR_CRC | ERR_RSP_CRC))
		return -EILSEQ;
	return -EIO;
}

/* Run c on the slot's IP and give the core its answer; the status as sd_run gives it. */
static u16 command(struct sd_slot *s, struct mmc_command *c, int dir, unsigned int blocks,
		   bool stop_clk)
{
	struct sd_job j;
	u8 rsp[16];
	u16 st;

	job_of(s, c, dir, blocks, stop_clk, &j);
	sd_send_token(s->ip, c->opcode, c->arg);
	st = sd_run(s->ip, &j);
	sd_read_rsp(s->ip, rsp, j.rsp_bytes);
	mmc_resp(c->resp, rsp, j.rsp_bytes == 16);
	c->error = command_errno(st);
	if (c->error && !quiet(s, c))
		pr_err("microcam_sdmmc: slot %u CMD%u: error %04x, response %08x\n", s->n, c->opcode,
		       st, c->resp[0]);
	return st;
}

static void unmap_data(struct sd_slot *s, struct mmc_data *d, unsigned int n,
		       enum dma_data_direction dir)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(d->sg, sg, n, i)
		dma_unmap_page(s->dma_dev, sg->dma_address, sg->length, dir);
}

/* Map the data's pages and list them in the ADMA table; a page that does not map undoes the rest. */
static int map_data(struct sd_slot *s, struct mmc_data *d, enum dma_data_direction dir)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(d->sg, sg, d->sg_len, i) {
		sg->dma_address = dma_map_page(s->dma_dev, sg_page(sg), sg->offset, sg->length, dir);
		if (dma_mapping_error(s->dma_dev, sg->dma_address)) {
			pr_err("microcam_sdmmc: slot %u: a data page did not map\n", s->n);
			unmap_data(s, d, i, dir);
			return -ENOMEM;
		}
		s->adma[i] = (struct adma_entry){
			.flags = i == d->sg_len - 1,
			.blocks = sg->length / d->blksz,
			.addr = mc_dma_to_miu(sg->dma_address),
			.len = sg->length,
		};
	}
	return 0;
}

/* A command with data; a block read or write keeps its status for the control file. */
static void transfer(struct sd_slot *s, struct mmc_command *c, struct mmc_data *d, bool stop_clk)
{
	enum dma_data_direction dir = d->flags & MMC_DATA_READ ? DMA_FROM_DEVICE : DMA_TO_DEVICE;
	bool rw = c->opcode == MMC_READ_SINGLE_BLOCK || c->opcode == MMC_READ_MULTIPLE_BLOCK ||
		  c->opcode == MMC_WRITE_BLOCK || c->opcode == MMC_WRITE_MULTIPLE_BLOCK;
	u16 st;

	if (rw) {
		s->last_rw = c->opcode;
		s->status = 0;
	}
	if (map_data(s, d, dir)) {
		c->error = d->error = -EIO;
		return;
	}
	mc_miu_flush();
	sd_adma_job(s->ip, d->blksz, mc_dma_to_miu(s->adma_pa));
	st = command(s, c, dir == DMA_FROM_DEVICE ? 1 : 2, d->blocks, stop_clk);
	unmap_data(s, d, d->sg_len, dir);
	d->error = c->error;
	if (!st)
		d->bytes_xfered += d->blocks * d->blksz;
	else if (rw)
		s->status = st;
}

static void sd_request(struct mmc_host *mmc, struct mmc_request *mrq)
{
	struct sd_slot *s = mmc_priv(mmc);
	struct sd_ip *ip = s->ip;

	mutex_lock(&ip->lock);
	if (!mmc->card)
		sd_abort(ip, false);
	sd_soc_clock(ip, s->hz);
	if (mrq->data)
		transfer(s, mrq->cmd, mrq->data, !mrq->stop);
	else
		command(s, mrq->cmd, 0, 0, true);
	if (mrq->stop)
		command(s, mrq->stop, 0, 0, true);
	mutex_unlock(&ip->lock);
	mmc_request_done(mmc, mrq);
}

/* --- the bus --- */

static unsigned int bus_of(u8 t)
{
	if (t == MMC_TIMING_UHS_SDR50 || t == MMC_TIMING_UHS_SDR104 || t == MMC_TIMING_MMC_HS200)
		return SD_BUS_SDR;
	return t == MMC_TIMING_UHS_DDR50 ? SD_BUS_DDR : SD_BUS_DEFAULT;
}

static void set_power(struct sd_slot *s, u8 mode)
{
	struct sd_ip *ip = s->ip;

	switch (mode) {
	case MMC_POWER_OFF:
		sd_bus_clock(ip, false);
		sd_soc_power(ip, false);
		sd_pads_set(&ip->pads, false);
		sd_sleep(s->pwr_off_ms);
		break;
	case MMC_POWER_UP:
		sd_soc_power(ip, true);
		udelay(10);
		sd_pads_set(&ip->pads, true);
		sd_soc_drive(ip, s->pad_order);
		if (ip->sd30)
			sd_soc_vdd(ip, false, 1);
		sd_sleep(1);
		break;
	case MMC_POWER_ON:
		sd_bus_clock(ip, true);
		sd_ip_reset(ip);
		sd_sleep(s->pwr_on_ms);
		break;
	}
}

/*
 * The clock is set with the timing the bus has now; a new timing's set is taken from the next
 * command on, and every command sets the clock again for it. The set is made again only when the
 * timing changes: it holds the phase the tuning kept.
 */
static void sd_set_ios(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct sd_slot *s = mmc_priv(mmc);
	struct sd_ip *ip = s->ip;

	mutex_lock(&ip->lock);
	if (ios->clock != s->asked_hz) {
		s->asked_hz = ios->clock;
		s->hz = ios->clock ? sd_soc_rate(ip, ios->clock) : 0;
		if (s->hz) {
			s->shown_hz = s->hz;
			sd_bus_clock(ip, false);
			sd_soc_clock(ip, s->hz);
			sd_bus_clock(ip, true);
			sd_set_nrc(ip, s->hz);
		}
	}
	if (ios->power_mode != s->power) {
		s->power = ios->power_mode;
		set_power(s, ios->power_mode);
	}
	ip->width = ios->bus_width == MMC_BUS_WIDTH_8 ? 4 : ios->bus_width == MMC_BUS_WIDTH_4 ? 2 : 0;
	if (bus_of(ios->timing) != ip->timing)
		sd_set_timing(ip, bus_of(ios->timing));
	mutex_unlock(&ip->lock);
}

static int sd_get_ro(struct mmc_host *mmc)
{
	return 0;
}

static int sd_get_cd(struct mmc_host *mmc)
{
	return card_in(mmc_priv(mmc));
}

static void sd_enable_sdio_irq(struct mmc_host *mmc, int on)
{
	struct sd_slot *s = mmc_priv(mmc);

	if (!s->ip->sdio)
		return;
	writew(on ? readw(s->ip->reg + (SDIO_DET_EN << 2)) | BIT(0) :
		    readw(s->ip->reg + (SDIO_DET_EN << 2)) & ~BIT(0), s->ip->reg + (SDIO_DET_EN << 2));
}

/* Stop the bus clock during the switch to 1.8 V. */
static int sd_signal_voltage(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct sd_slot *s = mmc_priv(mmc);
	struct sd_ip *ip = s->ip;
	bool v18 = ios->signal_voltage == MMC_SIGNAL_VOLTAGE_180;
	int err;

	if (!ip->sd30)
		return 0;
	if (v18) {
		sd_bus_clock(ip, false);
		sd_sleep(5);
		err = sd_soc_vdd(ip, true, 10);
		sd_bus_clock(ip, true);
		sd_sleep(5);
	} else {
		err = sd_soc_vdd(ip, false, 0);
	}
	if (err) {
		pr_err("microcam_sdmmc: slot %u: signal voltage %s failed\n", s->n, v18 ? "1.8 V" : "3.3 V");
		return -EIO;
	}
	return 0;
}

/*
 * SDR50 / SDR104: each of 18 TX phases with a tuning block; DDR50: each of 7 read strobe phases.
 * Keep the phase selected by sd_pick_phase.
 */
static int sd_tuning(struct mmc_host *mmc, u32 opcode)
{
	struct sd_slot *s = mmc_priv(mmc);
	struct sd_ip *ip = s->ip;
	u8 t = mmc->ios.timing;
	bool ddr = t == MMC_TIMING_UHS_DDR50;
	unsigned int n = ddr ? 7 : 18, p;
	char list[3 * 18 + 1];
	int len = 0, keep;
	u32 pass = 0;

	if (!ddr && t != MMC_TIMING_UHS_SDR50 && t != MMC_TIMING_UHS_SDR104)
		return 0;
	for (p = 0; p < n; p++) {
		sd_set_phase(ip, ddr, p);
		if (!mmc_send_tuning(mmc, opcode, NULL)) {
			pass |= BIT(p);
			len += scnprintf(list + len, sizeof(list) - len, " %u", p);
		}
	}
	keep = sd_pick_phase(pass, n);
	if (keep < 0) {
		pr_err("microcam_sdmmc: slot %u %s tuning: no phase passed\n", s->n, ddr ? "DDR50" : "SDR");
		return -EIO;
	}
	pr_info("microcam_sdmmc: slot %u %s tuning: phases%s pass, %d kept\n", s->n,
		ddr ? "DDR50" : "SDR", list, keep);
	sd_set_phase(ip, ddr, keep);
	return 0;
}

static const struct mmc_host_ops sd_ops = {
	.request			= sd_request,
	.set_ios			= sd_set_ios,
	.get_ro				= sd_get_ro,
	.get_cd				= sd_get_cd,
	.enable_sdio_irq		= sd_enable_sdio_irq,
	.start_signal_voltage_switch	= sd_signal_voltage,
	.execute_tuning			= sd_tuning,
};

/* --- card detect --- */

/* An edge the pin latched is cleared before the next one is armed: an edge after the arm is served. */
static void cdz_ack(unsigned int irq)
{
	struct irq_data *d = irq_get_irq_data(irq);

	if (d && d->chip && d->chip->irq_ack)
		d->chip->irq_ack(d);
}

/* The next edge to watch: away from the level the pin has with the card in or out. */
static void cdz_arm(struct sd_slot *s, bool in)
{
	irq_set_irq_type(s->cdz_irq, in != rev_cdz ? IRQ_TYPE_EDGE_RISING : IRQ_TYPE_EDGE_FALLING);
}

static irqreturn_t sd_cdz_irq(int irq, void *dev_id)
{
	struct sd_slot *s = mmc_priv(dev_id);

	disable_irq_nosync(irq);
	schedule_work(&s->hotplug);
	return IRQ_HANDLED;
}

/*
 * Report a stable level to MMC. Removal also ends any command waiting for the card.
 */
static void sd_hotplug(struct work_struct *work)
{
	struct sd_slot *s = container_of(work, struct sd_slot, hotplug);
	bool in;
	int ms;

	do {
		in = card_in(s);
		for (ms = 0; ms < 30; ms++) {
			usleep_range(1000, 1100);
			if (READ_ONCE(s->cdz_stop))
				return;
			if (card_in(s) != in)
				break;
		}
	} while (ms < 30);
	if (in) {
		mmc_detect_change(s->mmc, msecs_to_jiffies(300));
	} else {
		if (s->mmc->card)
			sd_card_set_removed(s->mmc->card);
		sd_abort(s->ip, true);
		mmc_detect_change(s->mmc, 0);
	}
	cdz_ack(s->cdz_irq);
	cdz_arm(s, in);
	if (!in) {
		s->shown_hz = 0;
		s->status = ERR_NO_CARD;
		s->last_rw = -1;
	}
	enable_irq(s->cdz_irq);
}

/* --- the control files --- */

struct sd_attr {
	struct device_attribute a;
	int slot;
};

#define to_slot(attr) slots[container_of(attr, struct sd_attr, a)->slot]

static ssize_t clock_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%dKHz\n", to_slot(attr)->shown_hz / 1000);
}

static const char *status_name(u32 e)
{
	static const struct { u32 e; const char *s; } names[] = {
		{ 0, "OK" }, { ERR_RD_CRC, "Read CRC Error" }, { ERR_WR_CRC, "Write CRC Error" },
		{ ERR_WR_TIMEOUT, "Write Timeout" }, { ERR_NO_RSP, "CMD No Response" },
		{ ERR_RSP_CRC, "Response CRC Error" }, { ERR_RD_TIMEOUT, "Read Timeout" },
		{ ERR_BUSY, "Card Busy" }, { ERR_WAIT, "Wait Event Timeout" },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(names); i++)
		if (names[i].e == e)
			return names[i].s;
	return "Card Not Recognized";
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sd_slot *s = to_slot(attr);
	const char *what = s->status ? "Err_<" : "";
	const char *name = status_name(s->status), *end = s->status ? ">" : "";

	if (s->last_rw < 0)
		return sprintf(buf, "SD Card Status : %s%s%s\n", what, name, end);
	return sprintf(buf, "SD %s Status : CMD_%d %s%s%s\n", s->last_rw <= 18 ? "Read" : "Write",
		       s->last_rw, what, name, end);
}

/* A number above 0 resets a card attached to the host. */
static ssize_t reset_store(struct device *dev, struct device_attribute *attr, const char *buf,
			   size_t len)
{
	int slot = container_of(attr, struct sd_attr, a)->slot;
	struct mmc_host *mmc;
	unsigned long v = 0;
	ssize_t ret = len;

	if (slot < 0 || slot >= SLOTS || !slots[slot])
		return -ENODEV;
	mmc = slots[slot]->mmc;

	if (kstrtoul(buf, 0, &v))
		return -EINVAL;
	if (!v) {
		pr_err("microcam_sdmmc: sdmmc%d_reset takes a number above 0\n", slot);
		return len;
	}
	mmc_claim_host(mmc);
	if (!mmc->card || sd_card_removed(mmc->card)) {
		pr_err("microcam_sdmmc: slot %d has no card\n", slot);
		ret = -ENODEV;
	} else {
		sd_hw_reset(mmc);
	}
	mmc_release_host(mmc);
	return ret;
}

/*
 * "SLOT SIGNAL LEVEL", "SLOT LEVEL", and with one slot "LEVEL"; SIGNAL clk, cmd,
 * data or all. Keep the levels for the next power-up.
 */
static ssize_t driving_store(struct device *dev, struct device_attribute *attr, const char *buf,
			     size_t len)
{
	int slot = 0, level, n;
	const char *sig = "all";
	char first[16], second[16], third[16], extra[2];
	struct sd_slot *s;
	struct sd_ip *ip;

	n = sscanf(buf, "%15s %15s %15s %1s", first, second, third, extra);
	if (n < 1 || n > 3 || kstrtoint(first, 10, &level))
		return -EINVAL;
	if (n >= 2) {
		if (n != 2 || nslots != 1)
			slot = level;
		if (kstrtoint(n == 3 ? third : second, 10, &level))
			return -EINVAL;
	}
	if (n == 3 || (n == 2 && nslots == 1))
		sig = n == 3 ? second : first;
	if (n == 1 && nslots != 1) {
		pr_err("microcam_sdmmc: write the slot number before the pad level\n");
		return -EINVAL;
	}
	if (slot < 0 || slot >= SLOTS || level < 0 || level > 7)
		return -EINVAL;
	s = slots[slot];
	if (!s)
		return -ENODEV;
	ip = s->ip;
	mutex_lock(&ip->lock);
	if (!strcmp(sig, "clk") || !strcmp(sig, "CLK") || !strcmp(sig, "cmd") || !strcmp(sig, "CMD")) {
		bool clk = sig[0] == 'c' ? sig[1] == 'l' : sig[1] == 'L';

		if (clk || sd_soc_clk_cmd_tied(ip, s->pad_order))
			ip->drv_clk = level;
		if (!clk || sd_soc_clk_cmd_tied(ip, s->pad_order))
			ip->drv_cmd = level;
	} else if (!strcmp(sig, "data") || !strcmp(sig, "DATA")) {
		ip->drv_data = level;
	} else if (!strcmp(sig, "all")) {
		ip->drv_clk = ip->drv_cmd = ip->drv_data = level;
	}
	sd_soc_drive(ip, s->pad_order);
	mutex_unlock(&ip->lock);
	return len;
}

#define SLOT_ATTRS(i)								\
	{ __ATTR(get_sdmmc##i##_clock, 0400, clock_show, NULL), i },		\
	{ __ATTR(get_sdmmc##i##_status, 0400, status_show, NULL), i },		\
	{ __ATTR(sdmmc##i##_reset, 0200, NULL, reset_store), i }

static struct sd_attr attrs[] = {
	SLOT_ATTRS(0), SLOT_ATTRS(1), SLOT_ATTRS(2),
	{ __ATTR(sdmmc_driving_control, 0200, NULL, driving_store), 0 },
};

static struct attribute *group_attrs[SLOTS][5] = {
	{ &attrs[0].a.attr, &attrs[1].a.attr, &attrs[2].a.attr, &attrs[9].a.attr },
	{ &attrs[3].a.attr, &attrs[4].a.attr, &attrs[5].a.attr },
	{ &attrs[6].a.attr, &attrs[7].a.attr, &attrs[8].a.attr },
};

static const struct attribute_group groups[SLOTS] = {
	{ .attrs = group_attrs[0] }, { .attrs = group_attrs[1] }, { .attrs = group_attrs[2] },
};

/* --- the device tree --- */

struct dt_cfg {
	u32 ip[SLOTS], pad[SLOTS], max_clk[SLOTS], int_cdz[SLOTS], sd30[SLOTS], fake_cdz[SLOTS];
	u32 cdz_gpio[SLOTS], pwr_gpio[SLOTS], pwr_off[SLOTS], pwr_on[SLOTS], sdio[SLOTS];
	u32 removable[SLOTS], one_bit[SLOTS], sdio_irq_off[SLOTS], phase_on[SLOTS];
	u32 tx_phase[SLOTS], rx_phase[SLOTS], pwr_high[SLOTS];
	u32 drv_clk[SLOTS], drv_cmd[SLOTS], drv_data[SLOTS];
	struct clk *clk[SLOTS];
};

/* 0 when every required property is there and the slots fit the SoC. */
static int read_dt(struct device_node *np, struct dt_cfg *c)
{
	const struct { const char *name; u32 *to; bool needed; } props[] = {
		{ "slot-ip-orders", c->ip, true }, { "slot-pad-orders", c->pad, true },
		{ "slot-max-clks", c->max_clk, true }, { "slot-intcdzs", c->int_cdz, true },
		{ "slot-support-sd30", c->sd30, true }, { "slot-fakecdzs", c->fake_cdz, true },
		{ "slot-cdzs-gpios", c->cdz_gpio, sd_pads_dt_numbers() },
		{ "slot-pwr-gpios", c->pwr_gpio, sd_pads_dt_numbers() },
		{ "slot-pwr-off-delay", c->pwr_off, true }, { "slot-pwr-on-delay", c->pwr_on, true },
		{ "slot-sdio-use", c->sdio, true }, { "slot-removable", c->removable, true },
		{ "slot-sdio-use-1bit", c->one_bit }, { "slot-sdio-dis-intr", c->sdio_irq_off },
		{ "slot-en-clk-phase", c->phase_on }, { "slot-tx-clk-phase", c->tx_phase },
		{ "slot-rx-clk-phase", c->rx_phase }, { "slot-en-pwr-high-valid", c->pwr_high },
		{ "slot-clk-driving", c->drv_clk }, { "slot-cmd-driving", c->drv_cmd },
		{ "slot-data-driving", c->drv_data },
	};
	u32 n = 0, rev = 0;
	unsigned int i;

	if (of_property_read_u32(np, "slotnum", &n) || of_property_read_u32(np, "revcdz", &rev) ||
	    n > SLOTS) {
		pr_err("microcam_sdmmc: DT slotnum or revcdz missing\n");
		return -EINVAL;
	}
	memset(c, 0, sizeof(*c));
	memset(c->drv_clk, 0xff, sizeof(c->drv_clk));
	memset(c->drv_cmd, 0xff, sizeof(c->drv_cmd));
	memset(c->drv_data, 0xff, sizeof(c->drv_data));
	for (i = 0; i < ARRAY_SIZE(props); i++)
		if (of_property_read_u32_array(np, props[i].name, props[i].to, n) && props[i].needed) {
			pr_err("microcam_sdmmc: DT %s missing\n", props[i].name);
			return -EINVAL;
		}
	for (i = 0; i < n; i++) {
		if (c->ip[i] >= SD_IPS)
			return -EINVAL;
		if (sd_pads_check(c->ip[i]))
			return -EINVAL;
		if (c->sdio[i] == 1 && c->ip[i] > 1) {
			pr_err("microcam_sdmmc: slot %u: IP%u has no SDIO\n", i, c->ip[i]);
			return -EINVAL;
		}
	}
	nslots = n;
	rev_cdz = rev;
	return 0;
}

/* --- probe, remove, PM --- */

static struct sd_slot *slot_of(struct device *dev, unsigned int i, const struct dt_cfg *c,
			       struct device_node *np)
{
	struct mmc_host *mmc = mmc_alloc_host(sizeof(struct sd_slot), dev);
	struct sd_ip *ip = &sd_ips[c->ip[i]];
	static const char *const mie[SD_IPS] = { "mie0_irq", "mie1_irq", "mie2_irq" };
	static const char *const cdz[SLOTS] = { "cdz_slot0_irq", "cdz_slot1_irq", "cdz_slot2_irq" };
	struct sd_slot *s;

	if (!mmc)
		return NULL;
	s = mmc_priv(mmc);
	s->ip = ip;
	s->mmc = mmc;
	s->n = i;
	s->pad_order = c->pad[i];
	s->max_clk = c->max_clk[i];
	s->cdz_irq_on = c->int_cdz[i];
	s->fake_cdz = c->fake_cdz[i];
	s->pwr_off_ms = c->pwr_off[i];
	s->pwr_on_ms = c->pwr_on[i];
	s->sdio = c->sdio[i];
	s->removable = c->removable[i];
	s->one_bit = c->one_bit[i];
	s->clk = c->clk[i];
	s->status = ERR_NO_CARD;
	s->last_rw = -1;
	ip->sd30 = c->sd30[i];
	ip->sdio_irq_off = c->sdio_irq_off[i];
	ip->clk_phase = c->phase_on[i];
	ip->tx_phase = c->tx_phase[i];
	ip->rx_phase = c->rx_phase[i];
	ip->pwr_high = c->pwr_high[i];
	ip->drv_clk = c->drv_clk[i];
	ip->drv_cmd = c->drv_cmd[i];
	ip->drv_data = c->drv_data[i];
	s->mie_irq = of_irq_get_byname(np, mie[ip->n]);
	s->cdz_irq = of_irq_get_byname(np, cdz[i]);
	return s;
}

static int slot_start(struct platform_device *pdev, struct sd_slot *s)
{
	struct mmc_host *mmc = s->mmc;
	struct sd_ip *ip = s->ip;
	int err;

	s->dma_dev = mc_dma_dev(&pdev->dev);
	s->adma = dma_alloc_coherent(s->dma_dev, ADMA_BYTES, &s->adma_pa, GFP_KERNEL);
	if (!s->adma)
		return -ENOMEM;
	mmc->ops = &sd_ops;
	mmc->f_min = sd_soc_rate(ip, 400000);
	mmc->f_max = s->max_clk;
	mmc->ocr_avail = MMC_VDD_165_195 | MMC_VDD_27_28 | MMC_VDD_28_29 | MMC_VDD_29_30 |
			 MMC_VDD_30_31 | MMC_VDD_31_32 | MMC_VDD_32_33;
	mmc->caps = MMC_CAP_MMC_HIGHSPEED | MMC_CAP_SD_HIGHSPEED |
		    (s->one_bit ? 0 : MMC_CAP_4_BIT_DATA) |
		    (ip->sd30 ? MMC_CAP_UHS_SDR50 | MMC_CAP_UHS_SDR104 | MMC_CAP_UHS_DDR50 : 0) |
		    (s->removable ? 0 : MMC_CAP_NONREMOVABLE) |
		    (s->cdz_irq_on ? 0 : MMC_CAP_NEEDS_POLL) |
		    (s->sdio && !ip->sdio_irq_off ? MMC_CAP_SDIO_IRQ : 0);
	mmc->caps2 = MMC_CAP2_NO_PRESCAN_POWERUP | (s->sdio ? 0 : MMC_CAP2_NO_SDIO);
	mmc->max_seg_size = 512 * 1024;
	mmc->max_segs = 128;
	mmc->max_req_size = 512 * 1024;
	mmc->max_blk_size = 512;
	mmc->max_blk_count = 1024;

	sd_soc_start(ip);
	err = sd_pads_get(&ip->pads, ip->n, &pdev->dev, s->n);
	if (err)
		goto free_adma;
	sd_pads_setup(&ip->pads, ip->n, !s->fake_cdz, ip->pwr_high);

	err = request_irq(s->mie_irq, sd_mie_irq, 0, "ms_sdmmc_mie", mmc);
	if (err) {
		pr_err("microcam_sdmmc: slot %u: MIE interrupt %u: %d\n", s->n, s->mie_irq, err);
		goto free_adma;
	}
	ip->sdio = s->sdio;
	if (s->sdio)
		sd_sdio_irq(ip, !ip->sdio_irq_off);
	sd_set_timing(ip, SD_BUS_DEFAULT);
	err = mmc_add_host(mmc);
	if (err)
		goto free_mie;

	if (s->cdz_irq_on) {
		INIT_WORK(&s->hotplug, sd_hotplug);
		cdz_ack(s->cdz_irq);
		cdz_arm(s, card_in(s));
		err = request_irq(s->cdz_irq, sd_cdz_irq, 0, "ms_sdmmc_cdz", mmc);
		if (err) {
			pr_err("microcam_sdmmc: slot %u: card detect interrupt %u: %d\n", s->n,
			       s->cdz_irq, err);
			goto remove_host;
		}
	}
	if (sysfs_create_group(&pdev->dev.kobj, &groups[s->n]))
		pr_warn("microcam_sdmmc: slot %u: no control files\n", s->n);
	return 0;

remove_host:
	mmc_remove_host(mmc);
free_mie:
	if (s->sdio)
		sd_sdio_irq(ip, false);
	free_irq(s->mie_irq, mmc);
free_adma:
	dma_free_coherent(s->dma_dev, ADMA_BYTES, s->adma, s->adma_pa);
	return err;
}

static void slot_stop(struct platform_device *pdev, struct sd_slot *s)
{
	struct mmc_host *mmc = s->mmc;

	sysfs_remove_group(&pdev->dev.kobj, &groups[s->n]);
	if (s->cdz_irq_on) {
		disable_irq(s->cdz_irq);
		WRITE_ONCE(s->cdz_stop, true);
		cancel_work_sync(&s->hotplug);
		free_irq(s->cdz_irq, mmc);
		irq_dispose_mapping(s->cdz_irq);
	}
	mmc_remove_host(mmc);
	if (s->sdio)
		sd_sdio_irq(s->ip, false);
	free_irq(s->mie_irq, mmc);
	dma_free_coherent(s->dma_dev, ADMA_BYTES, s->adma, s->adma_pa);
	clk_disable_unprepare(s->clk);
	clk_put(s->clk);
	slots[s->n] = NULL;
	mmc_free_host(mmc);
}

static int sd_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct sd_host *h;
	struct dt_cfg cfg, *c = &cfg;
	unsigned int i, nclks = 0, started = 0;
	int err;

	for (i = 0; i < SD_IPS; i++) {
		mutex_init(&sd_ips[i].lock);
		init_waitqueue_head(&sd_ips[i].wq);
	}
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	platform_set_drvdata(pdev, h);
	device_init_wakeup(&pdev->dev, true);

	err = read_dt(np, c);
	if (err)
		goto free_host;
	for (i = 0; i < nslots; i++) {
		c->clk[i] = of_clk_get(np, c->ip[i]);
		if (IS_ERR(c->clk[i])) {
			pr_err("microcam_sdmmc: slot %u: no clock\n", i);
			err = -EINVAL;
			goto stop_slots;
		}
		err = clk_prepare_enable(c->clk[i]);
		if (err) {
			clk_put(c->clk[i]);
			goto stop_slots;
		}
		nclks++;
	}
	for (; started < nslots; started++) {
		struct sd_slot *s = slot_of(&pdev->dev, started, c, np);

		if (!s) {
			err = -ENOMEM;
			goto stop_slots;
		}
		h->slot[started] = slots[started] = s;
		err = slot_start(pdev, s);
		if (err) {
			slots[started] = NULL;
			mmc_free_host(s->mmc);
			goto stop_slots;
		}
	}
	return 0;

stop_slots:
	while (nclks > started) {
		clk_disable_unprepare(c->clk[--nclks]);
		clk_put(c->clk[nclks]);
	}
	while (started)
		slot_stop(pdev, h->slot[--started]);
free_host:
	device_init_wakeup(&pdev->dev, false);
	platform_set_drvdata(pdev, NULL);
	nslots = 0;
	kfree(h);
	return err;
}

static platform_remove_t sd_remove(struct platform_device *pdev)
{
	struct sd_host *h = platform_get_drvdata(pdev);
	unsigned int i;

	platform_set_drvdata(pdev, NULL);
	for (i = nslots; i > 0; i--)
		slot_stop(pdev, h->slot[i - 1]);
	device_init_wakeup(&pdev->dev, false);
	nslots = 0;
	kfree(h);
	return PLATFORM_REMOVED;
}

static int sd_suspend(struct device *dev)
{
	unsigned int i;

	for (i = 0; i < nslots; i++) {
		clk_disable_unprepare(slots[i]->clk);
		sd_soc_suspend(slots[i]->ip);
	}
	return 0;
}

static int sd_resume(struct device *dev)
{
	unsigned int i;
	int ret = 0, err;

	for (i = 0; i < nslots; i++) {
		struct sd_slot *s = slots[i];

		err = clk_prepare_enable(s->clk);
		if (err)
			ret = err;
		sd_soc_resume(s->ip);
		sd_pads_reload(&s->ip->pads, s->ip->n);
		sd_pads_setup(&s->ip->pads, s->ip->n, !s->fake_cdz, s->ip->pwr_high);
	}
	return ret;
}

static const struct dev_pm_ops sd_pm = {
	.suspend	= sd_suspend,
	.resume		= sd_resume,
};

static const struct of_device_id sd_of_match[] = {
	{ .compatible = "sstar,sdmmc" },
	{ }
};
MODULE_DEVICE_TABLE(of, sd_of_match);

static struct platform_driver sd_driver = {
	.probe	= sd_probe,
	.remove	= sd_remove,
	.driver	= {
		.name		= "ms_sdmmc",
		.of_match_table	= sd_of_match,
		.pm		= &sd_pm,
	},
};
module_platform_driver(sd_driver);

MODULE_DESCRIPTION("SD host of the SigmaStar SSC8836 (Mercury6)");
MODULE_LICENSE("GPL");
