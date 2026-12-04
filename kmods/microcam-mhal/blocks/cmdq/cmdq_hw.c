// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Hardware register layer for the 8 CMDQ engines on the YIZHAN 4K microscope
 * camera (SigmaStar SSC8836 / Mercury6).
 *
 * Covers RIU bank mapping (1120, 1123..1129), global bridge and engine setup,
 * DT clock/IRQ lookup, trigger-bus event translation, timeout factorization,
 * MIU arbitration weights, and error IRQ handling.
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §2.1, §2.4–§2.8, §2.12.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_irq.h>

#include <mhal/core.h>
#include "cmdq_priv.h"

static const u16 cq_bank_table[CQ_ENGINE_COUNT] = {
	0x1120U, 0x1123U, 0x1124U, 0x1125U,
	0x1126U, 0x1127U, 0x1128U, 0x1129U,
};

/* Trigger-bus bit of each API event number; event 17 shares bit 13 with event 38. */
static const u16 cq_event_bit[] = {
	[1] = BIT(15), [7] = BIT(9), [17] = BIT(13), [21] = BIT(5), [22] = BIT(4),
	[25] = BIT(0), [26] = BIT(14), [29] = BIT(6), [30] = BIT(1), [31] = BIT(2),
	[32] = BIT(3), [33] = BIT(7), [34] = BIT(8), [35] = BIT(10), [36] = BIT(11),
	[37] = BIT(12), [38] = BIT(13),
};

/* Event 99 waits for the ISP trigger and its vsync together. */
#define CQ_EVENT_ISP_PAIR	99U

static const char *const cq_bit_names[16] = {
	"isp-trig", "isp-vsync", "disp0-int", "disp1-int", "dma-done", "jpe-trig",
	"ive-trig", "bdma-trig", "codec-int", "dummy-09", "wdma0-done", "wdma1-done",
	"wdma2-done", "wdma3-done", "ldc-trig", "dummy-15",
};

u16 cq_hw_bank(u32 id)
{
	return id < CQ_ENGINE_COUNT ? cq_bank_table[id] : cq_bank_table[0];
}

u16 cq_hw_rd16(u16 bank, u8 reg)
{
	return readw(mhal_riu_direct(bank, reg));
}

/*
 * CMDQ engine registers are grouped in 32-bit logical pairs (even reg = low
 * half, odd reg = high half). Writing the high half first and the low half
 * second preserves the sibling 16-bit register on the Mercury6 RIU bus.
 */
void cq_hw_wr16_pair(u16 bank, u8 reg, u16 val)
{
	u8 even_reg = reg & ~1U;
	u8 odd_reg = even_reg + 1U;
	u16 hi, lo;

	if (reg & 1U) {
		lo = cq_hw_rd16(bank, even_reg);
		hi = val;
	} else {
		hi = cq_hw_rd16(bank, odd_reg);
		lo = val;
	}
	writew(hi, mhal_riu_direct(bank, odd_reg));
	writew(lo, mhal_riu_direct(bank, even_reg));
}

void cq_hw_rmw16_pair(u16 bank, u8 reg, u16 clear_bits, u16 set_bits)
{
	u16 cur = cq_hw_rd16(bank, reg);

	cq_hw_wr16_pair(bank, reg, (cur & ~clear_bits) | set_bits);
}

void cq_hw_wr32_pair(u16 bank, u8 even_reg, u32 val)
{
	writew((u16)(val >> 16), mhal_riu_direct(bank, even_reg + 1U));
	writew((u16)(val & 0xFFFFU), mhal_riu_direct(bank, even_reg));
}

static u32 cq_hw_rd32_pair(u16 bank, u8 even_reg)
{
	u32 hi = cq_hw_rd16(bank, even_reg + 1U);
	u32 lo = cq_hw_rd16(bank, even_reg);

	return (hi << 16) | lo;
}

void cq_hw_riu_wr16(u32 riu_byte_addr, u16 val)
{
	void __iomem *p = (void __iomem *)(MHAL_RIU_VIRT_BASE +
					   ((riu_byte_addr & ~1U) << 1));

	writew(val, p);
}

void cq_hw_riu_rmw16(u32 riu_byte_addr, u16 val, u16 mask)
{
	void __iomem *p = (void __iomem *)(MHAL_RIU_VIRT_BASE +
					   ((riu_byte_addr & ~1U) << 1));
	u16 cur = readw(p);

	writew((cur & ~mask) | (val & mask), p);
}

