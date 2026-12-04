/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Wave5 encoder picture and header submission. */
#include <linux/bug.h>
#include <linux/kernel.h>
#include "enc_priv.h"

static u32 picture_axi(const struct w5enc_state *e, u32 base, u32 size)
{
	u32 sa = w5_secaxi(enc_standard(e->cfg), e->cfg->width, base, size);

	return (sa & W5_SA_LINE(2) ? 1u << 11 : 0) | (sa & W5_SA_ENC ? 1u << 15 : 0);
}

static u32 picture_qp(const struct enc_pic *p)
{
	return bits(p->force_skip, 1, 0) | bits(p->force_qp_on, 1, 1) |
	       bits(p->force_qp_i, 6, 2) | bits(p->force_qp_p, 6, 8) |
	       bits(p->force_qp_b, 6, 14) | bits(p->force_type_on, 1, 20) |
	       bits(p->force_type, 3, 21) | bits(p->force_idr, 1, 25);
}

static u32 source_format(const struct enc_cfg *c)
{
	static const u8 legacy_order[] = { 15, 0, 11, 12 };
	u32 endian = c->source_endian;
	u32 order = endian < ARRAY_SIZE(legacy_order) ? legacy_order[endian] : ~endian & 15;
	u32 fmt = bits(c->cbcr_interleave, 1, 1) | bits(c->nv21, 1, 0);

	if (c->packed_fmt >= 2 && c->packed_fmt <= 4)
		fmt = c->packed_fmt + 3;
	else if (c->packed_fmt)
		fmt |= 4;
	return fmt | 1u << 5 | order << 6;
}

int w5enc_encode(struct w5enc_state *e, const struct enc_pic *p)
{
	const struct enc_cfg *c = e->cfg;
	u32 bs_opt, sram_base, sram_size;
	int ret;

	w5_op_begin(enc_instance(e));
	sram_base = p->sram_size ? p->sram_base : e->sram_base;
	sram_size = p->sram_size ? p->sram_size : e->sram_size;
	/* the source picture: its index, planes, layout, and the window of the input ring */
	w5_wr(0x144, p->src_end ? ~0u : p->src_idx);
	w5_wr(0x148, lower_32_bits(p->src_y));
	w5_wr(0x14c, lower_32_bits(p->src_cb));
	w5_wr(0x150, lower_32_bits(p->src_cr));
	w5_wr(0x154, p->src_stride << 16 |
		      (c->cbcr_interleave ? p->src_stride : p->src_stride / 2));
	w5_wr(0x158, source_format(c));
	w5_wr(0x15c, c->frame_endian);
	w5_wr(0x198, p->ring_on ? p->ring_start << 16 | p->ring_lines : 0);
	/* the input ring's SRAM, none without the ring */
	w5_wr(0x1a0, p->ring_on ? sram_base : 0);
	w5_wr(0x1a4, p->ring_on ? 1u << 28 | sram_size : 0);
	w5_wr(0x124, picture_axi(e, sram_base, sram_size));
	/* the bitstream: where it goes, its options added to the firmware's own */
	w5_wr(0x118, lower_32_bits(p->bs_vpu));
	w5_wr(0x11c, p->bs_size);
	bs_opt = w5_rd(0x120) | bits(p->bs_flags, 1, 7) |
		 bits(p->bs_flags >> 8, 1, 8);
	w5_wr(0x120, bs_opt);
	/* the picture's coding: forced QP and type, long-term references, the map */
	w5_wr(0x168, picture_qp(p));
	w5_wr(0x16c, bits(p->longterm_ref, 1, 0) | bits(p->longterm_use, 1, 1) |
		      bits(p->bs_flags >> 16, 1, 2));
	w5_wr(0x134, bits(lower_32_bits(p->map_vpu) >> 4, 24, 0));
	w5_wr(0x13c, p->map_kinds);
	w5_wr(0x138, 0);
	w5_wr(0x164, 3);
	w5_wr(0x12c, 0x10);
	w5_wr(0x128, 0);
	w5_wr(0x160, 0);
	if (hevc(c))
		w5_wr(0x140, 0);
	w5_wr(0x170, 0);
	w5_wr(0x174, 0);
	w5_wr(0x178, 0);
	w5_wr(0x17c, 0);
	w5_wr(0x19c, 0x7fffff);
	/* the user data and SEI the picture carries */
	w5_wr(0x180, lower_32_bits(p->user_vpu));
	w5_wr(0x184, bits(p->user_len, 16, 16) | !!p->user_len);
	w5_wr(0x190, lower_32_bits(p->sei_vpu));
	w5_wr(0x194, bits(p->sei_len, 16, 16) | !!p->sei_len);
	ret = enc_issue(e, ENC_PICTURE, ~0u);
	if (ret == W5_NOT_READY)
		ret = W5_FAIL;
	w5_op_end();
	return ret;
}

int w5enc_header(struct w5enc_state *e, u32 kind, u64 dst, u32 room)
{
	int ret;

	w5_op_begin(enc_instance(e));
	w5_wr(0x164, kind);
	w5_wr(0x144, 0);
	w5_wr(0x124, picture_axi(e, e->sram_base, e->sram_size));
	w5_wr(0x118, lower_32_bits(dst));
	w5_wr(0x11c, room);
	ret = enc_issue(e, ENC_PICTURE, ~0u);
	if (!ret)
		e->rd = e->wr = dst;
	w5_op_end();
	return ret;
}
