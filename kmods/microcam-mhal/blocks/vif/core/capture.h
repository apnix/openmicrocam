/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_VIF_CAPTURE_H
#define MICROCAM_VIF_CAPTURE_H

#include <linux/bitops.h>
#include "../vif.h"

enum {
	VIF_CH_BANK = 0x1304,
	VIF_ROUTE_BANK = 0x1303,
	VIF_DMA_RESET_BANK = 0x1302,
	VIF_PIPE_RESET_BANK = 0x1342,
	VIF_NO_INTERFACE = 5,
};

static inline u32 channel_bank(u32 ch)
{
	return VIF_CH_BANK + ch / 4;
}

static inline u32 channel_slot(u32 ch)
{
	return ch % 4;
}

static inline bool paired_hdr(u32 hdr)
{
	return hdr == 1 || hdr == 2 || hdr == 4;
}

static inline u32 port_ring(u32 pipe, u32 port)
{
	return pipe + VIF_PIPES * port;
}

u16 vif_read(u32 bank, u32 reg);
u32 vif_route_for_channel(u32 ch);
void vif_route_pipe(u32 pipe, u32 ch, bool on);
void vif_fifo_select(u32 fifo, u32 ch, bool vc);
bool vif_otp_pipe(u32 pipe);
bool vif_hw_mask(u32 ch);
int vif_hw_set_mask(u32 ch, bool on);
void vif_write_line1(u32 ch, u16 line);
void vif_write_crop(u32 ch, u16 x, u16 y, u16 width, u16 height, bool enable);
void vif_block_irqs(void);
void vif_reset_events(void);
void vif_stop_events(void);
void vif_reset_masks(void);
void vif_model_init(bool first_probe);
extern bool vif_live;
extern struct mutex vif_config_lock;
int vif_fifo_subscribe(u32 group, bool on);
irqreturn_t vif_handle_irq(int irq, void *data);

#endif
