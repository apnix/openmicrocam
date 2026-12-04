/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "color.h"

enum {
	CCM_FILE = offsetof(struct iq_ctx, file.ccm), CCM_API = offsetof(struct iq_ctx, api.ccm),
	CCM_ROW = sizeof(((struct iq_outputs *)0)->ccm),
	HSV_FILE = offsetof(struct iq_ctx, file.hsv), HSV_API = offsetof(struct iq_ctx, api.hsv),
	HSV_ROW = sizeof(((struct iq_outputs *)0)->hsv),
	CCM_PERCENT = offsetof(struct iq_ctx, ccm_percent), HSV_BINS = 24,
};

struct color_axis {
	u32 low, value, high;
};

static int axis_blend(struct color_axis axis, u32 enabled, int lo, int hi)
{
	return iq_param_blend(0, enabled, axis.value, axis.low, axis.high, lo, hi);
}

static int linear_color(struct color_axis axis, u32 enabled, int lo, int hi)
{
	if (enabled != 1 || lo == hi || axis.value > axis.high)
		return hi;
	if (axis.value < axis.low || axis.high == axis.low)
		return lo;
	return lo + (s32)((axis.value - axis.low) * (u32)(hi - lo)) /
		    (s32)(axis.high - axis.low);
}

static struct color_axis gain_axis(const struct iq_ctx *ctx, unsigned int iso)
{
	const u32 *table = ctx->index.gain_table;

	return (struct color_axis){ table[lower_row(iso)], ctx->index.gain, table[iso] };
}

static unsigned int ct_lower(const struct iq_ctx *ctx, unsigned int upper)
{
	return upper ? upper - 1 : 0;
}

static struct color_axis ct_axis(const struct iq_ctx *ctx, unsigned int ct)
{
	return (struct color_axis){ ctx->index.ct_threshold[ct_lower(ctx, ct)],
				    ctx->index.target_ct, ctx->index.ct_threshold[ct] };
}

static int ccm_decode(u16 value)
{
	return value > 4096 ? value - 8192 : value;
}

static u16 ccm_encode(int value)
{
	return value < 0 ? value + 8192 : value;
}

static int hue_decode(u8 value)
{
	return value > 128 ? 128 - value : value;
}

static u8 hue_encode(int value)
{
	return value < 0 ? -value | 128 : value;
}

/* An end of the axis is taken as stored: a value beyond the 13-bit range passes unchanged. */
static u16 ccm_blend(struct color_axis axis, u32 flag, u16 lo, u16 hi)
{
	if (flag != 1 || lo == hi || axis.value > axis.high)
		return hi;
	if (axis.value < axis.low)
		return lo;
	return ccm_encode(linear_color(axis, flag, ccm_decode(lo), ccm_decode(hi)));
}

static u8 hue_blend(struct color_axis axis, u32 flag, u8 lo, u8 hi)
{
	return hue_encode(linear_color(axis, flag, hue_decode(lo), hue_decode(hi)));
}

static void ccm_product(const u16 *left, const u16 *right, u16 *output)
{
	unsigned int row, col, k;

	for (row = 0; row < 3; row++) {
		int sum = 0;
		unsigned int inferred = row == 2 ? 0 : 2;

		for (col = 0; col < 3; col++) {
			int product = 0;

			if (col == inferred)
				continue;
			for (k = 0; k < 3; k++)
				product += ccm_decode(left[row * 3 + k]) * ccm_decode(right[k * 3 + col]);
			product /= 1024;
			output[row * 3 + col] = ccm_encode(product);
			sum += product;
		}
		output[row * 3 + inferred] = ccm_encode(1024 - sum);
	}
}