void cq_hw_soft_reset(u16 bank)
{
	cq_hw_rmw16_pair(bank, 0x31U, 0x0001U, 0x0000U);
	cq_hw_rmw16_pair(bank, 0x31U, 0x0000U, 0x0001U);
}

/*
 * The bridges and the 8-engine topology. With every engine (a service asked for while no engine is in use) each
 * engine also gets its IRQs cleared and masked, before the topology.
 */
void cq_hw_global_setup(bool every_engine)
{
	void __iomem *br_a = mhal_riu_direct(CQ_BRIDGE_BANK_A, CQ_BRIDGE_MASK_REG);
	void __iomem *br_b = mhal_riu_direct(CQ_BRIDGE_BANK_B, CQ_BRIDGE_MASK_REG);
	u32 i;

	/* Enable masked RIU writes on both peripheral segments. */
	writew(readw(br_a) | 0x0001U, br_a);
	writew(readw(br_b) | 0x0001U, br_b);
	for (i = 0; every_engine && i < CQ_ENGINE_COUNT; i++) {
		cq_hw_rmw16_pair(cq_bank_table[i], 0x48U, 0x0000U, CQ_ERR_MASK_ALL);
		cq_hw_wr16_pair(cq_bank_table[i], 0x47U, 0xFFFFU);
	}

	/* Configure the 8-engine topology on group heads 0 and 4. */
	cq_hw_rmw16_pair(cq_bank_table[0], 0x00U, 0x0000U, 0x0002U);
	cq_hw_rmw16_pair(cq_bank_table[4], 0x00U, 0x0000U, 0x0002U);
	cq_hw_rmw16_pair(cq_bank_table[0], 0x11U, 0x0000U, 0x090DU);
	cq_hw_rmw16_pair(cq_bank_table[4], 0x11U, 0x0000U, 0x090DU);
}

/*
 * The ring's bounds, the write pointer at its start, then a reset that loads them. A service's ring also sets the MIU
 * select of its start; the early run and a MemScript kick leave the select as it is.
 */
void cq_hw_program_ring(u16 bank, u32 start_miu, u32 end_miu, bool set_miu_sel)
{
	u32 start_s4 = (start_miu & 0x7FFFFFFFU) >> 4;

	if (set_miu_sel)
		cq_hw_rmw16_pair(bank, 0x10U, 0x0002U, (start_miu & 0x80000000U) ? 0x0002U : 0x0000U);
	cq_hw_wr32_pair(bank, 0x04U, start_s4);
	cq_hw_wr32_pair(bank, 0x08U, start_s4);
	cq_hw_wr32_pair(bank, 0x06U, (end_miu & 0x7FFFFFFFU) >> 4);
	cq_hw_soft_reset(bank);
}

void cq_hw_set_write_and_kick(u16 bank, u32 wr_miu)
{
	cq_hw_wr32_pair(bank, 0x08U, (wr_miu & 0x7FFFFFFFU) >> 4);
	cq_hw_rmw16_pair(bank, 0x03U, 0x0000U, 0x0002U);
}

u32 cq_hw_latch_read_ptr(u16 bank, u32 start_miu)
{
	u32 rd_s4;

	cq_hw_rmw16_pair(bank, 0x03U, 0x0000U, 0x0100U);
	rd_s4 = cq_hw_rd32_pair(bank, 0x0AU);
	return (rd_s4 << 4) | (start_miu & 0x80000000U);
}

static struct device_node *cq_find_dt_node(u32 id)
{
	char compat[24];

	snprintf(compat, sizeof(compat), "sstar,cmdq%u", id);
	return of_find_compatible_node(NULL, NULL, compat);
}

u32 cq_hw_read_clk_mhz(u32 id)
{
	struct device_node *np = cq_find_dt_node(id);
	struct clk *clk;
	unsigned long hz = 0;

	if (!np)
		return CQ_DEFAULT_CLK_MHZ;

	clk = of_clk_get(np, 0);
	if (!IS_ERR(clk)) {
		hz = clk_get_rate(clk);
		clk_put(clk);
	}
	of_node_put(np);

	return hz >= 1000000UL ? (u32)(hz / 1000000UL) : CQ_DEFAULT_CLK_MHZ;
}

u32 cq_hw_read_irq(u32 id)
{
	struct device_node *np = cq_find_dt_node(id);
	u32 irq = 0;

	if (!np)
		return 0;

	irq = irq_of_parse_and_map(np, 0);
	of_node_put(np);
	return irq;
}

