// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP regpath: the register shadow (§5.1). Its only reader is the dbgmg 0x200 trace, which prints each bank as it
 * is taken in and, at each write, the value the shadow held before it. A bank's slot holds its RIU words in register
 * order.
 */
#include <linux/kernel.h>
#include <mhal/core.h>
#include "regpath.h"

#define SH_WORDS	0x80
#define SH_ROW		16	/* words per trace line */

/* the banks the shadow holds, by address */
static const u16 sh_bank[] = {
	0x1037, 0x1038, 0x1150, 0x1151, 0x1152, 0x1153, 0x1156, 0x1157, 0x1158, 0x1160, 0x1161, 0x1163, 0x116F,
	0x1170, 0x1171, 0x1172, 0x1173, 0x1174, 0x1175, 0x1176, 0x1177, 0x1178, 0x1179, 0x145A, 0x145B,
};
#define SH_BANKS	ARRAY_SIZE(sh_bank)

static u16 sh_mem[SH_BANKS][SH_WORDS];

static bool trace_on(void)
{
	return disp_dbgmg & 0x200;
}

/* a register's word in the shadow, NULL for a bank outside it */
static u16 *sh_word(u32 reg)
{
	unsigned s;

	for (s = 0; s < SH_BANKS; s++)
		if (sh_bank[s] == reg >> 8)
			return &sh_mem[s][(reg & 0xff) >> 1];
	return NULL;
}

static void trace_bank(unsigned s)
{
	char row[SH_ROW * 5 + 1];
	unsigned r, i;

	for (r = 0; r < SH_WORDS; r += SH_ROW) {
		for (i = 0; i < SH_ROW; i++)
			sprintf(row + 5 * i, " %04x", sh_mem[s][r + i]);
		rp_trace("shadow %06x:%s", DISP_REG(sh_bank[s], r), row);
	}
}

void rp_shadow_fill(void)
{
	unsigned s, i;

	for (s = 0; s < SH_BANKS; s++) {
		const u8 __iomem *riu = mhal_riu_direct(sh_bank[s], 0);

		for (i = 0; i < SH_WORDS; i++)
			sh_mem[s][i] = readw(riu + 4 * i);
		if (trace_on())
			trace_bank(s);
	}
}

void rp_shadow_note16(u32 reg, u16 val, u16 mask)
{
	u16 *word = sh_word(reg);

	if (!word)
		return;
	if (trace_on())
		rp_trace("shadow %06x was %04x, write %04x mask %04x", reg, *word, val, mask);
	*word = (*word & ~mask) | (val & mask);
}

void rp_shadow_note8(u32 reg, u8 val, u8 mask)
{
	u16 *word = sh_word(reg);
	unsigned shift = (reg & 1) * 8;
	u8 was;

	if (!word)
		return;
	was = *word >> shift;
	if (trace_on())
		rp_trace("shadow %06x was %02x, write %02x mask %02x", reg, was, val, mask);
	*word = (*word & ~((u16)mask << shift)) | ((u16)(val & mask) << shift);
}
