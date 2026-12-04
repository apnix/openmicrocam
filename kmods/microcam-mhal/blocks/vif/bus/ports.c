/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/kernel.h>

#include "bus.h"

/* Port-side colour conversion: mhal-vif.md §§10.4, 13. */
enum {
	BAYER_FIRST = 0x2a,
	BAYER_LAST = 0x2d,
	WDMA_YUV422 = 2,
	WDMA_BAYER16 = 3,
	WDMA_FBC = 10,
};

static bool yuv_output(u32 pixel)
{
	return pixel == 0 || (pixel >= 0xe && pixel <= 0x10);
}

static u32 bayer_order(u32 pixel)
{
	return pixel >= BAYER_FIRST && pixel < BAYER_LAST ? pixel - BAYER_FIRST : 3;
}

static int configure_yuv(u32 pipe, u32 port, u32 ch,
			 const struct vif_port_cfg *cfg, struct vif_size *size)
{
	u32 ring = pipe + VIF_PIPES * port;
	bool convert = port || !yuv_output(cfg->pixel);
	u32 intf = vif.group[channel_group(ch)].intf;
	struct ispscl_yuv2b_cfg yuv = { .input_h = size->height };
	u32 input;
	int ret;

	if (!port && convert && (cfg->pixel < BAYER_FIRST || cfg->pixel > BAYER_LAST)) {
		if (intf == VIF_MIPI)
			pr_warn("vif: pipe %u has an unknown output format %u\n", pipe, cfg->pixel);
		return 0;
	}

	if (DrvIspScl_Yuv2B_H_DN_Status(NULL, pipe))
		size->width /= 2;
	yuv.input_w = size->width;
	if (convert) {
		if (intf != VIF_MIPI && vif_bus_yc_swap(ch) && !DrvIspScl_Yuv2B_H_DN_Status(NULL, pipe))
			yuv.swap_yc = 1;
		yuv.bayer = bayer_order(cfg->pixel);
	}
	if (port) {
		yuv.crop_x = cfg->x;
		yuv.crop_y = cfg->y;
		yuv.crop_w = cfg->width;
		yuv.crop_h = cfg->height;
		yuv.output_w = cfg->out_width;
		yuv.output_h = cfg->out_height;
	}
	DrvIspScl_Yuv2B_Config(NULL, ring, &yuv);
	DrvIspScl_Yuv2B_Enable(NULL, ring, convert);

	if (cfg->work == VIF_FRAME) {
		input = cfg->fbc ? WDMA_FBC : convert ? WDMA_BAYER16 : WDMA_YUV422;
		ret = vif_frame_port_config(pipe, port, ch, input, cfg,
					    port ? yuv.output_w : yuv.input_w,
					    port ? yuv.output_h : yuv.input_h);
		if (ret)
			return ret;
		if (!port && convert && !cfg->fbc && cfg->both_fields && intf != VIF_MIPI)
			pr_warn("vif: field pairing is unavailable for BT656 Bayer output\n");
	} else if (!convert) {
		if (cfg->work == VIF_REALTIME) {
			ret = vif_frame_port_on(pipe, port, ch, WDMA_YUV422, cfg);
			if (ret)
				return ret;
		}
		if (pipe == 2)
			DrvIspScl_YuvPipe_Settle(NULL, yuv.input_w, yuv.input_h, 1);
	}

	if (!port && convert)
		DrvIspScl_Yuv2B_SetRunningMode(NULL, pipe, cfg->work == VIF_FRAME);
	return 0;
}

int vif_bus_port_yuv(u32 pipe, u32 port, u32 ch, const struct vif_port_cfg *cfg,
		     struct vif_size *size)
{
	int ret = configure_yuv(pipe, port, ch, cfg, size);

	if (!ret && cfg->work == VIF_FRAME)
		vif_frame_port_arm(pipe, port);
	return ret;
}

int vif_bus_port_cfg(u32 pipe, u32 port, u32 ch, const struct vif_port_cfg *cfg)
{
	const u32 intf = vif.group[channel_group(ch)].intf;
	struct vif_ch_info info;
	struct vif_size size;
	int ret = 0;

	HalVif_GetInfo(ch, &info);
	if (intf != VIF_PARALLEL || cfg->work == VIF_FRAME)
		vif_frame_ring_reset(pipe + VIF_PIPES * port);
	if (intf == VIF_PARALLEL) {
		if (cfg->work == VIF_FRAME) {
			u32 input = cfg->fbc ? WDMA_FBC : info.precision;

			ret = vif_frame_port_config(pipe, port, ch, input, cfg,
						    info.crop_width, info.crop_height);
		}
	} else if (info.rgb) {
		if (port) {
			pr_warn("vif: port 1 requires YUV422 input\n");
			return -1;
		}
		pr_warn("vif: BT656 cannot receive RGB sensor data\n");
	} else {
		vif_bus_bt_size(ch, &size);
		ret = configure_yuv(pipe, port, ch, cfg, &size);
	}

	if (!ret && cfg->work == VIF_FRAME)
		vif_frame_port_arm(pipe, port);
	if (ret)
		return ret;

	if (intf == VIF_PARALLEL || !vif.pipe[pipe].port_on[port ^ 1]) {
		vif_ch_irq_clear(ch, 0xf);
		vif_ch_irq(ch, 3, false);
		vif_ch_enable(ch, true);
	}
	return 0;
}
