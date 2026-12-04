/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include "stats.h"

static bool stats_ready(const struct isp_channel *channel)
{
	return channel->opened;
}

static size_t read_region(struct isp_channel *channel, enum stats_region region, size_t offset,
			  size_t size, void *out)
{
	const u8 *buffer = stats_dma(channel)->region[region];

	if (!stats_ready(channel) || !buffer)
		return 0;

	memcpy(out, buffer + offset, size);
	return size;
}

size_t isp_stats_read_ae(u32 ch, u32 slot, size_t size, void *out, u32 *nx, u32 *ny)
{
	struct isp_channel *channel = stats_channel(ch);

	if (!channel || !out || !nx || !ny)
		return -1;

	*nx = channel->inout.ae.blocks_x;
	*ny = channel->inout.ae.blocks_y;
	if (slot > 1)
		return 0;
	size = min(size, *nx * *ny * sizeof(struct isp_ae_block));
	return read_region(channel, slot ? STAT_AE1 : STAT_AE, 0, size, out);
}

size_t isp_stats_read_awb(u32 ch, u32 slot, size_t size, void *out, u32 *nx, u32 *ny)
{
	struct isp_channel *channel = stats_channel(ch);
	enum stats_region region = slot == 1 ? STAT_AWB_SHORT : STAT_AWB;

	if (!channel || !out || !nx || !ny)
		return -1;

	*nx = channel->inout.awb.blocks_x;
	*ny = channel->inout.awb.blocks_y;
	if (!stats_ready(channel))
		return 0;
	size = min(size, *nx * *ny * sizeof(struct isp_awb_block));
	if (stats_dma(channel)->region[region])
		read_region(channel, region, 0, size, out);
	return size;
}

size_t isp_stats_read_histogram(u32 ch, u32 slot, size_t size, void *out)
{
	static const enum stats_region histogram[] = { STAT_HIST0, STAT_HIST1, STAT_HIST_SHORT };
	struct isp_channel *channel = stats_channel(ch);

	if (!channel || !out)
		return -1;
	if (slot >= ARRAY_SIZE(histogram))
		return 0;

	return read_region(channel, histogram[slot], 0, min_t(size_t, size, 0x100), out);
}

size_t isp_stats_get_channel_af(u32 ch, size_t size, void *out, u32 index)
{
	struct isp_channel *channel = stats_channel(ch);

	if (!channel || !out)
		return -1;
	if (index >= 16)
		return 0;

	size = min_t(size_t, size, 0x1c0);
	return read_region(channel, STAT_AF, index * size, size, out);
}

size_t isp_stats_read_rgbir_histogram(u32 ch, size_t size, void *out)
{
	struct isp_channel *channel = stats_channel(ch);

	if (!channel || !out)
		return -1;
	if (channel->inout.bayer_order == 8)
		return 0;

	return read_region(channel, STAT_RGBIR, 0, min_t(size_t, size, 0x200), out);
}

int isp_stats_capture_3a(u32 type, void *out)
{
	struct isp_channel *channel = stats_channel(0);
	void *source;
	size_t size;

	if (!channel)
		return -1;
	if (type > 1 || !out)
		return 0;

	source = stats_dma(channel)->region[type ? STAT_AWB : STAT_AE];
	size = type ? sizeof(((struct isp_stats_area *)0)->awb) : sizeof(((struct isp_stats_area *)0)->ae);
	if (source)
		memcpy(out, source, size);
	return 0;
}

int isp_stats_read_af(u32 ch, struct isp_cus_af_statistics *stats)
{
	struct isp_channel *channel = stats_channel(ch);

	return channel && read_region(channel, STAT_AF, 0, sizeof(*stats), stats) ? 0 : 5;
}
