// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "vdec": one picture — its descriptor, its decode and report, the eStatus word — the ES ring, the VLC buffer
 * the firmware asks for, and the decoder's interrupt reasons (§3.2, §8.1, §8.2, §8.4).
 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/delay.h>
#include <linux/spinlock.h>
#include "vdec_priv.h"

/* the eStatus bits of a picture decoded with warnings: one per warning bit of the report (§8.4) */
u32 vd_warn_status(u32 warn, u32 codec)
{
	static const struct { u8 bit; u16 status; } map[] = {
		{ 16, 0x001 }, { 17, 0x002 }, { 19, 0x010 }, { 20, 0x020 }, { 21, 0x040 }, { 22, 0x080 },
		{ 25, 0x100 }, { 26, 0x200 },
	};
	u32 out = warn & BIT(18) ? (codec == CODEC_HEVC ? 0x004 : 0x008) : 0;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(map); i++)
		out |= warn & BIT(map[i].bit) ? map[i].status : 0;
	return out;
}

/* the eStatus value of a refused picture or header: one per known firmware error, 0xfffff for the rest (§8.4) */
u32 vd_err_status(u32 err, u32 codec, bool seq_change)
{
	static const struct { u32 err, status; } map[] = {
		{ 0x5000, 0x20000 }, { 0x5001, 0x20001 }, { 0x5002, 0x20002 }, { 0x500f, 0x20003 },
		{ 0x20000, 0x20004 }, { 0x80000, 0x20005 }, { 0x4004, 0x20006 }, { 0x4005, 0x20006 },
	};
	u32 i;

	/* a new sequence's header the decoder cannot take: the codec's own syntax error counts too */
	if (seq_change && ((err | 1) == 0x1003 || (err | 1) == 0x1009 || err == (codec == CODEC_HEVC ? 0x100b : 0x100d)))
		return 0x20007;
	for (i = 0; i < ARRAY_SIZE(map); i++)
		if (map[i].err == err)
			return map[i].status;
	return 0xfffff;
}

/* a crop rectangle as the firmware's inclusive edges */
static void vd_crop_edges(struct dec_pic *pic, u32 x, u32 y, u32 w, u32 h)
{
	pic->crop_top = y;
	pic->crop_bottom = y + h - 1;
	pic->crop_left = x;
	pic->crop_right = x + w - 1;
}

/*
 * the caller's own output picture fits the sequence: even sizes from an eighth of it up to it, the crop on 16 columns
 * and 2 rows, the planes tiled (exactly their 128-column, 64-row layout) or linear (large enough)
 */
static bool vd_out_fits(const struct dec_seq *s, const u8 *p)
{
	u32 w = vd_u32(p, 0x90), h = vd_u32(p, 0x94);
	u32 ys = vd_u32(p, 0x50), cs = vd_u32(p, 0x68), ysize = vd_u32(p, 0x4c), csize = vd_u32(p, 0x64);
	bool scaled = w != s->width || h != s->height || vd_u32(p, 0xa4);

	if (!w || !h || (w | h) & 1 || w > ALIGN(s->width, 8) || h > ALIGN(s->height, 8) ||
	    w < ALIGN(DIV_ROUND_UP(s->width, 8), 2) || h < ALIGN(DIV_ROUND_UP(s->height, 8), 2))
		return false;
	if ((vd_u32(p, 0x9c) | vd_u32(p, 0xa4)) & 15 || (vd_u32(p, 0xa0) | vd_u32(p, 0xa8)) & 1)
		return false;
	if (p[8])
		return ys == ALIGN(w, 128) && cs == ys && ysize == ys * ALIGN(h, 64) && csize == ys * ALIGN(h / 2, 64);
	return ys >= w && !(scaled && ys & 15) && ysize >= ys * h && csize >= cs * DIV_ROUND_UP(h, 2);
}

