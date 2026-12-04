/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>

#include "capture.h"

/* Group, device, pipe and port configuration: mhal-vif.md §§8–10. */
struct vif_model vif;
DEFINE_MUTEX(vif_config_lock);

void vif_model_init(bool first_probe)
{
	u32 g, ch, pipe;

	for (g = 0; g < VIF_GROUPS; g++) {
		struct vif_group *group = &vif.group[g];

		group->intf = VIF_NO_INTERFACE;
		group->mux = 0;
		group->hdr = 0;
		if (first_probe) {
			group->pad = VIF_UNROUTED;
			memset(group->plane, VIF_UNROUTED, sizeof(group->plane));
		}
	}
	for (ch = 0; ch < VIF_CHNS; ch++) {
		vif.channel[ch] = (struct vif_chn) {
			.work = ch < 4 ? VIF_OFF : VIF_REALTIME,
			.stream_mask = 1,
		};
	}
	for (pipe = 0; pipe < VIF_PIPES; pipe++)
		vif.pipe[pipe] = (struct vif_pipe) {
			.port_work = { VIF_OFF, VIF_OFF },
			.ch = VIF_UNROUTED,
		};
}

int MHal_VIF_Init(void)
{
	u32 ch, pipe;

	mutex_lock(&vif_config_lock);
	for (ch = 0; ch < VIF_CHNS; ch++)
		DrvVif_InputMask(ch, 1, 0);
	vif_block_irqs();
	for (pipe = 0; pipe < VIF_PIPES; pipe++)
		vif_route_pipe(pipe, 0, false);
	mutex_unlock(&vif_config_lock);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_Init);

int MHal_VIF_Deinit(void)
{
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_Deinit);

int MHal_VIF_Reset(void)
{
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_Reset);

int MHal_VIF_GroupSetConfig(u32 group, const struct vif_group_cfg *cfg,
			    const struct vif_mem_ops *ops)
{
	struct vif_group *entry;
	int ret = 0;

	if (group >= VIF_GROUPS || !cfg)
		return 0;
	if (cfg->intf > VIF_MIPI)
		return 0;
	mutex_lock(&vif_config_lock);
	entry = &vif.group[group];
	if (cfg->intf == VIF_MIPI) {
		vif_fifo_vc(group, true);
		if (cfg->hdr <= 4)
			entry->hdr = cfg->hdr;
		else
			ret = -1;
	} else {
		ret = vif_bus_group_cfg(group, cfg);
	}
	if (!ret) {
		entry->intf = cfg->intf;
		entry->mux = bt_input(cfg->intf) ? cfg->mux : 3;
	}
	mutex_unlock(&vif_config_lock);
	return ret;
}
EXPORT_SYMBOL(MHal_VIF_GroupSetConfig);

static int set_group_enabled(u32 group, bool on)
{
	u32 intf;
	int ret;

	if (group >= VIF_GROUPS)
		return 0;

	mutex_lock(&vif_config_lock);
	if (!vif_live) {
		mutex_unlock(&vif_config_lock);
		return -1;
	}
	intf = vif.group[group].intf;
	if (bt_input(intf))
		vif_bus_group_on(group, on);
	ret = intf <= VIF_MIPI ? vif_fifo_subscribe(group, on) : -1;
	if (!on)
		vif_fifo_vc(group, false);
	mutex_unlock(&vif_config_lock);
	return ret;
}

int MHal_VIF_GroupEnable(u32 group)
{
	return set_group_enabled(group, true);
}
EXPORT_SYMBOL(MHal_VIF_GroupEnable);

int MHal_VIF_GroupDisable(u32 group)
{
	return set_group_enabled(group, false);
}
EXPORT_SYMBOL(MHal_VIF_GroupDisable);

int MHal_VIF_GroupReset(u32 group, u32 kind)
{
	if (kind != 0)
		return -1;
	vif_aff_reset(group);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_GroupReset);

