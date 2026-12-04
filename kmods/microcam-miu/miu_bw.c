// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — the files of miu0 (the bandwidth each client takes, the DRAM's settings), the clients' names they
 * and the arbiter's files print, and the MIU's bandwidth self-test (BIST), which msys's file bw_set_bist starts.
 *
 * The bandwidth counter measures one client at a time: chosen in 1012.0D with a kind of count, started, read from
 * 1012.0E after the measuring time. Counts are in 1/1024 of the bus.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "miu.h"

#define BW_HIGH_ID		MIU_REG(BANK_DIG, 0x15)	/* bit 7: the client id's bit 6 */
#define BW_CTRL			MIU_REG(BANK_DIG, 0x0D)	/* 13:8 client id, 7:4 the count, 0 start */
#define BW_COUNT		MIU_REG(BANK_DIG, 0x0E)
#define BW_EFFI_SETUP		MIU_REG(BANK_DIG, 0x29)
#define DRAM_SIZE_CODE		MIU_REG(BANK_DIG, 0x69)	/* 15:12 log2 of the size in MiB */
#define SSC_OFF			BIT(15)			/* in ATOP 0x14 */

/* The clients as the bandwidth counter and the arbiter's files name them: 0x00–0x3F, then the CPU's way 0x70–0x73. */
#define BW_CLIENTS		0x44
static const char *const bw_names[BW_CLIENTS] = {
	"OVERALL", "GE", "BDMA", "MOVDMA", "AESDMA", "CMDQ0_R", "CMDQ1_R", "URDMA",
	"CSI_TX_R", "JPE_R", "JPE_W", "JPD", "BACH", "BACH1", "IVE", "MCU51",
	"USB30", "USB20", "USB20_H", "SD30", "SDIO30", "RSVD", "SATA", "EMAC",
	"EMAC1", "LDC", "GOP", "GOP1_R", "GOP2_R", "GOP3_R", "GOP4_R", "GOP5_R",
	"VCODEC_R", "VCODEC_W", "ISP_ROT_R", "ISP_MOT0W", "ISP_MOT0R", "ISP_MLOAD", "GOP_DISP3", "RSVD",
	"RDMA_DIP", "SC0_FRM_R", "SC0_FRM_W", "SC1_FRM_W", "SC2_FRM_W", "SC3_FRM_RW", "SC4_FRM_RW", "SC5_FRM_RW",
	"RSVD", "ISP_DMA_W", "ISP_DMA_R", "3DNR0_W", "3DNR0_R", "RSVD", "PQ_VIP_DISP_W", "DISP_CVBS_W",
	"ISP_DMAG", "GOP_DISP0", "GOP_DISP1", "GOP_DISP2", "MOPROT0_Y", "MOPROT0_C", "MOPROT1_Y", "MOPROT1_C",
	"CPU_W", "DLA_HIWAY_R", "DLA_HIWAY_W", "CPU_R",
};
/* Entries no client stands behind (the last two exist on other chips). */
static const u64 bw_unused = BIT_ULL(0x15) | BIT_ULL(0x27) | BIT_ULL(0x30) | BIT_ULL(0x35) | BIT_ULL(0x36) |
			     BIT_ULL(0x37);

static unsigned int bw_id(unsigned int i)
{
	return i < 0x40 ? i : 0x70 + i - 0x40;
}

static bool bw_used(unsigned int i)
{
	return i >= 0x40 || !(bw_unused & BIT_ULL(i));
}

const char *miu_bw_name(unsigned int id)
{
	return id < 0x40 && bw_used(id) ? bw_names[id] : NULL;
}

/* Field n of a sysfs line split at ";, " (empty fields count); NULL past the last one. */
const char *miu_field(const char *s, int n)
{
	while (n--) {
		s += strcspn(s, ";, ");
		if (!*s)
			return NULL;
		s++;
	}
	return s;
}

static bool bw_watched[BW_CLIENTS] = { [0] = true };	/* the table's entries measure_all measures */
static unsigned int bw_ms = 600;			/* the measuring time of one count */
static bool bw_to_log = true;				/* measure_all prints to the kernel log, not the file */

#define emit(...)		(len += scnprintf(buf + len, PAGE_SIZE - len, __VA_ARGS__))

