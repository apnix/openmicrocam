/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include "frame.h"

enum {
	SHADOW_SLOTS = MID_IQ_SLOTS, HISTORY_SLOTS = MID_IQ_HISTORY,
	SHADOW_3DNR = 0x1a, SHADOW_FREEZE = 0xdb, IQ_WRITE_FORCE = BIT(0),
};

static struct iq_shadow *shadow_slot(struct isp_channel *ch, u32 slot)
{
	return &ch->iq[slot].shadow;
}

static void *shadow_history(struct isp_channel *ch, u32 slot)
{
	return ch->black_level_history[slot];
}

static void apply_dirty(void *isp, struct iq_shadow *shadow, void *history, u32 half, bool force, bool simple)
{
	u8 *dirty = shadow->dirty;
	u32 ip;

	for (ip = 0; ip < IQ_SH_COUNT; ip++) {
		if ((ip == SHADOW_3DNR) != !!half || (!dirty[ip] && !force))
			continue;

		if (simple)
			DrvIsp_ApplySimpleBayerShadow(isp, (uintptr_t)shadow, (uintptr_t)history, ip);
		else
			DrvIsp_ApplyShadow(isp, (uintptr_t)shadow, (uintptr_t)history, ip);
		dirty[ip] = 0;
	}
}

void isp_frame_wdr_init(struct isp_channel *ch, u32 width, u32 height)
{
	void *isp = DrvIsp_GetHandle();
	u32 miu;

	if (!ch || !isp || !ch->wdr.pa)
		return;
	miu = ch->wdr.miu;
	if (!miu)
		return;

	DrvIsp_Statistics1MiuSel(isp, miu >= isp_mid_miu_boundary());
	DrvIsp_WDRSetWdrMloadBuffer(isp, ALIGN(miu, 16) & 0x7ffffff0);
	DrvIsp_WDRSetWdrLocalSizeEX(isp, width, height, 3, 3);
	DrvIsp_WDRMultipleFrameEnable(isp, isp_mid_is_frame_mode(ch->mode) == 1);
}

static void apply_tables(struct isp_mid_abi *mid, struct isp_channel *ch, struct iq_shadow *shadow, bool frame_mode)
{
	struct isp_mload *mload = ch->mload;
	const struct isp_mload_writer *writer = mid->writer.write_mask ? &mid->writer : NULL;
	void *staging = &shadow->mload;
	const void *wdr = ch->wdr.va;
	int status;

	if (wdr) {
		void *dest = IspMLoadConvertBuffAddr(0xb, staging);
		u32 size = IspMLoadGetWdrSize();

		if (dest)
			memcpy(dest, wdr, size);
		mid->memory.flush((void *)wdr, size);
	}

	status = IspMloadCombieSet(mload, staging, writer, frame_mode ? 0x81 : 1);
	ch->mload_status = status;
	if (!status)
		ch->mload_ok++;
	else if (frame_mode)
		ch->mload_lost++;
}

void isp_frame_shadow_apply(u32 id, u32 half, u32 slot, u32 history)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct isp_channel *ch = frame_channel(mid, id);
	void *isp = DrvIsp_GetHandle();
	bool dirty_enabled, frame_mode, simple;
	u32 ctrl;
	void *shadow;

	if (!isp || !frame_channel_open(ch) || half > 1 ||
	    slot >= SHADOW_SLOTS || history >= HISTORY_SLOTS)
		return;

	ctrl = ch->ctrl;
	frame_mode = isp_mid_is_frame_mode(ch->mode) == 1;
	simple = ch->inout.simple_bayer != 0;
	dirty_enabled = ch->debug_freeze != SHADOW_FREEZE;
	shadow = shadow_slot(ch, slot);
	if (half == 1) {
		ch->iq_applied1 = 0;
		ch->iq_fe_count++;
		if ((ctrl & ISP_CTRL_IQ) && dirty_enabled)
			apply_dirty(isp, shadow, shadow_history(ch, history), half, frame_mode, false);
		return;
	}

	ch->iq_applied0 = 0;
	ch->iq_fs_count++;
	if ((ctrl & ISP_CTRL_IQ) && dirty_enabled &&
	    (!(&ch->index)->enabled || !((&ch->index)->starts++ & 1))) {
		bool apply_simple = simple && !g_tIspMidHandler.simple_count;

		apply_dirty(isp, shadow, shadow_history(ch, history), half, frame_mode, apply_simple);
	}

	if ((ctrl & ISP_CTRL_MLOAD) && dirty_enabled)
		apply_tables(mid, ch, shadow, frame_mode);
	else
		ch->mload_status = -1;

	if (isp_skip_flags & BIT(8))
		DrvIsp_3DNR_PV_Enable(isp);
}