static bool yuv_pixel(u32 pixel)
{
	return pixel == 0 || (pixel >= 0xe && pixel <= 0x10);
}

static void configure_mipi_image(u32 ch, const struct vif_dev_cfg *cfg,
				 u8 a, u8 c, bool primary)
{
	vif_ch_frame_mask(ch, 0);
	vif_ch_format(ch, a, 0, c);
	if (primary)
		vif_ch_rgb_in(ch, !yuv_pixel(cfg->pixel));
	vif_ch_crop(ch, cfg->x, cfg->y, cfg->width, cfg->height);
	if (primary)
		vif_ch_source(ch, 0);
	vif_ch_line0(ch, cfg->height - cfg->height * 3 / 10);
}

static int configure_mipi(u32 ch, const struct vif_dev_cfg *cfg)
{
	static const u8 precision[] = { 0, 1, 3, 2, 2 };
	const struct vif_group *group = &vif.group[ch / 4];
	u32 hdr = group->hdr;
	u8 pad = READ_ONCE(group->pad);
	u8 a, c;

	if (cfg->precision >= ARRAY_SIZE(precision))
		return -1;
	a = cfg->precision == 3;
	c = precision[cfg->precision];

	vif_bus_pclk(ch, pad);
	configure_mipi_image(ch, cfg, a, c, true);
	if (ch + 1 >= VIF_CHNS)
		return 0;
	if (hdr == 1 || hdr == 2) {
		configure_mipi_image(ch + 1, cfg, a, c, false);
	} else if (hdr == 4) {
		u16 height = cfg->height * 2;

		vif_ch_format(ch + 1, a, 0, c);
		vif_write_crop(ch, cfg->x, cfg->y, cfg->width, height, false);
		vif_ch_crop(ch + 1, cfg->x, cfg->y, cfg->width, height);
		vif_bus_pclk(ch + 1, pad);
		vif_ch_line0(ch + 1, cfg->height - cfg->height * 3 / 10);
		if (!channel_slot(ch)) {
			vif_reg_update(channel_bank(ch), 0, BIT(5), 0);
			vif_reg_update(channel_bank(ch), 0, BIT(4), BIT(4));
		}
	}
	return 0;
}

int MHal_VIF_DevSetConfig(u32 dev, const struct vif_dev_cfg *cfg)
{
	u32 intf;
	int ret = 0;

	if (dev >= VIF_CHNS || !cfg)
		return -1;

	mutex_lock(&vif_config_lock);
	if (dev == 12)
		vif_fifo_select(3, dev, true);
	if (cfg->line1_cb) {
		vif_write_line1(dev, cfg->line1);
		MHal_VIF_RegisterEventCallback(dev, 2, cfg->line1_cb, 0, NULL);
	}

	intf = vif.group[dev / 4].intf;
	if (intf == VIF_MIPI)
		ret = configure_mipi(dev, cfg);
	else if (intf < VIF_MIPI)
		ret = vif_bus_dev_cfg(dev, cfg);
	mutex_unlock(&vif_config_lock);
	return ret;
}
EXPORT_SYMBOL(MHal_VIF_DevSetConfig);

static int set_device_enabled(u32 dev, bool on)
{
	const struct vif_group *group;
	int ret = 0;

	if (dev >= VIF_CHNS)
		return -1;

	mutex_lock(&vif_config_lock);
	group = &vif.group[dev / 4];
	WRITE_ONCE(vif.channel[dev].active, on);
	if (paired_hdr(group->hdr) && dev + 1 < VIF_CHNS &&
	    (on || group->hdr != 4 || !channel_slot(dev)))
		WRITE_ONCE(vif.channel[dev + 1].active, on);
	if (group->intf == VIF_MIPI || group->intf == VIF_PARALLEL) {
		if (!on)
			vif_ch_enable(dev, false);
		vif_ch_sw_reset(dev, on);
		if (paired_hdr(group->hdr) && dev + 1 < VIF_CHNS &&
		    (on || group->hdr == 4 || vif.channel[dev].work == VIF_FRAME)) {
			if (!on)
				vif_ch_enable(dev + 1, false);
			vif_ch_sw_reset(dev + 1, on);
		}
	} else if (!bt_input(group->intf)) {
		ret = -1;
	}
	mutex_unlock(&vif_config_lock);
	return ret;
}

