/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/vmalloc.h>
#include "../iq.h"

struct iq_item {
	u16 columns;
	u8 rows, type;
};

static const struct iq_item items[] = {
#include "items.inc"
};

struct iq_cfg {
	u8 *data;
	u32 size;
	u16 offset[ARRAY_SIZE(items)];
};

static const u8 item_width[] = {
	[0] = 1, [1] = 1, [2] = 2, [3] = 2, [4] = 4, [5] = 4,
	[8] = 1, [9] = 1, [10] = 2, [11] = 2, [12] = 4, [13] = 4,
	[15] = 1, [16] = 1, [17] = 2, [18] = 2, [19] = 4, [20] = 4,
};

u32 iq_item_width(u32 type)
{
	if (type < ARRAY_SIZE(item_width) && item_width[type])
		return item_width[type];
	return 1;
}

static u32 item_size(const struct iq_item *item)
{
	u8 type = item->type & 0x1f;

	if (type < 6)
		return 16;
	if (type < ARRAY_SIZE(item_width) && item_width[type])
		return 4 + item->rows * item->columns * item_width[type];
	return 0;
}

static u32 iq_debug_init_buffer(struct iq_cfg *cfg)
{
	u32 i, offset = 0;

	for (i = 0; i < ARRAY_SIZE(items); i++) {
		cfg->offset[i] = offset;
		offset += item_size(&items[i]);
	}
	return offset;
}

int Cfg_InitDbgBuf(struct iq_cfg **out)
{
	struct iq_cfg *cfg;

	if (!out)
		return -EINVAL;
	*out = NULL;
	cfg = vzalloc(sizeof(*cfg));
	if (!cfg)
		return -ENOMEM;
	cfg->size = iq_debug_init_buffer(cfg);
	cfg->data = vzalloc(cfg->size);
	if (!cfg->data) {
		vfree(cfg);
		return -ENOMEM;
	}
	*out = cfg;
	return 0;
}
EXPORT_SYMBOL(Cfg_InitDbgBuf);

u32 Cfg_GetDbgBufSize(const struct iq_cfg *cfg)
{
	return cfg->size;
}
EXPORT_SYMBOL(Cfg_GetDbgBufSize);

u32 cfg_InitBinInfo(struct iq_cfg *cfg, const void *file)
{
	u32 offset, checksum = 0;

	memcpy(cfg->data, (const u8 *)file + 8, cfg->size);
	for (offset = 0; offset + 4 <= cfg->size; offset += 4)
		checksum += get_unaligned_le32(cfg->data + offset);
	return checksum;
}
EXPORT_SYMBOL(cfg_InitBinInfo);

int cfg_ReleaseDBGInfo(struct iq_cfg **out)
{
	if (out && *out) {
		vfree((*out)->data);
		vfree(*out);
		*out = NULL;
	}
	return 0;
}
EXPORT_SYMBOL(cfg_ReleaseDBGInfo);

int iq_item_lookup(const struct iq_cfg *cfg, u32 item, struct iq_item_info *info)
{
	if (item >= ARRAY_SIZE(items))
		return -EINVAL;
	*info = (struct iq_item_info) {
		.offset = cfg->offset[item],
		.type = items[item].type,
		.rows = items[item].rows,
		.columns = items[item].columns,
	};
	return 0;
}

static u32 item_payload(u32 item)
{
	const struct iq_item *entry = &items[item];

	/* The generic ABI uses the raw type, including tuning tool flags. */
	return entry->columns * entry->rows * iq_item_width(entry->type);
}

int iq_item_data(const struct iq_cfg *cfg, u32 item, void **value)
{
	u32 offset;

	if (item >= ARRAY_SIZE(items))
		return -EINVAL;
	offset = cfg->offset[item] + 4;
	if (offset + item_payload(item) > cfg->size)
		return -EINVAL;
	*value = cfg->data + offset;
	return 0;
}

int iq_item_read(const struct iq_cfg *cfg, u32 item, void *value)
{
	void *payload;
	int ret = iq_item_data(cfg, item, &payload);

	if (!ret)
		memcpy(value, payload, item_payload(item));
	return ret;
}

int cfg_setcfgbyenum(struct iq_cfg *cfg, u32 item, const void *value)
{
	void *payload;
	int ret = iq_item_data(cfg, item, &payload);

	if (!ret)
		memcpy(payload, value, item_payload(item));
	return ret;
}
EXPORT_SYMBOL(cfg_setcfgbyenum);

u32 iq_item_count(u32 item)
{
	static const struct {
		u16 first, last;
		u8 rows;
	} ranges[] = {
		{ 0x001, 0x003, 1 }, { 0x10b, 0x162, 1 }, { 0x165, 0x175, 1 },
		{ 0x1e6, 0x1f0, 3 }, { 0x1f3, 0x202, 3 }, { 0x24b, 0x24f, 1 },
		{ 0x2d1, 0x2d7, 1 }, { 0x312, 0x314, 1 }, { 0x406, 0x40c, 1 },
		{ 0x40f, 0x42d, 1 },
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ranges); i++)
		if (item >= ranges[i].first && item <= ranges[i].last)
			return ranges[i].rows;
	return IQ_ISO_ROWS;
}

void iq_item_copy(const struct iq_cfg *cfg, u32 item, void *destination, u32 stride)
{
	struct iq_item_info info;
	void *payload;
	const u8 *src;
	u8 *dst = destination;
	u32 count, width, src_stride, row;

	if (iq_item_lookup(cfg, item, &info) ||
	    info.type >= ARRAY_SIZE(item_width) || !item_width[info.type] ||
	    iq_item_data(cfg, item, &payload))
		return;
	src = payload;
	count = iq_item_count(item);
	width = item_width[info.type] * (info.type < 6 ? 1 : info.columns);
	src_stride = info.type >= 15 ? width : 0;
	for (row = 0; row < count; row++, dst += stride, src += src_stride)
		memcpy(dst, src, width);
}

static const u8 fallback_iq[] = {
#include "fallback.inc"
};

u32 IspAlgoReadIqBinH(void *data, size_t size)
{
	memcpy(data, fallback_iq, min(size, sizeof(fallback_iq)));
	return sizeof(fallback_iq);
}
EXPORT_SYMBOL(IspAlgoReadIqBinH);
