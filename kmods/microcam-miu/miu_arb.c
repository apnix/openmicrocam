// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — the arbiter: who of the MIU's clients is served when, and the files of miu_arb0 that show and
 * change it.
 *
 * Clients come in four groups of 16 members (client id = group × 16 + member). Inside a group the arbiter serves
 * members by fixed priority or in turn, each for a burst of requests; two flow-control counters per group can hold
 * one or two members back to one burst per period. Each group has its registers in bank 0x1012 and four more in
 * 0x1013 (three extra burst lengths and, per member, which of the four lengths it gets); one register orders the
 * groups among themselves.
 *
 * The files keep the stock kernel's names, input and text: one client and one group are picked first (files
 * `client`, `group`), the others act on them.
 */
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "miu.h"

#define GROUPS			4
#define MEMBERS			16

/* A group's registers, bank 0x1012 from 0x20 + 0x10 × group. */
#define GROUP_REG(g, off)	MIU_REG(BANK_DIG, 0x20 + 0x10 * (g) + (off))
#define G_CFG			0x0
#define G_BURST			0x1	/* 15:8 the group's burst, 7:0 a member's */
#define G_FLOW(k)		(0xA + (k))	/* 15:8 the period, 7:4 and 3:0 the two members it holds back */
#define G_PRIO			0xC	/* a bit per member */
#define G_NOLIMIT		0xE	/* a bit per member: no burst limit */
/* The group's extra burst lengths and their choice per member, bank 0x1013 from 0x30 + 4 × group. */
#define EXTRA_REG(g, off)	MIU_REG(BANK_MMU, 0x30 + 4 * (g) + (off))
#define E_BURST23		0	/* 7:0 length 1, 15:8 length 2 */
#define E_BURST4		1	/* 7:0 length 3 */
#define E_SEL(h)		(2 + (h))	/* two bits per member, members 0–7, then 8–15 */
#define OUTER_CFG		MIU_REG(BANK_DIG, 0x7F)

/* cfg bits */
#define TAKE_TURNS		0x0001
#define MEMBER_LIMIT		0x0004
#define GROUP_LIMIT		0x0008
#define FLOW_ON(k)		(0x0100 << (k))
/* OUTER_CFG bits */
#define OUTER_FIXED		0x0100
#define OUTER_TURNS		0x1000

struct arb_group {
	u16 cfg, burst, flow[2], prio, nolimit;
};

struct arb_extra {
	u16 burst23, burst4, sel[2];
};

/* What the kernel sets at boot and on resume; the stock image's own values, not the OpenIPC i6c kernel source's. */
static const struct {
	struct arb_group group[GROUPS];
	struct arb_extra extra[GROUPS];
	u16 outer;
} boot_policy = {
	.group = {
		{ .cfg = 0x811D, .burst = 0x1008, .flow = { 0xFF22 }, .prio = 0x1000 },	/* BDMA held back */
		{ .cfg = 0x801D, .burst = 0x2010 },
		{ .cfg = 0x811D, .burst = 0x4020, .flow = { 0xFF88 }, .prio = 0xFFFC },	/* RDMA_DIP held back */
		{ .cfg = 0x801D, .burst = 0x2010, .prio = 0xFFFD },
	},
	.extra = {
		[0 ... GROUPS - 1] = { .burst23 = 0x2010, .burst4 = 0x0040 },
	},
	.outer = 0x9000,
};

/* What the files picked: one client, one group, the dump's form. */
static u8 picked_client, picked_group, dump_form;

static void group_read(int g, struct arb_group *gr)
{
	gr->cfg = miu_rd(GROUP_REG(g, G_CFG));
	gr->burst = miu_rd(GROUP_REG(g, G_BURST));
	gr->flow[0] = miu_rd(GROUP_REG(g, G_FLOW(0)));
	gr->flow[1] = miu_rd(GROUP_REG(g, G_FLOW(1)));
	gr->prio = miu_rd(GROUP_REG(g, G_PRIO));
	gr->nolimit = miu_rd(GROUP_REG(g, G_NOLIMIT));
}

