/* SPDX-License-Identifier: MIT-0 */
/*
 * EDID parser backing MI_HDMI_GetSinkInfo.
 *
 * Parses EDID base block 0 (header, manufacturer ID, established timings, standard
 * timings, detailed timing descriptors) and CEA-861 extension block 1 (audio,
 * video, HDMI VSDB, speaker allocation, extended colorimetry data blocks and DTDs),
 * then filters discovered timings through the kernel driver's SupportTimimg ioctl.
 *
 * Specification: docs/firmware/components/mi_disp-mi_hdmi.md §3.3-§3.6.
 * Kept as the vendor's: block 0's checksum is not checked, the speaker
 * allocation is the flag 0 / 1, not the mask. The rest of the parse reads what the monitor sent where it sent it.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "edid.h"

#define TIMING_UNSUPPORTED HDMI_TIMING_COUNT

struct vic_map {
	uint8_t vic;
	uint8_t timing;
};

static const struct vic_map vic_table[] = {
	{  2,  1 }, {  3,  1 }, {  4,  5 }, {  5,  8 }, {  6,  0 }, {  7,  0 },
	{ 16,  9 }, { 17,  3 }, { 18,  3 }, { 19,  4 }, { 20,  6 }, { 21,  2 },
	{ 22,  2 }, { 31,  7 }, { 32, 12 }, { 33, 11 }, { 34, 10 }, { 93, 27 },
	{ 94, 24 }, { 95, 13 }, { 96, 28 }, { 97, 26 }, { 98, 31 }, { 99, 32 },
	{ 100, 33 }, { 101, 34 }, { 102, 35 },
};

/* Active size and refresh rate -> MI_HDMI_TimingType_e (or TIMING_UNSUPPORTED for recognized non-output modes). */
struct mode_map {
	uint16_t h;
	uint16_t v;
	uint8_t hz;
	uint8_t timing;
};

static const struct mode_map mode_table[] = {
	/* Supported CEA modes */
	{  720,  240, 60,  0 }, { 1440,  240, 60,  0 }, {  720,  480, 60,  1 },
	{  720,  288, 50,  2 }, { 1440,  288, 50,  2 }, {  720,  576, 50,  3 },
	{ 1280,  720, 50,  4 }, { 1280,  720, 60,  5 }, { 1920,  540, 50,  6 },
	{ 1920, 1080, 50,  7 }, { 1920,  540, 60,  8 }, { 1920, 1080, 60,  9 },
	{ 1920, 1080, 30, 10 }, { 1920, 1080, 25, 11 }, { 1920, 1080, 24, 12 },
	{ 3840, 2160, 30, 13 }, { 3840, 2160, 25, 24 }, { 3840, 2160, 60, 26 },
	{ 3840, 2160, 24, 27 }, { 3840, 2160, 50, 28 }, { 4096, 2160, 24, 31 },
	{ 4096, 2160, 25, 32 }, { 4096, 2160, 30, 33 }, { 4096, 2160, 50, 34 },
	{ 4096, 2160, 60, 35 },
	/* Supported VESA DMT modes */
	{ 1024,  768, 60, 36 }, { 1280, 1024, 60, 37 }, { 1440,  900, 60, 38 },
	{ 1600, 1200, 60, 39 }, { 1280,  800, 60, 40 }, { 1680, 1050, 60, 42 },
	/* Recognized VESA/CEA modes with no MI_HDMI timing slot */
	{  640,  480, 60, TIMING_UNSUPPORTED }, {  640,  480, 67, TIMING_UNSUPPORTED },
	{  640,  480, 72, TIMING_UNSUPPORTED }, {  640,  480, 75, TIMING_UNSUPPORTED },
	{  720,  400, 70, TIMING_UNSUPPORTED }, {  720,  400, 88, TIMING_UNSUPPORTED },
	{  800,  600, 56, TIMING_UNSUPPORTED }, {  800,  600, 60, TIMING_UNSUPPORTED },
	{  800,  600, 70, TIMING_UNSUPPORTED }, {  800,  600, 75, TIMING_UNSUPPORTED },
	{  832,  624, 75, TIMING_UNSUPPORTED }, { 1024,  768, 70, TIMING_UNSUPPORTED },
	{ 1024,  768, 75, TIMING_UNSUPPORTED }, { 1024,  768, 87, TIMING_UNSUPPORTED },
	{ 1152,  870, 75, TIMING_UNSUPPORTED }, { 1280,  768, 60, TIMING_UNSUPPORTED },
	{ 1280,  960, 60, TIMING_UNSUPPORTED }, { 1280, 1024, 75, TIMING_UNSUPPORTED },
	{ 1360,  768, 60, TIMING_UNSUPPORTED }, { 1366,  768, 60, TIMING_UNSUPPORTED },
	{ 1400, 1050, 60, TIMING_UNSUPPORTED }, { 1600,  900, 60, TIMING_UNSUPPORTED },
	{ 1920, 1200, 60, TIMING_UNSUPPORTED }, { 2560, 1600, 60, TIMING_UNSUPPORTED },
};

