/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include <linux/mutex.h>
#include "frame.h"

enum { EXPOSURE_HISTORY = 6, EXPOSURE_DELAY = 3 };

static u32 isp_frame_pts_cursor;
struct isp_frame_stamp isp_frame_pts[METADATA_SLOTS];
struct isp_frame_metadata isp_frame_metadata[METADATA_SLOTS];

static u32 metadata_slot(struct isp_channel *ch)
{
	return ((u32)ch->frame) % METADATA_SLOTS;
}

/* Called with the ispmid lock held. */
int isp_frame_save_metadata(struct isp_channel *ch)
{
	struct isp_frame_metadata *entry;
	u32 ct_slot, exposure_slot;

	if (!ch)
		return -1;

	entry = &isp_frame_metadata[metadata_slot(ch)];
	ct_slot = ((u8)ch->history_slot);
	exposure_slot = (ct_slot + EXPOSURE_DELAY) % EXPOSURE_HISTORY;
	entry->shutter = ch->shutter_history[exposure_slot];
	entry->gain = ch->gain_history[exposure_slot];
	entry->ct = ch->ct_history[ct_slot];
	return 0;
}

int CameraIsp_SetNextFramePTS(const u64 *pts)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	struct isp_channel *ch;

	mutex_lock(&mid->process_lock.lock);
	ch = frame_channel(mid, mid->active_channel);
	if (ch && pts) {
		u32 cursor = isp_frame_pts_cursor;
		struct isp_frame_stamp *entry = &isp_frame_pts[cursor];

		entry->slot = metadata_slot(ch);
		if (entry->pts != *pts) {
			entry->pts = *pts;
			isp_frame_pts_cursor = (cursor + 1) % METADATA_SLOTS;
		}
	}
	mutex_unlock(&mid->process_lock.lock);
	return ch && pts ? 0 : -1;
}
EXPORT_SYMBOL(CameraIsp_SetNextFramePTS);

int MHalVpeIspNextFramePTS(struct isp_instance *instance, struct cq_iface *cmdq, const u64 *pts)
{
	int status;

	if (!instance || !pts)
		return 0;

	mutex_lock(&isp_mid_mutex);
	status = CameraIsp_SetNextFramePTS(pts);
	mutex_unlock(&isp_mid_mutex);
	return status == 0;
}
EXPORT_SYMBOL(MHalVpeIspNextFramePTS);

/* The exposure of the frame whose timestamp the caller names. */
int isp_frame_read_metadata(u32 ch_id, struct isp_frame_info *info)
{
	unsigned int i;

	if (!frame_channel(&g_tIspMidHandler, ch_id) || !info) {
		if (isp_mid_log_mask() & 2)
			printk("%s, ch:%u data:NULL\n", "CameraIsp_GetFrameMetaDataInfo", ch_id);
		return -1;
	}

	for (i = 0; i < METADATA_SLOTS; i++) {
		if (isp_frame_pts[i].pts == info->pts) {
			const struct isp_frame_metadata *entry = &isp_frame_metadata[isp_frame_pts[i].slot];

			info->shutter = entry->shutter;
			info->gain = entry->gain;
			info->ct = entry->ct;
			return 0;
		}
	}
	return -1;
}
