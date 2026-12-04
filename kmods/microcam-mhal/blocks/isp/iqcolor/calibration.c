/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "color.h"

enum {
	CALIBRATION_CTS = 3,
	LSC_POINTS = 32,
	ALSC_COLUMNS = IQ_ALSC_COLUMNS,
	ALSC_ROWS = IQ_ALSC_ROWS,
	ALSC_PAGE_BYTES = ALSC_COLUMNS * ALSC_ROWS * 2,
};

static int calibration_slots(const u8 *records[], u8 slots[], unsigned int count)
{
	unsigned int i, valid = 0, last = 0;
	bool found[CALIBRATION_CTS] = {};

	for (i = 0; i < count; i++) {
		found[i] = !!(records[i][0] & BIT(i));
		if (found[i]) {
			last = i;
			valid++;
		}
	}
	if (!valid)
		return -1;
	if (valid == 1) {
		memset(slots, last, CALIBRATION_CTS);
	} else {
		slots[0] = found[0] ? 0 : 1;
		slots[1] = found[1] ? 1 : 2;
		slots[2] = found[2] ? 2 : 1;
	}
	return 0;
}

int iq_calibrate_obc(struct iq_ctx *ctx, void *data)
{
	const u8 *blob = data;
	u8 *api = ctx->api_payloads.blacklevel;
	int status;

	if (blob[0] != 3)
		return -1;

	put_unaligned_le32(1, api);
	put_unaligned_le32(0, api + 4);
	memcpy(api + 8, blob + 0x34, IQ_ISO_ROWS * 8);
	memcpy(api + 8 + IQ_ISO_ROWS * 8, blob + 0x34, 8);
	status = iq_api_set_obc(ctx, (u8)ctx->index.index);
	ctx->api_dirty[IQ_API_OBC] = 1;
	return status;
}

int iq_calibrate_lsc(struct iq_ctx *ctx, void *data)
{
	const u8 *blob = data;
	const u8 *records[CALIBRATION_CTS];
	const u8 *position;
	u8 *api = ctx->api_payloads.lsc;
	u8 slots[CALIBRATION_CTS];
	unsigned int count, points, format, header, padding, i, channel;

	if (blob[0] != 5)
		return -1;
	count = blob[0xc];
	points = blob[0x10];
	if (count > CALIBRATION_CTS || !points || points > LSC_POINTS)
		return -1;

	format = blob[0x12];
	header = format == 1 ? 4 : 3;
	padding = format == 1 ? 2 : format == 0 ? 3 : 0;
	position = blob + 0x14 + count * 0x3c;
	for (i = 0; i < count; i++) {
		records[i] = position;
		position += header + 6 + 6 * points + padding;
	}
	if (calibration_slots(records, slots, count))
		return -1;

	position = records[slots[0]];
	put_unaligned_le32(1, api);
	memcpy(api + 4, position + header, 4);
	api[12] = position[1];
	for (i = 0; i < CALIBRATION_CTS; i++) {
		const u8 *record = records[slots[i]] + header;

		memcpy(ctx->api_payloads.alsc + 6 + 2 * i, record + 4, 2);
		for (channel = 0; channel < 3; channel++) {
			u8 *table = api + 14 + 2 * LSC_POINTS * (channel * CALIBRATION_CTS + i);

			memcpy(table, record + 6 + channel * points * 2, points * 2);
			memset(table + points * 2, 0, (LSC_POINTS - points) * 2);
		}
	}

	iq_api_set_lsc(ctx, (u8)ctx->index.index);
	ctx->api_dirty[IQ_API_LSC] = 1;
	iq_api_set_alsc(ctx, (u8)ctx->index.index);
	ctx->api_dirty[IQ_API_ALSC] = 1;
	return 0;
}

int iq_calibrate_alsc(struct iq_ctx *ctx, void *data)
{
	const u8 *blob = data;
	const u8 *records[CALIBRATION_CTS];
	const u8 *position;
	u8 *api = ctx->api_payloads.alsc;
	u8 slots[CALIBRATION_CTS];
	unsigned int count, width, height, row_bytes, channel_bytes, delta;
	unsigned int i, channel, row;
	int status;

	if (blob[0] != 5)
		return -1;
	count = blob[0xc];
	width = blob[0x10];
	height = blob[0x11];
	if (count > CALIBRATION_CTS || !width || width > ALSC_COLUMNS || !height || height > ALSC_ROWS)
		return -1;

	row_bytes = width * 2;
	channel_bytes = row_bytes * height;
	delta = max(width, height);
	position = blob + 0x14 + count * 0x34;
	for (i = 0; i < count; i++) {
		records[i] = position;
		position += 4 + 3 * channel_bytes + 2 * delta;
	}
	if (calibration_slots(records, slots, count))
		return -1;

	ctx->run.alsc_width = api[4] = width;
	ctx->run.alsc_height = api[5] = height;
	put_unaligned_le32(1, api);
	put_unaligned_le32(1, api + 16);
	api[12] = 0;
	position = records[slots[0]] + 4 + 3 * channel_bytes;
	memset(api + 20, 0, 52);
	memcpy(api + 20, position, delta);
	memcpy(api + 46, position + delta, delta);

	memset(api + 72, 0, 3 * CALIBRATION_CTS * ALSC_PAGE_BYTES);
	for (i = 0; i < CALIBRATION_CTS; i++) {
		const u8 *record = records[slots[i]];

		memcpy(api + 6 + 2 * i, record + 2, 2);
		for (channel = 0; channel < 3; channel++) {
			const u8 *src = record + 4 + channel * channel_bytes;
			u8 *dst = api + 72 + (channel * CALIBRATION_CTS + i) * ALSC_PAGE_BYTES;

			for (row = 0; row < height; row++)
				memcpy(dst + row * ALSC_COLUMNS * 2, src + row * row_bytes, row_bytes);
		}
	}
	status = iq_api_set_alsc(ctx, (u8)ctx->index.index);
	ctx->api_dirty[IQ_API_ALSC] = 1;
	return status;
}

int iq_calibrate_sdc(struct iq_ctx *ctx, void *data)
{
	const u8 *blob = data;
	u8 *table = color_bytes(ctx, SDC_FILE);
	unsigned int i, size;

	if (blob[0] != 4)
		return -1;
	size = get_unaligned_le16(blob + 0x1e);
	if (size > 256 || get_unaligned_le32(blob + 0x18) != 2)
		return -1;

	table[0] = 1;
	blob += 0x40 + size * 16;
	for (i = 0; i < 256; i++, blob += 8) {
		u32 x = get_unaligned_le16(blob);
		u32 y = get_unaligned_le16(blob + 2);
		u32 z = get_unaligned_le16(blob + 4);

		put_unaligned_le32(x + (y << 13) + (z << 26), table + 12 + 4 * i);
	}
	ctx->run.methods.trigger(ctx, 4, IQ_SDC);
	return 0;
}
