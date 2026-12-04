// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Debug procfs interface (/proc/cmdq/{dbglvl,engdump,finalcmd,dumpcmd,irqevt,
 * stat,dumpall}) and command/crash diagnostics for the CMDQ block on the
 * YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §2.6, §2.7, §2.12.
 */
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#include <mhal/core.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>
#include "cmdq_priv.h"

static struct proc_dir_entry *cq_proc_root;

/*
 * The engine dumpcmd and dumpall show, set by a write to either; 100 written sets CQ_DUMP_WIDE: both show 1 MiB of
 * commands from engine 0's buffer on, past its end, to find a writer that ran over it.
 */
#define CQ_DUMP_WIDE		CQ_ENGINE_COUNT
#define CQ_DUMP_WIDE_BYTES	0x100000U
static u32 cq_dump_sel;

/* Register pair offsets listed by /proc/cmdq/engdump (32-bit RIU strides). */
static const u8 cq_dump_reg_pairs[] = {
	0x00U, 0x02U, 0x04U, 0x06U, 0x08U, 0x0AU, 0x0CU, 0x0EU,
	0x10U, 0x20U, 0x22U, 0x24U, 0x28U, 0x2AU, 0x2CU, 0x2EU,
	0x30U, 0x32U, 0x40U, 0x42U, 0x44U, 0x46U, 0x48U, 0x4AU,
	0x4CU,
};

static ssize_t cq_parse_user_number(const char __user *buf, size_t count,
				   const char *format, void *out, bool *ok)
{
	char *text;

	*ok = false;
	if (!count)
		return 0;
	text = memdup_user_nul(buf, count);
	if (IS_ERR(text))
		return PTR_ERR(text);
	*ok = sscanf(text, format, out) == 1;
	kfree(text);
	return count;
}

static u32 cq_rd_pair_for_dump(u16 bank, u8 even_reg)
{
	u32 hi = cq_hw_rd16(bank, even_reg + 1U);
	u32 lo = cq_hw_rd16(bank, even_reg);

	return (hi << 16) | lo;
}

/* ---- Command decoders (seq_file and kernel log) ---- */

void cq_proc_dump_cmd_printk(u32 lo, u32 hi)
{
	u8 op = (u8)(hi >> 24);
	u32 bank = (hi >> 7) & 0x1FFFFU;
	u32 reg = hi & 0x7FU;
	u16 val = (u16)(lo >> 16);
	u16 mask = (u16)(lo & 0xFFFFU);

	if (hi == 0U && lo == 0x0000FFFFU) {
		pr_info("mhal-cmdq: [NOP]\n");
	} else if (op == CQ_OP_WRITE) {
		pr_info("mhal-cmdq: [WR] %04x:%02x v=%04x m=%04x\n",
			bank, reg, val, mask);
	} else if (op == CQ_OP_POLL_EQ) {
		pr_info("mhal-cmdq: [PEQ] %04x:%02x v=%04x m=%04x\n",
			bank, reg, val, mask);
	} else if (op == CQ_OP_POLL_NEQ) {
		pr_info("mhal-cmdq: [PNE] %04x:%02x v=%04x m=%04x\n",
			bank, reg, val, mask);
	} else if (op == CQ_OP_WAIT) {
		u16 bits = (u16)(~mask);
		int bit = fls(bits) - 1;

		pr_info("mhal-cmdq: [WAIT] bit=%d ev=%s (%04x)\n",
			bit, cq_trig_bit_name(bit), bits);
	} else {
		pr_info("mhal-cmdq: [RAW] %08x:%08x\n", hi, lo);
	}
}

/* The command the engine stopped on, read through its group's debug port, as words and decoded. */
void cq_proc_dump_stuck_cmd(struct cq_engine *eng)
{
	u16 dbg[4];

	cq_hw_read_debug_cmd(eng->id, dbg);
	pr_err("mhal-cmdq: queue %u stopped on %04x %04x %04x %04x\n",
	       eng->id, dbg[3], dbg[2], dbg[1], dbg[0]);
	cq_proc_dump_cmd_printk(((u32)dbg[1] << 16) | dbg[0],
				((u32)dbg[3] << 16) | dbg[2]);
}