static void ccm_saturate(void *output, const u16 *sat)
{
	static const int luma[] = {316, 624, 84};
	u8 *coeff = (u8 *)output + 6;
	unsigned int row, col, k, peak = 0, limit;
	int matrix[3][3], transform[3][3];

	for (row = 0; row < 3; row++) {
		peak = max_t(unsigned int, peak, get_unaligned_le16(coeff + row * 8));
		for (col = 0; col < 3; col++)
			matrix[row][col] = (s16)ccm_decode(get_unaligned_le16(coeff + 2 * (row * 3 + col)));
	}
	limit = peak ? (0x800000U / peak) >> 3 : 0;
	if (max3(sat[0], sat[1], sat[2]) > limit)
		pr_info("iq: color matrix saturation exceeds the coefficient range\n");

	for (row = 0; row < 3; row++) {
		int percent = (max3(sat[0], sat[1], sat[2]) > limit ? limit : sat[row]) * 100 >> 8;
		int sum = 0;

		for (col = 0; col < 3; col++) {
			transform[row][col] = luma[col] * (100 - percent) >> 10;
			sum += transform[row][col];
		}
		transform[row][row] += 100 - sum;
	}
	/* Each row sees the updated coefficients from the preceding rows. */
	for (row = 0; row < 3; row++) {
		for (col = 0; col < 3; col++) {
			int product = 0;

			for (k = 0; k < 3; k++)
				product += transform[row][k] * matrix[k][col];
			matrix[row][col] = (s16)(product / 100);
		}
	}
	for (row = 0; row < 3; row++) {
		int sum = matrix[row][0] + matrix[row][1] + matrix[row][2];

		matrix[row][row] = (s16)(matrix[row][row] + 1024 - sum);
		matrix[row][row] = min(matrix[row][row], 4095);
		for (col = 0; col < 3; col++)
			put_unaligned_le16(ccm_encode(matrix[row][col]), coeff + 2 * (row * 3 + col));
	}
}

struct color_field {
	u8 offset, width, count;
};

static const struct color_field ccm_fields[] = {
	{0, 1, 1}, {2, 1, 1}, {4, 2, 1}, {6, 2, 9}, {24, 2, 1}, {26, 2, 16},
};
static const struct color_field hsv_fields[] = {
	{0, 1, 1}, {2, 1, HSV_BINS}, {26, 1, HSV_BINS},
};

static void load_rows(struct iq_ctx *ctx, u8 *rows, unsigned int stride,
		      unsigned int item, const struct color_field *fields, unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		iq_item_copy(ctx->cfg, item + i, rows + fields[i].offset, stride);
}

static void load_flags(struct iq_ctx *ctx, u32 *flags, unsigned int offset,
		       unsigned int count, unsigned int item)
{
	const u8 *record = color_bytes(ctx, offset);
	struct iq_item_info meta;
	unsigned int i;

	if (!iq_item_lookup(ctx->cfg, item, &meta) && (u8)(meta.columns - 1) != count)
		pr_info("iq: invalid interpolation table size for item %#x\n", item);

	memset(flags, 0, sizeof(*flags) * count);
	if (record[0] == 1)
		for (i = 0; i < count; i++)
			flags[i] = record[i + 1];
}

static void ccm_load_file(struct iq_ctx *ctx)
{
	u8 *rows = color_bytes(ctx, CCM_FILE);
	u8 *thresholds = rows + 26;
	u16 sum = 0;
	unsigned int i;

	load_rows(ctx, rows, CCM_ROW, 0x2fd, ccm_fields, ARRAY_SIZE(ccm_fields));
	for (i = 0; i < IQ_ISO_ROWS; i++)
		sum += get_unaligned_le16(thresholds + 2 * i);

	if (sum) {
		for (i = 1; i < IQ_ISO_ROWS; i++) {
			u16 value = get_unaligned_le16(thresholds + 2 * i);

			if (!value) {
				memset(thresholds + 2 * i, 0, 2 * (IQ_ISO_ROWS - i));
				return;
			}
			if (value <= get_unaligned_le16(thresholds + 2 * (i - 1)))
				break;
		}
		if (i == IQ_ISO_ROWS)
			return;
	}
	memset(thresholds, 0, 2 * IQ_ISO_ROWS);
	put_unaligned_le16(2500, thresholds);
	put_unaligned_le16(3000, thresholds + 2);
	put_unaligned_le16(5000, thresholds + 4);
}

static void interpolate_field(u8 *out, const u8 *lo, const u8 *hi,
			      struct color_field field, struct color_axis axis, u32 flag)
{
	unsigned int i;

	for (i = 0; i < field.count; i++) {
		unsigned int at = field.offset + i * field.width;

		if (field.width == 2)
			put_unaligned_le16(axis_blend(axis, flag, get_unaligned_le16(lo + at),
						     get_unaligned_le16(hi + at)), out + at);
		else
			out[at] = axis_blend(axis, flag, lo[at], hi[at]);
	}
}

static u16 ccm_scaled(u16 value, unsigned int percent, unsigned int index)
{
	const u16 unit = index % 4 ? 0 : 1024;

	if (percent == 100)
		return value;
	return ccm_blend((struct color_axis){ 0, percent, 100 }, 1, unit, value);
}

