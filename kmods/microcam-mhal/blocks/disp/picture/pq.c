// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP picture: the picture-quality bin (§13) — its index read once at load, the source each output timing picks,
 * the register and SRAM tables of that source, the bin's picture values on the colour engine; the `pq` attribute.
 * The file format: docs/firmware/components/uboot.md §6.2.
 */
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/io.h>
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <mhal/core.h>
#include "picture.h"

#define RED(fmt, ...)	printk("\033[1;31m%s %d, " fmt "\033[m", ##__VA_ARGS__)
#define NOTE(fmt, ...)	printk(KERN_WARNING fmt, ##__VA_ARGS__)

#define LABEL		16		/* every indexed block starts with a 16-byte text label */
#define IP_INFO		0		/* the IP whose group per source names that source's output */
#define IP_PICTURE	1		/* the IP whose group per source holds the picture values */
#define NO_TABLE	0xFFFF
#define PK_SRAM_BANK	0x6F		/* 116F byte 0x20 bit 7: the peaking SRAM enable; output's DE follows it (§7.3) */
#define PK_SRAM_ADDR	0x20
#define PK_SRAM_BIT	0x80
#define COMMON		0xFFFE

enum { TAB_GENERAL = 50, TAB_COMB, TAB_SCALER, TAB_IHC = 64, TAB_ICC };	/* the other types have no writer here */
#define IHC_ENTRIES	0x441		/* 33 × 33, in four SRAMs one after the other */
#define ICC_ENTRIES	0x400
static const u16 ihc_part[4] = { 0x121, 0x110, 0x110, 0x100 };

/* where the bin's sections are (byte offsets in the image) and their counts */
static struct {
	const u8 *img;
	u16 n_ip, n_src, n_panels;
	u32 ip_info, skip, lut;		/* the IP records; the skip list's data; the panel's source table data */
	u16 panel, src;			/* current panel index and source */
	u16 sram_group[2];		/* the group the IHC and the ICC SRAM hold, NO_TABLE: unknown */
	bool manual;			/* the load type: no source follows the output timing */
	bool pk_sram;			/* the peaking SRAM enable, as the last scaler row to it set it */
	u8 (*outputs)[6];		/* per source {device 1?, interface, u16 width, u16 height} */
	u16 n_outputs;
} bin;

static u16 rd16(u32 at)
{
	return bin.img[at] | bin.img[at + 1] << 8;
}

static u32 rd32(u32 at)
{
	return rd16(at) | (u32)rd16(at + 2) << 16;
}

/* ---- the index (§6.2): the sections follow each other, each count read where the one before ends ---- */

static u32 skip_label_count(u32 at, u16 *n)
{
	*n = rd16(at + LABEL);
	return at + LABEL + 2;
}

static void bin_index(void)
{
	u16 rules, panels, x;
	u32 at;

	at = skip_label_count(0x30, &rules);
	panels = rd16(at);
	at += 2 + 14 * rules + 6 * rules * panels;		/* the G rules: none take part in loading */
	at = skip_label_count(at, &x);
	at += 12 * x;						/* the X rules: neither */
	at = skip_label_count(at, &x);
	bin.skip = rd32(at) + LABEL;
	at = skip_label_count(at + 4, &bin.n_ip);
	bin.ip_info = at;
	at = skip_label_count(at + 16 * bin.n_ip, &x);
	bin.lut = at;						/* the panels' source tables: count x, records here */
	bin.n_panels = bin.n_outputs = x;
}

/* a table: its rows, its row data, its group count and the group asked for */
struct pq_table {
	u16 type, rows, groups, group;
	u32 data;
};

/* the table index of an IP for a source, NO_TABLE past the panel's, the source's or the IP's count */
static u16 lut_index(u16 src, u16 ip)
{
	u32 rec = bin.lut + 8 * bin.panel;

	if (bin.panel >= bin.n_panels || src >= rd16(rec) || ip >= rd16(rec + 2))
		return NO_TABLE;
	return rd16(rd32(rec + 4) + LABEL + 2 * (src * rd16(rec + 2) + ip));
}

static bool table_of(u16 ip, u16 index, struct pq_table *t)
{
	u32 rec = bin.ip_info + 16 * ip;

	t->type = rd16(rec);
	if (index == NO_TABLE)
		return false;
	if (index == COMMON) {
		*t = (struct pq_table){ t->type, rd16(rec + 2), 1, 0, rd32(rec + 8) + LABEL };
	} else {
		t->rows = rd16(rec + 4);
		t->groups = rd16(rec + 6);
		t->group = index;
		t->data = rd32(rec + 12) + LABEL;
	}
	return t->rows && rd32(rec + (index == COMMON ? 8 : 12)) != 0xFFFFFFFF;
}