static void extra_read(int g, struct arb_extra *ex)
{
	ex->burst23 = miu_rd(EXTRA_REG(g, E_BURST23));
	ex->burst4 = miu_rd(EXTRA_REG(g, E_BURST4));
	ex->sel[0] = miu_rd(EXTRA_REG(g, E_SEL(0)));
	ex->sel[1] = miu_rd(EXTRA_REG(g, E_SEL(1)));
}

void miu_arb_load_policy(void)
{
	int g;

	for (g = 0; g < GROUPS; g++) {
		const struct arb_group *gr = &boot_policy.group[g];
		const struct arb_extra *ex = &boot_policy.extra[g];

		miu_wr(GROUP_REG(g, G_CFG), gr->cfg);
		miu_wr(GROUP_REG(g, G_BURST), gr->burst);
		miu_wr(GROUP_REG(g, G_FLOW(0)), gr->flow[0]);
		miu_wr(GROUP_REG(g, G_FLOW(1)), gr->flow[1]);
		miu_wr(GROUP_REG(g, G_PRIO), gr->prio);
		miu_wr(GROUP_REG(g, G_NOLIMIT), gr->nolimit);
		miu_wr(EXTRA_REG(g, E_BURST23), ex->burst23);
		miu_wr(EXTRA_REG(g, E_BURST4), ex->burst4);
		miu_wr(EXTRA_REG(g, E_SEL(0)), ex->sel[0]);
		miu_wr(EXTRA_REG(g, E_SEL(1)), ex->sel[1]);
	}
	miu_wr(OUTER_CFG, boot_policy.outer | MIU_TV_TOOL);
}

/* The burst a member gets when the group limits members (0: none). */
static unsigned int member_burst(const struct arb_group *gr, const struct arb_extra *ex, unsigned int m)
{
	if (!(gr->cfg & MEMBER_LIMIT) || gr->nolimit & BIT(m))
		return 0;
	switch (ex->sel[m / 8] >> (m % 8 * 2) & 3) {
	case 1:
		return ex->burst23 & 0xFF;
	case 2:
		return ex->burst23 >> 8;
	case 3:
		return ex->burst4 & 0xFF;
	}
	return gr->burst & 0xFF;
}

static unsigned int flow_member(u16 flow, int i)
{
	return flow >> (4 * i) & 0xF;
}

/* The counter that holds member m back, or -1. */
static int flow_of(const struct arb_group *gr, unsigned int m)
{
	int k;

	for (k = 0; k < 2; k++)
		if (gr->cfg & FLOW_ON(k) && (flow_member(gr->flow[k], 0) == m || flow_member(gr->flow[k], 1) == m))
			return k;
	return -1;
}

/* Let member m go; a counter left with no member is switched off. */
static void flow_drop(struct arb_group *gr, unsigned int m)
{
	int k;

	for (k = 0; k < 2; k++) {
		u16 f = gr->flow[k];
		unsigned int a = flow_member(f, 0), b = flow_member(f, 1);

		if (!(gr->cfg & FLOW_ON(k)))
			continue;
		if (a == m && b == m) {
			gr->flow[k] = 0;
			gr->cfg &= ~FLOW_ON(k);
		} else if (a == m) {
			gr->flow[k] = (f & ~0xF) | b;
		} else if (b == m) {
			gr->flow[k] = (f & ~0xF0) | a << 4;
		}
	}
}

/* Hold member m back: beside the one member of a counter with the same period, else on a free counter. */
static int flow_add(struct arb_group *gr, unsigned int m, u8 period)
{
	int k;

	for (k = 0; k < 2; k++) {
		u16 f = gr->flow[k];

		if (gr->cfg & FLOW_ON(k) && f >> 8 == period && flow_member(f, 0) == flow_member(f, 1)) {
			gr->flow[k] = (f & ~0xF0) | m << 4;
			return 0;
		}
	}
	for (k = 0; k < 2; k++)
		if (!(gr->cfg & FLOW_ON(k))) {
			gr->flow[k] = period << 8 | m << 4 | m;
			gr->cfg |= FLOW_ON(k);
			return 0;
		}
	pr_err("miu_arb: both flow-control counters of the group are taken (period %d)\n", period);
	return -EBUSY;
}

