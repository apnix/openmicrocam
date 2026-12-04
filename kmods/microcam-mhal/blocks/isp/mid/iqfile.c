/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The channel's tuning: the IQ file read from the isproot directory (or the built-in
 * one when there is none), and the start and release of the channel's algorithm state.
 */
#include <linux/fs.h>
#include <linux/err.h>
#include <linux/time.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include "../hal/hal.h"
#include "mid.h"

/* Kernel-space file access for the IQ files: the kernel's calls with the address limit lifted. A path is the system's
 * (init's) also when the caller is a kernel thread, as the channel's open from a bind is. */
struct file *isp_file_open(const char *path, int flags, umode_t mode)
{
	struct file *file;

	scoped_with_init_fs()
		file = filp_open(path, flags, mode);
	return IS_ERR(file) ? NULL : file;
}

ssize_t isp_file_read(struct file *file, void *buf, size_t size)
{
	return kernel_read(file, buf, size, &file->f_pos);
}

ssize_t isp_file_write(struct file *file, const void *buf, size_t size)
{
	return kernel_write(file, buf, size, &file->f_pos);
}

int isp_file_close(struct file *file)
{
	filp_close(file, NULL);
	return 0;
}

/* Read up to @size bytes of iqfile<@sensor>.bin from the isproot directory; 0 when there is none. */
ssize_t isp_mid_read_iq_file(u32 sensor, void *buf, size_t size)
{
	char path[sizeof(isp_root_path) + 24];
	struct file *file;
	ssize_t got;

	mid_log(1, "isp: IQ file of sensor %u from %s\n", sensor, isp_root_path);
	snprintf(path, sizeof(path), "%s/iqfile%u.bin", isp_root_path, sensor);
	file = isp_file_open(path, O_RDONLY, 0);
	if (!file)
		return 0;
	got = isp_file_read(file, buf, size);
	isp_file_close(file);
	return got;
}

/* The sensor's IQ file into @buf, or the built-in one when the sensor has none: the bytes read. */
static ssize_t iq_file_read(u32 sensor, u32 *buf, u32 size)
{
	ssize_t got = isp_mid_read_iq_file(sensor, buf, size);

	if (got > 0)
		return got;
	got = IspAlgoReadIqBinH(buf, size);
	mid_log(1, "isp: built-in IQ file, %zd of %u bytes\n", got, size);
	return got;
}

/*
 * Fill the channel's IQ configuration @cfg from the sensor's file, or from the built-in
 * file when it cannot be read. The file's first word is its checksum.
 */
int isp_mid_load_iq(u32 sensor, struct iq_cfg **cfg)
{
	u32 size, sum = 0, stated = 0;
	ssize_t got = 0;
	u32 *file;

	if (!cfg) {
		mid_log(2, "isp: no IQ configuration to load into\n");
		return -1;
	}
	Cfg_InitDbgBuf(cfg);
	size = Cfg_GetDbgBufSize(*cfg);
	file = kvcalloc(1, round_up(size + 16, 16), GFP_KERNEL);
	if (file) {
		got = iq_file_read(sensor, file, size);
		sum = cfg_InitBinInfo(*cfg, file);
		stated = file[0];
		kvfree(file);
	}
	if (got > 0 && stated == sum)
		return 0;
	mid_log(2, "isp: IQ file rejected: %zd bytes, checksum %x, file says %x\n", got, sum, stated);
	return -1;
}

void isp_mid_unload_iq(u32 sensor, struct iq_cfg **cfg)
{
	if (!cfg) {
		mid_log(2, "isp: no IQ configuration to unload\n");
		return;
	}
	cfg_ReleaseDBGInfo(cfg);
}

