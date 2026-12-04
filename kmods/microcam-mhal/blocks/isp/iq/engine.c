/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/vmalloc.h>
#include "internal.h"

enum iq_trigger_mode {
	TRIGGER_PENDING, TRIGGER_ISO_CT, TRIGGER_ISO, TRIGGER_CT,
	TRIGGER_ONE, TRIGGER_INIT = 6, TRIGGER_BAD_TABLE, TRIGGER_NONE,
	TRIGGER_CLEAR,
};

#define TRIGGER_FORCED BIT(6)

int iq_trigger(struct iq_ctx *ctx, u32 mode, u32 ip)
{
	u32 i;

	if (mode == TRIGGER_CLEAR) {
		ctx->index.force_pending = 0;
		memset(ctx->run.forced, 0, sizeof(ctx->run.forced));
	} else if (mode < TRIGGER_CLEAR) {
		ctx->index.force_pending = 1;
		if (mode >= TRIGGER_ISO_CT && mode <= TRIGGER_CT) {
			u32 list = mode - TRIGGER_ISO_CT;

			for (i = 0; i < ctx->run.trigger_count[list]; i++)
				ctx->run.forced[ctx->run.trigger_list[list][i]] = 1;
		} else if (mode == TRIGGER_ONE) {
			if (ip < IQ_IP_COUNT)
				ctx->run.forced[ip] = 1;
			else
				pr_warn("iq: unknown block %u in force request\n", ip);
		}
	} else {
		pr_warn("iq: unknown force mode %u\n", mode);
	}
	return 0;
}

int iq_set_orientation(struct iq_ctx *ctx, u32 mode)
{
	static const u8 rerun[] = { IQ_ALSC, IQ_NR3D, IQ_PFC };
	u32 i;

	ctx->run.mirror = mode;
	ctx->run.flip = mode > 1;
	for (i = 0; i < ARRAY_SIZE(rerun); i++)
		ctx->run.methods.trigger(ctx, TRIGGER_ONE, rerun[i]);
	return 0;
}

int iq_read_version(struct iq_ctx *ctx, u32 *vendor, u32 *major, u32 *minor)
{
	*vendor = ctx->run.version;
	*major = 1;
	*minor = 3;
	return 0;
}

int iq_set_version(struct iq_ctx *ctx, const u32 *vendor)
{
	ctx->run.version = *vendor;
	return 0;
}

int iq_parameters_ready(struct iq_ctx *ctx, u8 *status)
{
	*status = ctx->run.init_status;
	return 0;
}

int iq_read_iso_band(struct iq_ctx *ctx, u32 *index)
{
	*index = ctx->index.index;
	return 0;
}

static int iq_read_block_modes(struct iq_ctx *ctx)
{
	ctx->index.gain_table = ctx->gain_table[ctx->index.mode == 1];
	ctx->index.ir_table = ctx->ir_iso;
	return 0;
}

int iq_set_parameter_mode(struct iq_ctx *ctx, const u32 *mode)
{
	ctx->index.mode = *mode == 1;
	return iq_read_block_modes(ctx);
}

int iq_read_parameter_mode(struct iq_ctx *ctx, u32 *mode)
{
	*mode = ctx->index.mode;
	return 0;
}

int iq_set_fast_mode(struct iq_ctx *ctx, const u8 *fast)
{
	ctx->index.fast = *fast;
	return 0;
}

int iq_read_fast_mode(struct iq_ctx *ctx, u8 *fast)
{
	*fast = ctx->index.fast;
	return 0;
}

static void iq_bind_methods(struct iq_ctx *ctx)
{
	ctx->run.methods = (struct iq_methods) {
		.trigger = iq_trigger,
		.set_mirror_flip = iq_set_orientation,
		.get_mode = iq_read_parameter_mode,
		.set_mode = iq_set_parameter_mode,
		.get_fast = iq_read_fast_mode,
		.set_fast = iq_set_fast_mode,
		.get_init_status = iq_parameters_ready,
		.get_iso_index = iq_read_iso_band,
		.get_version = iq_read_version,
		.set_version = iq_set_version,
		.calibrate_alsc = iq_calibrate_alsc,
		.calibrate_lsc = iq_calibrate_lsc,
		.calibrate_obc = iq_calibrate_obc,
		.calibrate_sdc = iq_calibrate_sdc,
	};
}

