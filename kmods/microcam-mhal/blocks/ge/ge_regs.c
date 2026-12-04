// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * GE register file: every write goes through the engine's command FIFO and is kept in a shadow, so a
 * read-modify-write sees what was queued; the few registers the engine itself updates are read live.
 * Specification: docs/firmware/components/gfx-ge.md §4.6-§4.8.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/string.h>

#include <mhal/core.h>
#include "ge.h"

struct ge_dev ge;
u16 ge_scale_coeff = 500;	/* the initial-phase coefficient, 1..999, survives re-inits */
bool ge_irq_masked_once;	/* the interrupt word is masked on the first init after load only */

#define SPIN_REPORT	0x80000U	/* spins between two reports of a stuck wait */
#define REPORTS_TO_KICK	10		/* reports before the engine is pulsed */

static void __iomem *hw(unsigned int r)
{
	return mhal_riu_direct(GE_BANK, (u8)r);
}

static u16 hw_get(unsigned int r)
{
	return readw(hw(r));
}

/* The engine stopped draining: dump the bank and pulse EN / CFG, then keep waiting. */
static void ge_stuck(const char *what, u32 *spins, u32 *reports)
{
	unsigned int r;
	u16 en, cfg;

	if (++*spins < SPIN_REPORT)
		return;
	*spins = 0;
	pr_warn("ge: still waiting for %s (%u), status %#06x\n", what, *reports, hw_get(R_STAT));
	if (++*reports <= REPORTS_TO_KICK)
		return;
	for (r = 0; r < GE_NREGS; r += 8)
		pr_warn("ge: %02x: %04x %04x %04x %04x %04x %04x %04x %04x\n", r,
			hw_get(r), hw_get(r + 1), hw_get(r + 2), hw_get(r + 3),
			hw_get(r + 4), hw_get(r + 5), hw_get(r + 6), hw_get(r + 7));
	en = hw_get(R_EN);
	cfg = hw_get(R_CFG);
	writew(0, hw(R_EN));
	writew(0, hw(R_CFG));
	writew(en, hw(R_EN));
	writew(cfg, hw(R_CFG));
}

static u32 fifo_free(void)
{
	return (hw_get(R_STAT) >> 11) & 0x1f;
}

static u32 vq_used(void)
{
	return hw_get(R_VQ_USED) | ((u32)(hw_get(R_VQ_USED_HI) & 1) << 16);
}

/* Wait until the engine can take `slots` more commands. */
void ge_wait_room(u32 slots)
{
	u32 spins = 0, reports = 0;

	if (hw_get(R_CFG) & CFG_VQ) {
		u32 depth = 512U << (hw_get(R_VQ_SIZE) & 7);

		slots = min(slots, depth);
		while (fifo_free() < slots)
			ge_stuck("FIFO room", &spins, &reports);
		spins = reports = 0;
		while (vq_used() >= depth - slots)
			ge_stuck("queue room", &spins, &reports);
		return;
	}
	slots = min(slots, 8U);
	while (fifo_free() < slots)
		ge_stuck("FIFO room", &spins, &reports);
}

void ge_write(unsigned int r, u16 v)
{
	if (r < GE_NREGS)
		ge.shadow[r] = v;
	else
		pr_warn("ge: register %#x is past the bank\n", r);
	ge_wait_room(1);
	writew(v, hw(r));
}

/*
 * The engine's own registers (status, levels, fence, queue base) are read live, EN bit 0 and the queue size
 * field too; everything else is what was last written.
 */
u16 ge_read(unsigned int r)
{
	switch (r) {
	case R_EN:
		return (hw_get(r) & EN_ENGINE) | (ge.shadow[r] & ~EN_ENGINE);
	case R_VQ_SIZE:
		return (hw_get(r) & 7) | (ge.shadow[r] & ~7);
	case R_DBG: case R_TH: case R_VQ_USED: case R_VQ_USED_HI:
	case R_STAT ... 0x0f:
	case R_VQ_LO: case R_VQ_HI: case R_TAG:
		return hw_get(r);
	default:
		return ge.shadow[r];
	}
}

void ge_set_bits(unsigned int r, u16 mask, bool on)
{
	u16 v = ge_read(r);

	ge_write(r, on ? v | mask : v & ~mask);
}

/* Drain: queue the current fence, wait for FIFO room, then for the second-level queue and the busy bit. */
void ge_wait_idle(void)
{
	u32 spins = 0, reports = 0;

	ge_write(R_TAG, ge.fence);
	ge_wait_room(8);
	while (((hw_get(R_STAT) >> 3) & 0x1f) != 0x10)
		ge_stuck("idle", &spins, &reports);
	spins = reports = 0;
	while (hw_get(R_STAT) & 1)
		ge_stuck("not busy", &spins, &reports);
}

u16 ge_next_fence(bool step)
{
	if (step && ++ge.fence == 0)
		ge.fence = 1;
	return ge.fence;
}

#define FENCE_WRITES	4

