// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Decoder statistics: what ctx_info shows of each channel's pictures, their rates and their times. */
#include <linux/ktime.h>
#include <linux/seq_file.h>
#include <linux/math64.h>
#include <microcam_linux.h>
#include MC_UNALIGNED
#include "vdec_priv.h"

static u64 vd_ns(void)
{
	return ktime_get_raw_ns();
}

/*
 * One picture at a time is with the firmware, whichever channel it is: the moments of that picture and the gap from
 * the last report read to the next fire are the device's. The gap's averages are taken when a report is read.
 */
static struct {
	u64 fired, irq, done;	/* the picture's fire, its interrupt, the last report read */
	u64 irq_wait;		/* from the fire to the interrupt */
	struct { u64 start, sum; u32 count, avg; } gap[2];	/* 1 s, 3 s */
} dev;

static const u32 window_s[VD_WINDOWS] = { 1, 3, 5, 10 };

void vd_stat_fire_begin(struct vd_inst *v)
{
	u64 now = vd_ns();
	int i;

	v->st.fire_calls++;
	dev.fired = now;
	for (i = 0; i < 2; i++)
		dev.gap[i].sum += now - dev.done;
}

void vd_stat_fired(struct vd_inst *v)
{
	u64 spent = vd_ns() - dev.fired;
	int i;

	v->st.fire_out++;
	for (i = 0; i < 2; i++)
		v->st.win[i].host[VD_T_FIRE] += spent;
}

void vd_stat_irq(struct vd_inst *v, u32 reason)
{
	v->st.irqs++;
	switch (reason) {
	case W5_IRQ_PIC:
		v->st.done_irqs++;
		dev.irq = vd_ns();
		dev.irq_wait = dev.irq - dev.fired;
		break;
	case W5_IRQ_INIT_SEQ:
		v->st.seq_irqs++;
		break;
	case W5_IRQ_QUEUE_DONE:
		v->st.error_irqs++;
		break;
	}
}

/* a time in ns over count pictures, in 10 µs */
static u32 per_picture(u64 ns, u64 count)
{
	return div64_u64(ns, count * 10000);
}

static bool window_over(u64 start, u64 now, u32 seconds)
{
	return now - start > (u64)seconds * NSEC_PER_SEC;
}

static void gap_windows(void)
{
	u64 now = vd_ns();
	int i;

	for (i = 0; i < 2; i++) {
		if (!window_over(dev.gap[i].start, now, window_s[i]) || !dev.gap[i].count)
			continue;
		dev.gap[i].start = now;
		dev.gap[i].avg = per_picture(dev.gap[i].sum, dev.gap[i].count);
		dev.gap[i].sum = 0;
		dev.gap[i].count = 0;
	}
}

static void close_window(struct vd_window *w, int i, u64 now)
{
	int k;

	w->fps = div64_u64(w->frames * 100 * NSEC_PER_SEC, now - w->start);
	w->start = now;
	if (i < 2) {
		for (k = 0; k < VD_T_GAP; k++)
			w->avg_host[k] = per_picture(w->host[k], w->frames);
		w->avg_host[VD_T_GAP] = dev.gap[i].avg;
		for (k = 0; k < 2; k++)
			if (w->kind[k])
				w->avg_kind[k] = per_picture(w->kind_ns[k], w->kind[k]);
		for (k = 0; k < VD_FW_COUNT; k++)
			w->avg_fw[k] = div64_u64(w->fw[k], w->frames);
	}
	memset(w->host, 0, sizeof(w->host));
	memset(w->fw, 0, sizeof(w->fw));
	memset(w->kind, 0, sizeof(w->kind));
	memset(w->kind_ns, 0, sizeof(w->kind_ns));
	w->frames = 0;
}

/* VPU clock cycles in one firmware tick */
#define VD_TICK_CYCLES	0x8000