static int iq_check_resolution(struct iq_ctx *ctx)
{
	if (ctx->run.width == ctx->input->width && ctx->run.height == ctx->input->height)
		return 0;
	ctx->run.width = ctx->input->width;
	ctx->run.height = ctx->input->height;
	return 1;
}

static int iq_check_alsc_index(struct iq_ctx *ctx, struct iq_index_state *index,
			struct iq_ctx *file_ctx, u8 *mode)
{
	const u8 *table = get_unaligned_le32(ctx->api_payloads.alsc) == 1
			  ? ctx->api.alsc[0] + 0x48 : file_ctx->file.alsc[0] + 0x48;
	u32 i, previous = index->alsc_previous;
	s32 ct = index->ct;
	s16 nearest[3], gap;
	u32 distance;
	u32 target;

	for (i = 0; i < ARRAY_SIZE(index->alsc_ct); i++) {
		index->alsc_ct[i] = get_unaligned_le16(table + i * 0xb0e);
		gap = index->alsc_ct[i] - ct;
		nearest[i] = gap < 0 ? -gap : gap;
	}

	target = nearest[1] < nearest[0] ? 1 : 0;
	if (target == 1 && nearest[2] < nearest[1])
		target = 2;
	index->alsc_target = target;
	if (previous >= ARRAY_SIZE(index->alsc_ct))
		return -1;
	if (previous == target)
		return 0;

	if (previous < target) {
		gap = (s32)(index->alsc_ct[previous + 1] - index->alsc_ct[previous]) * 60 / 100;
		distance = ct - index->alsc_ct[previous];
	} else {
		gap = (s32)(index->alsc_ct[previous] - index->alsc_ct[previous - 1]) * 60 / 100;
		distance = index->alsc_ct[previous] - ct;
	}

	if (distance > abs(gap)) {
		index->alsc_previous = target;
		*mode = *mode ? TRIGGER_ISO_CT : TRIGGER_CT;
	} else {
		index->alsc_target = previous;
	}
	return 0;
}

static u8 iso_trigger(struct iq_ctx *ctx, u32 gain)
{
	struct iq_index_state *index = &ctx->index;
	u32 row, block, scale, divisor;
	s32 delta;

	row = 0;
	while (row < IQ_ISO_ROWS && index->gain_table[row] < gain)
		row++;
	if (index->forced_iso == 1)
		row = index->force_index;
	index->plain_index = min_t(u32, row, IQ_ISO_ROWS - 1);
	index->index = index->plain_index;
	index->gain = gain;
	index->remapped_index = 0;

	if (*ctx->file.rgbir[0] == 1 && index->mode != 1) {
		block = 0;
		while (block < 5 && (u16)ctx->input->debug[31 + block] < index->ir)
			block++;
		index->ir_block = block;
		index->remapped_index = index->ir_table[block][index->plain_index];
		index->index = min_t(u32, index->remapped_index, IQ_ISO_ROWS - 1);
		scale = abs((s8)(index->index - index->plain_index));
		index->gain *= scale < 31 ? BIT(scale) : 1;
	}

	if (!index->interpolating_ips)
		return index->previous_index == index->index ? TRIGGER_PENDING : TRIGGER_ISO;

	divisor = min(gain, index->last_trigger_gain);
	delta = gain - index->last_trigger_gain;
	if (divisor && abs((s32)(((u32)abs(delta) << 10) / divisor)) > index->gain_delta_threshold) {
		index->last_trigger_gain = gain;
		return TRIGGER_ISO;
	}
	return TRIGGER_PENDING;
}

