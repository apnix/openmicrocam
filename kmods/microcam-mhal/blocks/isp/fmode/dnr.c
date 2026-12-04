/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * 3DNR, rotation, motion and noise-estimation buffer management and engine setup
 * [R isp-2 §8, review §7.9].
 */
#include "fmode.h"

static void dnr_active_dims(const struct isp_attr *inout_cfg, u16 *width, u16 *height)
{
	if (isp_mid_uses_post_nr3d(inout_cfg->mode, inout_cfg->hdr)) {
		*height = (u16)inout_cfg->in.height;
		*width = (u16)inout_cfg->in.width;
	} else {
		*width = inout_cfg->plane_w;
		*height = inout_cfg->plane_h;
	}
}

void isp_nr3d_config_at_level(u32 level, u32 *count, u32 *cfg)
{
	/* one motion buffer at levels 1 and 2; level 1 also reads it back */
	*count = level == 1 || level == 2;
	cfg[0] = level == 1 ? 2 : 0;
	cfg[1] = 0;
}

void isp_nr3d_enable(u32 level)
{
	void *hal = DrvIsp_GetHandle();
	u32 count = 0;
	u32 cfg[2] = { 0, 0 };

	isp_nr3d_config_at_level(level, &count, cfg);
	DrvIsp_DNREngineClockEnable(hal, 0, 1);
	DrvIsp_DNREngineEnable(hal, 0, count != 0);
}

u32 isp_nr3d_block_width(u32 dram_id, u32 unused, u32 comp_mode, u32 width)
{
	u32 banks = (dram_id == 2 || dram_id == 3) ? 8 : 4;
	u32 groups = (comp_mode == 2) ? ((width + 15) >> 4) : ((width + 9) / 10);
	u32 line_bytes = groups * 16;

	if (((line_bytes + 127) >> 7) % banks != 0)
		return 0;
	return (((line_bytes + 255) >> 8) % banks != 0) ? 1 : 0;
}

static bool dnr_buf_fits(const struct fmode_dnr_buf *buf, u16 w, u16 h)
{
	return buf->pa && buf->width >= w && buf->height >= h;
}

void isp_nr3d_start(struct isp_channel *ch, struct fmode_dnr_cfg *dnr_cfg, struct isp_attr *inout_cfg, u32 level)
{
	void *hal = DrvIsp_GetHandle();
	struct fmode_rot_hw_cfg rot_hw;
	struct fmode_mot_hw_cfg mot_hw;
	struct fmode_dnr_buf *bufs = ch->dnr_bufs;
	u32 *mot0 = ch->dnr_motion.addr0;
	u32 *mot1 = ch->dnr_motion.addr1;
	u32 level_cfg[2] = { 0, 0 };
	u32 count = 0;
	u32 rot_code = inout_cfg->rotation;
	bool rot_on = DrvIsp_RotEngineIsEnable(rot_code);
	bool ring = dnr_cfg->ring_mode;
	u32 slots = ring ? 4 : 1;
	u32 i, t;
	u16 w, h;

	memset(&rot_hw, 0, sizeof(rot_hw));
	memset(&mot_hw, 0, sizeof(mot_hw));
	isp_nr3d_config_at_level(level, &count, level_cfg);

	if ((level && dnr_cfg->compress_mode != level_cfg[0]) ||
	    (rot_on && dnr_cfg->parallel_or_mode)) {
		if (isp_mid_log_mask() & 2)
			printk("isp fmode: 3dnr init config mismatch (level %u)\n", level);
		return;
	}

	/* the engine runs only on buffers that hold the active image */
	dnr_active_dims(inout_cfg, &w, &h);
	if (count) {
		if (dnr_buf_fits(&bufs[0], w, h) && dnr_buf_fits(&bufs[1], w, h))
			DrvIsp_DNREngineInit(hal, 0, (u16 *)dnr_cfg);
		else if (isp_mid_log_mask() & 2)
			printk("isp fmode: 3dnr buffer missing or too small\n");
	}

	rot_hw.rotation = rot_code;
	rot_hw.res_packed = *(u32 *)dnr_cfg;
	rot_hw.uncomp_flag = !dnr_cfg->compress_mode;
	rot_hw.parallel_or_mode = dnr_cfg->parallel_or_mode;
	rot_hw.block_width = dnr_cfg->block_width;
	rot_hw.reserved0 = dnr_cfg->reserved0;
	rot_hw.miu_req = (u8)DrvIsp_ROT_GetMiuReqNum();
	rot_hw.miu_cycle = 0x40;
	rot_hw.ring_mode = ring;
	if (rot_on) {
		/* a post-3DNR channel starts the ring at slot 3 */
		u32 first = (ring && isp_mid_uses_post_nr3d(inout_cfg->mode, inout_cfg->hdr)) ? 3 : 0;

		for (i = 0; i < slots; i++)
			rot_hw.addr[i] = ring ? dnr_cfg->ref_miu2[(first + i) & 3] : dnr_cfg->ref_miu[0];
	}
	memcpy(&ch->dnr_rot, &rot_hw, sizeof(rot_hw));
	DrvIsp_ROTEngineInit(hal, (u32 *)&rot_hw);

	mot_hw.enable = count != 0;
	mot_hw.rotation = rot_code;
	mot_hw.res_packed = *(u32 *)dnr_cfg;
	mot_hw.fixed_param = 0x4020;
	mot_hw.miu_req = (u8)DrvIsp_MotionRdmaGetMiuReqNum();
	mot_hw.miu_cycle = 0x40;
	mot_hw.ring_mode = ring;
	for (i = 0; i < slots; i++) {
		mot_hw.addr0[i] = mot0[i];
		mot_hw.addr1[i] = mot1[i];
	}
	memcpy(&ch->dnr_motion, &mot_hw, sizeof(mot_hw));

	DrvIsp_MotionEngineInit(hal, (u8 *)&mot_hw);

	/* a rotated single slot alternates its two frames: the next start reads the other one */
	if (rot_on && !ring) {
		t = dnr_cfg->ref_miu[0];
		dnr_cfg->ref_miu[0] = dnr_cfg->ref_miu2[0];
		dnr_cfg->ref_miu2[0] = t;
		t = mot0[0];
		mot0[0] = mot1[0];
		mot1[0] = t;
	}

	if (ch->inout.simple_bayer)
		DrvIsp_NE_EngineInit(hal, &rot_hw, &mot_hw);
	else
		DrvIsp_NE_EngineDeInit(hal);
}

