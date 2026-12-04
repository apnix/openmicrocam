/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef W5ENC_PRIV_H
#define W5ENC_PRIV_H

#include "../include/w5enc.h"

enum {
	ENC_CREATE = 8,
	ENC_DESTROY = 0x20,
	ENC_SET_FB = 0x80,
	ENC_PICTURE = 0x100,
	ENC_SET_PARAM = 0x200,
	ENC_QUERY = 0x4000,
	ENC_UPDATE_BS = 0x8000,
	ENC_QUEUE_REPORT = 0x1e0,
};

static inline bool hevc(const struct enc_cfg *c)
{
	return c->codec == CODEC_HEVC;
}

static inline u32 enc_standard(const struct enc_cfg *c)
{
	return hevc(c) ? 1 : 3;
}

static inline int enc_instance(const struct w5enc_state *e)
{
	return (enc_standard(e->cfg) << 16) | e->idx;
}

static inline u32 bits(u32 val, u32 width, u32 shift)
{
	return (val & ((1u << width) - 1)) << shift;
}

static inline int enc_issue(struct w5enc_state *e, u32 cmd, u32 opt)
{
	int ret = w5_op_issue(cmd, opt, NULL);

	if (ret != W5_TIMEOUT)
		e->queue_status = w5_rd(ENC_QUEUE_REPORT);
	return ret;
}

#endif