static u8 ct_trigger(struct iq_ctx *ctx, u8 mode)
{
	struct iq_index_state *index = &ctx->index;
	u32 ct = ctx->input->ct;
	const u8 *table;
	u32 i, stride;

	if (get_unaligned_le32(ctx->api_payloads.ccm) == 1) {
		table = ctx->api_payloads.ccm + 12;
		stride = 0x1c;
	} else if (index->ct_copy == 1 && !index->ct_copied) {
		table = ctx->file.ccm[0] + 0x1a;
		stride = sizeof(u16);
	} else {
		table = NULL;
	}
	if (table) {
		for (i = 0; i < IQ_ISO_ROWS; i++)
			index->ct_threshold[i] = get_unaligned_le16(table + i * stride);
		index->ct_copy = 0;
		index->ct_copied = 1;
	}

	index->ct = index->raw_ct = ct;
	if (index->fast == 1) {
		index->target_ct = ct;
		mode = TRIGGER_ISO_CT;
	} else if (ct != index->last_ct) {
		index->target_ct = ct;
		mode = mode == TRIGGER_ISO ? TRIGGER_ISO_CT : TRIGGER_CT;
	}
	index->last_ct = ct;

	index->ct_index = 2;
	if (index->ct_copied == 1) {
		for (i = IQ_ISO_ROWS - 1; i; i--)
			if (index->ct_threshold[i - 1] < index->target_ct &&
			    index->ct_threshold[i - 1] < index->ct_threshold[i])
				break;
		index->ct_index = i;
		index->ct_copy = 1;
		index->ct_copied = 0;
	}
	return mode;
}

static u8 iq_read_iso_index(struct iq_ctx *ctx)
{
	struct iq_index_state *index = &ctx->index;
	u8 mode;

	index->total_gain = ctx->input->total_gain;
	index->ir = ctx->input->ir_block;
	index->previous_index = index->index;
	if (index->gain_table[9] <= index->gain_table[0]) {
		pr_warn("iq: gain thresholds do not increase\n");
		return TRIGGER_BAD_TABLE;
	}

	mode = iso_trigger(ctx, index->total_gain);
	ctx->iso = index->index;
	mode = ct_trigger(ctx, mode);
	iq_check_alsc_index(ctx, index, ctx, &mode);
	iq_temperature_step(ctx, &mode);
	return mode;
}

static int iq_init_update_mode(struct iq_ctx *ctx)
{
	static const u8 classes[IQ_IP_COUNT] = {
		[IQ_DECOMP] = 2, [IQ_BNR] = 2, [IQ_NR3D] = 2,
		[IQ_OBC] = 2, [IQ_OBC_P1] = 2, [IQ_LSC] = 3, [IQ_ALSC] = 3,
		[IQ_HDR] = 1, [IQ_GAMMA_16_TO_12] = 2, [IQ_DPC] = 2,
		[IQ_ANTICT] = 2, [IQ_RGBIR] = 2, [IQ_WDR_LOCAL] = 2,
		[IQ_SPIKE_NR] = 2, [IQ_SDC] = 2, [IQ_DM] = 2, [IQ_CCM] = 1,
		[IQ_HSV] = 1, [IQ_GAMMA_RGB] = 2, [IQ_R2Y] = 2, [IQ_XNR] = 2,
		[IQ_YEE] = 2, [IQ_SIIR] = 2, [IQ_PFC] = 1, [IQ_GNR] = 2,
		[IQ_UVM] = 2, [IQ_ADJUV] = 2, [IQ_MXNR] = 2, [IQ_GAMMA_YUV] = 2,
		[IQ_YCUVM10] = 2, [IQ_COLORTRANS] = 2, [42 ... 47] = 6,
		[IQ_EFFECT] = 1,
	};
	u32 ip;

	memset(ctx->run.trigger_count, 0, sizeof(ctx->run.trigger_count));
	for (ip = 0; ip < IQ_IP_COUNT; ip++) {
		u32 group = classes[ip];

		ctx->run.trigger_class[ip] = group;
		if (group && group <= 3)
			ctx->run.trigger_list[0][ctx->run.trigger_count[0]++] = ip;
		if (group == 1 || group == 2)
			ctx->run.trigger_list[1][ctx->run.trigger_count[1]++] = ip;
		if (group == 1 || group == 3)
			ctx->run.trigger_list[2][ctx->run.trigger_count[2]++] = ip;
		ctx->run.mode[ip] = 1;
		ctx->run.trigger[ip] = 0;
		ctx->run.last_run[ip] = 0xff;
	}
	return 0;
}