void cq_proc_dump_crash(struct cq_engine *eng, u32 err_bits)
{
	u32 rd_miu;
	u16 sram_w, sram_r;

	pr_err("mhal-cmdq: queue %u timeout err=0x%08x\n", eng->id, err_bits);
	cq_proc_dump_stuck_cmd(eng);
	rd_miu = cq_hw_latch_read_ptr(eng->bank, eng->start_miu);
	sram_w = cq_hw_rd16(eng->bank, 0x0CU) & 0x7FU;
	sram_r = cq_hw_rd16(eng->bank, 0x0DU) & 0x7FU;
	pr_err("mhal-cmdq: ptrs s=%08x e=%08x w=%08x r=%08x fifo=(%03u,%03u)\n",
	       eng->start_miu, eng->end_miu, eng->write_miu, rd_miu,
	       sram_w, sram_r);
}

static void cq_seq_cmd(struct seq_file *m, u32 eng_id, const u8 *slot)
{
	u32 lo = *(const u32 *)slot;
	u32 hi = *(const u32 *)(slot + 4);
	u8 op = (u8)(hi >> 24);
	u32 bank = (hi >> 7) & 0x1FFFFU;
	u32 reg = hi & 0x7FU;
	u16 val = (u16)(lo >> 16);
	u16 mask = (u16)(lo & 0xFFFFU);
	const char *op_lbl = NULL;
	const char *cmp_sym = "==";

	seq_printf(m, "\t[CMDQ_%u]\x1b[35mCommand[0x%08lx]: %04x, %04x, %04x, %04x \x1b[m\n",
		   eng_id, (unsigned long)slot,
		   hi >> 16, hi & 0xFFFFU, val, mask);

	switch (op) {
	case CQ_OP_NULL:
		seq_puts(m, "\t\x1b[32m              NULL\x1b[m\n");
		return;
	case CQ_OP_WRITE:
		op_lbl = "WRITE";
		cmp_sym = "=";
		break;
	case CQ_OP_POLL_EQ:
		op_lbl = "POLLEQ";
		break;
	case CQ_OP_POLL_NEQ:
		op_lbl = "POLLNEQ";
		break;
	case CQ_OP_WAIT:
		seq_printf(m, "\t\x1b[32m              WAIT - Trigger Bus 0x%04x\x1b[m\n",
			   mask);
		return;
	default:
		seq_puts(m, "\t\x1b[32m           INVALID\x1b[m\n");
		return;
	}

	seq_printf(m, "\t\x1b[32m%18s - Bank 0x%04x Offset 0x%02x %s 0x%04x & ~(0x%04x) \x1b[m\n",
		   op_lbl, bank, reg, cmp_sym, val, mask);
}

/* ---- /proc/cmdq/dbglvl ---- */

static int cq_show_dbglvl(struct seq_file *m, void *v)
{
	seq_printf(m, "0:disable 1: lv1 2:lv2 4:lv3 7:all\n"
		      "dbglvl = 0x%08x\n", cq_dbg_level);
	return 0;
}

static int cq_open_dbglvl(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_dbglvl, NULL);
}

static ssize_t cq_write_dbglvl(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	long val = 0;
	bool ok = false;
	ssize_t ret = cq_parse_user_number(buf, count, "%li", &val, &ok);

	if (ret >= 0 && ok)
		cq_dbg_level = (u32)val;
	return ret;
}

/* ---- /proc/cmdq/dumpall ---- */

/* The wide view: each 8-byte command as its four 16-bit words, numbered from engine 0's buffer start. */
static void cq_seq_wide(struct seq_file *m)
{
	const u16 *w = (const u16 *)cq_engines[0].buf_va;
	u32 n;

	if (!w)
		return;
	seq_printf(m, "[CMDQ_all]\x1b[35mpCmdPoint: %08lx, size: %08x \x1b[m\n",
		   (unsigned long)w, CQ_DUMP_WIDE_BYTES);
	for (n = 0; n < CQ_DUMP_WIDE_BYTES / 8U; n++, w += 4)
		seq_printf(m, "[CMDQ_all]\x1b[35mCommand[%u]: %04x, %04x, %04x, %04x \x1b[m\n",
			   n, w[0], w[1], w[2], w[3]);
}