/* a report read: its firmware times, then the host's, then every window that is over */
void vd_stat_report(struct vd_inst *v, const struct dec_result *r, u64 entered)
{
	static const u8 peak[VD_PEAKS] = { VD_FW_PARSE, VD_FW_DECODE, VD_FW_TOTAL };
	const u32 ticks[VD_FW_COUNT] = {
		[VD_FW_SEEK] = r->tick[2] - r->tick[1], [VD_FW_PARSE] = r->tick[4] - r->tick[3],
		[VD_FW_DECODE] = r->tick[6] - r->tick[5], [VD_FW_TOTAL] = r->tick[6] - r->tick[0],
		[VD_FW_GAP] = r->tick[5] - r->tick[3], [VD_FW_SEEK_X] = r->fw_packed[0] & 0x3fff,
		[VD_FW_PARSE_X] = r->fw_packed[0] >> 14, [VD_FW_DECODE_X] = r->fw_packed[1] & 0xfffff,
	};
	const u32 hz = codec_vpu_hz();
	const bool p = r->pic_type != 0;
	u32 fw[VD_FW_COUNT];
	u64 now;
	int i, k;

	v->st.done_out++;
	for (k = 0; k < VD_FW_COUNT; k++)	/* ticks * cycles * 1e6 needs 64 bits */
		fw[k] = hz ? div_u64((u64)ticks[k] * VD_TICK_CYCLES * USEC_PER_SEC, hz) : 0;
	memcpy(v->st.last_fw[p], fw, sizeof(fw));
	for (i = 0; i < VD_PEAKS; i++)
		if (fw[peak[i]] >= v->st.max_fw[i][peak[i]])
			memcpy(v->st.max_fw[i], fw, sizeof(fw));
	now = vd_ns();
	for (i = 0; i < VD_WINDOWS; i++)
		v->st.win[i].frames++;
	for (i = 0; i < 2; i++) {
		struct vd_window *w = &v->st.win[i];

		w->host[VD_T_TOTAL] += now - dev.fired;
		w->host[VD_T_IRQ] += dev.irq_wait;
		w->host[VD_T_WAIT] += now - dev.irq;
		w->host[VD_T_DONE] += now - entered;
		for (k = 0; k < VD_FW_COUNT; k++)
			w->fw[k] += fw[k];
		w->kind[p]++;
		w->kind_ns[p] += dev.irq_wait;
		dev.gap[i].count++;
	}
	dev.irq_wait = 0;
	gap_windows();
	for (i = 0; i < VD_WINDOWS; i++) {
		struct vd_window *w = &v->st.win[i];

		now = vd_ns();
		if (window_over(w->start, now, window_s[i]) && (i >= 2 || w->frames))
			close_window(w, i, now);
	}
	dev.done = vd_ns();
}

u64 vd_stat_now(void)
{
	return vd_ns();
}

#define CENTI(x)	(x) / 100, (x) % 100
#define MILLI(x)	(x) / 1000, (x) % 1000

static void show_host(struct seq_file *s, const struct vd_window *w, u32 seconds)
{
	const u32 *t = w->avg_host;

	seq_printf(s, "                  %3d.%02d  %2d.%02d  %3d.%02d     %2d.%02d   %2d.%02d        %2d.%02d   %3d.%02d    "
		   "%3d.%02d(%u Sec)\n", CENTI(t[VD_T_TOTAL]), CENTI(t[VD_T_FIRE]), CENTI(t[VD_T_IRQ]),
		   CENTI(t[VD_T_WAIT]), CENTI(t[VD_T_DONE]), CENTI(t[VD_T_GAP]), CENTI(w->avg_kind[0]),
		   CENTI(w->avg_kind[1]), seconds);
}

