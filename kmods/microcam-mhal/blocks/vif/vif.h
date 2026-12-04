/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_VIF_H
#define MICROCAM_MHAL_VIF_H

#include <linux/fs.h>
#include <mhal/isp_if.h>

#include "vif_abi.h"

static inline bool bt_input(u32 intf)
{
	return intf == VIF_BT656 || intf == VIF_BT1120 ||
	       intf == VIF_BT1120_INTERLEAVED;
}

struct device_node;

enum {
	VIF_GROUPS = 4, VIF_CHNS = 16, VIF_PIPES = 8, VIF_PORTS = 2, VIF_SLOTS = 8,
	VIF_RINGS = VIF_PIPES * VIF_PORTS, VIF_UNROUTED = 0xff,
};

struct vif_group {
	u32 intf, mux, hdr;
	u8 pad;
	u8 plane[VIF_CHNS / VIF_GROUPS];
};

struct vif_chn {
	u32 work, stream_mask;
	bool active, hdr_pair, skip_start;
};

struct vif_pipe {
	u32 port_on[VIF_PORTS];
	s32 port_work[VIF_PORTS];
	u8 ch;
};

struct vif_model {
	struct vif_group group[VIF_GROUPS];
	struct vif_chn channel[VIF_CHNS];
	struct vif_pipe pipe[VIF_PIPES];
	u8 default_pad_map;
};

/* Core writes the model and publishes callback and context together. */
extern struct vif_model vif;

struct vif_size {
	u32 width, height;
};

/*
 * Core serializes every VIF RMW of shared words and each whole indirect window
 * transaction (.40–.49). Keep 1303.01, 1302.09 and 1342.46 writes here, including
 * WDMA reset requests. The ISP's reset (isp/hal/reset.c) also writes the last two
 * words.
 * Core's lock covers VIF only.
 */
void vif_reg_update(u32 bank, u32 reg, u16 mask, u16 value);
void vif_ch_source(u32 ch, u32 source);
void vif_ch_format(u32 ch, u8 a, u8 b, u8 c);
void vif_ch_frame_mask(u32 ch, u32 code);
void vif_ch_crop(u32 ch, u16 x, u16 y, u16 width, u16 height);
void vif_ch_line0(u32 ch, u16 line);
void vif_ch_rgb_in(u32 ch, bool on);
void vif_ch_enable(u32 ch, bool on);
void vif_ch_sw_reset(u32 ch, bool release);
void vif_ch_irq(u32 ch, u8 bits, bool masked);
void vif_ch_irq_clear(u32 ch, u8 bits);
void vif_ch_received(u32 ch, struct vif_size *size);
void vif_ch_skip_start(u32 dev);
bool vif_pipe_debug(u32 pipe);
u32 vif_irq_total_pixels(u32 ch);
void vif_ch_mask(u32 ch, bool masked);
void vif_fifo_vc(u32 fifo, bool on);
void vif_fifo_merge(u32 fifo, u32 mode);
void vif_aff_reset(u32 group);
void vif_wdma_reset(u32 dma);
bool vif_otp_port(u32 port);
u16 vif_efuse(u32 bank_reg);
int vif_port_work(u32 pipe, u32 port, s32 work);
void vif_ev_fire(u32 ch, u32 type, struct vif_ring_elem *elem);

/*
 * Pass NULL for ISPSCL's instance. Config and Enable run in order even on
 * refusal. H_DN, Config and Enable return zero at the VIF boundary.
 * H_DN Status returns the ISPSCL result, including -1.
 */

/* Bus: pin setup, BT/parallel settings and YUV branches of any bus. */
int vif_bus_dt(struct device_node *node);
void vif_bus_put_pads(void);
int vif_bus_group_cfg(u32 group, const struct vif_group_cfg *cfg);
int vif_bus_group_on(u32 group, bool on);
int vif_bus_dev_cfg(u32 dev, const struct vif_dev_cfg *cfg);
int vif_bus_port_cfg(u32 pipe, u32 port, u32 ch, const struct vif_port_cfg *cfg);
/* The HDR companion uses the input size after horizontal downscale. */
int vif_bus_port_yuv(u32 pipe, u32 port, u32 ch, const struct vif_port_cfg *cfg,
		     struct vif_size *size);
void vif_bus_pclk(u32 ch, u32 pad);
u8 vif_bus_field(u32 ch);
u32 vif_bus_yc_swap(u32 ch);
void vif_bus_bt_size(u32 ch, struct vif_size *size);

/*
 * Probe: reset stats, map RIU, initialize the pad map before the first success,
 * read DT, register IRQ/affinity and devices/sysfs. Init rings, mask IRQ,
 * init context, open WDMA, init mask state, set channel bases and mask inputs.
 * The successful-probe flag survives remove. The live flag and public
 * default-pad-map flag are separate.
 *
 * Remove bars submissions, masks and clears
 * sources, unpublishes callbacks and unregisters ISRCB. Drain the entered IRQ
 * and ISRCB paths before closing WDMA and releasing rings and mask state.
 * Unregister device access before releasing its state. The frame's exit uses
 * DrvVif_Deinit; unwind acquired resources on partial probe failure.
 */
void vif_frame_rings_init(void);
void vif_frame_rings_release(void);
int vif_frame_wdma_open(void);
void vif_frame_wdma_close(void);

/*
 * Port config: lock and validate port/route, then publish dev work and port
 * status. Dispatch, check OTP, and take the off path before ring reset. On
 * enable, check work mode, reset the ring and set up the selected bus path.
 * Preserve any published state on refusal. Set running mode on success.
 *
 * Off: reset the cap, publish status, zero/disable YUV2B for BT and MIPI,
 * set port mode off and disable WDMA auto. In frame mode stop FBC and raw
 * store, reset the BT frame index and unregister completion. Realtime YUV
 * on pipe 2 settles on BT and MIPI. BT keeps IRQ when its sibling is on.
 * Otherwise mask, then clear. For parallel, raw-store disable and completion
 * unregister use the pipe. MIPI stops the HDR pair after the primary stop,
 * then removes its route. Carry the request through all stop branches.
 */
int vif_port_off(u32 pipe, u32 port, const struct vif_port_cfg *cfg);
void vif_frame_ring_reset(u32 ring);
int vif_frame_port_on(u32 pipe, u32 port, u32 ch, u32 input,
		      const struct vif_port_cfg *cfg);
int vif_frame_port_config(u32 pipe, u32 port, u32 ch, u32 input,
			  const struct vif_port_cfg *cfg, u32 width, u32 height);
void vif_frame_port_arm(u32 pipe, u32 port);
void vif_frame_auto_off(u32 ring);
void vif_frame_port_off(u32 pipe, u32 port, enum vif_interface intf,
			const struct vif_port_cfg *cfg);
void vif_frame_hdr_off(u32 ring);
int vif_frame_cap(u32 pipe, bool on);

/*
 * In IRQ: frame start for each enabled port, then the MI start callback and
 * ISRCB unless skipped. Apply the pending mask before line work and ISRCB.
 * Process line-1 and pixel events, then clear handled sources. The old IRQ
 * group uses .5b/.5d through DrvVif_EnableInterrupt.
 * Frame serializes ring transitions, indices and reset with one IRQ-safe
 * lock. Call MI/PTS outside that lock and revalidate before committing.
 * Stop bars new work and drains in-flight completions before reuse.
 */
void vif_frame_on_start(u32 ring);
void vif_frame_on_line(u32 ring);
extern const struct file_operations vif_dbg_fops;
ssize_t vif_dbg_ints(char *buf);
ssize_t vif_dbg_info(char *buf);

#endif
