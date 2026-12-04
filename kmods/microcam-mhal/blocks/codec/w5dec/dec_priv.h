/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef CODEC_DEC_PRIV_H
#define CODEC_DEC_PRIV_H

#include <mhal/core.h>
#include <linux/kernel.h>
#include "../include/w5dec.h"

enum dec_command {
	DEC_CREATE = 0x08,
	DEC_FLUSH = 0x10,
	DEC_DESTROY = 0x20,
	DEC_INIT_SEQ = 0x40,
	DEC_SET_FB = 0x80,
	DEC_PIC = 0x100,
	DEC_VLC = 0x800,
	DEC_QUERY = 0x4000,
	DEC_UPDATE_BS = 0x8000,
};

/* the firmware's standard of the slot; 0xffff while the instance is not open (codec neither AVC nor HEVC) */
static inline u32 dec_standard(const struct w5dec_state *d)
{
	switch (d->open.codec) {
	case CODEC_AVC: return 2;
	case CODEC_HEVC: return 0;
	}
	return 0xffff;
}

static inline u32 dec_instance(const struct w5dec_state *d)
{
	return dec_standard(d) << 16 | d->idx;
}

static inline u32 dec_dimensions(u32 width, u32 height)
{
	return width << 16 | height;
}

static inline u32 dec_endian(const struct w5dec_state *d)
{
	return ~d->open.stream_endian & 0xf;
}

u32 w5_ms(void);
int dec_query(u32 option);
int dec_issue_picture(u32 cmd, u32 opt);
void dec_es_args(const struct w5dec_state *d);
int dec_read_pointer(struct w5dec_state *d);

#endif