static uint32_t timing_for_vic(uint8_t vic)
{
	for (size_t i = 0; i < sizeof(vic_table) / sizeof(vic_table[0]); i++) {
		if (vic_table[i].vic == vic)
			return vic_table[i].timing;
	}
	return TIMING_UNSUPPORTED;
}

static int timing_for_mode(uint32_t h, uint32_t v, uint32_t hz, uint32_t *out)
{
	for (size_t i = 0; i < sizeof(mode_table) / sizeof(mode_table[0]); i++) {
		if (mode_table[i].h == h && mode_table[i].v == v && mode_table[i].hz == hz) {
			*out = mode_table[i].timing;
			return 1;
		}
	}
	return 0;
}

/*
 * A Detailed Timing Descriptor's timing: active size and refresh rate from pixel clock and totals
 * (field rate for interlaced), rounded to whole hertz, looked up in mode_table.
 */
static int dtd_timing(const uint8_t *d, uint32_t *out)
{
	uint64_t clock_hz = (uint64_t)((uint32_t)d[0] | ((uint32_t)d[1] << 8)) * 10000u;
	uint32_t h_active = (uint32_t)d[2] | (((uint32_t)d[4] & 0xf0u) << 4);
	uint32_t h_blank = (uint32_t)d[3] | (((uint32_t)d[4] & 0x0fu) << 8);
	uint32_t v_active = (uint32_t)d[5] | (((uint32_t)d[7] & 0xf0u) << 4);
	uint32_t v_blank = (uint32_t)d[6] | (((uint32_t)d[7] & 0x0fu) << 8);
	uint64_t h_total = (uint64_t)h_active + h_blank;
	uint64_t v_total = (uint64_t)v_active + v_blank;
	uint64_t per_second, per_cycle;

	if (!h_total || !v_total)
		return 0;
	if (d[17] & 0x80u) {
		per_second = 2u * clock_hz;
		per_cycle = h_total * (2u * v_total + 1u);
	} else {
		per_second = clock_hz;
		per_cycle = h_total * v_total;
	}
	return timing_for_mode(h_active, v_active, (uint32_t)((per_second + per_cycle / 2u) / per_cycle), out);
}

/*
 * Record a supported video timing in `info`; a code the driver cannot output (timing 48, E_MI_HDMI_TIMING_MAX) is
 * not recorded.
 */
static void mark_video_timing(struct hdmi_sink_info *info, uint32_t timing)
{
	if (timing < HDMI_TIMING_COUNT)
		info->video_fmt[timing] = 1;
}