/* "all", or entry numbers split by ";, ". */
static void bw_watch(const char *buf, bool on)
{
	char *list, *rest, *item;
	unsigned int i;
	long n;

	if (!strncmp(buf, "all", 3)) {
		for (i = 0; i < BW_CLIENTS; i++)
			if (bw_used(i))
				bw_watched[i] = on;
		return;
	}
	rest = list = kstrdup(buf, GFP_KERNEL);
	while ((item = strsep(&rest, ";, ")))
		if (!kstrtol(item, 10, &n) && (unsigned long)n < BW_CLIENTS && bw_used(n))
			bw_watched[n] = on;
	kfree(list);
}

static ssize_t bw_list(char *buf)
{
	ssize_t len = 0;
	unsigned int i;

	emit("Num:IP_name\t[ Idx][Enable(1)/Disable(0)]\n");
	for (i = 0; i < BW_CLIENTS; i++)
		emit("%3d:" MIU_NAME_FMT "\t[0x%02X][%d]\n", i, bw_names[i], bw_id(i), bw_watched[i]);
	return len;
}

static ssize_t monitor_client_enable_store(struct device *dev, struct device_attribute *attr, const char *buf,
					   size_t count)
{
	bw_watch(buf, true);
	return count;
}

static ssize_t monitor_client_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return bw_list(buf);
}

static ssize_t monitor_client_disable_store(struct device *dev, struct device_attribute *attr, const char *buf,
					    size_t count)
{
	bw_watch(buf, false);
	return count;
}

static ssize_t monitor_client_disable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return bw_list(buf);
}

static ssize_t monitor_set_duration_ms_store(struct device *dev, struct device_attribute *attr, const char *buf,
					     size_t count)
{
	bw_ms = simple_strtoul(buf, NULL, 10);
	return count;
}

static ssize_t monitor_set_duration_ms_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", bw_ms);
}

static ssize_t measure_all_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	bw_to_log = simple_strtoul(buf, NULL, 10);
	return count;
}

/* One count of a client: kind 0x4 average, 0x5 peak, 0x2 / 0x6 the same over the efficiency, 0x3 efficiency. */
static s16 bw_count(unsigned int id, u16 kind, u16 start)
{
	u16 sel = (id & 0x3F) << 8 | kind << 4;

	miu_wr(BW_CTRL, 0);
	miu_wr(BW_CTRL, sel);
	miu_wr(BW_CTRL, sel | start);
	msleep(bw_ms);
	return miu_rd(BW_COUNT);
}

#define BW_LINE(effi)	"%3d:" MIU_NAME_FMT "\t" effi "\t%2d.%02d%%\t%2d.%02d%%\t%2d.%02d%%\t%2d.%02d%%\n"
#define BW_HEAD		"Num:client\tEFFI\tBWavg\tBWmax\tBWavg/E\tBWmax/E\n"
/* The log lines go out at the console's default level, as the stock kernel prints them. */
#define bw_log(...)	printk(KERN_DEFAULT __VA_ARGS__)
#define BW_RULE		"---------------------------------------------------------\n"

/* Each watched client's efficiency and bandwidth, in percent; an efficiency equal to the last one shown is red. */
static ssize_t measure_all_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int pct[5], hundredths[5], j;
	s16 v[5], last = 0;
	ssize_t len = 0;
	unsigned int i;

	if (bw_to_log) {
		bw_log(BW_HEAD);
		bw_log(BW_RULE);
	} else {
		emit(BW_HEAD);
		emit(BW_RULE);
	}
	for (i = 0; i < BW_CLIENTS; i++) {
		unsigned int id = bw_id(i);
		bool same;

		if (!bw_watched[i] || !bw_used(i))
			continue;
		miu_wr(BW_HIGH_ID, id & 0x40 ? 0x80 : 0);
		miu_wr(BW_EFFI_SETUP, 0x0404);
		v[1] = bw_count(id, 0x4, 1);
		v[2] = bw_count(id, 0x5, 1);
		v[3] = bw_count(id, 0x2, 1);
		v[4] = bw_count(id, 0x6, 1);
		v[0] = 0;
		if (v[1] + v[2] + v[3] + v[4]) {
			miu_wr(BW_EFFI_SETUP, 0);
			v[0] = bw_count(id, 0x3, 5);
		}
		if (!v[0])
			v[0] = 0x3FF;
		for (j = 0; j < 5; j++) {
			pct[j] = v[j] * 100 / 1024;
			hundredths[j] = v[j] * 10000 / 1024 % 100;
		}
		same = v[0] == last;
		if (!same && v[0] != 0x3FF)
			last = v[0];
#define BW_ARGS	i, bw_names[i], pct[0], hundredths[0], pct[1], hundredths[1], pct[2], hundredths[2], pct[3], \
		hundredths[3], pct[4], hundredths[4]
		if (bw_to_log && same)
			bw_log(BW_LINE("\x1b[1;31m%2d.%02d%%\x1b[0m"), BW_ARGS);
		else if (bw_to_log)
			bw_log(BW_LINE("%2d.%02d%%"), BW_ARGS);
		else if (same)
			emit(BW_LINE("\x1b[1;31m%2d.%02d%%\x1b[0m"), BW_ARGS);
		else
			emit(BW_LINE("%2d.%02d%%"), BW_ARGS);
#undef BW_ARGS
	}
	if (!len)
		emit("\n");
	return len;
}