int MHal_VIF_DevEnable(u32 dev)
{
	return set_device_enabled(dev, true);
}
EXPORT_SYMBOL(MHal_VIF_DevEnable);

int MHal_VIF_DevDisable(u32 dev)
{
	return set_device_enabled(dev, false);
}
EXPORT_SYMBOL(MHal_VIF_DevDisable);

u32 vif_route_for_channel(u32 ch)
{
	u32 pipe;

	for (pipe = 0; pipe < VIF_PIPES; pipe++)
		if (READ_ONCE(vif.pipe[pipe].ch) == ch)
			return pipe;
	return VIF_UNROUTED;
}

int MHal_VIF_PipeSetConfig(u32 dev, u32 pipe, const struct vif_pipe_cfg *cfg)
{
	if (dev >= VIF_CHNS || pipe >= VIF_PIPES || !cfg || !vif_otp_pipe(pipe))
		return -1;

	mutex_lock(&vif_config_lock);
	if (cfg->on == 1) {
		u32 swap;

		vif_route_pipe(pipe, dev, true);
		swap = vif_bus_yc_swap(dev);
		DrvIspScl_Yuv2B_H_DN(NULL, pipe, cfg->halve, cfg->halve && swap);
	} else if (cfg->on == 0) {
		vif_route_pipe(pipe, 0, false);
		DrvIspScl_Yuv2B_H_DN(NULL, pipe, 0, 0);
	}
	mutex_unlock(&vif_config_lock);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_PipeSetConfig);

int MHal_VIF_PipeQuery(void)
{
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_PipeQuery);

int DrvVif_GetVifChnByPipe(u32 pipe, u32 *ch)
{
	u32 physical = pipe < VIF_PIPES ? READ_ONCE(vif.pipe[pipe].ch) : 0;

	if (ch && physical <= VIF_CHNS)
		*ch = physical;
	return 0;
}
EXPORT_SYMBOL(DrvVif_GetVifChnByPipe);

int DrvVif_GetWdmaInputFmt(u32 ring)
{
	u32 ch;

	if (ring >= VIF_RINGS)
		return DrvVif_GetSensorInputFmt(0);
	ch = READ_ONCE(vif.pipe[ring % VIF_PIPES].ch);
	if (ch >= VIF_CHNS)
		return -1;
	return DrvVif_GetSensorInputFmt(ch);
}
EXPORT_SYMBOL(DrvVif_GetWdmaInputFmt);

int vif_port_work(u32 pipe, u32 port, s32 work)
{
	if (work == VIF_REALTIME && (pipe >= 3 || port)) {
		pr_warn("vif: realtime mode is unavailable\n");
		return -1;
	}
	WRITE_ONCE(vif.pipe[pipe].port_work[port], work);
	return 0;
}

static void stop_irq(u32 ch)
{
	vif_ch_irq(ch, 3, true);
	vif_ch_irq_clear(ch, 0xf);
}

static void yuv_off(u32 ring)
{
	const struct ispscl_yuv2b_cfg empty = { 0 };

	DrvIspScl_Yuv2B_Config(NULL, ring, &empty);
	DrvIspScl_Yuv2B_Enable(NULL, ring, 0);
}

static void pair_channels(u32 ch, bool paired)
{
	WRITE_ONCE(vif.channel[ch].hdr_pair, paired);
	WRITE_ONCE(vif.channel[ch + 1].hdr_pair, paired);
}