/* the {0xd0, 2} descriptor of DecodeOneFrame and UpdateSeqChange, checked and taken into v->pic */
int vd_check_picture(struct vd_inst *v, const u8 *p, bool decode)
{
	const struct vd_output *o = &v->out;
	struct dec_pic *pic = &v->pic;
	u32 w = vd_u32(p, 0x90), h = vd_u32(p, 0x94);
	u32 cx = vd_u32(p, 0x9c), cy = vd_u32(p, 0xa0), cw = vd_u32(p, 0xa4), ch = vd_u32(p, 0xa8);

	if (decode && p[9] && v->cmd.open.input_mode != 2)
		return VD_BAD_ARG;
	if (decode && vd_u32(p, 0xc8) != 1)
		return VD_UNSUPP;
	if (decode && vd_u32(p, 0xbc) < codec_limits()->sram_dec)
		return VD_SRAM;
	if (!v->mhal_bufs && !vd_out_fits(&v->cmd.sequence, p))
		return VD_BAD_ARG;
	memset(pic, 0, sizeof(*pic));
	if (v->mhal_bufs) {		/* the output configuration in place of the descriptor's */
		const struct dec_seq *s = &v->cmd.sequence;

		w = o->scale_on ? o->scale_w : s->width;
		h = o->scale_on ? o->scale_h : s->height;
		if (o->scale_on) {
			pic->out_w = w;
			pic->out_h = h;
		}
		cx = o->crop_on ? o->crop_x : 0;
		cy = o->crop_on ? o->crop_y : 0;
		cw = o->crop_on ? o->crop_w : 0;
		ch = o->crop_on ? o->crop_h : 0;
		pic->tiled = o->tiled;
	} else {
		pic->out_w = w;
		pic->out_h = h;
		pic->out_stride = vd_u32(p, 0x50);
		pic->out_y = *(const u64 *)(p + 0x40);
		pic->out_c = *(const u64 *)(p + 0x58);
		pic->out_cr = *(const u64 *)(p + 0x70);
		pic->tiled = p[8];
	}
	/* a crop given that is not the whole output */
	if ((cx | cy | cw | ch) && (cw != w || ch != h))
		vd_crop_edges(pic, cx, cy, cw, ch);
	pic->sram_base = vd_u32(p, 0xb0);
	pic->sram_size = vd_u32(p, 0xbc);
	if (decode) {
		pic->repeat = p[9];
		pic->skip_mode = vd_u32(p, 0xc) == 1 || vd_u32(p, 0xc) == 2 ? vd_u32(p, 0xc) : 0;
	}
	return VD_OK;
}

static DEFINE_SPINLOCK(vd_vlc_lock);

/* the first VLC buffer no picture holds, given to this one: its index, or −1 when all three are out */
static int vd_vlc_take(int idx, struct dec_pic *pic)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&vd_vlc_lock, flags);
	for (i = 0; i < VD_VLC_BUFS && vd_vlc_holder[i] != VD_VLC_FREE; i++)
		;
	if (i < VD_VLC_BUFS) {
		vd_vlc_holder[i] = idx;
		pic->vlc_vpu = vd_vlc[i].vpu;
		pic->vlc_size = vd_vlc[i].size;
	}
	spin_unlock_irqrestore(&vd_vlc_lock, flags);
	return i < VD_VLC_BUFS ? i : -1;
}

/* a picture's report names the VLC buffer it had: free again */
void vd_vlc_back(u32 vpu)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&vd_vlc_lock, flags);
	for (i = 0; i < VD_VLC_BUFS; i++)
		if (vd_vlc[i].size && vd_vlc[i].vpu == vpu)
			vd_vlc_holder[i] = VD_VLC_FREE;
	spin_unlock_irqrestore(&vd_vlc_lock, flags);
}

/* the VLC buffers an instance's pictures hold (idx −1: every instance's) are free again */
void vd_vlc_release(int idx)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&vd_vlc_lock, flags);
	for (i = 0; i < VD_VLC_BUFS; i++)
		if (idx < 0 || vd_vlc_holder[i] == idx)
			vd_vlc_holder[i] = VD_VLC_FREE;
	spin_unlock_irqrestore(&vd_vlc_lock, flags);
}

/* the reset dropped every picture in the firmware: their VLC buffers are free, whatever the result (§9) */
void vdec_reset_done(void)
{
	vd_vlc_release(-1);
}

int MHAL_VDEC_DecodeOneFrame(void *inst, void *p)
{
	struct vd_inst *v = inst;
	int ret, vlc;

	if (!p)
		return VD_NULL;
	if (!vd_param_is(p, 0xd0, 2))
		return VD_BAD_ARG;
	if (!v)
		return VD_NULL;
	if (v->state < VD_STREAMING || v->state == VD_STOPPED)
		return VD_STATE;
	if (v->mhal_bufs && v->stream_end)
		return VD_UNSUPP;
	if (v->wait != VD_NONE)		/* a picture in flight: busy before this one is read */
		return VD_BUSY;
	vd_stat_fire_begin(v);
	ret = vd_check_picture(v, p, true);
	if (ret)
		return ret;
	v->st.fire_mid++;
	if (!v->header_done)
		return VD_BUSY;
	vlc = vd_vlc_take(v->cmd.idx, &v->pic);
	if (vlc < 0)
		return VD_BUSY;
	v->st.fires++;
	ret = w5dec_decode(&v->cmd, &v->pic);
	if (ret) {
		vd_vlc_holder[vlc] = VD_VLC_FREE;
		return ret == W5_QUEUE_FULL ? VD_BUSY : VD_BAD_ARG;
	}
	vd_stat_fired(v);
	v->wait = VD_PICTURE;
	v->run = 1;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_DecodeOneFrame);