static int iq_init_block_state(struct iq_ctx *ctx)
{
	u32 ip;

	for (ip = 0; ip < IQ_IP_COUNT; ip++)
		ctx->run.present[ip] = 1;
	return 0;
}

static int iq_run_first_update(struct iq_ctx *ctx)
{
	u8 iso = ctx->index.index;
	u32 ip;

	iq_set_initial(ctx);
	for (ip = 0; ip < IQ_IP_COUNT; ip++)
		iq_run_ip(ctx, ip, iso, 1);
	return 0;
}

static void run_ip(struct iq_ctx *ctx, u32 ip, u8 iso)
{
	iq_run_ip(ctx, ip, iso, (u8)ctx->run.mode[ip]);
}

static void iq_run_frame_update(struct iq_ctx *ctx)
{
	u8 iso = ctx->index.index;
	u32 ip;

	for (ip = 0; ip < IQ_IP_COUNT; ip++) {
		if (ctx->run.trigger[ip]) {
			run_ip(ctx, ip, iso);
			if (ctx->run.print_mode == 0x101)
				pr_info("iq: update block %u (reason %#x)\n", ip, ctx->run.trigger[ip]);
		}
		ctx->run.trigger[ip] = 0;
	}
}

static void iq_run_api_update(struct iq_ctx *ctx)
{
	u8 iso = ctx->index.index;
	u32 slot;

	iq_api_modes(ctx);
	for (slot = 0; slot < IQ_API_SLOTS; slot++) {
		if (ctx->api_dirty[slot] == 1) {
			iq_api_apply(ctx, slot, iso);
			if (ctx->run.print_mode == 0x100)
				pr_info("iq: convert API slot %u\n", slot);
		}
		ctx->api_dirty[slot] = 0;
	}
}

static int iq_run_forced_update(struct iq_ctx *ctx)
{
	u32 ip;

	if (ctx->index.force_pending)
		for (ip = 0; ip < IQ_IP_COUNT; ip++)
			if (ctx->run.forced[ip] == 1)
				ctx->run.trigger[ip] |= TRIGGER_FORCED;
	ctx->run.methods.trigger(ctx, TRIGGER_CLEAR, IQ_IP_COUNT);
	return 0;
}

static int iq_select_parameters(struct iq_ctx *ctx, u32 mode, u32 ip)
{
	u32 i;

	if (ctx->run.debug_trigger)
		pr_info("iq: frame %u uses trigger mode %u\n", ctx->run.frame, mode);
	if (mode == TRIGGER_INIT) {
		for (i = 0; i < IQ_IP_COUNT; i++)
			ctx->run.trigger[i] |= BIT(5);
		return iq_run_first_update(ctx);
	}
	if (mode == TRIGGER_NONE)
		return 0;
	if (mode >= TRIGGER_ISO_CT && mode <= TRIGGER_CT) {
		u32 list = mode - TRIGGER_ISO_CT;

		for (i = 0; i < ctx->run.trigger_count[list]; i++)
			ctx->run.trigger[ctx->run.trigger_list[list][i]] |= BIT(list);
	} else if (mode == TRIGGER_ONE && ip < IQ_IP_COUNT) {
		ctx->run.trigger[ip] |= BIT(3);
	}
	iq_run_frame_update(ctx);
	return 0;
}