struct shadow_work {
	u32 channel, slot, history;
	u8 half;
};

void isp_frame_apply_iq_shadow(void *args)
{
	const struct shadow_work *item = args;

	isp_frame_shadow_apply(item->channel, item->half, item->slot, item->history);
}

void isp_frame_queue_iq_shadow(u32 id, struct isp_channel *ch, u64 frame, u32 delay, u32 half)
{
	static const char *const names[] = { "IqSG0FS", "IqSG0FE", "IqSG1FS", "IqSG1FE" };
	union {
		u32 words[FRAME_WORK_BYTES / sizeof(u32)];
		struct shadow_work work;
	} args = { .work = {
		.channel = id, .slot = ch->iq_slot,
		.history = ch->iq_history, .half = half,
	} };
	u32 flags = isp_mid_is_frame_mode(ch->inout.mode) | (delay << 16);

	if (half < ARRAY_SIZE(names))
		isp_frame_enqueue_work(&ch->work, frame + delay, isp_frame_apply_iq_shadow,
			      WORK_ISP, &args, names[half], flags);
}

/* The caller processes the previous slot while the next slot is prepared. */
void isp_frame_rotate_iq(struct isp_channel *ch)
{
	u32 prev = ch->iq_slot, slot = (prev + 1) % SHADOW_SLOTS;
	u32 table_count = IspMLoadGetMaxShdId() + 1;
	struct iq_shadow *src = shadow_slot(ch, prev);
	struct iq_shadow *dest = shadow_slot(ch, slot);
	u32 i, j;

	ch->iq_slot = slot;
	memcpy(dest->bank, src->bank, sizeof(src->bank));
	memcpy(dest->black_level, src->black_level, sizeof(src->black_level));
	ch->iq[slot].wb = ch->iq[prev].wb;
	ch->iq[slot].main_gain = ch->iq[prev].main_gain;
	ch->iq[slot].second_gain = ch->iq[prev].second_gain;
	ch->iq[slot].post_gain = ch->iq[prev].post_gain;
	memcpy(dest->dirty, src->dirty, sizeof(src->dirty));
	dest->wdr_enabled = src->wdr_enabled;
	dest->hdr_enabled = src->hdr_enabled;
	dest->hdr_ratio = src->hdr_ratio;

	memset(dest->changed, 0, sizeof(dest->changed));
	memset(dest->mload_changed, 0, sizeof(dest->mload_changed));
	for (i = 0; i < SHADOW_SLOTS; i++) {
		const struct iq_shadow *other = shadow_slot(ch, i);

		for (j = 0; j < IQ_SH_COUNT; j++)
			dest->changed[j] |= other->changed[j];
		for (j = 0; j < table_count; j++)
			dest->mload_changed[j] |= other->mload_changed[j];
	}

	for (i = 0; i < table_count; i++) {
		void *from, *to;
		u32 id, size;

		if (!dest->mload_changed[i])
			continue;
		id = IspMLoadConvertIDs(i);
		from = IspMLoadConvertBuffAddr(id, &src->mload);
		to = IspMLoadConvertBuffAddr(id, &dest->mload);
		size = IspMLoadGetSize(id);
		if (from && to && size)
			memcpy(to, from, size);
	}
}