/* a rectangle as left, top, right, bottom, given as x, y, width, height */
static void vd_put_rect(void *r, u32 off, const u32 *rect)
{
	vd_put(r, off, rect[0]);
	vd_put(r, off + 4, rect[1]);
	vd_put(r, off + 8, rect[2] - rect[0]);
	vd_put(r, off + 0xc, rect[3] - rect[1]);
}

/*
 * dump_dbg vdecout: the picture a report names, Y and C of its display buffer, to a file of its own for each report
 * read, named for its size, channel and the count left
 */
static void vd_dump_pic(struct vd_inst *v, const void *r, const struct codec_buf *b)
{
	char dir[sizeof(v->dump[1].dir)], path[0x100];
	int left = codec_dump_take(&v->dump[1], dir, sizeof(dir));

	if (!left)
		return;
	snprintf(path, sizeof(path), "%s/yuv_%dx%d_dev00_chn%02d_Cnt%d.yuv", dir, vd_u32(r, 0x38), vd_u32(r, 0x3c),
		 v->cmd.idx, left);
	VcodecDumpBuffer(path, b ? b->size : 0, b ? b->vpu : 0, b ? (u32)(uintptr_t)b->va : 0, b ? b->size : 0);
}

int MHAL_VDEC_DecodeFrameDone(void *inst, void *r)
{
	static struct dec_result res;
	struct vd_inst *v = inst;
	struct codec_buf *b = NULL;
	u64 entered = vd_stat_now(), y, cb, cr;
	u32 stride, size, luma;
	int ret;

	if (!r)
		return VD_NULL;
	if (!vd_param_is(r, 0xb0, 1))
		return VD_BAD_ARG;
	if (!v)
		return VD_NULL;
	if (v->state < VD_STREAMING)
		return VD_STATE;
	v->st.done_calls++;
	v->wait = VD_NONE;
	v->run = 0;
	memset(&res, 0, sizeof(res));
	ret = w5dec_result(&v->cmd, &res);
	v->st.reports++;
	if (ret)
		return VD_BAD_ARG;
	if (!res.seq_changed)	/* a picture that opens a new sequence keeps its VLC buffer */
		vd_vlc_back(res.vlc_used);
	if (!res.success) {
		vd_put(r, 8, vd_err_status(res.err, v->codec, res.seq_changed));
		if (vd_u32(r, 8) != 0x20001) {
			v->errors++;
			pr_err("decode error 0x%x eStatus 0x%x\n", res.err, vd_u32(r, 8));
		}
	} else {
		vd_put(r, 8, vd_warn_status(res.warn, v->codec));
		if (vd_u32(r, 8)) {
			v->warnings++;
			pr_warn("vdec %d: the report warns %08x, eStatus bits %03x\n", v->cmd.idx, res.warn,
				vd_u32(r, 8));
		}
		v->frames++;
	}
	v->pic_type = res.pic_type;
	vd_put(r, 0xc, res.seq_changed);
	if (res.seq_changed)
		v->state = VD_SEQ_CHANGED;
	vd_put_rect(r, 0x10, res.dec_rect);
	vd_put_rect(r, 0x20, res.disp_rect);
	vd_put(r, 0x30, res.dec_w);
	vd_put(r, 0x34, res.dec_h);
	if (v->mhal_bufs && v->out.crop_on) {
		vd_put(r, 0x38, v->out.crop_w);
		vd_put(r, 0x3c, v->out.crop_h);
	} else {
		vd_put(r, 0x38, res.disp_w);
		vd_put(r, 0x3c, res.disp_h);
	}
	vd_put(r, 0x40, lower_32_bits(res.rd));
	vd_put(r, 0x44, lower_32_bits(res.wr));
	if (v->mhal_bufs && res.idx_display >= 0 && res.idx_display < W5DEC_FB_MAX) {
		b = &v->disp[res.idx_display];
		stride = v->disp_stride;
		y = b->vpu;
		cb = w5_fb_chroma(y, stride, v->disp_lines);
		cr = 0xffffffff;	/* the display pool's entries carry no Cr plane */
		size = b->size;
	} else {
		/* the caller's buffers: the planes the firmware wrote, their stride and size not known here */
		stride = 0;
		y = res.out_y;
		cb = res.out_c;
		cr = res.out_cr;
		size = 0;
	}
	luma = cb - y;
	vd_put(r, 0x48, lower_32_bits(y));
	vd_put(r, 0x4c, 0);
	vd_put(r, 0x54, luma);
	vd_put(r, 0x58, stride);
	*(u64 *)((u8 *)r + 0x60) = cb;
	vd_put(r, 0x6c, min(luma / 2, size - luma));
	vd_put(r, 0x70, stride / 2);
	*(u64 *)((u8 *)r + 0x78) = cr;
	vd_put(r, 0x90, res.nal_type);
	*((u8 *)r + 0x94) = res.long_term;
	vd_put(r, 0x98, res.err_mbs);
	vd_put(r, 0x9c, res.total_mbs);
	vd_put(r, 0xa0, res.byte_start);
	vd_put(r, 0xa4, res.byte_end);
	vd_put(r, 0xa8, res.idx_decoded);
	vd_put(r, 0xac, res.idx_display);
	v->stream_end = res.stream_end;
	vd_stat_report(v, &res, entered);
	vd_dump_pic(v, r, b);
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_DecodeFrameDone);