static void iq_load_cfg_item(struct iq_ctx *ctx)
{
	static const struct {
		u16 item, offset;
	} inputs[] = {
		{ 0x101, offsetof(struct iq_ctx, chip) },
		{ 0x102, offsetof(struct iq_ctx, ir_iso) },
		{ 0x103, offsetof(struct iq_ctx, gain_table[0]) },
		{ 0x105, offsetof(struct iq_ctx, gain_table[1]) },
		{ 0x107, offsetof(struct iq_ctx, extend_iso) },
		{ 0x108, offsetof(struct iq_ctx, iso) },
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(inputs); i++)
		iq_item_read(ctx->cfg, inputs[i].item, iq_bytes(ctx, inputs[i].offset));
	iq_read_block_modes(ctx);
	iq_read_iso_index(ctx);
	ctx->row_gain = ctx->index.gain_table[(u8)ctx->index.index];
	iq_select_parameters(ctx, TRIGGER_INIT, IQ_IP_COUNT);
	ctx->index.first_run = 0;
}

static int iq_init_context(struct iq_ctx *ctx)
{
	struct iq_nr3d_params *nr3d = &ctx->run.nr3d;

	nr3d->dimensions[0] = 16;
	nr3d->dimensions[1] = 32;
	nr3d->dimensions[2] = 32;
	nr3d->dimensions[3] = 1;
	memset(nr3d->thresholds, 0, sizeof(nr3d->thresholds));
	memset(nr3d->profile, 0x40, sizeof(nr3d->profile));
	if (ctx->input->pipe == 4)
		iq_init_yuv2bayer(ctx);
	else if (ctx->input->pipe == 5)
		iq_init_yuv(ctx);
	return 0;
}

static u16 contrast_curve(u32 x, u32 low_weight, u32 high_weight)
{
	u32 left, right, square;

	if (x == 255)
		return 1023;
	if (x < 128) {
		square = x * x;
		return (low_weight * x * (128 - x) + 512 * square) >> 14;
	}
	left = 256 - x;
	right = x - 128;
	return (512 * left * left + high_weight * left * right + 1023 * right * right) >> 14;
}

static void iq_init_defaults(struct iq_ctx *ctx)
{
	u32 i;

	memset(ctx->shadow->dirty, 0, sizeof(ctx->shadow->dirty));
	memset(ctx->mload->dirty, 0, sizeof(ctx->mload->dirty));
	memset(ctx->run.ran, 0, sizeof(ctx->run.ran));
	iq_init_update_mode(ctx);
	ctx->index.last_trigger_gain = ctx->index.total_gain = 1024;
	ctx->index.ct_index = ctx->index.alsc_previous = ctx->index.alsc_target = 1;
	ctx->index.last_ct = ctx->index.target_ct = ctx->index.ct = ctx->index.raw_ct = 5000;
	ctx->index.ct_threshold[0] = 2500;
	ctx->index.ct_threshold[1] = 3500;
	ctx->index.ct_threshold[2] = 6000;
	for (i = 0; i < IQ_ISO_ROWS; i++)
		ctx->index.identity[i] = i;
	ctx->index.first_run = ctx->index.init = ctx->index.ct_copy = 1;
	ctx->index.debug_ip = IQ_IP_COUNT;
	ctx->run.debug_selected_ip = IQ_IP_COUNT;
	ctx->run.width = ctx->input->width;
	ctx->run.height = ctx->input->height;
	ctx->run.exposure_gain = 1024;
	ctx->run.exposure_shutter = 300;

	iq_api_bind_setters(&ctx->api_payloads);
	iq_init_block_state(ctx);
	iq_load_cfg_item(ctx);
	iq_api_defaults(ctx, &ctx->api_payloads);
	iq_api_modes(ctx);
	ctx->row_gain = ctx->gain_table[0][(u8)ctx->index.index];
	iq_run_ip(ctx, 42, 0, 1);
	ctx->run.methods.trigger(ctx, TRIGGER_CLEAR, IQ_IP_COUNT);

	for (i = 0; i < ARRAY_SIZE(ctx->run.contrast_high); i++) {
		ctx->run.contrast_high[i] = contrast_curve(i, 200, 1840);
		ctx->run.contrast_low[i] = contrast_curve(i, 800, 1280);
	}
	ctx->run.alsc_width = IQ_ALSC_COLUMNS;
	ctx->run.alsc_height = IQ_ALSC_ROWS;
	iq_init_context(ctx);
}