/* a table's values for its group, one byte per row, as many as fit */
static void table_values(const struct pq_table *t, u8 *out, u16 n)
{
	u16 r;

	for (r = 0; r < t->rows && r < n; r++)
		out[r] = bin.img[t->data + r * (3 + t->groups) + 3 + t->group];
}

/* ---- writing a table ---- */

static void riu16(u16 bank, u8 reg, u16 val, u16 mask)
{
	void __iomem *p = mhal_riu_direct(bank, reg);

	writew((readw(p) & ~mask) | (val & mask), p);
}

static void rows_write(const struct pq_table *t)
{
	u32 row;
	u16 r;

	for (r = 0; r < t->rows; r++) {
		void __iomem *p;
		u8 mask, addr;

		row = t->data + r * (3 + t->groups);
		addr = bin.img[row + 1];
		mask = bin.img[row + 2];
		p = mhal_riu_direct(0x1100 | bin.img[row], addr >> 1) + (addr & 1);
		writeb((readb(p) & ~mask) | (bin.img[row + 3 + t->group] & mask), p);
		if (t->type == TAB_SCALER && bin.img[row] == PK_SRAM_BANK && addr == PK_SRAM_ADDR && (mask & PK_SRAM_BIT))
			bin.pk_sram = bin.img[row + 3 + t->group] & PK_SRAM_BIT;
	}
}

bool disp_pic_pk_sram(void)
{
	return bin.pk_sram;
}

static void ihc_write(u32 at)
{
	int s, i;

	for (s = 0; s < 4; s++) {
		riu16(0x1169, 0x7C, 1, 0x0001);
		riu16(0x1169, 0x7C, s << 1, 0x0006);
		for (i = 0; i < ihc_part[s]; i++, at += 2) {
			riu16(0x1169, 0x7D, i, 0x01FF);
			riu16(0x1169, 0x7E, rd16(at), 0x01FF);
			riu16(0x1169, 0x7E, 0x8000, 0x8000);
		}
		riu16(0x1169, 0x7C, 0, 0x0001);
	}
}

static void icc_write(u32 at)
{
	int i;

	riu16(0x1169, 0x78, 1, 0x0001);
	for (i = 0; i < ICC_ENTRIES; i++, at += 2) {
		riu16(0x1169, 0x79, i, 0x03FF);
		riu16(0x1169, 0x7A, bin.img[at] | (bin.img[at + 1] & 1) << 8, 0x01FF);
		riu16(0x1169, 0x7A, 0x8000, 0x8000);
	}
	riu16(0x1169, 0x78, 0, 0x0001);
}

/* IHC and ICC: an SRAM is written only when it is to hold another group than it does */
static void table_write(const struct pq_table *t)
{
	u16 *held = &bin.sram_group[t->type == TAB_ICC];

	if (t->type == TAB_SCALER && t->group >= t->groups) {
		NOTE("[PQBin]IP_Info error: Scaler Reg Table\n");
		return;
	}
	if (t->type == TAB_GENERAL || t->type == TAB_SCALER) {
		rows_write(t);
	} else if ((t->type == TAB_IHC || t->type == TAB_ICC) && *held != t->group) {
		u32 at = t->data + t->group * t->rows;

		*held = t->group;
		if (t->type == TAB_IHC)
			ihc_write(at);
		else
			icc_write(at);
	}
}

static void sram_forget(void)
{
	memset(bin.sram_group, 0xFF, sizeof(bin.sram_group));
}

/* the tables of the current source, IP by IP, those the skip list names left out */
static void settings_load(void)
{
	struct pq_table t;
	u16 ip;

	if (!bin.img)
		return;
	NOTE("[PQ]QMIPtype_size=%d \n", bin.n_ip);
	for (ip = 0; ip < bin.n_ip; ip++) {
		if (rd16(bin.skip + 2 * ip))
			continue;
		if (table_of(ip, lut_index(bin.src, ip), &t))
			table_write(&t);
	}
}

/* ---- load (flag 1) ---- */

static void outputs_read(void)
{
	u32 rec = bin.lut + 8 * 0;
	struct pq_table t;
	u16 s;

	if (bin.n_outputs != 1) {
		NOTE("%s %d, PnlNum:%d more than 1\n", "MDrv_PQ_InitSourceTypeTable", 336, bin.n_outputs);
		bin.n_outputs = 0;
		return;
	}
	NOTE("SourceLUT %u, SourceNum=%u, IPNum=%u, Offset=%lx\n", 0, rd16(rec), rd16(rec + 2),
	     (unsigned long)rd32(rec + 4));
	bin.n_src = rd16(rec);
	kfree(bin.outputs);
	bin.outputs = kcalloc(bin.n_src, sizeof(*bin.outputs), GFP_KERNEL);
	if (!bin.outputs) {
		NOTE("%s %d, Allocate SrcTypeInfo Table Fail\n", "MDrv_PQ_InitSourceTypeTable", 1166);
		return;
	}
	for (s = 0; s < bin.n_src; s++)
		if (table_of(IP_INFO, lut_index(s, IP_INFO), &t))
			table_values(&t, bin.outputs[s], sizeof(*bin.outputs));
	if (bin.n_src)
		bin.src = bin.n_src - 1;	/* a load leaves the last source chosen */
}

