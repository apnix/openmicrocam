/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_VIF_FRAME_H
#define MICROCAM_VIF_FRAME_H

#include "../vif.h"

static inline u32 frame_ring_id(u32 pipe, u32 port)
{
	return pipe + VIF_PIPES * port;
}

int frame_pipe_for_channel(u32 ch);
void frame_debug_reset(void);

int frame_dma_config(u32 ring, u32 width, u32 height, u32 input,
		     bool fbc, bool fields);
void frame_dma_stop(u32 ring);
void frame_dma_raw_off(u32 ring);
void frame_dma_fbc_off(u32 ring);
void frame_dma_index(u32 ring, u32 mode);
void frame_dma_trigger(u32 ring);
void frame_dma_arm(u32 ring, u32 addr, u32 field_addr, u16 pitch, u8 index,
		   bool fields, bool first);
void frame_dma_invalidate(u32 ring);
u32 frame_dma_fence(u32 ring);
u32 frame_dma_done(u32 ring);
void frame_dma_size(u32 ring, struct vif_size *size);

#endif