/* the firmware asked (reason 0x800) for a VLC buffer of its size in the place of one of the device's three */
int MHAL_VDEC_AddVlcBuffer(void *inst)
{
	struct vd_inst *v = inst;
	struct codec_buf *b;
	char name[24];
	u64 at;
	u32 size;
	int i;

	if (!v)
		return VD_NULL;
	if (v->wait != VD_VLC || w5dec_vlc_info(&v->cmd, &at, &size))
		return VD_BAD_ARG;
	for (i = 0; i < VD_VLC_BUFS; i++)
		if (vd_vlc[i].size && vd_vlc[i].vpu == at)
			break;
	if (i == VD_VLC_BUFS)
		return VD_BAD_ARG;
	if (vd_vlc_holder[i] == VD_VLC_FREE)	/* the firmware names a buffer no picture has */
		return VD_BUSY;
	b = &vd_vlc[i];
	snprintf(name, sizeof(name), "%s", b->name);
	codec_buf_free(CODEC_DEC, NULL, b);
	if (codec_buf_alloc(CODEC_DEC, NULL, name, size, 0, 0, b))
		return VD_BAD_ARG;
	if (w5dec_vlc(&v->cmd, b->vpu, b->size))
		return VD_BAD_ARG;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_AddVlcBuffer);

int MHAL_VDEC_SetBSRdPtr(void *inst, u32 rd, u32 update_wr)
{
	struct vd_inst *v = inst;

	if (!v)
		return VD_NULL;
	return w5dec_rd_set(&v->cmd, rd, update_wr) ? VD_BAD_ARG : VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_SetBSRdPtr);

/* dump_dbg vdecin: the len bytes the caller put at the write pointer, to the channel's stream file */
static void vd_dump_es(struct vd_inst *v, u32 len)
{
	char dir[sizeof(v->dump[0].dir)], path[0x100];
	u32 off = v->cmd.wr - (u32)v->cmd.open.es_vpu;

	if (!codec_dump_take(&v->dump[0], dir, sizeof(dir)))
		return;
	snprintf(path, sizeof(path), "%s/es_dev00_chn%02d.es", dir, v->cmd.idx);
	VcodecDumpBuffer(path, len, v->cmd.open.es_vpu + off, v->es_va ? (u32)(uintptr_t)v->es_va + off : 0, len);
}

/*
 * the write pointer only grows, the caller wraps it with SetBSRdPtr; behind the read pointer it stops one byte short
 * of it
 */
int MHAL_VDEC_UpdateBSBuffer(void *inst, u32 len)
{
	struct vd_inst *v = inst;

	if (!v)
		return VD_NULL;
	vd_dump_es(v, len);
	if (v->cmd.rd > v->cmd.wr && len >= v->cmd.rd - v->cmd.wr)
		return VD_BAD_ARG;
	return w5dec_bs_set(&v->cmd, v->cmd.wr + len, len, false) ? VD_BAD_ARG : VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_UpdateBSBuffer);

