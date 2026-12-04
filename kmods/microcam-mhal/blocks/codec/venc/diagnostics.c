// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Encoder channel diagnostics and tuning. */
#include <linux/ktime.h>
#include <linux/seq_file.h>
#include <linux/math64.h>
#include <linux/string.h>
#include "venc_priv.h"

static u16 hevc_scaling, avc_scaling;

void venc_minqp_scaling(u16 *hevc, u16 *avc)
{
	*hevc = READ_ONCE(hevc_scaling);
	*avc = READ_ONCE(avc_scaling);
}

ssize_t venc_param_ctrl_show(char *buf)
{
	int i, n;
	u16 hevc, avc;

	venc_minqp_scaling(&hevc, &avc);
	n = scnprintf(buf, PAGE_SIZE, "\n/****dev param****/\n"
		      "minqpscaling_[formhe]_[formfe]\nminqpscaling_%u_%u\n"
		      "\n/****per chn param****/\nhvsqp_[chnId]_[enable/disable]_[level]\n",
		      hevc, avc);
	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		struct ve_inst *v = ve_at(i);

		if (v)
			n += scnprintf(buf + n, PAGE_SIZE - n, "hvsqp_%d_%u_%u\n",
				       i, v->cfg.hvs_qp, v->cfg.hvs_scale);
	}
	n += scnprintf(buf + n, PAGE_SIZE - n, "\nmblv_[chnId]_[enable/disable]\n");
	for (i = 0; i < W5_INSTANCES; i++) {
		struct ve_inst *v = ve_at(i);

		if (v)
			n += scnprintf(buf + n, PAGE_SIZE - n, "mblv_%d_%u\n", i,
				       v->cfg.codec == CODEC_HEVC ? v->cfg.cu_rc : v->cfg.mb_rc);
	}
	codec_unlock();
	return n + scnprintf(buf + n, PAGE_SIZE - n, "\n");
}

ssize_t venc_param_ctrl_store(const char *buf, size_t n)
{
	struct ve_inst *v;
	unsigned int ch, en, level;
	bool hvs;

	if (sscanf(buf, "minqpscaling_%u_%u", &en, &level) == 2) {
		WRITE_ONCE(hevc_scaling, en);
		WRITE_ONCE(avc_scaling, level);
		return n;
	}
	hvs = sscanf(buf, "hvsqp_%u_%u_%u", &ch, &en, &level) == 3;
	if (!hvs && sscanf(buf, "mblv_%u_%u", &ch, &en) != 2)
		return n;
	if (ch >= W5_INSTANCES)
		return n;
	codec_lock();
	v = ve_at(ch);
	if (v && hvs) {
		v->cfg.hvs_qp = en;
		v->cfg.hvs_scale = level;
		v->cfg.change |= ENC_CH_VBV;
	} else if (v && v->cfg.cu_rc != en) {
		/* the level rate control of the codec: H.265's CUs, H.264's macroblocks; H.264's is weighed against
		 * the H.265 setting, as stock does. A running stream takes it at its next picture */
		if (v->cfg.codec == CODEC_HEVC)
			v->cfg.cu_rc = en;
		else
			v->cfg.mb_rc = en;
		if (v->state > VE_WAIT)
			v->cfg.change |= ENC_CH_VBV;
	}
	codec_unlock();
	return n;
}

static void show_host_period(struct seq_file *s, const u32 *t, unsigned int seconds)
{
	static const u8 width[] = { 6, 4, 5, 7, 5, 10, 6, 7 };
	int i;

	seq_puts(s, "               ");
	for (i = 0; i < VE_DT_COUNT; i++)
		seq_printf(s, "%*u.%02u", width[i], t[i] / 1000, (t[i] / 10) % 100);
	seq_printf(s, "(%u Sec)\n", seconds);
}

#define MS(x)	(x) / 1000, (x) % 1000

/* VPU clock cycles in one firmware tick (a product whose information names 0x100 instead is not built) */
#define FW_CYCLES	0x8000

