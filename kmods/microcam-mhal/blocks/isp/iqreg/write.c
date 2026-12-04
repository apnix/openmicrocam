/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * One IQ parameter into the shadow image [R isp-4-iq-engine.md §10.1]. Each bank has a
 * 0x200-byte image, one 16-bit register per 32-bit slot; the apply copies it to the
 * hardware later.
 */
#include <linux/bitops.h>
#include <linux/module.h>
#include "iqreg.h"

#define P(param, bank_code, register, field, block_offset) \
	[(param) - IQ_REG_FIRST] = { (bank_code), (register), (block_offset), (field) }
static const struct iq_reg_param iq_reg_params[IQ_REG_LAST - IQ_REG_FIRST + 1] = {
#include "regmap.inc"
};
#undef P

/* The banks of the shadow's images, by their place in it. */
#define CODE(code) 0x##code,
static const u8 iq_bank_codes[IQ_BANKS] = { IQ_BANK_CODES(CODE) };
#undef CODE

u16 *iq_bank_image(struct iq_shadow *shadow, u8 bank)
{
	u32 i;

	if (bank == 0x12 || bank == 0x13)
		return shadow->black_level[bank - 0x12].reg;
	for (i = 0; i < IQ_BANKS; i++)
		if (iq_bank_codes[i] == bank)
			return shadow->bank[i].reg;
	return NULL;
}

static void iq_put_field(u16 *reg, u32 value, u32 mask)
{
	*reg = (*reg & ~mask) | (value & mask);
}

/*
 * Small fields share a register: the first holds what fits above the mask's lowest bit,
 * the last the remainder, every other one 16 / width of them from bit 0. Each element is
 * a byte, whatever the parameter's type.
 */
static void iq_pack(u16 *reg, const u8 *src, s32 count, u32 bit, u32 width)
{
	s32 k;

	for (k = 0; k < count; k++, bit += width)
		iq_put_field(reg, (u32)src[k] << bit, GENMASK(bit + width - 1, bit));
}

void iq_write_shadow_fields(const struct iq_cfg *cfg, struct iq_shadow *shadow, const u8 *src, u32 param)
{
	const struct iq_reg_param *p = &iq_reg_params[param - IQ_REG_FIRST];
	struct iq_item_info info;
	s32 n, i, width, first = 0, per = 0, last = 0;
	u32 bits = 0, shift, value, rest;
	u16 *reg;

	if (p->bank == 0xff)
		return;
	reg = iq_bank_image(shadow, p->bank);
	if (!reg)
		return;
	reg += 2 * p->reg;
	iq_item_lookup(cfg, param, &info);
	width = iq_item_width(info.type);
	n = info.columns;
	for (rest = p->mask & 0xffff; rest; rest &= rest - 1)
		bits++;
	shift = p->mask & 0xffff ? __ffs(p->mask) : 16;
	if (bits) {
		first = (16 - shift) / bits;
		per = 16 / bits;
		last = (n - first) % per;
	}

	for (i = 0; i < n;) {
		switch (param) {
		case 0x19f:	/* IQ_NR3D_PR_RATIO_CONF: two 5-bit values per register */
			*reg = src[i] | src[i + 1] << 5;
			reg += 2;
			i += 2;
			continue;
		case 0x1b5:	/* IQ_NR3D_NPF_NODE_DIST: six registers between elements 9 and 10 */
			if (i == 10)
				reg += 12;
			*reg = src[i++];
			reg += 2;
			continue;
		case 0x33b:	/* IQ_YEE_MOT_NR_STR: one, seven byte pairs, one in the high byte */
			if (i == 0)
				*reg = src[i++];
			else if (i < 15)
				*reg = src[i] << 8 | src[i + 1], i += 2;
			else if (i == 15)
				*reg = src[i++] << 8;
			else
				return;
			reg += 2;
			continue;
		case 0x352:	/* IQ_YEE_LABELN_WEISTR: one register between elements 5 and 6 */
			if (i == 6)
				reg += 2;
			*reg = ((const u16 *)src)[i++];
			reg += 2;
			continue;
		}
		if (bits < 9 && n > 1) {
			s32 count = shift && i == 0 ? first : n - last == i ? last : per;

			iq_pack(reg, src + i, count, i == 0 && shift ? shift : 0, bits);
			i += count;
			reg += 2;
		} else if ((s32)p->mask < 0x10000) {
			/* An element neither 1 nor 2 bytes wide writes 0. */
			value = width == 1 ? src[i] : width == 2 ? ((const u16 *)src)[i] : 0;
			iq_put_field(reg, (value << shift) & 0xffff, p->mask);
			i++;
			reg += 2;
		} else {
			u32 word = ((const u32 *)src)[i++];

			reg[0] = word;
			reg[2] = word >> 16;
			reg += 4;
		}
	}
}

void iq_reg_write_range(struct iq_ctx *ctx, const void *block, u32 first, u32 last)
{
	u32 param;

	for (param = first; param <= last; param++)
		iq_write_shadow_fields(ctx->cfg, ctx->shadow,
			  (const u8 *)block + iq_reg_params[param - IQ_REG_FIRST].offset, param);
}