/* --- The files --- */

#define GREEN			"\x1b[1;32m"
#define CYAN			"\x1b[1;36m"
#define PLAIN			"\x1b[0m"
#define emit(...)		(len += scnprintf(buf + len, PAGE_SIZE - len, __VA_ARGS__))

static ssize_t client_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned long id = simple_strtoul(buf, NULL, 10);

	if (id < GROUPS * MEMBERS && miu_bw_name(id))
		picked_client = id;
	else
		pr_err("miu_arb: %d is not a client\n", (int)id);
	return count;
}

static ssize_t group_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned long g = simple_strtoul(buf, NULL, 10);

	if (g < GROUPS)
		picked_group = g;
	else
		pr_err("miu_arb: %d is not a group (0-3)\n", (int)g);
	return count;
}

/* The client table, a group to a column; `mark` says which entries to show in green. */
static ssize_t client_table(char *buf, bool (*mark)(unsigned int id))
{
	unsigned int m, g;
	ssize_t len = 0;

	for (g = 0; g < GROUPS; g++)
		emit("ID:IP_name\t");
	emit("\n");
	for (m = 0; m < MEMBERS; m++) {
		for (g = 0; g < GROUPS; g++) {
			unsigned int id = g * MEMBERS + m;
			const char *name = miu_bw_name(id);
			bool on = mark(id);

			if (on && name)
				emit(GREEN "%3d:" MIU_NAME_FMT "\t" PLAIN, id, name);
			else if (on)
				emit(GREEN "%3d:       \t" PLAIN, id);
			else if (name)
				emit("%2d:" MIU_NAME_FMT "\t", id, name);
			else
				emit("%2d:       \t", id);
		}
		emit("\n");
	}
	return len;
}

static bool is_picked_client(unsigned int id)
{
	return id == picked_client;
}

static bool in_picked_group(unsigned int id)
{
	return id / MEMBERS == picked_group;
}

static ssize_t client_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return client_table(buf, is_picked_client);
}

static ssize_t group_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return client_table(buf, in_picked_group);
}

static ssize_t group_burst_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned long burst = simple_strtoul(buf, NULL, 10);
	unsigned int g = picked_group;
	struct arb_group gr;

	pr_info("miu_arb: group %d burst %d\n", g, (int)burst);
	group_read(g, &gr);
	if (burst)
		gr.cfg |= GROUP_LIMIT;
	else
		gr.cfg &= ~GROUP_LIMIT;
	gr.burst = (gr.burst & 0xFF) | burst << 8;
	miu_wr(GROUP_REG(g, G_CFG), gr.cfg);
	miu_wr(GROUP_REG(g, G_BURST), gr.burst);
	return count;
}

static ssize_t group_burst_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int g = picked_group;
	struct arb_group gr;

	group_read(g, &gr);
	return scnprintf(buf, PAGE_SIZE, "Group %d burst: %d\n", g, gr.cfg & GROUP_LIMIT ? gr.burst >> 8 : 0);
}

/* "<n> <burst>": the member burst on (burst ≠ 0) and length n (0: the group's member burst, 1–3 the extra ones). */
static ssize_t group_member_burst_store(struct device *dev, struct device_attribute *attr, const char *buf,
					size_t count)
{
	const char *f = miu_field(buf, 1);
	unsigned int n = simple_strtoul(buf, NULL, 10), burst = f ? simple_strtoul(f, NULL, 10) : 0;
	unsigned int g = picked_group;
	struct arb_group gr;
	struct arb_extra ex;

	pr_info("miu_arb: group %d member burst %d at length %d\n", g, burst, n);
	group_read(g, &gr);
	extra_read(g, &ex);
	if (!burst) {
		miu_wr(GROUP_REG(g, G_CFG), gr.cfg & ~MEMBER_LIMIT);
		return count;
	}
	miu_wr(GROUP_REG(g, G_CFG), gr.cfg | MEMBER_LIMIT);
	if (n == 0)
		miu_wr(GROUP_REG(g, G_BURST), (gr.burst & 0xFF00) | burst);
	else if (n == 1)
		miu_wr(EXTRA_REG(g, E_BURST23), (ex.burst23 & 0xFF00) | burst);
	else if (n == 2)
		miu_wr(EXTRA_REG(g, E_BURST23), (ex.burst23 & 0xFF) | burst << 8);
	else if (n == 3)
		miu_wr(EXTRA_REG(g, E_BURST4), (ex.burst4 & 0xFF00) | burst);
	return count;
}