int iq_set_ccm(struct iq_ctx *ctx, u32 iso, u32 ct, u32 mode)
{
	u8 *out = color_bytes(ctx, CCM_OUT);
	u32 *flags = ctx->run.itp_flags.ccm;
	const u8 *percentages = color_bytes(ctx, CCM_PERCENT);
	const u8 *rows, *lo, *hi;
	struct color_axis cct, gain;
	u16 coeff[9], product[9], saturation[3];
	unsigned int i, percent = 100;
	unsigned int low_iso = lower_row(iso), low_ct = ct_lower(ctx, ct);
	u16 lo_sat, hi_sat;

	if (mode == 4)
		return -1;
	if (mode == 1) {
		ccm_load_file(ctx);
		load_flags(ctx, flags, offsetof(struct iq_ctx, index.itp.ccm), ARRAY_SIZE(ccm_fields), 0x41f);
	}

	gain = gain_axis(ctx, iso);
	cct = ct_axis(ctx, ct);
	if (mode == 3) {
		rows = color_bytes(ctx, CCM_API);
		lo = rows + CCM_ROW * low_ct;
		hi = rows + CCM_ROW * ct;
		percent = percentages[iso];
		if (iso != low_iso && gain.high != gain.low) {
			u32 decrease = (gain.high - gain.value) * (percent - percentages[low_iso]);

			percent = min_t(unsigned int, (u8)(percent - decrease / (gain.high - gain.low)), 100);
		}
		lo_sat = get_unaligned_le16(lo + 24);
		hi_sat = get_unaligned_le16(hi + 24);
	} else {
		rows = color_bytes(ctx, CCM_FILE);
		lo = rows + CCM_ROW * ctx->index.identity[low_ct];
		hi = rows + CCM_ROW * ctx->index.identity[ct];
		lo_sat = get_unaligned_le16(rows + CCM_ROW * low_iso + 24);
		hi_sat = get_unaligned_le16(rows + CCM_ROW * iso + 24);
	}

	for (i = 0; i < ARRAY_SIZE(ccm_fields); i++)
		if (i != 3 && i != 4)
			interpolate_field(out, lo, hi, ccm_fields[i], cct, flags[i]);

	for (i = 0; i < ARRAY_SIZE(coeff); i++) {
		u16 a = ccm_scaled(get_unaligned_le16(lo + 6 + 2 * i), percent, i);
		u16 b = ccm_scaled(get_unaligned_le16(hi + 6 + 2 * i), percent, i);

		coeff[i] = ccm_blend(cct, flags[3], a, b);
	}
	ccm_product(ctx->input->ccm, coeff, product);
	memcpy(out + 6, product, sizeof(product));
	put_unaligned_le16(axis_blend(gain, flags[4], lo_sat, hi_sat), out + 24);

	for (i = 0; i < ARRAY_SIZE(saturation); i++)
		saturation[i] = get_unaligned_le16(out + 24) * iq_temperature_value(ctx, TEMP_CCM_R + i) / 50;
	ccm_saturate(out, saturation);
	iq_write_ccm(ctx, out);
	return 0;
}

static int hsv_value(const u8 *row, unsigned int offset, bool hue)
{
	u16 value = get_unaligned_le16(row + offset);

	return hue ? clamp((int)(s16)value, -64, 64) : min_t(int, value, 255);
}

static int hsv_axis_value(const u8 *api, bool manual, unsigned int lo,
			  unsigned int hi, struct color_axis axis, unsigned int offset, bool hue)
{
	const unsigned int stride = 0x122;

	if (manual)
		return hsv_value(api + stride * IQ_ISO_ROWS, offset, hue);

	return axis_blend(axis, 1, hsv_value(api + stride * lo, offset, hue),
			  hsv_value(api + stride * hi, offset, hue));
}

static void apply_hsv_api(struct iq_ctx *ctx, u8 *out, unsigned int iso, unsigned int ct,
			  struct color_axis gain, struct color_axis cct)
{
	const u8 *api = ctx->api_payloads.hsv;
	const u8 *rows = api + 8;
	const u8 *percent = color_bytes(ctx, CCM_PERCENT);
	unsigned int lo_iso = lower_row(iso), lo_ct = ct_lower(ctx, ct);
	unsigned int i, global, weight;
	bool manual = get_unaligned_le32(api + 4) != 0;