static ssize_t dram_info_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char *const types[4] = { "Unknown", "Unknown", "DDR2", "DDR3" };
	struct miu_dram_info info;
	ssize_t len = 0;

	MDrv_MIU_Info(&info);
	emit("DRAM Type:   %s\n", types[info.type]);
	emit("DRAM Size:   %dMB\n", 1 << (miu_rd(DRAM_SIZE_CODE) >> 12));
	emit("DRAM Freq:   %dMHz\n", info.dram_freq);
	emit("MIUPLL Freq: %dMHz\n", info.miupll_freq);
	emit("Data Rate:   %dx Mode\n", info.data_rate);
	emit("Bus Width:   %dbit\n", info.bus_width);
	emit("SSC:         %s\n", miu_rd(MIU_REG(BANK_ATOP, 0x14)) & SSC_OFF ? "OFF" : "ON");
	return len;
}

static DEVICE_ATTR_RW(monitor_client_enable);
static DEVICE_ATTR_RW(monitor_client_disable);
static DEVICE_ATTR_RW(monitor_set_duration_ms);
static DEVICE_ATTR_RW(measure_all);
static DEVICE_ATTR_RO(dram_info);

struct device_attribute *const miu_bw_files[] = {
	&dev_attr_monitor_client_enable, &dev_attr_monitor_client_disable, &dev_attr_monitor_set_duration_ms,
	&dev_attr_measure_all, &dev_attr_dram_info, NULL
};

/* --- Suspend: the DRAM size code is all of the MIU's own state a resume must give back --- */

static u16 saved_size_code;

void miu_bw_suspend(void)
{
	saved_size_code = miu_rd(DRAM_SIZE_CODE) & 0xF000;
}

void miu_bw_resume(void)
{
	miu_wr(DRAM_SIZE_CODE, saved_size_code | (miu_rd(DRAM_SIZE_CODE) & 0x0FFF));
}

/* --- The self-test --- */

/* Who reaches the MIU's test port: the TV tool (on) or the self-test (off). */
int msys_miu_client_switch(int tv_tool)
{
	if (tv_tool != 0 && tv_tool != 1)
		return -1;
	miu_bits(MIU_REG(BANK_DIG, 0x7F), MIU_TV_TOOL, tv_tool ? MIU_TV_TOOL : 0);
	return 0;
}
EXPORT_SYMBOL(msys_miu_client_switch);

/*
 * Start the self-test taking `percent` (0–98) of the bandwidth, or stop it. The values are the stock kernel's,
 * a subset of what the OpenIPC i6c kernel source writes; the test's own start is not among them.
 */
int miu_set_bist(int on, unsigned int percent)
{
	if (percent >= 99)
		return -EINVAL;
	if (!on) {
		miu_wr(MIU_REG(BANK_ARB, 0x76), 0x0040);
	} else {
		miu_wr(DRAM_SIZE_CODE, miu_rd(DRAM_SIZE_CODE) & 0xF000);
		miu_wr(MIU_REG(BANK_ARB, 0x71), 0x001E);	/* the CPU's way and the groups' cut lengths */
		miu_wr(MIU_REG(BANK_ARB, 0x75), 0x8080);
		miu_wr(MIU_REG(BANK_ARB, 0x76), 0x4040);
		miu_wr(MIU_REG(BANK_ARB, 0x77), 0x0808);
		miu_wr(MIU_REG(BANK_ARB, 0x7C), 0xFFC0);
		miu_wr(MIU_REG(BANK_DIG, 0x5F), 0x4040);
		miu_wr(MIU_REG(BANK_DIG, 0x73), 0);
		miu_wr(MIU_REG(BANK_DIG, 0x72), percent * 5);
		miu_wr(MIU_REG(BANK_DIG, 0x71), 0);
		miu_bits(MIU_REG(BANK_DIG, 0x20), 0x0001, 0);	/* group 0 by fixed priority */
	}
	msys_miu_client_switch(!on);
	return 0;
}
EXPORT_SYMBOL(miu_set_bist);