/* every load starts here: the SRAMs' groups forgotten, panel 0 */
static void bin_start(void)
{
	sram_forget();
	NOTE("Start PQ Bin Init \n");
	bin.panel = 0;
}

static void bin_load(const u8 *img, u32 size)
{
	struct pq_table t;
	u16 ip;

	bin_start();
	NOTE("u8ID=%d \n", 0);
	bin.img = img;
	NOTE("\n BinStartaDDR ID%u=%lx \n", 0, (unsigned long)img);
	bin_index();
	for (ip = 0; ip < bin.n_ip; ip++)		/* the common tables; the SRAMs get theirs per source */
		if (table_of(ip, COMMON, &t) && t.type != TAB_IHC && t.type != TAB_ICC)
			table_write(&t);
	outputs_read();
}

/* ---- the bin's picture values (§13.3) ---- */

static s16 signed_of(u16 v)
{
	return v & 0x1000 ? -(s16)(v & 0x0FFF) : (s16)v;
}

/* half the distance between two curve points, rounded down */
static u16 half_gap(u16 a, u16 b)
{
	return (a > b ? a - b : b - a) / 2;
}

/* the bin's value per curve (§13.3): byte offsets in the IP_PICTURE values; the R / G / B gains are bytes 0–2 and
 * the YUV → RGB coefficients 11–28 */
static const u8 bin_at[CURVES] = {
	[CRV_BRI_R] = 3, [CRV_BRI_G] = 4, [CRV_BRI_B] = 5, [CRV_HUE] = 6, [CRV_SATURATION] = 7, [CRV_CONTRAST] = 8,
	[CRV_SHARP0] = 9, [CRV_SHARP1] = 10,
};

/* the bin's picture values for the current source become the device's PQ data, and each value the middle of its
 * curve: the point at 25 is half the 0-point's distance to it (a distance, not a point between them), the
 * one at 75 halfway to the 100-point, rounded towards the middle */
static void picture_take(u8 dev)
{
	struct pic_dev *p = &pic_devs[dev];
	u8 v[0x20] = { 0 };
	struct pq_table t;
	int k;

	if (bin.img && table_of(IP_PICTURE, lut_index(bin.src, IP_PICTURE), &t))
		table_values(&t, v, sizeof(v));
	p->pq_on = true;
	memcpy(p->pq.gain, v, 3);
	for (k = 0; k < 9; k++)
		p->pq.coef[k] = signed_of(get_unaligned_le16(v + 11 + 2 * k));
	for (k = CURVES - 1; k >= 0; k--) {
		u16 *pt = p->curve[k], mid = v[bin_at[k]];

		p->pq.at[k] = mid;
		pt[2] = mid;
		pt[1] = half_gap(mid, pt[0]);
		pt[3] = pt[4] > mid ? mid + half_gap(pt[4], mid) : mid - half_gap(pt[4], mid);
	}
}

void pic_pq_apply(u8 dev)
{
	struct pic_dev *p = &pic_devs[dev];
	struct pic_engine *g = eng(dev, pic_engine_of(dev));

	eng_set_yuv(g, YUV_USER, p->pq.coef);
	memcpy(g->gain, p->pq.gain, 3);
	pic_put(dev, p->pq.at);
	if (dev == 0)
		pic_sharpness(dev, p->pq.at[CRV_SHARP0], p->pq.at[CRV_SHARP1]);
}

/* ---- the source an output picks (§13.2) ---- */

