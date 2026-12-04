// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Encoder instance parameters and their effects on the running stream. */
#include <linux/slab.h>
#include "venc_priv.h"

void ve_clear_user(struct ve_inst *v)
{
	unsigned int i;

	for (i = 0; i < v->user_count; i++)
		kfree(v->user[i]);
	v->user_count = 0;
}

static int queue_user(struct ve_inst *v, const void *p)
{
	u32 len = ve_get(p, 12);
	const void *data = (const void *)(uintptr_t)ve_get(p, 8);
	struct ve_user *entry;

	if (!data || !len || len > VE_USER_BYTES || v->user_count == VE_USER_MAX)
		return VE_ARG;
	entry = kmalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return VE_ARG;
	entry->len = len;
	memcpy(entry->data, data, len);
	v->user[v->user_count++] = entry;
	return VE_OK;
}

static int set_refresh(struct enc_cfg *c, u32 enabled, u32 rows)
{
	u32 height = DIV_ROUND_UP(c->height, c->codec == CODEC_AVC ? 16 : 64);

	if (c->ref_mode == 1 || c->ref_mode == 2)
		return VE_ARG;
	if (c->codec == CODEC_HEVC)
		rows = DIV_ROUND_UP(rows, 2);
	if (!enabled || (rows && (u64)rows * c->intra_period >= height)) {
		c->refresh_mode = !!enabled;
		c->mb_refresh_mode = c->refresh_mode;
		c->refresh_arg = rows;
		c->mb_refresh_arg = rows;
	}
	return VE_OK;
}

static void smart_detection(struct enc_cfg *c, const void *p)
{
	int i;
	u32 sum = 0;

	for (i = 0; i < 16; i++)
		sum += get_unaligned_le16((const u8 *)p + 8 + 2 * i);
	if (sum <= 256) {
		c->smart_still = 100 - sum * 100 / 256;
		c->smart_frames = 15;
	}
}

static int set_common(struct ve_inst *v, u32 id, const void *p)
{
	struct enc_cfg *c = &v->cfg;
	u32 op = id & 0xffff, size, value;
	u16 ver = 1;

	switch (op) {
	case 4:		/* the OTP rate rule first, before anything is allocated */
		if (!ve_rate_ok(c))
			return VE_UNSUPPORTED;
		return ve_start(v);
	case 5:
		return ve_stop(v);
	case 0x0c:
	case 0x10:
		size = 0x14;
		break;
	case 0x0d:
	case 0x0f:
	case 0x25:
		size = 0xc;
		break;
	case 0x15:
		size = 0x10;
		break;
	case 0x18:
		size = 0x20;
		break;
	case 0x1b:
		size = 0x28;
		ver = 2;
		break;
	default:
		return op >= 1 && op <= 0x25 ? VE_OK : VE_UNSUPPORTED;
	}
	if (!p || !ve_header(p, size, ver))
		return VE_ARG;
	value = ve_get(p, 8);
	switch (op) {
	case 0x0c:
		if (c->ref_mode != 1 && c->ref_mode != 2 && !c->split_ll && !c->ring_input) {
			c->reencode = (u8)value;
			c->reencode_w0 = ve_get(p, 12);
			c->reencode_w1 = ve_get(p, 16);
		}
		break;
	case 0x0d:
		if (value)
			v->input_hint = value;
		break;
	case 0x0f:
		v->ring_ref = (u8)value;
		if (!v->ring_ref)
			v->since_i = 0;
		break;
	case 0x10:
		return set_refresh(c, (u8)value, ve_get(p, 12));
	case 0x15:
		c->ring_input = value == 2;
		c->ring_mode = c->ring_input && ve_get(p, 12) <= 3 ? ve_get(p, 12) : 0;
		break;
	case 0x18:
		if (READ_ONCE(v->phase))
			return VE_ARG;
		c->map_vpu = value;
		v->map_cb[0] = ve_get(p, 16);
		v->map_cb[1] = ve_get(p, 20);
		break;
	case 0x1b:
		smart_detection(c, p);
		break;
	case 0x25:
		c->fps_int = max(value, 1u);
		break;
	}
	return VE_OK;
}

int ve_set(struct ve_inst *v, u32 id, const void *p)
{
	u32 fx;
	int ret;

	if (!v)
		return VE_NULL;
	if (enc_cfg_is_common(id))
		return set_common(v, id, p);
	if (!p)
		return VE_NULL;
	ret = enc_cfg_set(&v->cfg, id, p, v->state, &fx);
	if (fx & ENC_FX_INST_BUF)
		ve_take_inst_buf(v);
	if (fx & ENC_FX_RESTART_GOP) {
		v->since_i = 0;
		v->force_next_idr = true;
	}
	if (fx & ENC_FX_VUI_WRITE)
		ve_write_vui(v);
	if (fx & ENC_FX_SEI_WRITE)
		ve_write_sei(v, ((const u32 *)p)[2]);
	if (ret)
		return ret;
	if (fx & ENC_FX_RATE_CHECK)
		return ve_rate_ok(&v->cfg) ? VE_OK : VE_UNSUPPORTED;
	if (fx & ENC_FX_USER_DATA)
		return queue_user(v, p);
	return VE_OK;
}

static int get_common(const struct ve_inst *v, u32 op, void *p)
{
	const struct enc_cfg *c = &v->cfg;

	switch (op) {
	case 0x0c:
		if (!ve_header(p, 0x14, 1))
			return VE_ARG;
		*(u8 *)(p + 8) = c->reencode;
		ve_put(p, 12, c->reencode_w0);
		ve_put(p, 16, c->reencode_w1);
		break;
	case 0x0f:
		if (!ve_header(p, 0xc, 1))
			return VE_ARG;
		*(u8 *)(p + 8) = v->ring_ref;
		break;
	case 0x10:
		if (!ve_header(p, 0x14, 1))
			return VE_ARG;
		ve_put(p, 8, !!c->refresh_mode);
		ve_put(p, 12, c->refresh_arg * (c->codec == CODEC_AVC ? 1 : 2));
		ve_put(p, 16, 0);
		break;
	case 0x18:
		if (!ve_header(p, 0x20, 1))
			return VE_ARG;
		ve_put(p, 8, c->map_vpu);
		ve_put(p, 12, 0);
		ve_put(p, 16, v->map_cb[0]);
		ve_put(p, 20, v->map_cb[1]);
		break;
	case 0x22:
		if (!ve_header(p, 0x14, 1))
			return VE_ARG;
		memset(p + 8, 0, 12);
		break;
	default:
		if (op < 1 || op > 0x25)
			return VE_UNSUPPORTED;
		break;
	}
	return VE_OK;
}

int ve_get_param(struct ve_inst *v, u32 id, void *p)
{
	if (!v || !p)
		return VE_NULL;
	if (enc_cfg_is_common(id))
		return get_common(v, id & 0xffff, p);
	return enc_cfg_get(&v->cfg, id, p);
}