static ssize_t group_member_burst_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int g = picked_group;
	struct arb_group gr;
	struct arb_extra ex;

	group_read(g, &gr);
	extra_read(g, &ex);
	if (!(gr.cfg & MEMBER_LIMIT))
		return scnprintf(buf, PAGE_SIZE, "Group %d member burst: %d\n", g, 0);
	return scnprintf(buf, PAGE_SIZE, "Group %d member burst: %d %d %d %d\n", g, gr.burst & 0xFF,
			 ex.burst23 & 0xFF, ex.burst23 >> 8, ex.burst4 & 0xFF);
}

static ssize_t client_nolimit_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned long unlimited = simple_strtoul(buf, NULL, 10);
	unsigned int id = picked_client, g = id / MEMBERS;
	struct arb_group gr;

	pr_info("miu_arb: client %d %s\n", id, unlimited ? "without a burst limit" : "under the member burst limit");
	group_read(g, &gr);
	if (unlimited)
		gr.nolimit |= BIT(id % MEMBERS);
	else
		gr.nolimit &= ~BIT(id % MEMBERS);
	if (!(gr.cfg & MEMBER_LIMIT) && unlimited)
		pr_warn("miu_arb: group %d limits no member burst, client %d had no limit already\n", g, id);
	else if (!(gr.cfg & MEMBER_LIMIT))
		pr_warn("miu_arb: group %d limits no member burst to put client %d under\n", g, id);
	miu_wr(GROUP_REG(g, G_NOLIMIT), gr.nolimit);
	return count;
}

static ssize_t client_nolimit_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int id = picked_client;
	struct arb_group gr;
	struct arb_extra ex;

	group_read(id / MEMBERS, &gr);
	extra_read(id / MEMBERS, &ex);
	return scnprintf(buf, PAGE_SIZE, "Client %d burst length: %d, (0: no-limited)\n", id,
			 member_burst(&gr, &ex, id % MEMBERS));
}

/* Which of the four burst lengths the client gets, 1–3; 0 is not taken (as the stock kernel). */
static ssize_t client_max_mbr_serv_idx_store(struct device *dev, struct device_attribute *attr, const char *buf,
					     size_t count)
{
	unsigned long n = simple_strtoul(buf, NULL, 10);
	unsigned int id = picked_client, m = id % MEMBERS, shift = m % 8 * 2;
	struct arb_extra ex;

	pr_info("miu_arb: client %d takes burst length %d\n", id, (int)n);
	if (!n || n > 3)
		return count;
	extra_read(id / MEMBERS, &ex);
	miu_wr(EXTRA_REG(id / MEMBERS, E_SEL(m / 8)), (ex.sel[m / 8] & ~(3 << shift)) | n << shift);
	return count;
}

static ssize_t client_max_mbr_serv_idx_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int id = picked_client, m = id % MEMBERS;
	struct arb_extra ex;

	extra_read(id / MEMBERS, &ex);
	return scnprintf(buf, PAGE_SIZE, "Client %d max member service index: %d\n", id,
			 ex.sel[m / 8] >> (m % 8 * 2) & 3);
}

