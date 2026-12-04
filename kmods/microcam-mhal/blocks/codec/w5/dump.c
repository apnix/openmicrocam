// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "w5": the VPU state dump core prints after a command error or a timeout (§4.7). Where the VCPU and the bit
 * processor stand is read and printed always; the VCPU's registers and the BPU and VCE register files only when the
 * "dbg" entry of the log table is at level 3 or more.
 */
#include <linux/kernel.h>
#include "w5_priv.h"

#define LOG_DBG			10	/* "dbg" in the log table */
#define LOG_WIDE		3

#define H_VCPU_REG_SEL		0x014	/* 0x200 | n selects VCPU register n into 0x01c */
#define H_VCPU_REG_VAL		0x01c
#define VCPU_REGS		25

#define FIO_BPU_FIRST		0x8000
#define FIO_BPU_END		0x8100
#define FIO_BIT_PC		0x8018
#define FIO_BIT_BUSY		0x8030
#define FIO_BIT_STACK0		0x8080
#define FIO_BIT_STACK1		0x8084
#define FIO_IRB_ADDR		0x8074	/* 0x110000 | register: an IRB read */
#define FIO_IRB_DATA		0x8078
#define FIO_IRB_READY		0x807c	/* bit 0 */
#define MIB_FIRST		0x110
#define MIB_COUNT		8
#define FIO_VCE_ADDR		0x8300	/* 0x8000 | word index */
#define FIO_VCE_DATA		0x8304
#define FIO_VCE_STATUS		0x8308	/* 1 when the word came */
#define VCE_END			0x200
#define VCE_NONE		0xfffffffe

#define PC_SAMPLES		20

#define WORDS_MAX		PC_SAMPLES

static bool wide;

#define NO_ADDR			~0u

/* one log line: a label, the first word's address unless NO_ADDR, then the words in hex */
static void print_words(const char *label, u32 at, const u32 *v, int n)
{
	char buf[WORDS_MAX * 9 + 1];
	int i, len = 0;

	for (i = 0; i < n; i++)
		len += scnprintf(buf + len, sizeof(buf) - len, " %08x", v[i]);
	if (at == NO_ADDR)
		printk("w5 dump: %s:%s\n", label, buf);
	else
		printk("w5 dump: %s %04x:%s\n", label, at, buf);
}

static u32 vce_word(u32 addr)
{
	w5_fio_wr(FIO_VCE_STATUS, 0);
	w5_fio_wr(FIO_VCE_ADDR, 0x8000 | addr >> 2);
	if (w5_fio_rd(FIO_VCE_STATUS) == 1)
		return w5_fio_rd(FIO_VCE_DATA);
	printk("w5 dump: vce word %04x gave no answer\n", addr);
	return VCE_NONE;
}

/* the IRB answers within a few polls; one that has not answered in MIB_WAIT_MS is shown as VCE_NONE */
#define MIB_WAIT_MS		2

static u32 mib_word(u32 reg)
{
	u32 t0 = w5_ms();

	w5_fio_wr(FIO_IRB_ADDR, 0x110000 | reg);
	while (!(w5_fio_rd(FIO_IRB_READY) & 1))
		if (w5_ms() - t0 > MIB_WAIT_MS) {
			printk("w5 dump: mib %03x gave no answer\n", reg);
			return VCE_NONE;
		}
	return w5_fio_rd(FIO_IRB_DATA);
}

/* the VCPU: when wide, its registers (16 general, then the control ones; 20 is not shown), then where its PC runs */
static void vcpu_state(void)
{
	u32 r[VCPU_REGS], pc[PC_SAMPLES];
	int n;

	if (wide) {
		for (n = 0; n < VCPU_REGS; n++) {
			if (n == 20)
				continue;
			w5_wr(H_VCPU_REG_SEL, 0x200 | n);
			r[n] = w5_rd(H_VCPU_REG_VAL);
		}
		for (n = 0; n < 16; n += 4)
			print_words("vcpu gpr", n, r + n, 4);
		printk("w5 dump: vcpu cr0 %08x cr1 %08x ml %08x mh %08x\n", r[16], r[17], r[18], r[19]);
		printk("w5 dump: vcpu lr %08x pc %08x sr %08x ssp %08x\n", r[21], r[22], r[23], r[24]);
	}
	for (n = 0; n < PC_SAMPLES; n++)
		pc[n] = w5_rd(H_VCPU_PC);
	print_words("vcpu pc x20", NO_ADDR, pc, PC_SAMPLES);
}

static void bit_pc(void)
{
	u32 pc[PC_SAMPLES];
	int n;

	for (n = 0; n < PC_SAMPLES; n++)
		pc[n] = w5_fio_rd(FIO_BIT_PC);
	print_words("bit pc x20", NO_ADDR, pc, PC_SAMPLES);
}

/* a register file four words a line, through one of the two FIO readers */
static void file_rows(const char *label, u32 first, u32 end, u32 (*rd)(u32))
{
	u32 row[4], a;
	int i;

	for (a = first; a < end; a += 16) {
		for (i = 0; i < 4; i++)
			row[i] = rd(a + 4 * i);
		print_words(label, a, row, 4);
	}
}

static void mib_regs(void)
{
	u32 v[MIB_COUNT];
	int i;

	for (i = 0; i < MIB_COUNT; i++)
		v[i] = mib_word(MIB_FIRST + i);
	print_words("mib", MIB_FIRST, v, MIB_COUNT);
}

/* the bit processor: where its PC runs, its register file when wide, its busy word, the top two words of its stack */
static void bit_state(void)
{
	u32 busy, s0;

	bit_pc();
	if (wide)
		file_rows("bpu", FIO_BPU_FIRST, FIO_BPU_END, w5_fio_rd);
	busy = w5_fio_rd(FIO_BIT_BUSY);
	s0 = w5_fio_rd(FIO_BIT_STACK0);
	printk("w5 dump: bit busy %08x stack %08x %08x\n", busy, s0, w5_fio_rd(FIO_BIT_STACK1));
}

/* the SoC has one VPU core (§1) */
void w5_dump(void)
{
	wide = codec_log_on(LOG_DBG, LOG_WIDE) > 0;
	printk("w5 dump: VPU state%s\n", wide ? ", with the register files" : "");
	vcpu_state();
	bit_state();
	mib_regs();
	if (wide)
		file_rows("vce", 0, VCE_END, vce_word);
	printk("w5 dump: end\n");
}