static int cq_show_dumpall(struct seq_file *m, void *v)
{
	struct cq_engine *eng;
	u32 off, limit;

	if (cq_dump_sel == CQ_DUMP_WIDE) {
		cq_seq_wide(m);
		return 0;
	}
	eng = &cq_engines[cq_dump_sel];
	if (!eng->active || !eng->buf_va || eng->buf_size < 16U)
		return 0;

	limit = eng->buf_size - 16U;
	pr_info("mhal-cmdq: queue %u buf=%p bytes=%u\n",
		eng->id, eng->buf_va, limit);
	for (off = 0; off < limit; off += 8U) {
		const u8 *p = eng->buf_va + off;

		cq_proc_dump_cmd_printk(*(const u32 *)p, *(const u32 *)(p + 4));
	}
	return 0;
}

static int cq_open_dumpall(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_dumpall, NULL);
}

static ssize_t cq_write_dumpall(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	long val = 0;
	bool ok = false;
	ssize_t ret = cq_parse_user_number(buf, count, "%li", &val, &ok);

	if (ret < 0 || !ok)
		return ret;
	if (val == 100L) {
		pr_info("mhal-cmdq: dumpcmd and dumpall now show 1 MiB from engine 0's buffer\n");
		cq_dump_sel = CQ_DUMP_WIDE;
	} else if (val >= 0 && val < (long)CQ_ENGINE_COUNT) {
		cq_dump_sel = (u32)val;
	}
	return ret;
}

/* ---- /proc/cmdq/dumpcmd ---- */

static int cq_show_dumpcmd(struct seq_file *m, void *v)
{
	struct cq_engine *eng;
	u32 pos;

	if (cq_dump_sel == CQ_DUMP_WIDE) {
		cq_seq_wide(m);
		return 0;
	}
	eng = &cq_engines[cq_dump_sel];
	if (!eng->active || !eng->buf_va)
		return 0;
	if (!eng->kicked) {
		pr_info("mhal-cmdq: queue %u idle (never kicked)\n", eng->id);
		return 0;
	}

	pos = eng->prev_fire_miu;
	while (pos != eng->fire_miu) {
		const u8 *p = eng->buf_va + (pos - eng->start_miu);

		cq_proc_dump_cmd_printk(*(const u32 *)p, *(const u32 *)(p + 4));
		pos += 8U;
		if (pos > eng->end_miu + 8U)
			pos = eng->start_miu;
	}
	return 0;
}

static int cq_open_dumpcmd(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_dumpcmd, NULL);
}

static ssize_t cq_write_dumpcmd(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	long val = 0;
	bool ok = false;
	ssize_t ret = cq_parse_user_number(buf, count, "%li", &val, &ok);

	if (ret >= 0 && ok && val == 100L)
		cq_dump_sel = CQ_DUMP_WIDE;
	else if (ret >= 0 && ok && val >= 0 && val < (long)CQ_ENGINE_COUNT)
		cq_dump_sel = (u32)val;
	return ret;
}

/* ---- /proc/cmdq/engdump ---- */

static void cq_seq_eng_regs(struct seq_file *m, const struct cq_engine *eng)
{
	u32 base_va = MHAL_RIU_VIRT_BASE + ((u32)eng->bank << 9);
	u32 v54, v76, v78;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(cq_dump_reg_pairs); i++) {
		u8 reg = cq_dump_reg_pairs[i];

		seq_printf(m, "0x%08x-0x%08x\n",
			   base_va + ((u32)reg << 2),
			   cq_rd_pair_for_dump(eng->bank, reg));
	}
	v54 = cq_rd_pair_for_dump(eng->bank, 0x54U);
	v76 = cq_rd_pair_for_dump(eng->bank, 0x76U);
	v78 = cq_rd_pair_for_dump(eng->bank, 0x78U);
	seq_printf(m, "tb irq clr = 0x%08x-0x%08x\n"
		      "0x%08x-0x%08x\n"
		      "0x%08x-0x%08x\n"
		      "0x%08x-0x%08x\n",
		   base_va + (0x54U << 2), v54,
		   base_va + (0x76U << 2), v76,
		   base_va + (0x78U << 2), v78,
		   base_va + (0x78U << 2), v78);
}