void isp_nr3d_stop(void)
{
	void *hal = DrvIsp_GetHandle();

	DrvIsp_DNREngineDeInit(hal, 0);
	DrvIsp_DNREngineClockEnable(hal, 0, 0);
	DrvIsp_DNREngineParallelMode(hal, 0);
	DrvIsp_ROTEngineDeInit(hal);
	DrvIsp_MotionEngineDeInit(hal);
	DrvIsp_NE_EngineDeInit(hal);
}

/* Get one DMA buffer for the channel and note it in its record; an open channel gets it cleared. */
static int dnr_buf_get(struct isp_channel *ch, const void *mem_ops, struct fmode_dnr_buf *buf, const char *tag,
		       u32 size, u32 clear_len, u16 w, u16 h)
{
	u32 pa = 0, miu = 0;
	void *va = NULL;

	buf->width = w;
	buf->height = h;
	buf->pitch = w;
	if (isp_mid_alloc_dma(ch->owner, mem_ops, tag, size,
				 &pa, &va, &miu, 0) == -1) {
		if (isp_mid_log_mask() & 2)
			printk("isp fmode: 3dnr buffer %s: no memory\n", tag);
		return -1;
	}
	buf->va = va;
	buf->pa = pa;
	buf->miu = miu;
	buf->size = size;
	if (fmode_ch_open(ch))
		memset(va, 0, clear_len);
	return 0;
}

/*
 * The engines read a pair of addresses per slot. In ring mode the four slots take the buffer's
 * two halves in turn; otherwise only slot 0 is used.
 */
static void dnr_slot_addrs(u32 *a, u32 *b, u32 first, u32 second, bool ring)
{
	u32 k;

	if (!ring) {
		a[0] = first;
		b[0] = second;
		return;
	}
	for (k = 0; k < 4; k++)
		a[k] = b[k] = (k & 1) ? second : first;
}

