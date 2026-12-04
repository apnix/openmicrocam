/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_IQCONV_H
#define MICROCAM_MHAL_IQCONV_H

#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/string.h>
#include "../iq.h"

enum {
	CONV_STATE_BLOCKED = 4,
	CONV_NO_CASCADE = 0xff,
	CONV_SHADING_ROWS = 3,
	CONV_NR3D_GAIN_OFF = offsetof(struct iq_ctx, run.nr3d.profile[0]),
	CONV_NR3D_THD_OFF = offsetof(struct iq_ctx, run.nr3d.profile[1]),
};

/* An IP's rows: their place in the IQ file's and the API's rows, one row's bytes, the row count. */
#define CONV_TABLE(name) { offsetof(struct iq_rows, name), \
	sizeof(((struct iq_outputs *)0)->name), ARRAY_SIZE(((struct iq_rows *)0)->name) }

struct conv_table {
	unsigned int rows_off;
	unsigned int row_bytes;
	unsigned int rows;
};

static const struct conv_table TBL_BNR = CONV_TABLE(bnr);
static const struct conv_table TBL_NR3D = CONV_TABLE(nr3d);
static const struct conv_table TBL_OBC = CONV_TABLE(obc);
static const struct conv_table TBL_OBC_P1 = CONV_TABLE(obc_p1);
static const struct conv_table TBL_LSC = CONV_TABLE(lsc);
static const struct conv_table TBL_ALSC = CONV_TABLE(alsc);
static const struct conv_table TBL_HDR = CONV_TABLE(hdr);
static const struct conv_table TBL_DPC = CONV_TABLE(dpc);
static const struct conv_table TBL_ANTICT = CONV_TABLE(antict);
static const struct conv_table TBL_RGBIR = CONV_TABLE(rgbir);
static const struct conv_table TBL_WDRLOC = CONV_TABLE(wdr_local);
static const struct conv_table TBL_SPIKE = CONV_TABLE(spike_nr);
static const struct conv_table TBL_DM = CONV_TABLE(dm);
static const struct conv_table TBL_XNR = CONV_TABLE(xnr);
static const struct conv_table TBL_YEE = CONV_TABLE(yee);
static const struct conv_table TBL_SIIR = CONV_TABLE(siir);
static const struct conv_table TBL_MXNR = CONV_TABLE(mxnr);
static const struct conv_table TBL_PFC = CONV_TABLE(pfc);
static const struct conv_table TBL_GNR = CONV_TABLE(gnr);
static const struct conv_table TBL_UVM = CONV_TABLE(uvm);
static const struct conv_table TBL_YUVGAMA = CONV_TABLE(gamma_yuv);

static inline bool conv_blocked(const struct iq_ctx *ctx)
{
	return ctx->run.conv_state == CONV_STATE_BLOCKED;
}

static inline bool conv_bypassed(const struct iq_ctx *ctx, enum iq_api_slot slot)
{
	return ctx->api_bypass[slot] == 1;
}

static inline bool conv_enabled(const u8 *payload)
{
	return get_unaligned_le32(payload) == 1;
}

static inline u8 *conv_bytes(struct iq_ctx *ctx, unsigned int offset)
{
	return (u8 *)ctx + offset;
}

static inline const u8 *conv_cbytes(const struct iq_ctx *ctx, unsigned int offset)
{
	return (const u8 *)ctx + offset;
}

static inline u8 *conv_api_row(struct iq_ctx *ctx, const struct conv_table *tbl, unsigned int row)
{
	return (u8 *)&ctx->api + tbl->rows_off + row * tbl->row_bytes;
}

static inline const u8 *conv_file_row(const struct iq_ctx *ctx, const struct conv_table *tbl, unsigned int row)
{
	return (const u8 *)&ctx->file + tbl->rows_off + row * tbl->row_bytes;
}

static inline void conv_reset_table(struct iq_ctx *ctx, const struct conv_table *tbl)
{
	memcpy(conv_api_row(ctx, tbl, 0), conv_file_row(ctx, tbl, 0), tbl->row_bytes * tbl->rows);
}

static inline void conv_clear_byte(struct iq_ctx *ctx, const struct conv_table *tbl, unsigned int field)
{
	unsigned int row;

	for (row = 0; row < tbl->rows; row++)
		conv_api_row(ctx, tbl, row)[field] = 0;
}

static inline const u8 *conv_pick_iso(const u8 *payload, unsigned int entry_bytes, unsigned int row)
{
	if (get_unaligned_le32(payload + 4) == 0)
		return payload + 8 + row * entry_bytes;
	return payload + 8 + IQ_ISO_ROWS * entry_bytes;
}

struct conv_span {
	u16 dst;
	u16 src;
	u16 len;
};

static inline void conv_copy_spans(u8 *dst, const u8 *src,
				   const struct conv_span *spans, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		memcpy(dst + spans[i].dst, src + spans[i].src, spans[i].len);
}

static inline void conv_prepare_pair(struct iq_ctx *ctx, const struct conv_table *tbl,
				     enum iq_api_slot partner_slot, const u8 *partner_payload,
				     u32 iso)
{
	if (conv_bypassed(ctx, partner_slot) || conv_enabled(partner_payload)) {
		if (iso != CONV_NO_CASCADE)
			iq_api_apply(ctx, partner_slot, CONV_NO_CASCADE);
	} else {
		conv_reset_table(ctx, tbl);
	}
}

/* External converter owned by iqapi, invoked by the dummy-ex side channel. */
int iq_api_set_effect(struct iq_ctx *ctx, u32 iso);

/* Bayer-domain converters. */
int iq_api_set_obc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_obc_p1(struct iq_ctx *ctx, u32 iso);
int iq_api_set_ge(struct iq_ctx *ctx, u32 iso);
int iq_api_set_dpc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_dpc_cluster(struct iq_ctx *ctx, u32 iso);
int iq_api_set_rgbir(struct iq_ctx *ctx, u32 iso);
int iq_api_set_demosaic(struct iq_ctx *ctx, u32 iso);
int iq_api_set_pfc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_pfc_extra(struct iq_ctx *ctx, u32 iso);

/* Noise-reduction converters. */
int iq_api_set_spike_nr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_nlm(struct iq_ctx *ctx, u32 iso);
int iq_api_set_gnr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_mxnr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_siir(struct iq_ctx *ctx, u32 iso);
int iq_api_set_xnr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_nr3d(struct iq_ctx *ctx, u32 iso);
int iq_api_set_nr3d_extra(struct iq_ctx *ctx, u32 iso);

/* Sharpness and side-channel converters. */
int iq_api_set_yee(struct iq_ctx *ctx, u32 iso);
int iq_api_set_yee_extra(struct iq_ctx *ctx, u32 iso);
int iq_api_set_test_pattern(struct iq_ctx *ctx, u32 iso);
int iq_api_set_test_pattern_extra(struct iq_ctx *ctx, u32 iso);

/* Tone and HDR converters. */
int iq_api_set_wdr_local(struct iq_ctx *ctx, u32 iso);
int iq_api_set_wdr_curve(struct iq_ctx *ctx, u32 iso);
int iq_api_set_defog(struct iq_ctx *ctx, u32 iso);
int iq_api_set_hdr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_hdr_extra(struct iq_ctx *ctx, u32 iso);

/* Shading converters. */
int iq_api_set_lsc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_alsc(struct iq_ctx *ctx, u32 iso);

#endif