static int cq_show_engdump(struct seq_file *m, void *v)
{
	u32 i;

	seq_puts(m, "-- Total 8 CMDQ HW Ver:V1.4---------------------------------------------\n");
	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		const struct cq_engine *eng = &cq_engines[i];
		u32 rd_miu, fire_s4;

		if (!eng->active)
			continue;

		rd_miu = cq_hw_latch_read_ptr(eng->bank, eng->start_miu);
		fire_s4 = eng->kicked ? ((eng->fire_miu & 0x7FFFFFFFU) >> 4) : 0U;

		seq_printf(m, " ====================================================== CMDQ #%u ===============\n"
			      " Mode: (%u-%u-%u)DRVID(%u-%u)\n"
			      " Basis: miu        size         phyadr -     viradr \n"
			      "        0x%08lx      0x%8x        0x%08X - 0x%08lX \n"
			      "s,e,w,r: 0x%08x, 0x%08x, 0x%08x, 0x%08x\n"
			      "fire_w,total_cnt,current_cnt: 0x%08x,%u,%u\n"
			      "*************************************************************\n",
			   i,
			   eng->mode, eng->force_riu, eng->active, i, i,
			   MHAL_RIU_VIRT_BASE, eng->buf_size,
			   eng->buf_miu, (unsigned long)eng->buf_va,
			   eng->start_miu, eng->end_miu,
			   eng->write_miu, rd_miu,
			   fire_s4, eng->capacity, eng->pending_cmds);
		cq_seq_eng_regs(m, eng);
		seq_puts(m, "-- CMDQ forbidden tag ----------------------------------------------------------\n");
	}
	seq_puts(m, "-- CMDQ Dump Context ----------------------------------------------------------\n");
	return 0;
}

static int cq_open_engdump(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_engdump, NULL);
}

/* ---- /proc/cmdq/finalcmd ---- */

static int cq_show_finalcmd(struct seq_file *m, void *v)
{
	u32 i;

	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		u16 dbg[4];

		if (!cq_engines[i].active)
			continue;
		cq_hw_read_debug_cmd(i, dbg);
		cq_proc_dump_cmd_printk(((u32)dbg[1] << 16) | dbg[0],
					((u32)dbg[3] << 16) | dbg[2]);
	}
	return 0;
}

static int cq_open_finalcmd(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_finalcmd, NULL);
}

/* ---- /proc/cmdq/irqevt ---- */

static int cq_show_irqevt(struct seq_file *m, void *v)
{
	u32 i;

	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		if (!cq_engines[i].active)
			continue;
		seq_printf(m, "[CMDQ_%u] IrqMask: %04x\n",
			   i, cq_hw_rd16(cq_engines[i].bank, 0x47U));
	}
	seq_printf(m, "[CMDQ_%u] echo cmdqId Mask (0x1:poll neq 0x2:poll eq 0x4:wait 0x8:write)\n", cq_dump_sel);
	return 0;
}

static int cq_open_irqevt(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_irqevt, NULL);
}

static bool cq_parse_irqevt(char *text, u32 *first, u32 *last, u32 *mask)
{
	char *arg = strim(text);
	char *separator = strpbrk(arg, " \t\n\r\f\v");
	u32 id;

	if (!separator) {
		*first = 0;
		*last = CQ_ENGINE_COUNT;
		return !kstrtouint(arg, 16, mask);
	}

	*separator = '\0';
	if (kstrtouint(arg, 10, &id) || id >= CQ_ENGINE_COUNT ||
	    kstrtouint(strim(separator + 1), 16, mask))
		return false;

	*first = id;
	*last = id + 1;
	return true;
}

