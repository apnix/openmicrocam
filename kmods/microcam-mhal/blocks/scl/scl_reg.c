// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * How the SCL block writes the scaler's registers (mhal-scl-jpe-cmdq.md §3.2): straight to the RIU, or into the
 * inquire buffer that collects a frame's configuration (one entry per register, later writes merged into it) and
 * goes out with the frame, or into a frame list that is sent at once. A buffer or a list goes through the caller's
 * CMDQ when there is one, else to the RIU.
 */
#include <linux/io.h>
#include <linux/kernel.h>

#include "scl.h"

#define QUEUE_MAX	512
#define CMDQ_HEADROOM	10

static struct cq_reg_masked queue[QUEUE_MAX];
static u32 queue_n;
static bool queueing;

static void __iomem *riu(u32 addr)
{
	return (void __iomem *)(MHAL_RIU_VIRT_BASE + addr * 2);
}

u16 riu_r16(u32 addr)
{
	return readw(riu(addr));
}

void riu_w16(u32 addr, u16 val, u16 mask)
{
	if (mask != 0xffff)
		val = (readw(riu(addr)) & ~mask) | (val & mask);
	writew(val, riu(addr));
}

void riu_w32(u32 addr, u32 val)
{
	riu_w16(addr, val & 0xffff, 0xffff);
	riu_w16(addr + 2, val >> 16, 0xffff);
}

static void cmd_merge(struct cq_reg_masked *tab, u32 *n, u32 max, u32 addr, u16 val, u16 mask)
{
	u32 i;

	for (i = 0; i < *n; i++) {
		if (tab[i].addr == addr) {
			tab[i].value = (tab[i].value & ~mask) | (val & mask);
			tab[i].mask |= mask;
			return;
		}
	}
	if (*n == max) {
		pr_err("scl: register buffer full, %#x dropped\n", addr);
		return;
	}
	tab[*n].addr = addr;
	tab[*n].value = val & mask;
	tab[*n].mask = mask;
	(*n)++;
}

void reg_set_queueing(bool on)
{
	queueing = on;
}

bool reg_queueing(void)
{
	return queueing;
}

void reg_w16(u32 addr, u16 val, u16 mask)
{
	if (queueing)
		cmd_merge(queue, &queue_n, QUEUE_MAX, addr, val, mask);
	else
		riu_w16(addr, val, mask);
}

void reg_w32(u32 addr, u32 val)
{
	reg_w16(addr, val & 0xffff, 0xffff);
	reg_w16(addr + 2, val >> 16, 0xffff);
}

/* Send n commands: through the CMDQ, waiting for room, or to the RIU one by one. */
static void cmds_send(struct cq_iface *q, struct cq_reg_masked *c, u32 n)
{
	u32 i;

	if (q) {
		while (!q->check_avail(q, n + CMDQ_HEADROOM))
			;
		q->write_mask_multi(q, c, n);
		return;
	}
	for (i = 0; i < n; i++)
		riu_w16(c[i].addr, c[i].value, c[i].mask);
}

void reg_queue_send(struct cq_iface *q)
{
	cmds_send(q, queue, queue_n);
	queue_n = 0;
}

void reg_queue_drop(void)
{
	queue_n = 0;
}

u32 reg_queue_len(void)
{
	return queue_n;
}

const struct cq_reg_masked *reg_queue_entries(void)
{
	return queue;
}

/* A frame list keeps every write as it comes: the CMDQ runs them in order. */
void flist_add(struct scl_list *l, u32 addr, u16 val, u16 mask)
{
	if (l->n == l->max) {
		pr_err("scl: frame list full, %#x dropped\n", addr);
		return;
	}
	l->c[l->n].addr = addr;
	l->c[l->n].value = val & mask;
	l->c[l->n].mask = mask;
	l->n++;
}

void flist_send(struct scl_list *l, struct cq_iface *q)
{
	cmds_send(q, l->c, l->n);
	l->n = 0;
}