static void show_fw_period(struct seq_file *s, const char *name, const u32 *t, bool peak)
{
	if (peak)
		seq_printf(s, "    %-15s:%4u.%03u  %8u.%03u  %8u.%03u  %8u.%03u %18u.%03u\n", name, MS(t[VE_FW_SEEK]),
			   MS(t[VE_FW_ENCODE]), MS(t[VE_FW_PACKAGE]), MS(t[VE_FW_TOTAL]), MS(t[VE_FW_GAP]));
	else
		seq_printf(s, "    %-15s:%4u.%03u %3u.%03u|%u.%03u %3u.%03u|%u.%03u %4u.%03u|%u.%03u %18u.%03u\n", name,
			   MS(t[VE_FW_SEEK]), MS(t[VE_FW_SEEK_X]), MS(t[VE_FW_ENCODE]), MS(t[VE_FW_ENCODE_X]),
			   MS(t[VE_FW_PACKAGE]), MS(t[VE_FW_PACKAGE_X]), MS(t[VE_FW_TOTAL]), MS(t[VE_FW_GAP]));
}

static void show_rates(struct seq_file *s, const struct ve_inst *v, bool drops)
{
	int i;

	seq_puts(s, drops ? "    drop FPS    : " : "    Real FPS    : ");
	for (i = 0; i < ARRAY_SIZE(v->periods); i++) {
		u32 fps = drops ? v->periods[i].drop_fps : v->periods[i].fps;

		seq_printf(s, "%3u.%02u ", fps / 100, fps % 100);
	}
	seq_printf(s, "%s(1/3/5/10 Sec)\n", drops ? "" : " ");
}

static void show_times(struct seq_file *s, const struct ve_inst *v)
{
	seq_printf(s, "    Real kbps   :  %u  %u  %u  %u kbps (1/3/5/10 Sec)\n",
		   v->periods[0].rate, v->periods[1].rate, v->periods[2].rate, v->periods[3].rate);
	show_rates(s, v, false);
	show_rates(s, v, true);
	seq_puts(s, "    Enc Time(ms):  Total   Fire     Isr Isr->Done    Done  Done->Start  I-frame   P-frame\n");
	show_host_period(s, v->periods[0].avg_host, 1);
	show_host_period(s, v->periods[1].avg_host, 3);
	seq_puts(s, "    FW Enc Time(ms):    Seek      Encoding      Packaging       Total      EncStartToPackStart\n");
	show_fw_period(s, "LAST_1_SEC_AVG ", v->periods[0].avg_fw, false);
	show_fw_period(s, "LAST_3_SEC_AVG ", v->periods[1].avg_fw, false);
	show_fw_period(s, "LAST_I_FRAME   ", v->last_fw[0], false);
	show_fw_period(s, "LAST_P_FRAME   ", v->last_fw[1], false);
	show_fw_period(s, "MAX_ENCODING   ", v->max_fw[0], true);
	show_fw_period(s, "MAX_PACKAGING  ", v->max_fw[1], true);
	show_fw_period(s, "MAX_TOTAL      ", v->max_fw[2], true);
}

static void show_firmware_report(struct seq_file *s, const struct ve_inst *v)
{
	const u8 *p;

	if (v->state != VE_STREAMING || !v->work.va)
		return;
	p = v->work.va + VE_FW_PARAM;
	seq_printf(s, "    fw info:    :  id[%u]  num_processed_mb[%u]  runStage[%u]  doneStage[%u]  state[%u]  status[%u]  \n",
		   get_unaligned_le16(p), ve_get(p, 4), ve_get(p, 8), ve_get(p, 12),
		   ve_get(p, 28), ve_get(p, 16));
	seq_printf(s, "    cmd[0x%x]  num[%u]  reason[0x%x]  sfs(drop:%u off:%u)  Report(Retry:%u Err:%u) StageFix[%u] Timeout[%u])\n",
		   ve_get(p, 20), ve_get(p, 24), ve_get(p, 32), ve_get(p, 36), ve_get(p, 40),
		   get_unaligned_le16(p + 44), get_unaligned_le16(p + 46),
		   get_unaligned_le16(p + 48), get_unaligned_le16(p + 50));
}