/* the {0x28, 1} ring descriptor names the ring by its base (+0x08): another ring is refused */
static bool vd_ring_is(const struct vd_inst *v, const void *p)
{
	return *(const u64 *)((const u8 *)p + 8) == v->cmd.open.es_vpu;
}

int MHAL_VDEC_GetBSBuffer(void *inst, void *p)
{
	struct vd_inst *v = inst;
	u32 rd, room;

	if (!v || !p)
		return VD_NULL;
	if (!vd_param_is(p, 0x28, 1) || !vd_ring_is(v, p))
		return VD_BAD_ARG;
	w5_op_begin(-1);
	room = w5dec_bs_room(&v->cmd, &rd);
	w5_op_end();
	vd_put(p, 0x14, rd);
	vd_put(p, 0x18, v->cmd.wr);
	vd_put(p, 0x1c, room);
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_GetBSBuffer);

#define VD_FLUSH_TRIES	10001

/*
 * the ring's stream flags sent again, then the firmware's queue flushed; while it is busy with a picture, a wait for
 * that picture's interrupt, its report read and its VLC buffer given back, and the read pointer set to where the
 * firmware is. Any answer but busy ends it: the instance's VLC buffers are free.
 */
int MHAL_VDEC_FlushBSBuffer(void *inst, void *p)
{
	struct vd_inst *v = inst;
	struct dec_result res;
	u32 tries, reason, rd;

	if (!v || !p)
		return VD_NULL;
	if (!vd_param_is(p, 0x28, 1) || !vd_ring_is(v, p))
		return VD_BAD_ARG;
	w5dec_bs_set(&v->cmd, v->cmd.wr, 0, v->cmd.stream_flags & BIT(1));
	for (tries = VD_FLUSH_TRIES; tries; tries--) {
		if (w5dec_flush(&v->cmd) != W5_STILL_RUNNING) {
			vd_vlc_release(v->cmd.idx);
			return VD_OK;
		}
		/* the interrupt's reason cleared, every reason when none came; the report read either way */
		if (w5dec_wait_irq(10, &reason))
			reason = ~0u;
		w5dec_clear_irq(reason);
		if (!w5dec_result(&v->cmd, &res))
			vd_vlc_back(res.vlc_used);
		if (tries == 1)
			break;
		usleep_range(1000, 1100);
		w5_op_begin(-1);
		w5dec_bs_room(&v->cmd, &rd);
		w5_op_end();
		w5dec_rd_set(&v->cmd, rd, true);
	}
	pr_err("vdec %d: the firmware stays busy on a flush\n", v->cmd.idx);
	return VD_SEQ_STATE;
}
EXPORT_SYMBOL(MHAL_VDEC_FlushBSBuffer);

int MHAL_VDEC_ClearDispFlag(void *inst, u32 idx)
{
	struct vd_inst *v = inst;

	if (!v)
		return VD_NULL;
	if (v->state == VD_CREATED || idx >= v->disp_count)	/* only the registered display pictures carry a flag */
		return VD_BAD_ARG;
	return w5dec_disp_flag(&v->cmd, 0, BIT(idx)) ? VD_BAD_ARG : VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_ClearDispFlag);

/* hard-IRQ, the w5 window lock held: the reason's event record */
int vdec_on_irq(void *owner, const struct w5_irq *q, struct codec_event *rec)
{
	struct vd_inst *v = owner;
	u32 size;

	switch (q->reason) {
	case W5_IRQ_PIC:
		rec->kind = 0;
		break;
	case W5_IRQ_INIT_SEQ:
		rec->kind = 9;
		v->wait = VD_NONE;
		break;
	case W5_IRQ_PARTIAL:
		rec->kind = 10;
		v->wait = VD_VLC;
		break;
	case W5_IRQ_QUEUE_DONE:		/* kind 8: core hands it to the reset channel of both devices (§3.1) */
		rec->kind = 8;
		break;
	default:
		return -ENOENT;
	}
	rec->in = rec->out = 0;
	rec->bytes = 0;
	rec->w7 = rec->w8 = rec->w9 = 0;
	if (q->reason == W5_IRQ_INIT_SEQ) {
		size = w5_rd(0x1f8);
		rec->w7 = size >> 16;
		rec->w8 = size & 0xffff;
	}
	if (rec->kind != 8)
		v->run = rec->kind;
	vd_stat_irq(v, q->reason);
	rec->owner = v;
	return 0;
}