static ssize_t cq_write_irqevt(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char *text;
	u32 first, last, val, i;
	bool ok;
	u16 reg_mask;

	if (!count)
		return 0;
	text = memdup_user_nul(buf, count);
	if (IS_ERR(text))
		return PTR_ERR(text);
	ok = cq_parse_irqevt(text, &first, &last, &val);
	kfree(text);
	if (!ok)
		return count;

	reg_mask = 0;
	if (val & 0x01U)
		reg_mask |= CQ_ERR_POLL_NEQ;
	if (val & 0x02U)
		reg_mask |= CQ_ERR_POLL_EQ;
	if (val & 0x04U)
		reg_mask |= CQ_ERR_WAIT;
	if (val & 0x08U)
		reg_mask |= CQ_ERR_WRITE;

	/* only the four error kinds' bits change; the rest of the mask stays as the engine has it */
	for (i = first; i < last; i++) {
		u16 bank = cq_engines[i].bank;

		if (cq_engines[i].active)
			cq_hw_wr16_pair(bank, 0x47U, (cq_hw_rd16(bank, 0x47U) & ~CQ_ERR_MASK_ALL) | reg_mask);
	}
	return count;
}

/* ---- /proc/cmdq/stat ---- */

static int cq_show_stat(struct seq_file *m, void *v)
{
	u32 i;

	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		struct cq_engine *eng = &cq_engines[i];
		u32 depth, rd_miu, k, idx, shown = 0;
		bool lost = false;
		u16 sram_w, sram_r;

		if (!eng->active)
			continue;

		depth = eng->capacity >= 2U ? eng->capacity - 2U : 0U;
		rd_miu = cq_hw_latch_read_ptr(eng->bank, eng->start_miu);
		sram_w = cq_hw_rd16(eng->bank, 0x0CU) & 0x7FU;
		sram_r = cq_hw_rd16(eng->bank, 0x0DU) & 0x07U;

		seq_printf(m, "[CMDQ_%u]\n"
			      "  Kick History: (curr-max):(%u-%u)\n"
			      "    - buffer depth: %u cmds\n"
			      "    - s,e,w,r: 0x%08x, 0x%08x, 0x%08x, 0x%08x\n"
			      "    - sram w,r: %03u, %03u\n",
			   i,
			   eng->hist_head, CQ_HISTORY_DEPTH,
			   depth,
			   eng->start_miu, eng->end_miu,
			   eng->write_miu, rd_miu,
			   sram_w, sram_r);

		idx = (eng->hist_head + CQ_HISTORY_DEPTH - 1U) %
		      CQ_HISTORY_DEPTH;
		for (k = 0; k < CQ_HISTORY_DEPTH; k++) {
			const struct cq_kick_record *rec = &eng->hist[idx];

			seq_printf(m, "    [%u]: 0x%08x -> %6u cmds @ %u.%u\n",
				   idx, rec->end_miu, rec->cmd_cnt,
				   rec->at.sec, rec->at.nsec);
			/* newest first: once the kicks shown hold more commands than the ring, older ones are written over */
			if (rec->cmd_cnt && (lost || shown + rec->cmd_cnt > depth)) {
				seq_puts(m, "\t\x1b[35m - Buffer has been overwritten - \x1b[m\n");
				lost = true;
			} else if (rec->cmd_cnt && eng->buf_va && eng->buf_size) {
				u32 c, pos = rec->start_miu;

				shown += rec->cmd_cnt;
				for (c = 0; c < rec->cmd_cnt; c++) {
					if (pos < eng->start_miu ||
					    pos > eng->end_miu + 8U)
						break;
					cq_seq_cmd(m, i, eng->buf_va +
						   (pos - eng->start_miu));
					pos += 8U;
					if (pos > eng->end_miu + 8U)
						pos = eng->start_miu;
				}
			}
			idx = (idx + CQ_HISTORY_DEPTH - 1U) % CQ_HISTORY_DEPTH;
		}

		seq_printf(m, "  CMD statistics:\n"
			      "          NULL: %6u\n"
			      "         WRITE: %6u\n"
			      "          WAIT: %6u\n"
			      "        POLLEQ: %6u\n"
			      "       POLLNEQ: %6u\n"
			      "       INVALID: %6u\n",
			   eng->stats.cnt_null,
			   eng->stats.cnt_write,
			   eng->stats.cnt_wait,
			   eng->stats.cnt_polleq,
			   eng->stats.cnt_pollneq,
			   eng->stats.cnt_invalid);
	}
	return 0;
}

