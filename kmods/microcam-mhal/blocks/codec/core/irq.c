// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "core" of the codec group: the interrupt entry, one pass of the interrupt (codec.h «interrupt»), the consumer's
 * callbacks, and the reset / resume handshake between the two sides. Spec: mhal-vcodec.md §3.1, §3.2, §9.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/string.h>
#include <linux/atomic.h>
#include "core_priv.h"

#define BRIDGE_REG(r)	((void __iomem *)(0xFD000000UL + (0x1629u << 9) + ((r) << 2)))
#define VPU_HOLD	0xfe	/* bridge 0x21: the bits that hold the VPU's ports */
#define EV_RESET	8	/* the event kind of reason 0x1000: it goes to the reset channel */

/* the reset channel's phases (codec.h struct codec_reset) */
enum { PH_OTHER = 1, PH_OWNER = 2, PH_ASK = 3, PH_GO = 4, PH_UP = 5 };

int codec_irq_run(bool polling, struct codec_event *rec)
{
	struct w5_irq q;
	enum codec_side side;
	void *owner;
	int ret;

	w5_bridge_pulse();
	w5_op_begin(-1);		/* the window lock only */
	if (!w5_irq_take(&q)) {
		w5_op_end();
		return -ENOENT;
	}
	owner = w5_inst_owner(q.idx, &side);
	if (!owner) {
		w5_op_end();
		pr_err("codec: irq reason %#x, no instance %d\n", q.reason, q.idx);
		return -ENODEV;
	}
	w5_irq_ack(&q);
	ret = side == CODEC_ENC ? venc_on_irq(owner, &q, rec) : vdec_on_irq(owner, &q, rec);
	if (ret >= 0 && rec->kind == EV_RESET)
		cc.side[side].recover = true;
	w5_irq_done(&q);
	w5_op_end();
	return ret < 0 ? ret : side;
}

static void tell(enum codec_side s, u32 irq, u32 phase, void *owner, struct codec_reset *r)
{
	struct codec_consumer *c = &cc.side[s].cons;

	r->phase = phase;
	r->owner = owner;
	if (c->reset)
		c->reset(irq, r);
}

irqreturn_t codec_irq_entry(int irq, void *data)
{
	struct codec_event rec;
	struct codec_reset r;
	int s, d;

	if (data != &cc || irq != cc.irq)
		return IRQ_NONE;
	atomic_set(&cc.in_isr, 1);
	s = codec_irq_run(false, &rec);
	if (s >= 0 && rec.kind == EV_RESET) {
		/* each side whose device is up, the encoder's first; the owner's side as PH_OWNER */
		for (d = CODEC_ENC; d < CODEC_SIDES; d++)
			if (codec_dev_up(d))
				tell(d, irq, d == s ? PH_OWNER : PH_OTHER, rec.owner, &r);
	} else if (s >= 0 && codec_dev_up(s) && cc.side[s].cons.event) {
		cc.side[s].cons.event(irq, &rec);
	}
	atomic_set(&cc.in_isr, 0);
	return IRQ_HANDLED;
}

static bool may_ask(enum codec_side other)
{
	return cc.ask_other && cc.side[other].cons.reset && codec_side_has_inst(other);
}

/* 0 done, 1 retry: the other side was asked and did not answer, 2 the interrupt pass did not end */
int codec_reset_pre(enum codec_side s)
{
	enum codec_side other = !s;
	struct codec_reset r;
	bool asked = false;
	int t;

	if (atomic_inc_return(&cc.pre_count) < 2 && may_ask(other)) {
		tell(other, cc.irq, PH_ASK, NULL, &r);
		if (r.phase != PH_GO)
			return 1;
		cc.ask_other = false;
		asked = true;
	}
	w5_reset_begin();
	w5_bridge_pulse();
	writew(0xff, BRIDGE_REG(0x22));
	writew(readw(BRIDGE_REG(0x21)) | VPU_HOLD, BRIDGE_REG(0x21));
	for (t = 0; atomic_read(&cc.in_isr); t++) {
		if (t == 100) {
			pr_err("codec: pre-reset: the interrupt pass did not end in 100 ms\n");
			return 2;
		}
		msleep(1);
	}
	codec_clocks_off();
	codec_vpu_down();
	if (asked)
		tell(other, cc.irq, PH_GO, NULL, &r);
	return 0;
}

/* 0 done, 1 retry, 2 busy */
int codec_reset_post(enum codec_side s)
{
	enum codec_side other = !s;
	struct codec_reset r;
	bool told = !cc.ask_other && cc.side[other].cons.reset && codec_side_has_inst(other);

	if (venc_busy() || vdec_busy())
		return 2;
	if (atomic_inc_return(&cc.post_count) < 2 && cc.ask_other && codec_side_has_inst(other))
		return 1;
	codec_clocks_on();
	w5_bridge_pulse();
	codec_preset();
	if (codec_fw_load(&cc.side[s]))
		return 2;
	if (told)
		tell(other, cc.irq, PH_UP, NULL, &r);
	/* a new reset round may begin */
	atomic_set(&cc.post_count, 0);
	atomic_set(&cc.pre_count, 0);
	return 0;
}

void codec_resume(void)
{
	struct codec_reset r;
	int s;

	w5_sw_reset();
	for (s = 0; s < CODEC_SIDES; s++) {
		memset(&r, 0, sizeof(r));
		if (cc.side[s].cons.reset)
			cc.side[s].cons.reset(cc.irq, &r);
	}
}