/* The HDR pair's second channel and its routes, after the first channel's port stopped. */
static void end_hdr_port(u32 pipe, u32 port, u32 ch, u32 width,
			 const struct vif_port_cfg *cfg)
{
	bool frame = cfg->work == VIF_FRAME;
	bool companion = pipe + 1 < VIF_PIPES;

	pair_channels(ch, false);
	if (frame && companion) {
		WRITE_ONCE(vif.pipe[pipe + 1].port_on[port], cfg->on);
		yuv_off(pipe + 1);
		vif_frame_hdr_off(pipe + 1);
	} else if (cfg->work == VIF_REALTIME) {
		vif_wdma_reset(port_ring(pipe, port));
	}
	stop_irq(ch + 1);

	/* The routes go back to no channel, then the FIFOs a wide or realtime pair took to channels 0 and 4. */
	if (companion)
		vif_route_pipe(pipe + 1, 0, false);
	if (cfg->work == VIF_REALTIME || width >= 0xa00) {
		if (frame)
			vif_route_pipe(pipe, 0, false);
		vif_fifo_select(0, 0, false);
		vif_fifo_select(1, 4, false);
	}
}

int vif_port_off(u32 pipe, u32 port, const struct vif_port_cfg *cfg)
{
	u32 ch = vif.pipe[pipe].ch;
	u32 ring = port_ring(pipe, port);
	const struct vif_group *group;
	struct vif_ch_info info;
	bool mipi, parallel;

	if (ch >= VIF_CHNS)
		return -1;
	group = &vif.group[ch / 4];
	mipi = group->intf == VIF_MIPI;
	parallel = group->intf == VIF_PARALLEL;

	/* Capture stops and the port leaves its mode before any of its hardware does. */
	vif_frame_cap(pipe, false);
	WRITE_ONCE(vif.pipe[pipe].port_on[port], cfg->on);
	vif_port_work(pipe, port, VIF_OFF);
	if (mipi)
		HalVif_GetInfo(ch, &info);

	/* The path to memory: the ISPSCL conversion, then the DMA. */
	if (!parallel)
		yuv_off(ring);
	vif_frame_auto_off(ring);
	if (cfg->work == VIF_FRAME)
		vif_frame_port_off(pipe, port, group->intf, cfg);
	else if (!parallel && pipe == 2 && yuv_pixel(cfg->pixel))
		DrvIspScl_YuvPipe_Settle(NULL, 0, 0, 0);

	/* A BT channel serves both ports: its interrupts stop with the last one. */
	if (!bt_input(group->intf) || !READ_ONCE(vif.pipe[pipe].port_on[port ^ 1]))
		stop_irq(ch);
	if (mipi && group->hdr && ch + 1 < VIF_CHNS)
		end_hdr_port(pipe, port, ch, info.crop_width, cfg);
	return 0;
}

static void arm_channel(u32 ch)
{
	vif_ch_irq_clear(ch, 0xf);
	vif_ch_irq(ch, 3, false);
	vif_ch_enable(ch, true);
}

static void set_route(u32 pipe, u16 source)
{
	vif_reg_update(VIF_ROUTE_BANK, 0x10 + pipe, 0x307, source);
}

/* An HDR pair takes two pipes: the first channel on this one, the second on the next. */
static int route_hdr(u32 pipe, u32 port, u32 ch, u32 width, u32 work)
{
	u32 other = ch + 1;
	u16 group = ch / 4;
	bool wide = width >= 0xa00;

	if (other >= VIF_CHNS)
		return -1;
	pair_channels(ch, true);
	if (work == VIF_FRAME && (pipe == VIF_PIPES - 1 || (wide && ch != 0)))
		return -1;

	if (work == VIF_REALTIME) {
		set_route(0, 0x100);
		set_route(1, 1);
		vif_fifo_select(0, other, false);
		vif_fifo_select(1, ch, false);
	} else if (pipe + 1 < VIF_PIPES) {
		set_route(pipe, wide ? 0x101 : group | 0x100);
		set_route(pipe + 1, group);
		if (wide) {
			vif_fifo_select(0, ch, false);
			vif_fifo_select(1, other, false);
		}
	}
	if (pipe + 1 < VIF_PIPES) {
		WRITE_ONCE(vif.pipe[pipe + 1].ch, other);
		WRITE_ONCE(vif.pipe[pipe + 1].port_on[port], vif.pipe[pipe].port_on[port]);
	}
	return 0;
}

