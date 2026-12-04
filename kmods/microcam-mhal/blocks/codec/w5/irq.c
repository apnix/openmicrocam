// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "w5": one pass of the interrupt decode (§3.2): which reason is served, which instance register names its
 * instance, which of that register's three slots, and the acknowledge of that slot and of the reason.
 */
#include <linux/io.h>
#include <mhal/core.h>
#include "w5_priv.h"

#define BRIDGE_BANK	0x1629
#define BRIDGE_PULSE	0x23

/* the registers that name instances, all four read at a pending pass */
enum { BS_INST, DONE_INST, PARTIAL_INST, OTHER_INST, INST_REGS };
static const u16 inst_reg[INST_REGS] = { 0x1e4, 0x1e8, 0x1f0, 0x1fc };

/* the reasons in the order a pass serves them, each with the register that names its instance */
static const struct { u32 reason; u8 inst; } order[] = {
	{ W5_IRQ_BS,		BS_INST },
	{ W5_IRQ_PARTIAL,	PARTIAL_INST },
	{ W5_IRQ_QUEUE_DONE,	DONE_INST },
	{ W5_IRQ_INIT_SEQ,	DONE_INST },
	{ W5_IRQ_PIC,		DONE_INST },
	{ W5_IRQ_SET_PARAM,	DONE_INST },
	{ W5_IRQ_LOW_LATENCY,	OTHER_INST },
};

#define SLOT_VALID(s)	(1u << (24 + (s)))
#define SLOT_INDEX(v, s) (((v) >> (8 * (s))) & 0xff)
#define SLOT_SHIFT	28

void w5_bridge_pulse(void)
{
	void __iomem *r = mhal_riu_direct(BRIDGE_BANK, BRIDGE_PULSE);

	writew(readw(r) | 1, r);
	writew(readw(r) & ~1, r);
}

int w5_irq_take(struct w5_irq *q)
{
	u32 inst[INST_REGS];
	unsigned int i;
	int n, s;

	q->status = w5_rd(H_INT_STS);
	q->reason = q->all = q->inst_reg = q->inst_word = 0;
	q->slot = q->idx = -1;
	if (!q->status)
		return 0;
	q->all = w5_rd(H_VINT_REASON);
	for (n = 0; n < INST_REGS; n++)
		inst[n] = w5_rd(inst_reg[n]);
	for (i = 0; i < ARRAY_SIZE(order) && !(q->all & order[i].reason); i++)
		;
	if (i == ARRAY_SIZE(order)) {
		/* a reason the table does not name: all of it is served, the index from the other register, no slot */
		q->reason = q->all;
		q->inst_reg = inst_reg[OTHER_INST];
		q->inst_word = inst[OTHER_INST];
		q->idx = q->inst_word & 0x1f;
		return 1;
	}
	q->reason = order[i].reason;
	q->inst_reg = inst_reg[order[i].inst];
	q->inst_word = inst[order[i].inst];
	for (s = 0; s < 3; s++)
		if (q->inst_word & SLOT_VALID(s)) {
			q->slot = s;
			q->idx = SLOT_INDEX(q->inst_word, s);
			return 1;
		}
	q->idx = 0;		/* no valid slot: the pass is reported for index 0 (§3.2 step 3) */
	return 1;
}

void w5_irq_ack(const struct w5_irq *q)
{
	u32 v;

	if (q->slot < 0)
		return;
	v = q->inst_word & ~(3u << SLOT_SHIFT) & ~SLOT_VALID(q->slot);
	v |= 0xffu << (8 * q->slot) | (u32)q->slot << SLOT_SHIFT;
	w5_wr(q->inst_reg, v);
}

void w5_irq_done(const struct w5_irq *q)
{
	w5_wr(H_VINT_REASON_CLR, q->reason);
	w5_wr(H_VINT_CLEAR, 1);
}