static u8 intf_code(u32 intf)
{
	static const struct { u32 bit; u8 code; } codes[] = {
		{ 0x1, 1 }, { 0x4, 2 }, { 0x2, 3 }, { 0x100000, 4 }, { 0x40000, 5 }, { 0x80000, 6 }, { 0x10000, 7 },
		{ 0x20000, 8 }, { 0x200000, 9 }, { 0x400000, 10 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(codes); i++)
		if (intf & codes[i].bit)
			return codes[i].code;
	return 0;
}

/* the source for an output: of those for the same device, the first with the same interface and size, else the first
 * with the same size and no interface, else the first; NO_TABLE when none is for the device */
static u16 source_for(const u8 *key)
{
	u16 best = NO_TABLE, s;
	int rank = 0;

	for (s = 0; s < bin.n_src && rank < 3; s++) {
		const u8 *o = bin.outputs[s];
		int r;

		if (o[0] != key[0])
			continue;
		r = memcmp(o + 2, key + 2, 4) ? 1 : o[1] == key[1] ? 3 : o[1] == 0 ? 2 : 1;
		if (r > rank) {
			rank = r;
			best = s;
		}
	}
	return best;
}

void disp_pic_timing(struct disp_dev *d)
{
	u8 key[6] = { d->id == 1, intf_code(d->intf), d->t.hact, d->t.hact >> 8, d->t.vact, d->t.vact >> 8 };

	if (!bin.outputs)		/* no bin: nothing to take, the picture stays (manual or not) */
		return;
	if (!bin.manual)
		bin.src = source_for(key);
	picture_take(d->id);
	pic_pq_apply(d->id);
	settings_load();
}

/* ---- the entry (§13.1) ---- */

enum { PQ_LOAD = 1, PQ_SOURCE, PQ_PROCESS, PQ_LOAD_TYPE };

static bool word_given(const MHAL_DISP_PqConfig_t *c)
{
	if (c->size == 4 && c->data)
		return true;
	RED("Data Size(%d) is not correct:%x", "_HalDispIfGetInfoPqSet", 2609, c->size, (u32)(uintptr_t)c);
	return false;
}

int disp_pic_pq(struct disp_dev *d, const MHAL_DISP_PqConfig_t *c)
{
	u32 v;

	switch (c->flags) {
	case PQ_LOAD:
		if (!c->data || !c->size) {
			RED("pData=%p, Size:%ld\n", "_HalDispIfGetInfoPqSet", 2598, c->data, (long)c->size);
			return DISP_CFGERR;
		}
		bin_load(c->data, c->size);
		return DISP_OK;
	case PQ_SOURCE:
		if (!word_given(c))
			return DISP_CFGERR;
		v = *(u32 *)c->data;
		bin.src = v & 0xFFFF;
		if (bin.img && (v >> 16) < bin.n_outputs)
			bin.panel = v >> 16;
		picture_take(v >> 16);
		return DISP_OK;
	case PQ_PROCESS:
		if (!word_given(c) || !d)
			return DISP_CFGERR;
		if (*(u32 *)c->data) {		/* the picture data held, not the bin's for the source */
			settings_load();
			pic_pq_apply(d->id);
		}
		return DISP_OK;
	case PQ_LOAD_TYPE:
		if (!word_given(c))
			return DISP_CFGERR;
		bin.manual = *(u32 *)c->data;
		return DISP_OK;
	}
	RED("UnSupport Flag:%x", "_HalDispIfGetInfoPqSet", 2620, c->flags);
	return DISP_CFGERR;
}

/* the attribute as the log and the scripts know it: empty to read */
ssize_t disp_pic_pq_show(char *buf)
{
	return 0;
}

#define PQ_STATE_ASK	0x112233	/* the flag word that asks for the PQ state, as any other text does */

/*
 * "<file> <hex flag>" puts the flag to the PQ entry with no data. The entry's check refuses it with its own line, and
 * the attribute goes on to the flag's action as stock does: LOAD starts a load with no bin, so the SRAMs' groups are
 * forgotten and the sources read again from the bin held; SOURCE wants a word and does nothing; an unknown flag is
 * refused a second time. PROCESS and LOAD_TYPE take nothing: stock reads their word from the file's text and, for
 * PROCESS, a device handle it never set. The file is not read: nothing uses its text.
 * Any other text asks for the PQ state, which this chip keeps none of: an empty green line.
 */
ssize_t disp_pic_pq_store(const char *buf, size_t n)
{
	char *w[DISP_WORDS];
	MHAL_DISP_PqConfig_t c = { 0 };
	unsigned long flag;

	if (disp_cut_words(buf, w) != 2 || kstrtoul(w[1], 16, &flag) || flag == PQ_STATE_ASK) {
		printk("\033[1;32m\033[m");
		return n;
	}
	c.flags = flag;
	disp_pic_pq(NULL, &c);
	if (flag == PQ_LOAD) {
		bin_start();
		NOTE("MDrv_PQ_Init()  Error: idx:%d PQ_Bin_BufSize < 0 !!  \r\n", 0);
		outputs_read();
	} else if (flag < PQ_SOURCE || flag > PQ_LOAD_TYPE) {
		RED("UnSupport Flag:%x\n", "_HalDispIfSetPqSet", 2676, (u32)flag);
	}
	return n;
}