static int parse_block0_header_and_vendor(const uint8_t *b0, struct hdmi_sink_info *info)
{
	static const uint8_t magic[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	uint16_t mfg_id;
	uint8_t letters[3];
	uint32_t serial;

	if (memcmp(b0, magic, sizeof(magic)) != 0)
		return -1;

	info->version = b0[0x12];
	info->revision = b0[0x13];
	info->ext_block_num = b0[0x7e] > 3u ? 3u : b0[0x7e];

	mfg_id = (uint16_t)(((uint16_t)b0[8] << 8) | b0[9]);
	letters[0] = (uint8_t)((mfg_id >> 10) & 0x1fu);
	letters[1] = (uint8_t)((mfg_id >> 5) & 0x1fu);
	letters[2] = (uint8_t)(mfg_id & 0x1fu);
	for (int i = 0; i < 3; i++) {
		if (letters[i] < 1u || letters[i] > 26u)
			return -1;
		info->mfg_name[i] = (uint8_t)('@' + letters[i]);
	}

	info->product_code = (uint32_t)b0[0x0a] | ((uint32_t)b0[0x0b] << 8);
	serial = (uint32_t)b0[0x0c] | ((uint32_t)b0[0x0d] << 8) |
		 ((uint32_t)b0[0x0e] << 16) | ((uint32_t)b0[0x0f] << 24);
	info->serial_number = serial;
	info->mfg_week = b0[0x10];
	info->mfg_year = (uint32_t)b0[0x11] + 1990u;
	return 0;
}

static void parse_established_timings(const uint8_t *b0, struct hdmi_sink_info *info)
{
	/* Of the 24 established-timing bits, only 1024x768@60 (byte 0x24 bit 3) has an MI_HDMI timing. */
	if (b0[0x24] & (1u << 3))
		mark_video_timing(info, 36);
}

static void parse_standard_timings(const uint8_t *b0, struct hdmi_sink_info *info)
{
	for (int i = 0; i < 8; i++) {
		uint8_t x = b0[0x26 + i * 2];
		uint8_t y = b0[0x26 + i * 2 + 1];
		uint16_t h, v;
		uint32_t hz, timing;

		if (x == 0x01 && y == 0x01)
			continue;
		h = (uint16_t)(((uint16_t)x + 31u) * 8u);
		switch (y >> 6) {
		case 0: v = (uint16_t)((h * 10u) / 16u); break;
		case 1: v = (uint16_t)((h * 3u) / 4u);   break;
		case 2: v = (uint16_t)((h * 4u) / 5u);   break;
		default: v = (uint16_t)((h * 9u) / 16u); break;
		}
		hz = (uint32_t)(y & 0x3fu) + 60u;
		if (timing_for_mode(h, v, hz, &timing))
			mark_video_timing(info, timing);
	}
}

static void parse_block0_descriptors(const uint8_t *b0, struct hdmi_sink_info *info)
{
	for (int i = 0; i < 4; i++) {
		const uint8_t *desc = b0 + 0x36 + i * 18;
		int is_dtd = (desc[0] != 0 || desc[1] != 0) || (desc[2] == 0 && desc[3] == 0);
		uint32_t timing;

		if (!is_dtd)
			continue;

		if (dtd_timing(desc, &timing)) {
			mark_video_timing(info, timing);
			if (i == 0)
				info->native_timing = timing;
		}
	}
}

static void parse_audio_block(const uint8_t *body, uint8_t len, struct hdmi_sink_info *info)
{
	static const uint32_t rate_hz[7] = {
		32000u, 44100u, 48000u, 88200u, 96000u, 176400u, 192000u
	};

	for (uint8_t off = 0; off + 3u <= len; off = (uint8_t)(off + 3u)) {
		uint8_t b0 = body[off];
		uint8_t b1 = body[off + 1u];
		uint8_t fmt = (uint8_t)((b0 >> 3) & 0x0fu);

		if (fmt == 1u) {
			uint32_t channels = (uint32_t)(b0 & 7u) + 1u;

			if (channels > info->max_pcm_channels)
				info->max_pcm_channels = channels;
			info->audio_fmt[0] = 1;
		} else if (fmt >= 2u && fmt <= 7u) {
			info->audio_fmt[fmt - 1u] = 1;
		}

		for (int bit = 0; bit < 7; bit++) {
			if (b1 & (1u << bit))
				info->audio_sample_rate[bit] = rate_hz[bit];
		}
	}
}

static void parse_video_block(const uint8_t *body, uint8_t len, struct hdmi_sink_info *info)
{
	for (uint8_t i = 0; i < len; i++) {
		uint8_t svd = body[i];
		uint8_t low = (uint8_t)(svd & 0x7fu);
		uint8_t vic = (low >= 1u && low <= 64u) ? low : svd;

		mark_video_timing(info, timing_for_vic(vic));
	}
}

static void parse_vsdb_block(const uint8_t *body, uint8_t len, struct hdmi_sink_info *info)
{
	info->ieee_oui[0] = body[0];
	info->ieee_oui[1] = body[1];
	info->ieee_oui[2] = body[2];

	if (body[0] != 0x03u || body[1] != 0x0cu || body[2] != 0x00u) {
		info->support_hdmi = 0;
		return;
	}
	info->support_hdmi = 1;

	if (len < 4u)
		return;
	info->phy_addr_a = (uint8_t)(body[3] >> 4);
	info->phy_addr_b = (uint8_t)(body[3] & 0x0fu);
	info->phy_addr_c = (uint8_t)(body[4] >> 4);
	info->phy_addr_d = (uint8_t)(body[4] & 0x0fu);

	if (len <= 5u)
		return;
	info->support_dvi_dual   = (uint8_t)(body[5] & 1u);
	info->deep_color_ycbcr444 = (uint8_t)((body[5] >> 3) & 1u);
	info->deep_color_30bit   = (uint8_t)((body[5] >> 4) & 1u);
	info->deep_color_36bit   = (uint8_t)((body[5] >> 5) & 1u);
	info->deep_color_48bit   = (uint8_t)((body[5] >> 6) & 1u);
	info->support_ai         = (uint8_t)((body[5] >> 7) & 1u);

	if (len == 6u)
		return;
	info->max_tmds_clock = (uint32_t)body[6] * 5u;

	if (len == 7u)
		return;
	info->hdmi_video_present = (uint8_t)((body[7] >> 5) & 1u);
	info->i_latency_present  = (uint8_t)((body[7] >> 6) & 1u);
	info->latency_present    = (uint8_t)((body[7] >> 7) & 1u);

	/* The latency bytes follow the flags: the progressive pair when the monitor says it sent it, then the
	 * interlaced pair; each only when the block is long enough to hold it. */
	if (info->latency_present) {
		if (len > 8u)
			info->video_latency = body[8];
		if (len > 9u)
			info->audio_latency = body[9];
		if (info->i_latency_present) {
			if (len > 10u)
				info->i_video_latency = body[10];
			if (len > 11u)
				info->i_audio_latency = body[11];
		}
	}
}

static void parse_speaker_block(const uint8_t *body, struct hdmi_sink_info *info)
{
	if (body[0] != 0 || body[1] != 0)
		info->speaker = 1;
}

static void parse_ext_block(const uint8_t *body, struct hdmi_sink_info *info)
{
	if (body[0] == 5u) {
		if (body[1] & 1u)
			info->support_xvycc601 = 1;
		if (body[1] & 2u)
			info->support_xvycc709 = 1;
	}
}

/*
 * The CEA-861 extension in block 1. -1 when it is not a CEA extension of a known revision or its table offset is
 * out of the block. A revision 1 or 2 block, and one with no data blocks (offset 0 or 4), is well formed.
 */
static int parse_block1_cea(const uint8_t *edid, struct hdmi_sink_info *info)
{
	const uint8_t *b1 = edid + 0x80;
	uint8_t dtd_off;
	uint8_t pos;

	if (b1[0] != 2u || b1[1] < 1u)
		return -1;
	dtd_off = b1[2];
	if (dtd_off > 0x7fu || (dtd_off != 0u && dtd_off < 4u))
		return -1;
	if (dtd_off == 0u)
		return 0;

	if (b1[1] >= 2u) {
		info->support_ycbcr444 = (uint8_t)((b1[3] >> 5) & 1u);
		info->support_ycbcr422 = (uint8_t)((b1[3] >> 4) & 1u);
	}

	pos = 4u;
	while (b1[1] >= 3u && pos < dtd_off) {
		uint8_t hdr = b1[pos];
		uint8_t tag = (uint8_t)(hdr >> 5);
		uint8_t len = (uint8_t)(hdr & 0x1fu);
		const uint8_t *body = b1 + pos + 1u;

		if (tag == 1u)
			parse_audio_block(body, len, info);
		else if (tag == 2u)
			parse_video_block(body, len, info);
		else if (tag == 3u)
			parse_vsdb_block(body, len, info);
		else if (tag == 4u)
			parse_speaker_block(body, info);
		else if (tag == 7u)
			parse_ext_block(body, info);

		pos = (uint8_t)(pos + 1u + len);
	}

	/* The block's own descriptors: from the table offset to the checksum byte. */
	for (unsigned at = dtd_off; at + 18u <= 0x7fu; at += 18u) {
		const uint8_t *desc = b1 + at;
		uint32_t timing;

		if (desc[0] == 0u && desc[1] == 0u)
			break;
		if (dtd_timing(desc, &timing))
			mark_video_timing(info, timing);
	}

	return 0;
}

/*
 * The driver's say on the timings found: the native one and each one set. A timing the driver does not output is
 * cleared. The answer is the first query that failed, whatever the ones after it did.
 */
static int32_t filter_supported_timings(struct hdmi_sink_info *info)
{
	int32_t first_error = 0;
	int32_t rc;
	uint8_t ok = 0;

	rc = hdmi_query_timing_support(info->native_timing, &ok);
	if (rc == 0 && ok == 0)
		info->native_timing = TIMING_UNSUPPORTED;
	if (rc != 0)
		first_error = rc;

	for (uint32_t t = 0; t < HDMI_TIMING_COUNT; t++) {
		if (!info->video_fmt[t])
			continue;
		ok = 0;
		rc = hdmi_query_timing_support(t, &ok);
		if (rc == 0 && ok == 0)
			info->video_fmt[t] = 0;
		if (rc != 0 && first_error == 0)
			first_error = rc;
	}

	return first_error == 0 ? 0 : HDMI_ERR_EDID_PARSE;
}

int32_t hdmi_parse_edid(const uint8_t *edid, struct hdmi_sink_info *info)
{
	if (parse_block0_header_and_vendor(edid, info) != 0)
		return HDMI_ERR_EDID_PARSE;

	parse_established_timings(edid, info);
	parse_standard_timings(edid, info);
	parse_block0_descriptors(edid, info);

	if (info->ext_block_num > 0u && parse_block1_cea(edid, info) != 0)
		return HDMI_ERR_EDID_PARSE;

	return filter_supported_timings(info);
}