static void show_fw(struct seq_file *s, const char *name, const u32 *t, bool peak)
{
	if (peak)
		seq_printf(s, "    %-15s:%4u.%03u       %8u.%03u       %8u.%03u   %8u.%03u %10u.%03u\n", name,
			   MILLI(t[VD_FW_SEEK]), MILLI(t[VD_FW_PARSE]), MILLI(t[VD_FW_DECODE]), MILLI(t[VD_FW_TOTAL]),
			   MILLI(t[VD_FW_GAP]));
	else
		seq_printf(s, "    %-15s:%4u.%03u|%u.%03u %7u.%03u|%u.%03u %8u.%03u|%u.%03u %4u.%03u %10u.%03u\n", name,
			   MILLI(t[VD_FW_SEEK]), MILLI(t[VD_FW_SEEK_X]), MILLI(t[VD_FW_PARSE]),
			   MILLI(t[VD_FW_PARSE_X]), MILLI(t[VD_FW_DECODE]), MILLI(t[VD_FW_DECODE_X]),
			   MILLI(t[VD_FW_TOTAL]), MILLI(t[VD_FW_GAP]));
}

/* the firmware's view of the channel, in the host parameter area at the end of its work buffer */
static void show_fw_report(struct seq_file *s, const struct vd_inst *v)
{
	const u8 *a = (const u8 *)v->work.va + v->work.size - 0x1000;

	seq_printf(s, "    fw info:    :  id[%d]  runStage[%d]  doneStage[%d]  state[%d]  status[%d]\n"
		   "    cmd[0x%x]  reason[0x%x]  Report(Retry:%d Err:%d) StageFix[%d] Timeout[%d]\n",
		   get_unaligned_le16(a), vd_u32(a, 8), vd_u32(a, 12), vd_u32(a, 28), vd_u32(a, 16), vd_u32(a, 20),
		   vd_u32(a, 32), get_unaligned_le16(a + 44), get_unaligned_le16(a + 46), get_unaligned_le16(a + 48),
		   get_unaligned_le16(a + 50));
}

void vd_stat_show(struct seq_file *s, const struct vd_inst *v)
{
	const struct vd_stats *t = &v->st;
	static const char * const fw_rows[] = { "LAST_1_SEC_AVG", "LAST_3_SEC_AVG", "LAST_I_FRAME", "LAST_P_FRAME" };
	static const char * const peak_rows[VD_PEAKS] = { "MAX_PARSING", "MAX_DECODING", "MAX_TOTAL" };
	int i;

	seq_printf(s, "    DecCnt      :  Fire[%d]  Done[%d]  ISR[%d]  DoneISR[%d] SeqInitISR[%d] HwErrISR[%d]\n"
		   "                   Fire[%d/%d/%d]  Done[%d/%d/%d]  SeqInit[%d/%d]  SeqInitDone[%d/%d]\n",
		   t->fires, t->reports, t->irqs, t->done_irqs, t->seq_irqs, t->error_irqs, t->fire_calls,
		   t->fire_mid, t->fire_out, t->done_calls, t->done_calls, t->done_out, t->seq_calls, t->seq_issued,
		   t->complete_calls, t->complete_done);
	seq_printf(s, "    Real FPS    :  %2d.%02d  %2d.%02d  %2d.%02d  %2d.%02d  (1/3/5/10 Sec)\n",
		   CENTI(t->win[0].fps), CENTI(t->win[1].fps), CENTI(t->win[2].fps), CENTI(t->win[3].fps));
	seq_puts(s, "    Dec Time(ms):  Total   Fire     Isr Isr->Done    Done  Done->Start  I-frame   P-frame\n");
	show_host(s, &t->win[0], 1);
	show_host(s, &t->win[1], 3);
	seq_puts(s, "    FW Dec Time(ms):      Seek            Parsing            Decoding      Total    ParseStartToDecStart\n");
	for (i = 0; i < 4; i++)
		show_fw(s, fw_rows[i], i < 2 ? t->win[i].avg_fw : t->last_fw[i - 2], false);
	for (i = 0; i < VD_PEAKS; i++)
		show_fw(s, peak_rows[i], t->max_fw[i], true);
	if (v->state >= VD_STREAMING && v->work.va)
		show_fw_report(s, v);
}