static ssize_t client_priority_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	bool high = simple_strtoul(buf, NULL, 10) != 0;
	unsigned int id = picked_client, g = id / MEMBERS;
	u16 prio;

	pr_info("miu_arb: client %d priority %d\n", id, high);
	prio = miu_rd(GROUP_REG(g, G_PRIO)) & ~BIT(id % MEMBERS);
	miu_wr(GROUP_REG(g, G_PRIO), prio | high << (id % MEMBERS));
	return count;
}

static ssize_t client_priority_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int id = picked_client;

	return scnprintf(buf, PAGE_SIZE, "Client %d priority: %d\n", id,
			 miu_rd(GROUP_REG(id / MEMBERS, G_PRIO)) >> (id % MEMBERS) & 1);
}

/* "1 <period>" holds the picked client back to one burst per period (1–255); "0" lets it go. */
static ssize_t client_flowctrl_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int id = picked_client, g = id / MEMBERS, m = id % MEMBERS;
	const char *f = miu_field(buf, 1);
	unsigned long on = simple_strtoul(buf, NULL, 10), period = 0;
	struct arb_group gr;
	int k, old;

	if (!id || !miu_bw_name(id)) {
		pr_err("miu_arb: client %d cannot be held back; pick one with echo <id> > client\n", id);
		return count;
	}
	if (on) {
		period = f ? simple_strtoul(f, NULL, 10) : 0;
		if (f && (period < 1 || period > 255))
			pr_err("miu_arb: period %d is not in 1-255\n", (int)period);
		if (period < 1 || period > 255) {
			pr_err("miu_arb: use echo 1 <period> > client_flowctrl, or echo 0\n");
			return count;
		}
	}
	group_read(g, &gr);
	k = flow_of(&gr, m);
	old = k < 0 ? -1 : gr.flow[k] >> 8;
	flow_drop(&gr, m);
	if (on && flow_add(&gr, m, period) && old >= 0)
		flow_add(&gr, m, old);		/* no free counter: back to the old period */
	miu_wr(GROUP_REG(g, G_CFG), gr.cfg);
	miu_wr(GROUP_REG(g, G_FLOW(0)), gr.flow[0]);
	miu_wr(GROUP_REG(g, G_FLOW(1)), gr.flow[1]);
	return count;
}

static ssize_t client_flowctrl_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int g, k, i;
	ssize_t len = 0;

	emit("Flow Control:\n");
	emit("echo [id] > client\n");
	emit("enable:  echo 1 [period] > client_flowctrl\n");
	emit("disable: echo 0 > client_flowctrl\n");
	emit("\nNum:IP_name\t[period]\n");
	for (g = 0; g < GROUPS; g++) {
		struct arb_group gr;

		group_read(g, &gr);
		for (k = 0; k < 2; k++) {
			if (!(gr.cfg & FLOW_ON(k)))
				continue;
			for (i = 0; i < 2; i++) {
				unsigned int id = g * MEMBERS + flow_member(gr.flow[k], i);

				if (i && flow_member(gr.flow[k], 0) == flow_member(gr.flow[k], 1))
					break;
				if (miu_bw_name(id))
					emit("%3d:" MIU_NAME_FMT "\t[  0x%02X]\n", id, miu_bw_name(id), gr.flow[k] >> 8);
			}
		}
	}
	return len;
}

static ssize_t dump_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned long form = simple_strtoul(buf, NULL, 10);

	if (form < 2)
		dump_form = form;
	else
		pr_err("miu_arb: dump form %d: 0 text, 1 registers\n", (int)form);
	return count;
}