u32 cq_hw_decode_status(u16 bank, u16 raw_status)
{
	u32 out = raw_status;

	if (raw_status & CQ_ERR_POLL_NEQ) {
		u8 cmd_op = (u8)(cq_hw_rd16(bank, 0x3DU) & 0xFFU);

		out &= ~CQ_ERR_POLL_NEQ;
		switch (cmd_op) {
		case CQ_OP_POLL_NEQ:
			out |= CQ_ERR_POLL_NEQ;
			break;
		case CQ_OP_POLL_EQ:
			out |= CQ_ERR_POLL_EQ;
			break;
		case CQ_OP_WAIT:
			out |= CQ_ERR_WAIT;
			break;
		case CQ_OP_WRITE:
			out |= CQ_ERR_WRITE;
			break;
		default:
			break;
		}
	}
	return out;
}

/*
 * The command an engine stopped on, read as four words through its group head's debug port: select the engine (the
 * latch low), the word in reg 43, then raise the latch and read.
 */
void cq_hw_read_debug_cmd(u32 id, u16 words[4])
{
	u16 head = cq_bank_table[id & ~3U];
	u32 local = id & 3U;
	u32 w;

	for (w = 0; w < 4U; w++) {
		cq_hw_wr32_pair(head, 0x3EU, local);
		cq_hw_wr32_pair(head, 0x42U, w << 16);
		cq_hw_wr32_pair(head, 0x3EU, BIT(16) | local);
		words[w] = cq_hw_rd16(head, 0x40U);
	}
}

static irqreturn_t cq_irq_handler(int irq, void *dev_id)
{
	struct cq_engine *eng = dev_id;
	u16 raw;
	u32 decoded;

	if (!eng || !eng->active)
		return IRQ_NONE;

	raw = cq_hw_rd16(eng->bank, 0x44U);
	decoded = cq_hw_decode_status(eng->bank, raw);
	cq_dbg(CQ_DBG_EVENTS, "engine %u interrupt, status 0x%04x\n", eng->id, decoded);
	/* An error clears all of its kinds with it. */
	cq_hw_rmw16_pair(eng->bank, 0x48U, 0x0000U,
			 (u16)(decoded | ((decoded & CQ_ERR_MASK_ALL) ? CQ_ERR_MASK_ALL : 0U)));

	if (decoded & CQ_ERR_MASK_ALL) {
		if (eng->err_cb)
			eng->err_cb((s32)eng->id);
		cq_proc_dump_crash(eng, decoded);
	}
	return IRQ_HANDLED;
}

/*
 * Clock on, bus settings, the timeout jump cleared and the mode (ring or direct); a reset after them takes them.
 */
void cq_hw_enable_engine(u16 b, u16 mode_bits)
{
	cq_hw_rmw16_pair(b, 0x01U, 0x0000U, 0x0001U);
	cq_hw_rmw16_pair(b, 0x11U, 0x0000U, 0x190DU);
	cq_hw_rmw16_pair(b, 0x20U, 0x0000U, 0x0080U);
	cq_hw_wr32_pair(b, 0x28U, 0xFF070000U);
	cq_hw_rmw16_pair(b, 0x02U, 0x0006U, mode_bits);
}

int cq_hw_setup_engine(struct cq_engine *eng, u8 mode, bool first)
{
	u16 b = eng->bank;
	u16 mode_bits = (mode == CQ_MODE_RING) ? 0x0004U : 0x0000U;

	if (first)
		cq_hw_global_setup(true);

	eng->clk_mhz = cq_hw_read_clk_mhz(eng->id);
	cq_dbg(CQ_DBG_SETUP, "engine %u clock %u MHz\n", eng->id, eng->clk_mhz);
	eng->irq_num = cq_hw_read_irq(eng->id);

	/*
	 * An early run hands the engine over when its script wrote 0xA55A to reg 78, or when it was stopped; past
	 * CQ_EARLY_WAIT_LIMIT waits of 1 ms the service is refused.
	 */
	if (cq_early_mask & BIT(eng->id)) {
		u32 tries = 0;

		while (cq_hw_rd16(b, 0x78U) != 0xA55AU) {
			if (!(cq_early_mask & BIT(eng->id)))
				break;
			usleep_range(1000, 1000);
			if (++tries == CQ_EARLY_WAIT_LIMIT) {
				pr_warn("mhal-cmdq: engine %u still busy with its early run, service refused\n", eng->id);
				return -ETIMEDOUT;
			}
		}
		cq_early_mask &= ~BIT(eng->id);
	}

	cq_hw_enable_engine(b, mode_bits);
	cq_hw_soft_reset(b);

	/* The poll timer and its ratio share reg 4a; the timer's 0xFF covers the ratio's 0x0F. */
	cq_hw_rmw16_pair(b, 0x4AU, 0x0000U, 0x00FFU);

	cq_hw_wr16_pair(b, 0x48U, 0xFFFFU);
	cq_hw_rmw16_pair(b, 0x48U, 0x0000U, CQ_ERR_MASK_ALL);
	cq_hw_wr16_pair(b, 0x47U, 0xFEFFU);

	if (eng->irq_num && !eng->irq_registered) {
		int err;

		snprintf(eng->irq_name, sizeof(eng->irq_name), "cmdq%u", eng->id);
		err = request_irq(eng->irq_num, cq_irq_handler, IRQF_SHARED | IRQF_ONESHOT,
				  eng->irq_name, eng);
		if (err) {
			pr_err("mhal-cmdq: engine %u irq %u not registered (%d)\n", eng->id, eng->irq_num, err);
			cq_hw_teardown_engine(eng);
			return err;
		}
		eng->irq_registered = 1;
	}
	return 0;
}