/* Hand the output size and the rotation of @out to the IQ of the channel's current slot. */
void isp_mid_set_iq_size(u32 id, struct isp_channel *ch, const struct isp_attr *out)
{
	/* isp_attr rotation -> the IQ's mirror/flip code */
	static const u32 mirror_flip[8] = { 0, 4, 3, 4, 1, 2, 5, 5 };
	u32 code = out->rotation < ARRAY_SIZE(mirror_flip) ? mirror_flip[out->rotation] : 0;

	DrvIsp_Init_Cfg_CameraOpen(DrvIsp_GetHandle());
	DrvAlgo_IF_IQ_SetMirrorFlip(ch->iq[ch->iq_slot].ctx, &code);
}

/* The IQ debug words a channel starts with (what each word sets is not known). */
static const u32 iq_debug_start[ARRAY_SIZE(((struct iq_shadow *)0)->debug)] = {
	[0] = 1, [5] = 16, [8] = 16,
	[30] = 10, 45, 63, 71, 150, 200,
};

static bool awb_gain_valid(u16 gain)
{
	return gain >= 0x400 && gain < 0x2000;
}

/*
 * Start the channel's AE, AWB and IQ from its loaded IQ file. @shutter, @gain_min and @gain_max are
 * the caller's exposure limits: the only exposure's, or in HDR the short one's (the sensor gives the
 * long one's). @r, @g, @b are the AWB's first gains, used when all three are in range.
 */
