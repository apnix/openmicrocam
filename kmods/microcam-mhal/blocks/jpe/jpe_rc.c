// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * CBR rate controller for the Mercury6 JPE block: each frame's quality from the size of the last frame that came out.
 *
 * At a fixed scene a JPEG's size follows the scale its tables are scaled by: bits ∝ scale^(-1/2). The last frame
 * out tells the scene, so the scale that gives a frame its share of the bitrate is that frame's scale times
 * (its bits / the share)^2. The frame takes the highest quality whose scale is at least that one: it is not
 * larger than its share. With no frame out yet, the stream opens at the lowest quality (or the initial one set
 * through jpe_rc), for the same reason.
 *
 * Every frame is held to its share, with no buffer that lets frames run over it after smaller ones: the channel
 * this serves (USB isochronous) carries the share and holds only a frame or two more.
 */
#include <linux/kernel.h>
#include <linux/math64.h>

#include "jpe_priv.h"

/* Scales in 1/256 percent. */
#define SCALE_SHIFT	8

/* The percent the tables of quality `qf` are scaled by: jpe_scale_qtables's rule. */
static u32 scale_of(u32 qf)
{
	return (qf < 50U ? 5000U / qf : 200U - 2U * qf) << SCALE_SHIFT;
}

void jpe_rc_init(struct jpe_rc_model *m)
{
	memset(m, 0, sizeof(*m));
}

void jpe_rc_configure(struct jpe_rc_model *m, const struct jpe_chan *ch)
{
	struct jpe_rc_setup s;
	u64 share;

	memset(&s, 0, sizeof(s));
	s.bitrate = ch->bitrate;
	s.width = ch->crop_w ? ch->crop_w : ch->width;
	s.height = ch->crop_h ? ch->crop_h : ch->height;
	s.fps_num = ch->fps_num;
	s.fps_den = ch->fps_den;
	s.init_qf = ch->init_qf;
	s.min_qf = clamp_t(u8, ch->min_qf, 1U, 99U);
	s.max_qf = clamp_t(u8, ch->max_qf, 1U, 99U);
	if (s.min_qf > s.max_qf)
		s.min_qf = s.max_qf;
	/* The same settings again keep the model where its frames took it. */
	if (m->ready && memcmp(&s, &m->cfg, sizeof(s)) == 0)
		return;
	jpe_rc_init(m);
	m->cfg = s;

	share = ch->bitrate;
	if (ch->fps_num != 0U)
		share = div64_u64(share * (ch->fps_den ? ch->fps_den : 1U), ch->fps_num);
	m->share_bits = (u32)max_t(u64, share, 1ULL);
	m->ready = true;
}

u32 jpe_rc_pick_qf(struct jpe_rc_model *m)
{
	u32 qf;

	if (m->scale == 0U) {
		if (m->cfg.init_qf != 0U)
			return clamp_t(u32, m->cfg.init_qf, m->cfg.min_qf, m->cfg.max_qf);
		return m->cfg.min_qf;
	}
	for (qf = m->cfg.max_qf; qf > m->cfg.min_qf; qf--)
		if (scale_of(qf) >= m->scale)
			break;
	return qf;
}

void jpe_rc_finish_frame(struct jpe_rc_model *m, u32 real_bits, u32 used_qf)
{
	u64 s;

	if (!m->ready || real_bits == 0U || used_qf == 0U)
		return;
	/* used scale × (bits / share)^2, in two steps; past the lowest quality's scale it can only pick that one */
	s = div64_u64((u64)scale_of(used_qf) * real_bits, m->share_bits);
	if (s > scale_of(1U))
		s = scale_of(1U);
	else
		s = div64_u64(s * real_bits, m->share_bits);
	m->scale = (u32)clamp_t(u64, s, 1ULL, scale_of(1U));
}
