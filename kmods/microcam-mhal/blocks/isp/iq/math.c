/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/math64.h>
#include <linux/printk.h>
#include <linux/vmalloc.h>
#include "../iq.h"

s32 iq_lerp(s32 x0, s32 x1, s32 y0, s32 y1, s32 x)
{
	s64 dx = (s64)x1 - x0;
	s64 dy = (s64)y1 - y0;
	s64 position = (s64)x - x0;
	s64 scaled;

	if (!dx || (dx > 0 ? x <= x0 : x >= x0))
		return y0;
	if (dx > 0 ? x >= x1 : x <= x1)
		return y1;

	scaled = (u64)position * dy << 10;
	return y0 + (div64_s64(scaled, dx) >> 10);
}

u64 iq_lerp_u64(u64 x0, u64 x1, u64 y0, u64 y1, u64 x)
{
	u64 width, position, step;
	bool rising = x1 > x0;

	if (x0 == x1 || (rising ? x <= x0 : x >= x0))
		return y0;
	if (rising ? x >= x1 : x <= x1)
		return y1;

	width = rising ? x1 - x0 : x0 - x1;
	position = rising ? x - x0 : x0 - x;
	/* Use the difference from the low-x point to the high-x point. */
	step = div64_u64(position * (rising ? y1 - y0 : y0 - y1) << 10, width) >> 10;
	return y1 >= y0 ? y0 + step : y0 - step;
}

static bool curve_before(s32 x, s32 end, bool rising)
{
	return rising ? x < end : x >= end;
}

static s32 curve_value(const struct ae_curve *curve, s32 x)
{
	u32 i, n = curve->points;
	bool rising;

	if (n < 2 || n > ARRAY_SIZE(curve->x))
		return curve->y[0];
	rising = curve->x[0] < curve->x[n - 1];
	if (rising ? x <= curve->x[0] : x >= curve->x[0])
		return curve->y[0];
	if (rising ? x >= curve->x[n - 1] : x <= curve->x[n - 1])
		return curve->y[n - 1];

	for (i = 1; i < n; i++)
		if (!curve_before(x, curve->x[i - 1], rising) && curve_before(x, curve->x[i], rising))
			return iq_lerp(curve->x[i - 1], curve->x[i], curve->y[i - 1], curve->y[i], x);
	return curve->y[0];
}

s32 ae_curve_at(struct ae_curve lut, s32 x)
{
	return curve_value(&lut, x);
}

s32 iq_param_blend(u32 debug, u32 interpolate, u32 x, u32 x0, u32 x1, s32 y0, s32 y1)
{
	s32 result = y1;
	u32 step, part;
	s32 delta, amount;

	if (interpolate == 1 && y0 != y1 && x <= x1) {
		result = y0;
		if (x >= x0) {
			step = (x1 - x0) >> 4;
			part = step ? (x - x0) / step : 17;
			delta = y1 - y0;
			if (part > 16)
				result = 0;
			else if (part == 8)
				result = y0 + ((delta + 1) >> 1);
			else {
				u32 distance = part < 8 ? part : 16 - part;

				amount = (distance & 1 ? (delta + 8) >> 4 : 0)
				       + (distance & 2 ? (delta + 4) >> 3 : 0)
				       + (distance & 4 ? (delta + 2) >> 2 : 0);
				result = part < 8 ? y0 + amount : y1 - amount;
			}
		}
	}
	if (debug == 1)
		pr_info("iq blend: %u between %u and %u gives %d\n", x, x0, x1, result);
	return result;
}

u32 iq_ipow(u32 base, u32 exponent)
{
	u32 value = 1;

	while (exponent) {
		if (exponent & 1)
			value *= base;
		base *= base;
		exponent >>= 1;
	}
	return value;
}

s64 iq_round_shift(s64 value, u32 shift)
{
	u64 magnitude = value < 0 ? -(u64)value : value;
	u64 rounded;

	if (!shift || shift >= 64)
		return shift ? 0 : value;
	rounded = ((magnitude >> (shift - 1)) + 1) >> 1;
	return value < 0 ? -rounded : rounded;
}

s32 iq_sign_extend_10(u32 value, s32 range)
{
	u32 sign = range < 0x200 ? BIT(9) : BIT(10);

	if (range >= 0x400)
		return 0;
	return value & sign ? value | -sign : value;
}

static u32 word_sign(u32 bits)
{
	return bits && bits <= 32 ? BIT(bits - 1) : 0;
}

s32 iq_to_signed_field(s32 value, u32 biased, u32 bias_bits, u32 bits)
{
	u32 bias = word_sign(bias_bits);
	u32 sign = word_sign(bits);

	if (biased == 1 && value > (s32)bias)
		value = bias - value;
	return value < 0 && sign ? (value & (sign - 1)) | sign : value;
}

s32 iq_from_signed_field(u32 value, u32 biased, u32 bias_bits, u32 bits)
{
	u32 sign = word_sign(bits);

	if (value & sign)
		value |= -sign;
	if (biased == 1 && (s32)value < 0)
		value = word_sign(bias_bits) - value;
	return value;
}

void **iq_grid_alloc(u32 rows, u32 columns, u32 element_size)
{
	u64 stride = (u64)columns * element_size;
	void **table;
	u8 *data;
	u32 i;

	if (!rows || stride > SIZE_MAX / rows || stride + sizeof(*table) > SIZE_MAX / rows)
		return NULL;
	table = vzalloc(rows * (stride + sizeof(*table)));
	if (!table)
		return NULL;

	data = (u8 *)(table + rows);
	for (i = 0; i < rows; i++, data += stride)
		table[i] = data;
	return table;
}

void iq_grid_free(void **rows)
{
	vfree(rows);
}

s32 iq_to_s13(s32 value)
{
	return iq_to_signed_field(value, 0, 0, 13);
}