void isp_mid_start_algorithms(struct isp_channel *ch, u32 id, const struct mid_shutter_info *shutter, u16 gain_min,
			      u32 gain_max, u32 digital_gain_max, u16 width, u16 height, u16 r, u16 g, u16 b)
{
	struct isp_algo_input *in = &isp_algo_in;
	struct isp_ae_init ae = {
		.aperture = 18, .size = sizeof(ae), .fps = 30, .shutter = 300,
		.gain = 0x400, .digital_gain = 0x400, .digital_gain_max = digital_gain_max,
	};
	const struct mid_shutter_info *range = shutter;
	struct mid_shutter_info sensor;
	const struct isp_attr *inout;
	struct isp_ae_out *ae_out;
	struct isp_wbg_cfg *wbg;
	struct iq_cfg *cfg;
	u32 range_min = gain_min, range_max = gain_max;
	u32 *debug, vif, slot;

	if (!ch) {
		mid_log(2, "isp: 3A and IQ start without a channel\n");
		return;
	}
	inout = &ch->inout;
	cfg = ch->iq_cfg;

	vif = isp_mid_sensor_to_vif(ch->sensor);
	if (isp_mid_uses_hdr_pipe(ch->mode)) {
		vif += DrvIsp_Vif_GetHdrChOffset();
		if (DrvSensorGetShutterInfo(vif, &sensor) ||
		    DrvSensorGetAEMinMaxGain(vif, &range_min, &range_max))
			return;
		range = &sensor;
		ae.short_shutter_min = shutter->min / NSEC_PER_USEC;
		ae.short_shutter_max = shutter->max / NSEC_PER_USEC;
		ae.short_shutter_step = shutter->step;
		ae.short_gain_min = gain_min;
		ae.short_gain_max = gain_max;
	}
	ae.shutter_min = range->min / NSEC_PER_USEC;
	ae.shutter_max = range->max / NSEC_PER_USEC;
	ae.shutter_step = range->step;
	ae.gain_min = range_min;
	ae.gain_max = range_max;

	debug = &ch->ae_debug[0];
	debug[0] = 1;
	debug[1] = 0;
	in->ae.debug = debug;
	in->ae.blocks_x = inout->ae.blocks_x;
	in->ae.blocks_y = inout->ae.blocks_y;
	ae_out = &ch->ae_out;
	ae_out->aperture = 18;
	ae_out->current_y = 100;
	ae_out->long_exp = (struct isp_exposure){ .shutter = 300, .sensor_gain = 0x400, .isp_gain = 0x400 };
	ae_out->short_exp = (struct isp_exposure){ .shutter = 30, .sensor_gain = 0x400, .isp_gain = 0x400 };
	ch->ae = AeInit(cfg, &ae, &in->ae, ae_out);

	debug = &ch->awb_debug[0];
	debug[0] = 1;
	debug[4] = 0;
	in->awb.debug = debug;
	if (awb_gain_valid(r) && awb_gain_valid(g) && awb_gain_valid(b)) {
		in->awb.initial_gain[0] = r;
		in->awb.initial_gain[1] = g;
		in->awb.initial_gain[2] = b;
	} else {
		in->awb.initial_gain[0] = in->awb.initial_gain[1] = in->awb.initial_gain[2] = 0x400;
	}
	ch->awb = AwbInit(cfg, &in->awb, &ch->awb_out);

	ch->iq_slot = 0;
	memcpy(ch->iq[0].shadow.debug, iq_debug_start, sizeof(iq_debug_start));
	in->iq.size = sizeof(in->iq);
	in->iq.digital_gain = ae_out->long_exp.isp_gain;
	in->iq.digital_gain_short = ae_out->short_exp.isp_gain;
	in->iq.total_gain = 0x400;
	in->iq.sensor_temp = 36;
	in->iq.isp_temp = 36;
	in->iq.ct = 5800;
	in->iq.r = in->iq.g = in->iq.b = in->iq.ir_gain = 0x400;
	in->iq.ir_block = 0;
	in->iq.reserved0 = 0;
	in->iq.width = width;
	in->iq.height = height;
	in->iq.cell_width = 16;
	in->iq.cell_height = 16;
	in->iq.pipe = isp_iq_pipe(ch);
	in->iq.ae = NULL;
	in->iq.debug = ch->iq[0].shadow.debug;
	in->iq.ccm_update = 0;
	memset(in->iq.ccm, 0, sizeof(in->iq.ccm));
	in->iq.ccm[0] = in->iq.ccm[4] = in->iq.ccm[8] = 0x400;
	in->iq.ne = ch->ne_out;
	in->iq.hdr_state = ch->hdr_state;
	in->iq.hdr_alignment = ch->hdr_align;
	ch->iq[0].ctx = IqInit(cfg, &in->iq, &ch->iq[0].shadow);

	/* The slot's white balance starts from the AWB's first gains (the hardware order is R, Gr, Gb, B). */
	slot = ch->iq_slot;
	wbg = &ch->iq[slot].wb;
	memset(wbg, 0, sizeof(*wbg));
	wbg->ch[0].gain = ch->awb_out.gains[0];
	wbg->ch[1].gain = ch->awb_out.gains[1];
	wbg->ch[2].gain = ch->awb_out.gains[3];
	wbg->ch[3].gain = ch->awb_out.gains[2];
}

void isp_mid_stop_algorithms(struct isp_channel *ch)
{
	u32 slot;

	if (!ch) {
		mid_log(2, "isp: 3A and IQ release without a channel\n");
		return;
	}
	AeRelease(ch->ae);
	ch->ae = NULL;
	AwbRelease(ch->awb);
	ch->awb = NULL;
	ch->iq_slot = 0;
	ch->iq_history = 0;
	/* The slots share one IQ context: released once, forgotten in every slot. */
	IqRelease(ch->iq[0].ctx);
	for (slot = 0; slot < MID_IQ_SLOTS; slot++)
		ch->iq[slot].ctx = NULL;
}

void isp_mid_stop_wdr(struct isp_channel *ch)
{
	void *isp = DrvIsp_GetHandle();

	if (!ch || !isp) {
		mid_log(2, "isp: WDR release without a channel\n");
		return;
	}
	DrvIsp_Statistics1MiuSel(isp, 0);
	DrvIsp_WDRSetWdrMloadBuffer(isp, 0);
	DrvIsp_WDRSetWdrLocalSizeEX(isp, 0, 0, 3, 3);
	DrvIsp_WDRMultipleFrameEnable(isp, 0);
}