int venc_proc_ctx_show(void *seq_file, int dev_id, long ctx)
{
	struct seq_file *s = seq_file;
	int i, shown = 0;

	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		const struct ve_inst *v = ve_at(i);
		const struct enc_cfg *c;
		u32 fps;

		if (!v || (ctx >= 0 && ctx != i))
			continue;
		shown++;
		c = &v->cfg;
		fps = (c->fps_info & 0xffff) * 100 / ((c->fps_info >> 16) + 1);
		seq_printf(s, "Venc Dev%d-Ctx%d Info\n", dev_id, i);
		seq_puts(s, "    Resolution   FPS    Gop Type State:Dev/Ctx Miu(W/T)    Size(Byte)   Cnt  Last_GOP_Size(byte)\n");
		seq_printf(s, " Inf:%ux%u  %u.%02u %5u    %c %8u/%2d %7u/%2u %10u %8u   %u\n",
			   c->width, c->height, fps / 100, fps % 100, c->intra_period,
			   v->last_type ? 'P' : 'I', v->state, i,
			   v->work.heap == CODEC_HEAP_PROTECT, v->work.heap == CODEC_HEAP_PROTECT,
			   v->last_size, v->reports, v->last_gop_bytes);
		seq_printf(s, "    QP          :  %d  i_qp[%d:%d]  p_qp[%d:%d]\n",
			   v->last_qp, c->qp_min_i, c->qp_max_i, c->qp_min_p, c->qp_max_p);
		seq_printf(s, "    EncCnt      :  Fire[%u]  Done[%u]  ISR[%u]  DoneISR[%u] HwErrISR[%u]  FireIn[%u]\n",
			   v->fire_tries, v->reports, v->interrupts, v->done_irqs, v->error_irqs, v->fire_calls);
		seq_printf(s, "                   Firemid[%u] Fireout[%u] DoneIn[%u] Donemid[%u] Doneout[%u] Cancel[%u]\n",
			   v->fire_mid, v->fires, v->done_calls, v->reports, v->reports, v->cancel);
		show_times(s, v);
		seq_printf(s, "    customermap    :  roi 0x%x, bgFps %u/%u, qpMap %u, modeMap %u, preSumQp %u, mapAddr used frames %u\n",
			   c->roi_used, c->bg_src_fps, c->bg_dst_fps, c->map_on, 0, v->map_sum, v->map_frames);
		show_firmware_report(s, v);
	}
	codec_unlock();
	return shown;
}

int venc_proc_dev_show(void *seq_file, int dev_id)
{
	struct seq_file *s = seq_file;
	int i;

	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		static const char * const modes[] = { "CBR ", "VBR ", "AVBR", "UBR " };
		const struct codec_limits *lim = codec_limits();
		const struct ve_inst *v = ve_at(i);
		const struct enc_cfg *c;
		u32 fps, kbps;

		if (!v)
			continue;
		c = &v->cfg;
		fps = (c->fps_info & 0xffff) * 100 / ((c->fps_info >> 16) + 1);
		kbps = c->bitrate / 1000;
		seq_printf(s, "  %s    %2d %4d %5u %5u %5u %5u  %u|%u %10u  %s %2u.%02u %5u",
			   c->codec == CODEC_AVC ? "H264" : "H265", dev_id, i, c->width, c->height,
			   lim->max_w[CODEC_ENC], lim->max_h[CODEC_ENC], c->ring_input, c->ring_mode, v->reports,
			   c->rc_on && c->rc_submode < ARRAY_SIZE(modes) ? modes[c->rc_submode] : "FIXQP",
			   fps / 100, fps % 100, c->intra_period);
		seq_printf(s, "  BitR: %2u.%03uM I_QP:%d/%d  P_QP:%d/%d qpdelta:%d gradient_level:%u\n",
			   kbps / 1000, kbps % 1000, c->qp_max_i, c->qp_min_i,
			   c->qp_max_p, c->qp_min_p, c->ip_qp_delta, c->gradient_level);
	}
	codec_unlock();
	return 0;
}

static void dump_buf(const char *dir, const char *kind, int chn, const struct codec_buf *b)
{
	char path[0x40];

	snprintf(path, sizeof(path), "%s/fw_%s_%d.data", dir, kind, chn);
	VcodecDumpBuffer(path, b->size, b->vpu, (u32)(uintptr_t)b->va, b->size);
}