void cq_hw_teardown_engine(struct cq_engine *eng)
{
	/* interrupts masked, the handler gone, then the engine stopped */
	cq_hw_wr16_pair(eng->bank, 0x47U, 0xFFFFU);
	if (eng->irq_registered) {
		free_irq(eng->irq_num, eng);
		eng->irq_registered = 0;
	}
	cq_hw_rmw16_pair(eng->bank, 0x01U, 0x0001U, 0x0000U);
}

void cq_hw_set_weight(u32 id, u32 weight)
{
	u16 bank = cq_bank_table[0];
	u32 shift;

	if (id >= 4U)
		return;

	shift = (id & 1U) * 8U;
	cq_hw_rmw16_pair(bank, 0x50U, 0, 1U);
	cq_hw_rmw16_pair(bank, 0x51U + id / 2U,
			 0xFU << shift, (weight & 0xFU) << shift);
}

#define CQ_TIMEOUT_AMT_MAX	0xFFFFFU
#define CQ_TIMEOUT_BASE_MAX	0xFFU

/*
 * The timeout counter counts base x amount steps of 4 engine clocks. Of the bases that keep the amount in its field,
 * the one that loses the fewest clocks to truncation wins, the smaller base on a tie.
 */
void cq_hw_calc_timeout(u32 ns, u32 clk_mhz, u32 *base_out, u32 *amt_out)
{
	u32 mhz = clk_mhz ? clk_mhz : CQ_DEFAULT_CLK_MHZ;
	u32 steps_ns = ns >> 2;
	/* steps_ns * mhz / 1000 without a 64-bit division */
	u64 ticks = (u64)(steps_ns / 1000U) * mhz + (steps_ns % 1000U) * mhz / 1000U;
	u32 t, base, lowest, best, best_loss;

	if (!ticks) {
		*base_out = 1U;
		*amt_out = 1U;
		return;
	}
	if (ticks >= (u64)CQ_TIMEOUT_BASE_MAX * CQ_TIMEOUT_AMT_MAX) {
		*base_out = CQ_TIMEOUT_BASE_MAX;
		*amt_out = CQ_TIMEOUT_AMT_MAX;
		return;
	}
	t = (u32)ticks;
	lowest = DIV_ROUND_UP(t, CQ_TIMEOUT_AMT_MAX);
	best = CQ_TIMEOUT_BASE_MAX;
	best_loss = t % best;
	for (base = CQ_TIMEOUT_BASE_MAX - 1U; base >= lowest; base--) {
		if (t % base <= best_loss) {
			best = base;
			best_loss = t % base;
		}
	}
	*base_out = best;
	*amt_out = t / best;
}

u16 cq_trig_event_bits(u32 event_id)
{
	if (event_id == CQ_EVENT_ISP_PAIR)
		return BIT(0) | BIT(1);
	if (event_id >= ARRAY_SIZE(cq_event_bit) || !cq_event_bit[event_id])
		return 0xFFFFU;
	return cq_event_bit[event_id];
}

/* The name of a trigger-bus bit; a wait on several bits is named by its highest. */
const char *cq_trig_bit_name(int bit)
{
	return bit >= 0 && bit < (int)ARRAY_SIZE(cq_bit_names) ? cq_bit_names[bit] : "UNKNOWN";
}
