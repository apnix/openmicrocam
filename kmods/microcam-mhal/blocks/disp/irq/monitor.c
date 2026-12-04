/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP irq: the DAC frame-lock monitor (§9.5), one frame of it at each VDE fall of a device. While the frame lock
 * of the device is on (1172:3F), each frame is locked, locked with an AFF error, or out of lock. A run of bad frames
 * longer than the tolerance mutes the DAC (145B:15) and widens the tolerance; a run longer than the wide one resets
 * the synthesizer (145B:01), and the next frame releases it. A long run of locked frames narrows the tolerance again
 * and unmutes.
 */
#include <linux/kernel.h>
#include "irq.h"

#define AFF_TIGHT	5	/* frames with an AFF error tolerated */
#define AFF_WIDE	0x78
#define UNLOCK_TIGHT	0x0F	/* frames out of lock tolerated */
#define UNLOCK_WIDE	0x1E
#define STABLE_RUN	0x78	/* locked frames that end the watch */

#define LOCKED		0x8000	/* 1150:17 */
#define DROPPED		0x4000	/* 1150:17, sticky until written 1 */

static struct fpll_watch {
	u8 aff3, aff12;			/* runs of frames with AFF 3, with AFF 1 or 2 */
	u8 lost, dropped;		/* runs of frames with neither lock bit, with the sticky unlock */
	u8 locked;			/* run of locked frames */
	bool aff_wide, unlock_wide;	/* the tolerance widened by a mute or a reset */
	bool muted;
	bool releasing;			/* the synthesizer reset ends at the next frame */
	u8 aff_resets, unlock_resets;	/* for the log */
} watch[DISP_DEVS];

static void dac_mute(struct fpll_watch *m, bool mute)
{
	irq_put(0x145B, 0x15, mute ? 0 : 7);
	m->muted = mute;
}

static void runs_clear(struct fpll_watch *m)
{
	m->aff3 = m->aff12 = m->lost = m->dropped = m->locked = 0;
	m->aff_wide = m->unlock_wide = false;
}

static void note(u8 dev, const struct fpll_watch *m, const char *what, u16 aff, u16 lock)
{
	if (disp_dbgmg & DBG_ZONE)	/* the error counts are read for this line only */
		printk(KERN_DEBUG "disp-irq: fpll%u: %s; aff3 %u aff1/2 %u lost %u dropped %u locked %u, aff %x lock %04x err %04x %04x\n",
			dev, what, m->aff3, m->aff12, m->lost, m->dropped, m->locked, aff, lock,
			irq_get16(0x1150, 0x18), irq_get16(0x1150, 0x19));
}

static void aff_frame(u8 dev, struct fpll_watch *m, u16 aff, u16 lock)
{
	u8 tolerated = m->aff_wide ? AFF_WIDE : AFF_TIGHT, run;

	if (aff == 3)
		m->aff3++;
	else
		m->aff12++;
	m->lost = m->dropped = m->locked = 0;
	run = max(m->aff3, m->aff12);
	if (!m->muted && run > tolerated) {
		note(dev, m, "muted for AFF", aff, lock);
		dac_mute(m, true);
		m->aff_wide = true;
		tolerated = AFF_WIDE;
	}
	if (run > tolerated) {
		note(dev, m, "synthesizer reset for AFF", aff, lock);
		irq_put(0x145B, 0x01, 1);
		m->releasing = true;
		m->aff_resets++;
		m->aff3 = m->aff12 = 0;
		m->aff_wide = m->unlock_wide = true;
	}
}

static void locked_frame(u8 dev, struct fpll_watch *m, u16 aff, u16 lock)
{
	if (++m->locked <= STABLE_RUN)
		return;
	if (m->aff3 || m->aff12 || m->lost || m->dropped || m->muted)
		note(dev, m, m->muted ? "stable, unmuted" : "stable", aff, lock);
	runs_clear(m);
	if (m->muted)
		dac_mute(m, false);
}

static void unlocked_frame(u8 dev, struct fpll_watch *m, u16 aff, u16 lock)
{
	u8 tolerated = m->unlock_wide ? UNLOCK_WIDE : UNLOCK_TIGHT;

	if (lock & DROPPED)
		m->dropped++;
	else
		m->lost++;
	if (!m->muted && max(m->lost, m->dropped) > tolerated) {
		note(dev, m, "muted for lost lock", aff, lock);
		dac_mute(m, true);
		m->unlock_wide = true;
		tolerated = UNLOCK_WIDE;
		irq_put(0x145B, 0x01, 1);	/* a synthesizer reset pulse */
		irq_put(0x145B, 0x01, 0);
	}
	if (m->lost > tolerated) {
		note(dev, m, "synthesizer reset for lost lock", aff, lock);
		irq_put(0x1150, 0x15, 0x81);
		irq_put(0x145B, 0x01, 1);
		m->releasing = true;
		m->unlock_resets++;
		m->lost = m->dropped = 0;
		m->unlock_wide = true;
	}
	m->aff3 = m->aff12 = m->locked = 0;
	m->aff_wide = true;
}

void irq_monitor_frame(u8 dev)
{
	struct fpll_watch *m = &watch[dev];
	u16 aff, lock;

	if (!(irq_get16(0x1172, 0x3F) & BIT(dev))) {
		if (m->aff3 || m->lost || m->dropped || m->locked)
			irq_dbg(DBG_ZONE, "fpll%u: frame lock off, the watch starts over\n", dev);
		if (m->muted)
			dac_mute(m, false);
		runs_clear(m);
		m->aff_resets = m->unlock_resets = 0;
		return;
	}

	aff = irq_get16(0x1150, 0x31) & 3;
	lock = irq_get16(0x1150, 0x17);
	if (m->releasing) {
		irq_put(0x145B, 0x01, 0);
		irq_put(0x1150, 0x15, 1);
		m->releasing = false;
		irq_dbg(DBG_ZONE, "fpll%u: synthesizer reset released\n", dev);
	}
	irq_put(0x1150, 0x17, DROPPED);		/* the sticky unlock and the AFF bits are cleared every frame */
	irq_put(0x1150, 0x30, aff << 2);
	irq_put(0x1150, 0x30, 0);

	if ((lock & (LOCKED | DROPPED)) != LOCKED)
		unlocked_frame(dev, m, aff, lock);
	else if (aff)
		aff_frame(dev, m, aff, lock);
	else
		locked_frame(dev, m, aff, lock);
}