int isp_nr3d_alloc(struct isp_channel *ch, struct fmode_dnr_cfg *dnr_cfg, struct isp_attr *inout_cfg,
			      const void *mem_ops, u32 level)
{
	struct fmode_dnr_buf *hist, *ref, *mot;
	u32 level_cfg[2] = { 0, 0 };
	u32 count = 0;
	u32 dram_id, half;
	bool rot_on;
	u16 w, h;

	if (!dnr_cfg || !inout_cfg)
		return -1;

	isp_nr3d_config_at_level(level, &count, level_cfg);
	dram_id = DrvIsp_ReadDramId();
	dnr_active_dims(inout_cfg, &w, &h);
	rot_on = DrvIsp_RotEngineIsEnable(inout_cfg->rotation);

	dnr_cfg->width = w;
	dnr_cfg->height = h;
	dnr_cfg->bayer = inout_cfg->bayer_phase;
	dnr_cfg->compress_mode = level_cfg[0];
	dnr_cfg->block_width = isp_nr3d_block_width(dram_id, 0, level_cfg[0], w);
	dnr_cfg->reserved0 = 0;
	dnr_cfg->req_cfg = 3;
	dnr_cfg->reserved2 = 0;
	dnr_cfg->dram_req = dram_id ? 0x40404040U : 0x20202020U;
	if (rot_on) {
		/* the rotation engine reads the reference as a ring unless the channel runs frame mode */
		dnr_cfg->ring_mode = isp_mid_is_frame_mode(ch->mode) != 1;
		dnr_cfg->parallel_or_mode = 0;
	} else {
		dnr_cfg->ring_mode = 0;
		dnr_cfg->parallel_or_mode = isp_mid_chip.revision != 1;
	}

	/* a level uses at most one set: history, reference, motion */
	if (!count)
		return 0;
	hist = ch->dnr_bufs;
	ref = hist + 1;
	mot = hist + 2;

	if (!hist->miu) {
		u32 size = DrvIsp_3DNR_CalHistBufSize(dnr_cfg);

		if (dnr_buf_get(ch, mem_ops, hist, "DNR_INFO1", size, size, w, h))
			return -1;
		dnr_cfg->hist_miu = hist->miu;
	}

	if (!ref->miu) {
		/* with rotation the reference holds two frames */
		half = DrvIsp_3DNR_CalRefBufSize(dnr_cfg);
		if (!half)
			return -1;
		if (dnr_buf_get(ch, mem_ops, ref, "DNR_INFO0", rot_on ? 2 * half : half,
				rot_on ? 2 * half : half, w, h))
			return -1;
		dnr_slot_addrs(dnr_cfg->ref_miu, dnr_cfg->ref_miu2, ref->miu,
			       rot_on ? ref->miu + half : ref->miu, dnr_cfg->ring_mode);
	}

	if (rot_on && !mot->miu) {
		/* two motion frames; only the first is cleared */
		half = (u32)DrvIsp_MotionCalBufSize(w, h);
		if (dnr_buf_get(ch, mem_ops, mot, "DNR_INFO2", 2 * half, half, w, h))
			return -1;
		dnr_slot_addrs(ch->dnr_motion.addr0, ch->dnr_motion.addr1,
			       mot->miu, mot->miu + half, dnr_cfg->ring_mode);
		if (isp_mid_log_mask() & 8)
			printk("isp 3dnr: motion buffer pa 0x%x va 0x%x miu 0x%x\n", mot->pa, (u32)(uintptr_t)mot->va, mot->miu);
	}

	return 0;
}

int isp_nr3d_free(struct isp_channel *ch)
{
	struct fmode_dnr_buf *bufs = ch->dnr_bufs;
	struct fmode_dnr_cfg *dnr_cfg = &ch->dnr_cfg;
	u32 dev = ch->owner;

	if (bufs[0].miu) {
		isp_mid_free_dma(dev, bufs[0].miu, bufs[0].va, bufs[0].size);
		memset(&bufs[0], 0, sizeof(bufs[0]));
		dnr_cfg->hist_miu = 0;
	}
	if (bufs[1].miu) {
		isp_mid_free_dma(dev, bufs[1].miu, bufs[1].va, bufs[1].size);
		memset(&bufs[1], 0, sizeof(bufs[1]));
		memset(dnr_cfg->ref_miu, 0, sizeof(dnr_cfg->ref_miu));
		memset(dnr_cfg->ref_miu2, 0, sizeof(dnr_cfg->ref_miu2));
	}
	if (bufs[2].miu) {
		isp_mid_free_dma(dev, bufs[2].miu, bufs[2].va, bufs[2].size);
		memset(&bufs[2], 0, sizeof(bufs[2]));
	}
	return 0;
}