static int iq_process(struct iq_ctx *ctx)
{
	u8 iso = ctx->index.index;

	if (ctx->input->ccm_update == 1)
		run_ip(ctx, IQ_CCM, iso);
	if (ctx->color_to_gray == 1)
		run_ip(ctx, IQ_YCUVM10, iso);
	if (ctx->input->pipe == 1)
		run_ip(ctx, IQ_HDR, iso);
	iq_nr3d_ae_rerun(ctx);
	return 0;
}

static int update_gray(struct iq_ctx *ctx, u8 iso)
{
	static const u8 field_size[] = { 1, 1, 1, 1, 4 };
	const u32 mode = ctx->run.mode[IQ_YCUVM10];
	const u32 stride = 0xe;
	u32 *flags = ctx->run.itp_flags.ycuvm10;
	u8 *file = ctx->file.ycuvm10[0];
	u8 *out = ctx->out.ycuvm10;
	const u8 *low, *high;
	u8 lower = iso ? iso - 1 : 0;
	u32 i, j, x0, x1;

	iq_api_apply(ctx, IQ_API_GRAY, iso);
	if (mode == 4)
		return -1;
	if (mode == 1) {
		const u8 *itp = ctx->index.itp.ycuvm10;

		for (i = 0; i < ARRAY_SIZE(field_size); i++)
			iq_item_copy(ctx->cfg, 0x3ff + i, file + 2 * i, stride);
		memset(flags, 0, ARRAY_SIZE(field_size) * sizeof(*flags));
		if (itp[0] == 1)
			for (i = 0; i < ARRAY_SIZE(field_size); i++)
				flags[i] = itp[1 + i];
	}

	high = mode == 3 ? ctx->api.ycuvm10[0] : file;
	low = high + lower * stride;
	high += iso * stride;
	x0 = ctx->index.gain_table[lower];
	x1 = ctx->index.gain_table[iso];
	for (i = 0; i < ARRAY_SIZE(field_size); i++) {
		for (j = 0; j < field_size[i]; j++) {
			u32 offset = 2 * i + j;

			out[offset] = iq_param_blend(0, flags[i], ctx->index.gain, x0, x1,
						    low[offset], high[offset]);
		}
	}
	iq_apply_style(ctx, IQ_YCUVM10);
	iq_adjust_ycuvm10(ctx);
	iq_write_ycuvm10(ctx, out);
	ctx->api_dirty[IQ_API_GRAY] = 0;
	return 0;
}

static int iq_process_frame(struct iq_ctx *ctx)
{
	/* One gain history serves every channel. */
	static struct {
		u32 total, long_gain, short_gain;
	} previous;
	const struct iq_input *in = ctx->input;
	u8 iso = ctx->index.index;

	if (previous.total != in->total_gain || previous.long_gain != in->digital_gain ||
	    previous.short_gain != in->digital_gain_short) {
		previous.total = in->total_gain;
		previous.long_gain = in->digital_gain;
		previous.short_gain = in->digital_gain_short;
		run_ip(ctx, IQ_OBC, iso);
		run_ip(ctx, IQ_OBC_P1, iso);
	}
	run_ip(ctx, IQ_WDR_LOCAL, iso);
	iq_nr3d_ae_rerun(ctx);

	if (ctx->api_dirty[IQ_API_GRAY] == 1 && update_gray(ctx, iso))
		return -1;
	if (get_unaligned_le32(ctx->api_payloads.adaptivegamma) == 1 && ctx->api_payloads.gamma.enable == 1) {
		iq_api_apply(ctx, IQ_API_GAMMA, iso);
		run_ip(ctx, IQ_GAMMA_RGB, iso);
	}
	if (get_unaligned_le32(ctx->api_payloads.alsc_adj) == 1) {
		run_ip(ctx, IQ_ALSC, iso);
	} else {
		if (ctx->run.alsc_adj.started == 1)
			run_ip(ctx, IQ_ALSC, iso);
		ctx->run.alsc_adj.started = 0;
	}
	iq_debug_log(ctx);
	return 0;
}