void venc_fw_dump(const char *dir)
{
	int i;

	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		const struct ve_inst *v = ve_at(i);
		struct codec_buf work;

		if (!v)
			continue;
		if (v->state < VE_OPEN) {
			pr_info("codec: fw_dbg: encoder channel %d has no firmware instance\n", i);
			continue;
		}
		/* the firmware's share of the work buffer: the task area after it has a descriptor only when apart */
		work = v->work;
		work.size = VE_FW_WORK;
		dump_buf(dir, "ven_work", i, &work);
		dump_buf(dir, "ven_task", i, &v->task);
	}
	codec_unlock();
}

u32 ve_now(void)
{
	return div_u64(ktime_get_raw_ns(), NSEC_PER_USEC);
}

static const u32 period_sec[] = { 1, 3, 5, 10 };

static void accumulate(struct ve_period *p, const struct ve_sample *s,
		       u32 started, u32 now, u32 seconds)
{
	u32 elapsed;
	int i;

	if (!p->start)
		p->start = started;
	p->frames++;
	p->drops += s->drop;
	p->bytes += s->bytes;
	for (i = 0; i < VE_DT_COUNT; i++)
		p->host[i] += s->host[i];
	for (i = 0; i < VE_FW_COUNT; i++)
		p->fw[i] += s->fw[i];
	elapsed = now - p->start;
	if (elapsed < seconds * 1000000)
		return;
	p->rate = div_u64(p->bytes * 8000, elapsed);
	p->fps = div_u64((u64)p->frames * 100000000, elapsed);
	p->drop_fps = div_u64((u64)p->drops * 100000000, elapsed);
	for (i = 0; i < VE_DT_COUNT; i++) {
		p->avg_host[i] = div_u64(p->host[i], p->frames);
		p->host[i] = 0;
	}
	for (i = 0; i < VE_FW_COUNT; i++) {
		p->avg_fw[i] = div_u64(p->fw[i], p->frames);
		p->fw[i] = 0;
	}
	p->frames = p->drops = 0;
	p->bytes = 0;
	p->start = now;
}

void ve_record(struct ve_inst *v, u32 start, const struct enc_result *r, bool drop)
{
	const bool intra = r->pic_type == 0 || r->pic_type == 5;
	const u32 now = ve_now();
	const u32 irq = READ_ONCE(v->irq_time);
	struct ve_sample s = { .bytes = drop ? 0 : r->bytes, .drop = drop };
	static const int peak[] = { VE_FW_ENCODE, VE_FW_PACKAGE, VE_FW_TOTAL };
	int i;

	s.host[VE_DT_TOTAL] = now - v->fire_start;
	s.host[VE_DT_FIRE] = v->fire_end - v->fire_start;
	if ((s32)(irq - v->fire_end) >= 0 && (s32)(start - irq) >= 0) {
		s.host[VE_DT_IRQ] = irq - v->fire_end;
		s.host[VE_DT_WAIT] = start - irq;
		s.host[intra ? VE_DT_I : VE_DT_P] = s.host[VE_DT_IRQ];
	}
	s.host[VE_DT_DONE] = now - start;
	s.host[VE_DT_NEXT] = v->start_gap;
	v->last_done = now;
	if (!drop) {
		/* tick counts and the packed values; ticks of FW_CYCLES clock cycles */
		const u32 ticks[VE_FW_COUNT] = {
			r->tick[2] - r->tick[1], r->r160 & 0xfffff,
			r->tick[4] - r->tick[3], (r->r140 >> 12 & 0xff000) | r->r160 >> 20,
			r->tick[6] - r->tick[5], r->r140 & 0xffffff,
			r->tick[6] - r->tick[0], r->tick[5] - r->tick[3],
		};
		const u32 hz = codec_vpu_hz();

		for (i = 0; i < VE_FW_COUNT; i++)
			/* ticks * cycles * 1e6 needs 64 bits */
			s.fw[i] = hz ? div_u64((u64)ticks[i] * FW_CYCLES * 1000000, hz) : 0;
		memcpy(v->last_fw[!intra], s.fw, sizeof(s.fw));
		for (i = 0; i < ARRAY_SIZE(peak); i++)
			if (s.fw[peak[i]] >= v->max_fw[i][peak[i]])
				memcpy(v->max_fw[i], s.fw, sizeof(s.fw));
	}
	for (i = 0; i < ARRAY_SIZE(period_sec); i++)
		accumulate(&v->periods[i], &s, v->fire_start, now, period_sec[i]);
}