/* The fence travels through the command queue: the engine's fence register reaches it after what came before. */
void ge_write_fence(u16 tag)
{
	int i;

	for (i = 0; i < FENCE_WRITES; i++)
		ge_write(R_TAG, tag);
}

/* The interrupt word: bits 11:10 clear the pending interrupt when pulsed, bits 7:6 mask it, bit 5 inhibits it [I]. */
#define IRQ_CLEAR	0x0c00U
#define IRQ_MASK	0x00c0U
#define IRQ_INHIBIT	0x0020U

void ge_irq_clear(void)
{
	u16 v = ge.shadow[R_IRQCTL];

	ge_write(R_IRQCTL, v | IRQ_CLEAR);
	ge_write(R_IRQCTL, v & ~IRQ_CLEAR);
}

/* clear what is pending, then let it through */
void ge_irq_enable(void)
{
	u16 v = ge.shadow[R_IRQCTL];

	ge_write(R_IRQCTL, v | IRQ_CLEAR);
	ge_write(R_IRQCTL, v & ~(IRQ_CLEAR | IRQ_MASK | IRQ_INHIBIT));
}

void ge_irq_disable(void)
{
	ge_write(R_IRQCTL, ge.shadow[R_IRQCTL] | IRQ_MASK | IRQ_INHIBIT);
}

/* A fence is done once the engine's fence register has reached it (16-bit wrap), or the engine is idle. */
bool ge_fence_done(u16 tag)
{
	u16 now = ge_read(R_TAG);

	if ((u16)(now - tag) < 0x8000)
		return true;
	return !(ge_read(R_STAT) & 1);
}

#define FENCE_WAIT_STEP_US	500U
#define FENCE_WAIT_LIMIT_MS	200U
#define FENCE_WAIT_STEPS	(FENCE_WAIT_LIMIT_MS * 1000U / FENCE_WAIT_STEP_US)

/* Wait up to FENCE_WAIT_LIMIT_MS for `tag` to complete, without holding the engine lock. */
bool ge_wait_fence(u16 tag)
{
	unsigned int step;

	if (ge_fence_done(tag))
		return true;
	for (step = 0; step < FENCE_WAIT_STEPS; step++) {
		usleep_range(FENCE_WAIT_STEP_US, FENCE_WAIT_STEP_US * 2);
		if (ge_fence_done(tag))
			return true;
	}
	pr_warn("ge: fence %#x timed out (at %#x, status %#06x)\n",
		tag, ge_read(R_TAG), ge_read(R_STAT));
	return false;
}

#define MIU2_BASE	0xC0000000ULL

/*
 * The address the engine takes for a buffer at `addr`: below MIU2 as it is (MIU1 is the half with bit 31 set),
 * an MIU2 one as its offset in MIU2, with `*miu2` set for the flag the caller writes elsewhere.
 */
u32 ge_engine_addr(u64 addr, bool *miu2)
{
	*miu2 = addr >= MIU2_BASE;
	return *miu2 ? (u32)(addr - MIU2_BASE) & 0x7fffffffU : (u32)addr;
}

/* Command queue: base written five times (the engine latches it unreliably), then the size field; code 8 has none. */
void ge_vq_program(u64 phys, u32 code)
{
	bool miu2;
	u32 bus;
	int i;

	if (code >= 8)
		return;
	bus = ge_engine_addr(phys, &miu2);
	for (i = 0; i < 5; i++) {
		ge_write(R_VQ_HI, bus >> 16);
		ge_write(R_VQ_LO, bus & 0xffff);
	}
	ge_write(R_VQ_SIZE, (ge_read(R_VQ_SIZE) & ~7) | (code < 2 ? 0 : code - 1));
}

/* Size in bytes -> size code 0 (4 KiB) .. 8 (1 MiB): the largest whose size fits. */
u32 ge_vq_code(u32 bytes)
{
	u32 code = 8;

	while (code > 0 && bytes < (4096U << code))
		code--;
	return code;
}

/* The state the engine starts a fresh queue with. */
void ge_engine_reset_state(void)
{
	ge_wait_idle();
	ge_write(R_EN, EN_ENGINE);
	ge_write(R_TH, 0);
	ge_write(R_BLEND, 0xff00);
	ge_write(R_ROT, 0x0040);
	ge_write(R_LSTYLE, 0x0100);
}

static void ge_hal_clock(bool on)
{
	void __iomem *w = mhal_riu_direct(0x000B, 0x48);
	u16 v = readw(w);

	writew(on ? v & ~1 : v | 1, w);
}