static int start_mipi_port(u32 pipe, u32 port, u32 ch, const struct vif_port_cfg *cfg)
{
	struct vif_ch_info info;
	struct vif_size dma_size;
	bool pair = vif.group[ch / 4].hdr != 0;
	u32 input;
	int ret;

	HalVif_GetInfo(ch, &info);
	vif_frame_ring_reset(port_ring(pipe, port));
	if (pair && route_hdr(pipe, port, ch, info.crop_width, cfg->work))
		return -1;
	if (port && info.rgb) {
		pr_warn("vif: port 1 requires YUV422 input\n");
		return -1;
	}

	dma_size = (struct vif_size) { info.crop_width, info.crop_height };
	input = cfg->fbc ? 10 : info.precision;
	if (!info.rgb) {
		ret = vif_bus_port_yuv(pipe, port, ch, cfg, &dma_size);
		if (ret)
			return ret;
	} else if (cfg->work == VIF_FRAME) {
		ret = vif_frame_port_config(pipe, port, ch, input, cfg,
					    info.crop_width, info.crop_height);
		if (ret)
			return ret;
		vif_frame_port_arm(pipe, port);
	}
	if (pair && !port && cfg->work == VIF_FRAME) {
		ret = vif_frame_port_config(pipe + 1, port, ch + 1, input, cfg,
					    dma_size.width, dma_size.height);
		if (ret)
			return ret;
		vif_frame_port_arm(pipe + 1, port);
	}
	arm_channel(ch);
	if (pair)
		arm_channel(ch + 1);
	return 0;
}

static int change_port(u32 pipe, u32 port, const struct vif_port_cfg *cfg)
{
	u32 ch = vif.pipe[pipe].ch;
	u32 intf;

	if (!vif_live || ch >= VIF_CHNS)
		return -1;
	intf = vif.group[ch / 4].intf;
	WRITE_ONCE(vif.channel[ch].work, cfg->work);
	WRITE_ONCE(vif.pipe[pipe].port_on[port], cfg->on);

	if (intf > VIF_MIPI)
		return 0;
	if (!vif_otp_port(port)) {
		pr_warn("vif: chip configuration disables port 1\n");
		return -1;
	}
	if (intf == VIF_PARALLEL && port != 0) {
		pr_warn("vif: parallel input has no port 1\n");
		return -1;
	}
	if (!cfg->on) {
		vif_port_off(pipe, port, cfg);
		return 0;
	}
	if (vif_port_work(pipe, port, cfg->work) && intf != VIF_PARALLEL) {
		pr_warn("vif: pipe %u port %u cannot use the requested mode\n", pipe, port);
		return -1;
	}
	if (intf == VIF_MIPI)
		return start_mipi_port(pipe, port, ch, cfg);
	return vif_bus_port_cfg(pipe, port, ch, cfg);
}

int MHal_VIF_PortSetConfig(u32 pipe, u32 port, const struct vif_port_cfg *cfg)
{
	int ret;

	if (pipe >= VIF_PIPES || port >= VIF_PORTS || !cfg)
		return -1;
	mutex_lock(&vif_config_lock);
	ret = change_port(pipe, port, cfg);
	if (!ret)
		DrvIspScl_Yuv2B_SetRunningMode(NULL, pipe, cfg->work == VIF_FRAME);
	mutex_unlock(&vif_config_lock);
	return ret;
}
EXPORT_SYMBOL(MHal_VIF_PortSetConfig);
