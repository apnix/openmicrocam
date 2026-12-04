// SPDX-License-Identifier: GPL-2.0
/*
 * For mainline f_uvc (7.3): the list of format and frame objects it answers the V4L2 format queries from, built from
 * the streaming descriptors themselves, so the two cannot disagree, and each frame's buffer size (uvc.toml's
 * max_buffer). The byte offsets are the UVC 1.5 payload specifications' (MJPEG, frame-based) for their format and frame
 * descriptors.
 */
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/unaligned.h>
#include "webcam_linux.h"

/* every object of the list, freed together */
struct piece {
	struct list_head all;
	u8 data[] __aligned(8);
};
static LIST_HEAD(pieces);

static void *piece(size_t size)
{
	struct piece *p = kzalloc(sizeof(*p) + size, GFP_KERNEL);

	if (!p)
		return NULL;
	list_add(&p->all, &pieces);
	return p->data;
}

void webcam_uvc_formats_free(void)
{
	struct piece *p, *n;

	list_for_each_entry_safe(p, n, &pieces, all) {
		list_del(&p->all);
		kfree(p);
	}
}

static struct uvcg_format *add_format(struct uvcg_streaming_header *h, const u8 *d)
{
	struct uvcg_format_ptr *ptr = piece(sizeof(*ptr));
	struct uvcg_format *f;

	if (!ptr)
		return NULL;
	if (d[2] == UVC_VS_FORMAT_MJPEG) {
		struct uvcg_mjpeg *m = piece(sizeof(*m));

		if (!m)
			return NULL;
		memcpy(&m->desc, d, min_t(size_t, d[0], sizeof(m->desc)));
		f = &m->fmt;
		f->type = UVCG_MJPEG;
	} else {
		struct uvcg_framebased *b = piece(sizeof(*b));

		if (!b)
			return NULL;
		memcpy(&b->desc, d, min_t(size_t, d[0], sizeof(b->desc)));
		f = &b->fmt;
		f->type = UVCG_FRAMEBASED;
	}
	INIT_LIST_HEAD(&f->frames);
	ptr->fmt = f;
	list_add_tail(&ptr->entry, &h->formats);
	h->num_fmt++;
	return f;
}

/* a frame of format f and its buffer size (a frame-based descriptor has none) */
static int add_frame(struct uvcg_format *f, const u8 *d, u32 buffer)
{
	struct uvcg_frame_ptr *ptr = piece(sizeof(*ptr));
	struct uvcg_frame *fr = piece(sizeof(*fr));
	bool mjpeg = f->type == UVCG_MJPEG;
	/* the fields after the bit rates: MJPEG has the buffer size before the default interval */
	const u8 *after = d + (mjpeg ? 21 : 17);
	unsigned int i, n = after[4];
	u32 *intervals = piece(n * sizeof(u32));

	if (!ptr || !fr || !intervals)
		return -ENOMEM;
	fr->fmt_type = f->type;
	fr->frame.b_length = d[0];
	fr->frame.b_descriptor_type = d[1];
	fr->frame.b_descriptor_subtype = d[2];
	fr->frame.b_frame_index = d[3];
	fr->frame.bm_capabilities = d[4];
	fr->frame.w_width = get_unaligned_le16(d + 5);
	fr->frame.w_height = get_unaligned_le16(d + 7);
	fr->frame.dw_min_bit_rate = get_unaligned_le32(d + 9);
	fr->frame.dw_max_bit_rate = get_unaligned_le32(d + 13);
	fr->frame.dw_default_frame_interval = get_unaligned_le32(after);
	fr->frame.b_frame_interval_type = n;
	fr->frame.dw_max_video_frame_buffer_size = buffer;
	if (!mjpeg)
		fr->frame.dw_bytes_perline = get_unaligned_le32(after + 5);
	for (i = 0; i < n; i++)
		intervals[i] = get_unaligned_le32(d + 26 + 4 * i);
	fr->dw_frame_interval = intervals;
	ptr->frm = fr;
	list_add_tail(&ptr->entry, &f->frames);
	f->num_frames++;
	return 0;
}

/* buffers: each frame's buffer size, in the descriptors' order */
int webcam_uvc_formats(struct f_uvc_opts *opts, struct uvc_descriptor_header **streaming, const u32 *buffers)
{
	struct uvcg_streaming_header *h = piece(sizeof(*h));
	struct uvcg_format *f = NULL;
	const u8 *d;

	if (!h)
		return -ENOMEM;
	INIT_LIST_HEAD(&h->formats);
	for (; *streaming; streaming++) {
		d = (const u8 *)*streaming;
		switch (d[2]) {
		case UVC_VS_FORMAT_MJPEG:
		case UVC_VS_FORMAT_FRAME_BASED:
			f = add_format(h, d);
			if (!f)
				goto fail;
			break;
		case UVC_VS_FRAME_MJPEG:
		case UVC_VS_FRAME_FRAME_BASED:
			if (!f || add_frame(f, d, *buffers++))
				goto fail;
			break;
		}
	}
	opts->header = h;
	return 0;
fail:
	webcam_uvc_formats_free();
	return -ENOMEM;
}