static void bind_shadow(struct iq_ctx *ctx, const struct iq_input *in, struct iq_shadow *shadow)
{
	ctx->input = in;
	ctx->shadow = shadow;
	ctx->shadow_flags = &shadow->flags;
	ctx->mload = &shadow->mload;
}

struct iq_ctx *IqInit(struct iq_cfg *cfg, const struct iq_input *in, struct iq_shadow *shadow)
{
	struct iq_ctx *ctx;

	iq_abi_check();
	if (!cfg || !in || !shadow)
		return NULL;
	ctx = vzalloc(sizeof(*ctx));
	if (!ctx)
		return NULL;
	bind_shadow(ctx, in, shadow);
	ctx->cfg = cfg;
	iq_bind_methods(ctx);
	iq_init_defaults(ctx);
	ctx->run.init_status = 1;
	return ctx;
}
EXPORT_SYMBOL(IqInit);

int IqRelease(struct iq_ctx *ctx)
{
	vfree(ctx);
	return 0;
}
EXPORT_SYMBOL(IqRelease);

/*
 * The caller's debug words for this frame: [1] == 1 prints the trigger modes, [2] names a block,
 * [14] an API slot to reset; a request in [6] runs a trigger at once, the one in [10] when [9]
 * asks for it. True when the request or an earlier forced run makes this frame a forced one.
 */
static bool debug_request(struct iq_ctx *ctx, u8 *ip)
{
	struct iq_runtime *run = &ctx->run;
	const u32 *debug = ctx->input->debug;
	bool own_mode = (u8)debug[9] == 1;
	u8 reset = debug[14];

	run->debug_trigger = (u8)debug[1] == 1 || run->debug_override == 1;
	run->debug_selected_ip = debug[2];
	run->debug_reset = reset;
	*ip = ctx->index.debug_ip;
	if ((u8)debug[6] != 1)
		return ctx->index.force_pending == 1;

	if (own_mode)
		*ip = run->debug_selected_ip;
	run->methods.trigger(ctx, own_mode ? (u8)debug[10] : TRIGGER_CLEAR, *ip);
	run->debug_reset = reset < IQ_API_SLOTS ? reset : 0;
	return own_mode;
}

int DoIq(struct iq_ctx *ctx, const struct iq_input *in, struct iq_shadow *shadow)
{
	u8 ip, mode;
	bool forced, api_dirty;

	bind_shadow(ctx, in, shadow);
	ctx->run.wdr_enable = &shadow->wdr_enabled;
	ctx->run.hdr_enable = &shadow->hdr_enabled;
	ctx->run.frame = in->frame;
	if (!in->debug || !(u8)in->debug[0])
		return 0;

	forced = debug_request(ctx, &ip);
	if (forced)
		iq_run_forced_update(ctx);
	api_dirty = iq_api_triggers(ctx) == 1;
	if (api_dirty)
		iq_run_api_update(ctx);
	mode = iq_read_iso_index(ctx);
	if (iq_check_resolution(ctx))
		mode = TRIGGER_ISO_CT;
	if (!forced && !api_dirty && mode == TRIGGER_PENDING)
		mode = TRIGGER_NONE;

	ctx->run.bayer_path = in->pipe != 4;
	iq_select_parameters(ctx, mode, IQ_IP_COUNT);
	iq_process(ctx);
	shadow->hdr_ratio = get_unaligned_le16(ctx->out.hdr + 0xe);
	return 0;
}
EXPORT_SYMBOL(DoIq);

int DoIqPerFrame(struct iq_ctx *ctx, const struct iq_input *in, struct iq_shadow *shadow)
{
	bind_shadow(ctx, in, shadow);
	ctx->run.frame = in->frame;
	iq_process_frame(ctx);
	return 0;
}
EXPORT_SYMBOL(DoIqPerFrame);