	if (get_unaligned_le32(api) != 1)
		return;
	weight = axis_blend(gain, 1, percent[lo_iso], percent[iso]);
	global = manual ? rows[0x122 * IQ_ISO_ROWS + 0x120] :
			 axis_blend(gain, 1, rows[0x122 * lo_iso + 0x120], rows[0x122 * iso + 0x120]);

	for (i = 0; i < HSV_BINS; i++) {
		unsigned int at = 2 * i;
		int hue_iso = hsv_axis_value(rows, manual, lo_iso, iso, gain, at + 0x60, true);
		int hue_ct = hsv_axis_value(rows, manual, lo_ct, ct, cct, at, true);
		int hue_unit = hsv_axis_value(rows, manual, lo_ct, ct, cct, at + 0xc0, true);
		unsigned int sat_iso = hsv_axis_value(rows, manual, lo_iso, iso, gain, at + 0x90, false);
		unsigned int sat_ct = hsv_axis_value(rows, manual, lo_ct, ct, cct, at + 0x30, false);
		unsigned int sat_unit = hsv_axis_value(rows, manual, lo_ct, ct, cct, at + 0xf0, false);
		u8 lo = hue_encode(clamp(hue_iso + hue_unit, -64, 64));
		u8 hi = hue_encode(clamp(hue_iso + hue_ct, -64, 64));

		out[2 + i] = hue_blend((struct color_axis){ 0, weight, 100 }, 1, lo, hi);
		out[26 + i] = iq_param_blend(0, 1, weight, 0, 100,
					min(global * sat_iso * sat_unit >> 12, 255U),
					min(global * sat_iso * sat_ct >> 12, 255U));
	}
}

int iq_set_hsv(struct iq_ctx *ctx, u32 iso, u32 ct, u32 mode)
{
	u8 *out = color_bytes(ctx, HSV_OUT);
	u32 *flags = ctx->run.itp_flags.hsv;
	const u8 *lo, *hi;
	struct color_axis cct;
	unsigned int lower = ct_lower(ctx, ct), upper = ct;
	unsigned int i;

	if (mode == 4)
		return -1;
	if (mode == 1) {
		load_rows(ctx, color_bytes(ctx, HSV_FILE), HSV_ROW, 0x305, hsv_fields, ARRAY_SIZE(hsv_fields));
		load_flags(ctx, flags, offsetof(struct iq_ctx, index.itp.hsv), ARRAY_SIZE(hsv_fields), 0x420);
	}
	cct = ct_axis(ctx, ct);
	if (mode == 3) {
		lo = color_bytes(ctx, HSV_API) + HSV_ROW * lower;
		hi = color_bytes(ctx, HSV_API) + HSV_ROW * upper;
	} else {
		lo = color_bytes(ctx, HSV_FILE) + HSV_ROW * ctx->index.identity[lower];
		hi = color_bytes(ctx, HSV_FILE) + HSV_ROW * ctx->index.identity[upper];
	}

	interpolate_field(out, lo, hi, hsv_fields[0], cct, flags[0]);
	for (i = 2; i < 2 + HSV_BINS; i++)
		out[i] = hue_blend(cct, flags[1], lo[i], hi[i]);
	interpolate_field(out, lo, hi, hsv_fields[2], cct, flags[2]);
	apply_hsv_api(ctx, out, iso, ct, gain_axis(ctx, iso), cct);
	iq_write_hsv(ctx, out);
	return 0;
}

u32 iq_smooth_ccm(struct iq_ctx *ctx, u32 target, u32 current_ct)
{
	s32 *history = ctx->index.ccm_history;
	s32 increment = clamp((s32)(current_ct - target) >> 5, -1000, 1000);
	u32 next = ctx->index.target_ct + history[0];
	unsigned int i;

	if (target == current_ct)
		return current_ct;
	if (ctx->index.target_ct == target) {
		for (i = 0; i < ARRAY_SIZE(ctx->index.ccm_history) - 1; i++)
			history[i] = increment;
	} else {
		memmove(history, history + 1, sizeof(ctx->index.ccm_history) - sizeof(*history));
	}
	if (next < min(target, current_ct) || next > max(target, current_ct)) {
		memset(history, 0, sizeof(ctx->index.ccm_history));
		return clamp(next, min(target, current_ct), max(target, current_ct));
	}
	history[ARRAY_SIZE(ctx->index.ccm_history) - 1] = increment;
	return next;
}