static ssize_t dump_text(char *buf, ssize_t len)
{
	u16 outer = miu_rd(OUTER_CFG);
	unsigned int g, k, m;

	for (g = 0; g < GROUPS; g++) {
		struct arb_group gr;
		struct arb_extra ex;

		group_read(g, &gr);
		extra_read(g, &ex);
		emit(CYAN "==== Group %d ================================\n" PLAIN, g);
		emit(" Outer-Prio: ");
		if (outer & OUTER_TURNS)
			emit("Round-Robin\n");
		else if (outer & OUTER_FIXED)
			emit("%d\n", g ? 4 : 0);	/* the stock kernel's numbers, not the group's priority */
		emit(" Inner-Prio: %s\n", gr.cfg & TAKE_TURNS ? "Round-Robin" : "Fix priority");
		emit(" Burst     : %d\n", gr.cfg & GROUP_LIMIT ? gr.burst >> 8 : 0);
		for (k = 0; k < 2; k++) {
			emit(" FlowCtrl%d : ", k);
			if (!(gr.cfg & FLOW_ON(k))) {
				emit("None\n");
				continue;
			}
			for (m = 0; m < 2; m++) {
				const char *name = miu_bw_name(g * MEMBERS + flow_member(gr.flow[k], m));

				if (name)
					emit(MIU_NAME_FMT ", ", name);
			}
			emit("Preiod 0x%02X\n", gr.flow[k] >> 8);
		}
		emit(CYAN "---------------------------------------------\n" PLAIN);
		emit("Id:Client\tBurst\tPriority\n");
		for (m = 0; m < MEMBERS; m++) {
			const char *name = miu_bw_name(g * MEMBERS + m);

			if (name)
				emit("%2d:" MIU_NAME_FMT "\t%d\t%d\n", g * MEMBERS + m, name, member_burst(&gr, &ex, m),
				     gr.cfg & TAKE_TURNS ? gr.prio >> m & 1 : 0xFF);
		}
	}
	return len;
}

/* The registers as a policy table the C source can take. */
static ssize_t dump_regs(char *buf, ssize_t len)
{
	unsigned int g;

	emit("    // miu%d\n", 0);
	emit("    {\n");
	for (g = 0; g < GROUPS; g++) {
		struct arb_group gr;

		group_read(g, &gr);
		emit("        {   // group %d\n", g);
		emit("            .cfg = 0x%04X,\n", gr.cfg);
		emit("            .burst = 0x%04X,\n", gr.burst);
		emit("            .flowctrl0 = 0x%04X,\n", gr.flow[0]);
		emit("            .flowctrl1 = 0x%04X,\n", gr.flow[1]);
		emit("            .mbr_priority = 0x%04X,\n", gr.prio);
		emit("            .mbr_nolimit = 0x%04X,\n", gr.nolimit);
		emit("        },\n");
	}
	for (g = 0; g < GROUPS; g++) {
		struct arb_extra ex;

		extra_read(g, &ex);
		emit("        {   // group %d\n", g);
		emit("            .burst_23 = 0x%04X,\n", ex.burst23);
		emit("            .burst_4 = 0x%04X,\n", ex.burst4);
		emit("            .mbr_sel0 = 0x%04X,\n", ex.sel[0]);
		emit("            .mbr_sel1 = 0x%04X,\n", ex.sel[1]);
		emit("        },\n");
	}
	emit("    },\n");
	emit("    .cfg = 0x%04X,\n", miu_rd(OUTER_CFG));
	return len;
}

static ssize_t dump_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	ssize_t len = 0;

	emit("Dump Settings:\n");
	emit("text: echo 0 > dump\n");
	emit("reg : echo 1 > dump\n\n");
	return dump_form ? dump_regs(buf, len) : dump_text(buf, len);
}

static DEVICE_ATTR_RW(client);
static DEVICE_ATTR_RW(group);
static DEVICE_ATTR_RW(group_burst);
static DEVICE_ATTR_RW(group_member_burst);
static DEVICE_ATTR_RW(client_nolimit);
static DEVICE_ATTR_RW(client_max_mbr_serv_idx);
static DEVICE_ATTR_RW(client_priority);
static DEVICE_ATTR_RW(client_flowctrl);
static DEVICE_ATTR_RW(dump);

struct device_attribute *const miu_arb_files[] = {
	&dev_attr_client, &dev_attr_group, &dev_attr_group_burst, &dev_attr_group_member_burst,
	&dev_attr_client_nolimit, &dev_attr_client_max_mbr_serv_idx, &dev_attr_client_priority,
	&dev_attr_client_flowctrl, &dev_attr_dump, NULL
};