static int cq_open_stat(struct inode *inode, struct file *file)
{
	return single_open(file, cq_show_stat, NULL);
}

static ssize_t cq_write_stat(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	u32 val = 0;
	bool ok = false;
	ssize_t ret = cq_parse_user_number(buf, count, "%x", &val, &ok);

	if (ret >= 0 && ok && val < CQ_ENGINE_COUNT && cq_engines[val].active) {
		struct cq_engine *eng = &cq_engines[val];

		pr_info("mhal-cmdq: engine %u statistics cleared\n", eng->id);
		eng->hist_head = 0;
		memset(eng->hist, 0, sizeof(eng->hist));
		memset(&eng->stats, 0, sizeof(eng->stats));
	}
	return ret;
}

/* ---- Registration table ---- */

static const struct proc_ops cq_fops_dbglvl =
	PROC_OPS(cq_open_dbglvl, seq_read, cq_write_dbglvl, seq_lseek, single_release);

static const struct proc_ops cq_fops_dumpall =
	PROC_OPS(cq_open_dumpall, seq_read, cq_write_dumpall, seq_lseek, single_release);

static const struct proc_ops cq_fops_dumpcmd =
	PROC_OPS(cq_open_dumpcmd, seq_read, cq_write_dumpcmd, seq_lseek, single_release);

static const struct proc_ops cq_fops_engdump = PROC_OPS(cq_open_engdump, seq_read, NULL, seq_lseek, single_release);

static const struct proc_ops cq_fops_finalcmd = PROC_OPS(cq_open_finalcmd, seq_read, NULL, seq_lseek, single_release);

static const struct proc_ops cq_fops_irqevt =
	PROC_OPS(cq_open_irqevt, seq_read, cq_write_irqevt, seq_lseek, single_release);

static const struct proc_ops cq_fops_stat = PROC_OPS(cq_open_stat, seq_read, cq_write_stat, seq_lseek, single_release);

struct cq_proc_item {
	const char *name;
	const struct proc_ops *fops;
};

static const struct cq_proc_item cq_proc_items[] = {
	{ "dbglvl",   &cq_fops_dbglvl },
	{ "dumpall",  &cq_fops_dumpall },
	{ "dumpcmd",  &cq_fops_dumpcmd },
	{ "engdump",  &cq_fops_engdump },
	{ "finalcmd", &cq_fops_finalcmd },
	{ "irqevt",   &cq_fops_irqevt },
	{ "stat",     &cq_fops_stat },
};

void cq_proc_setup(void)
{
	size_t i;

	if (cq_proc_root)
		return;

	cq_proc_root = proc_mkdir("cmdq", NULL);
	if (!cq_proc_root)
		return;

	for (i = 0; i < ARRAY_SIZE(cq_proc_items); i++) {
		const struct cq_proc_item *item = &cq_proc_items[i];

		if (proc_create_data(item->name, mc_proc_writable(item->fops) ? 0644 : 0444,
				     cq_proc_root, item->fops, NULL))
			continue;
		/* a file that cannot be made takes back the ones made before it and the directory */
		pr_warn("mhal-cmdq: /proc/cmdq/%s not made\n", item->name);
		while (i--)
			remove_proc_entry(cq_proc_items[i].name, cq_proc_root);
		remove_proc_entry("cmdq", NULL);
		cq_proc_root = NULL;
		return;
	}
}

void cq_proc_teardown(void)
{
	size_t i;

	if (!cq_proc_root)
		return;

	for (i = 0; i < ARRAY_SIZE(cq_proc_items); i++)
		remove_proc_entry(cq_proc_items[i].name, cq_proc_root);
	remove_proc_entry("cmdq", NULL);
	cq_proc_root = NULL;
}