void ge_engine_init(u32 vq_bytes, u64 vq_phys)
{
	ge_wait_idle();
	ge_hal_clock(true);
	if (ge_read(R_CFG) & CFG_VQ) {
		pr_info("ge: the command queue is already running, left as it is\n");
	} else {
		ge_set_bits(R_CFG, CFG_CMDQ, true);
		ge_write(R_FMT, 0x0909);
		if (vq_bytes >= 0x2000) {
			ge_set_bits(R_CFG, CFG_VQ, true);
			ge_vq_program(vq_phys, ge_vq_code(vq_bytes));
		}
		ge_engine_reset_state();
	}
	ge_set_bits(R_CFG, CFG_CLKGATE, true);	/* the clock stops while the engine idles */
	ge_write(R_TH, ge_read(R_TH) | 0x0d);
	ge_write(R_IRQCTL, IRQ_MASK);
	if (!ge_irq_masked_once) {
		if (!(ge_read(R_IRQCTL) & IRQ_INHIBIT))
			ge_irq_disable();
		ge_irq_masked_once = true;
	}
}

/* Registers the driver starts from as the engine holds them: all but its own, the interrupt word, fence and queue. */
static bool loaded_at_start(unsigned int r)
{
	switch (r) {
	case R_DBG: case R_VQ_USED ... 0x0f: case R_IRQCTL: case 0x22 ... 0x25: case R_VQ_LO ... R_CLUT_SEL:
	case 0x31: case R_TAG: case 0x5a: case 0x5b: case R_CMD:
		return false;
	default:
		return true;
	}
}

/* At the driver's start: once the engine idles, its registers become the shadow. */
void ge_load_shadow(void)
{
	unsigned int r;

	ge_wait_idle();
	for (r = 0; r < GE_NREGS; r++)
		if (loaded_at_start(r))
			ge.shadow[r] = hw_get(r);
}

void ge_load_palette(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ge.palette); i++) {
		u32 c = ge.palette[i];

		ge_write(R_CLUT_HI, swab16(c & 0xffff));
		ge_write(R_CLUT_LO, swab16(c >> 16));
		ge_write(R_CLUT_SEL, i | 0x100);
	}
}

/* Take the engine; nested holds only count. */
void ge_hold(void)
{
	if (!ge.lock_ok)
		return;
	if (ge.depth++ == 0)
		mutex_lock(&ge.lock);
}

void ge_unhold(void)
{
	int was = ge.depth;

	if (was < 1) {
		pr_err("ge: released while not held\n");
		return;
	}
	ge.depth = was - 1;
	if (was == 1)
		mutex_unlock(&ge.lock);
}

/*
 * |num| * per_mille / (|den| * 1000) in frac_bits of fraction, then the sign of num / den as two's complement in a
 * field of 1 + int_bits + frac_bits bits; num and den are 16-bit two's complement.
 */
static u32 fix_quotient(s16 num, s16 den, u8 int_bits, u8 frac_bits, u16 per_mille)
{
	u32 n = abs(num), d = abs(den), q;

	if (!num)
		return 0;
	q = (u32)div_u64((u64)per_mille * (n << frac_bits), d * 1000U);
	if ((num < 0) != (den < 0))
		q = -q;
	return q & ((1U << (1 + int_bits + frac_bits)) - 1);
}

u32 ge_fixdiv(s16 num, s16 den, u8 int_bits, u8 frac_bits)
{
	return fix_quotient(num, den, int_bits, frac_bits, 1000);
}

/* a fraction (no integer bits) scaled by per_mille / 1000 */
u32 ge_fixdiv_scaled(s16 num, s16 den, u8 frac_bits, u16 per_mille)
{
	return fix_quotient(num, den, 0, frac_bits, per_mille);
}

/* Buffer format code -> the engine's format field; 0xff marks a code the engine has no field for. */
static const u8 hw_fmt_of[32] = {
	0x00, 0x01, 0x02, 0xff, 0x04, 0xff, 0x06, 0x07, 0x08, 0x09, 0x0a, 0xff, 0x0c, 0xff, 0x0e, 0x0f,
	0x10, 0x13, 0x12, 0x11, 0x14, 0x15, 0x16, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x1d, 0x1f, 0x1e,
};

u16 ge_hw_fmt(u32 fmt)
{
	if (fmt < ARRAY_SIZE(hw_fmt_of) && hw_fmt_of[fmt] != 0xff)
		return hw_fmt_of[fmt];
	return 0xffff;
}

/* Bytes a pixel of `fmt` takes, also the alignment of a buffer's base and pitch; 0: that side cannot take it. */
u8 ge_fmt_bytes(u32 fmt, bool is_src)
{
	switch (fmt) {
	case 0x00: case 0x01: case 0x02:	/* the 1, 2, 4-bit indexed formats: a source only */
		return is_src ? 1 : 0;
	case 0x04:
		return 1;
	case 0x0c:
		return is_src ? 0 : 2;
	case 0x06 ... 0x0a: case 0x0e: case 0x10: case 0x11:
		return 2;
	case 0x0f: case 0x1d: case 0x1e: case 0x1f:
		return 4;
	default:
		return 0;
	}
}

void ge_one_pixel(bool on)
{
	u16 en = ge_read(R_EN);

	en = on ? en | EN_ONEPIX : en & ~EN_ONEPIX;
	ge_write(R_EN, en | EN_BURST);
}
