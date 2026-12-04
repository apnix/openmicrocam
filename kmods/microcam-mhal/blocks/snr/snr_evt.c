// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * SNR's events: the frame event that lets the driver send its queued exposure, carried from the interrupt to a
 * thread; the watch that restarts a sensor whose frames stopped; masking a pad's input for a number of frames.
 * Specification: docs/firmware/components/mhal-csi-snr.md §3.6–§3.8, §3.10.
 */
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/wait.h>
#include <microcam_linux.h>


#include "snr.h"

/* ---- deferred work: a ring of 16 calls run in order by one thread; a full ring drops the call ---- */

#define WQ_SLOTS	16
#define WQ_PRIO		95

struct snr_job {
	void (*fn)(u32 arg);
	u32 arg;
};

static struct {
	spinlock_t lock;
	wait_queue_head_t wake;
	struct snr_job ring[WQ_SLOTS];
	u32 head, count;
	struct task_struct *task;
} wq = {
	.lock = __SPIN_LOCK_UNLOCKED(wq.lock),
	.wake = __WAIT_QUEUE_HEAD_INITIALIZER(wq.wake),
};

static void wq_add(void (*fn)(u32 arg), u32 arg)
{
	unsigned long flags;
	bool queued = false;

	spin_lock_irqsave(&wq.lock, flags);
	if (wq.count < WQ_SLOTS) {
		wq.ring[(wq.head + wq.count) % WQ_SLOTS] = (struct snr_job){ fn, arg };
		wq.count++;
		queued = true;
	}
	spin_unlock_irqrestore(&wq.lock, flags);
	if (queued)
		wake_up(&wq.wake);
}

static bool wq_take(struct snr_job *job)
{
	unsigned long flags;
	bool got = false;

	spin_lock_irqsave(&wq.lock, flags);
	if (wq.count) {
		*job = wq.ring[wq.head];
		wq.head = (wq.head + 1) % WQ_SLOTS;
		wq.count--;
		got = true;
	}
	spin_unlock_irqrestore(&wq.lock, flags);
	return got;
}

/* A wait that fails ends the thread: the calls queued after it are not run. */
static int wq_thread(void *unused)
{
	struct snr_job job;
	int rc;

	while (!kthread_should_stop()) {
		rc = wait_event_interruptible(wq.wake, wq.count || kthread_should_stop());
		if (rc) {
			snr_err("event thread: wait failed (%d), it ends\n", rc);
			return rc;
		}
		while (wq_take(&job))
			job.fn(job.arg);
	}
	return 0;
}

int snr_wq_start(void)
{
	struct sched_attr prio = { .size = sizeof(prio), .sched_policy = SCHED_RR, .sched_priority = WQ_PRIO };
	struct task_struct *t;

	t = kthread_run(wq_thread, NULL, "snr-events");
	if (IS_ERR(t))
		return PTR_ERR(t);
	get_task_struct(t);	/* the thread may end before its stop */
	sched_setattr_nocheck(t, &prio);
	wq.task = t;
	return 0;
}

void snr_wq_stop(void)
{
	if (!wq.task)
		return;
	kthread_stop(wq.task);
	put_task_struct(wq.task);
	wq.task = NULL;
}

/* ---- the frame event ---- */

static void frame_notify(u32 chn)
{
	DrvSensorAeNotify(chn, 0);
}

/* In interrupt context: the driver is told from the thread. */
void snr_frame_event(void *chn)
{
	wq_add(frame_notify, (u32)(unsigned long)chn);
}

/*
 * ---- the watch: every 1.5 s the frame and line counts of each watched pad; a pad where either stood still is
 * started again, and its counts are kept only while both move ----
 */

#define WATCH_MS	1500

enum { CNT_INTERVAL, CNT_FRAME_START, CNT_UNUSED, CNT_LINE0, CNT_LINE1, CNT_N };

static struct {
	u32 pads;			/* pads watched */
	u32 frames[SNR_PADS];
	u32 lines[SNR_PADS];
	bool running;
	struct timer_list timer;
} watch;

static void restart_pad(u32 pad)
{
	snr_err("pad %u: no frames from the sensor, starting it again\n", pad);
	DrvSensorInit(pad);
}

static void watch_tick(struct timer_list *unused)
{
	u32 counts[CNT_N];
	u8 group, chn = 0;
	u32 pad;

	for (pad = 0; pad < SNR_PADS; pad++) {
		if (!(watch.pads & BIT(pad)))
			continue;
		group = 0xff;
		DrvVif_SNRPad2GroupID(pad, &group, NULL);
		if (group == 0xff || DrvVif_GetStreamMask(group * 4))
			continue;		/* not routed, or its stream is off: no frames are owed */
		DrvVif_Dev2ChnID(group * 4, &chn);
		DrvVif_IntGet(chn, counts);
		if (counts[CNT_FRAME_START] == watch.frames[pad] || counts[CNT_LINE0] == watch.lines[pad]) {
			wq_add(restart_pad, pad);
		} else {
			watch.frames[pad] = counts[CNT_FRAME_START];
			watch.lines[pad] = counts[CNT_LINE0];
		}
	}
	mod_timer(&watch.timer, jiffies + msecs_to_jiffies(WATCH_MS));
}

void snr_monitor(u32 pad, bool on)
{
	if (on) {
		watch.pads |= BIT(pad);
		if (!watch.running) {
			timer_setup(&watch.timer, watch_tick, 0);
			mod_timer(&watch.timer, jiffies + msecs_to_jiffies(WATCH_MS));
			watch.running = true;
		}
		return;
	}
	watch.pads &= ~BIT(pad);
	if (!watch.pads && watch.running) {
		timer_delete_sync(&watch.timer);
		watch.running = false;
	}
}

/* ---- skipping frames: a pad's input masked for n frame times ---- */

static struct snr_skip {
	struct timer_list timer;
	bool busy;
	bool synced;		/* a frame-synced pair of channels */
	u8 chn;
} skip[SNR_PADS];

/* VIF's input mask is shared: each user holds its own bit (mhal-vif.md §10.6); SNR is user 1. */
#define MASK_USER_SNR 1

static void mask_input(struct snr_skip *k, u32 on)
{
	u32 c;

	if (k->synced) {
		for (c = k->chn; c <= k->chn + 1u; c++)
			DrvVif_InputMaskFrameSync(c, on, MASK_USER_SNR);
		DrvVif_TriggerMaskChange(k->chn);
	} else {
		DrvVif_InputMask(k->chn, on, MASK_USER_SNR);
	}
}

static void skip_done(struct timer_list *timer)
{
	struct snr_skip *k = timer_container_of(k, timer, timer);

	mask_input(k, 0);
	k->busy = false;
}

void snr_skip_init(void)
{
	memset(skip, 0, sizeof(skip));
}

int snr_skip_frames(u32 pad, u32 fps, u32 frames)
{
	struct snr_skip *k;
	u32 frame_ms;
	u8 group, synced;

	if (!snr_pad_ok(pad))
		return -1;
	k = &skip[pad];
	if (k->busy) {
		snr_err("pad %u: still skipping frames\n", pad);
		return -1;
	}
	if (DrvVif_SNRPad2GroupID(pad, &group, &synced))
		return -1;
	k->busy = true;
	k->synced = synced == 1;
	k->chn = group * 4;
	frame_ms = fps >= 1000 ? 1000 / (fps / 1000) : 1000 / fps;
	mask_input(k, 1);
	timer_setup(&k->timer, skip_done, 0);
	mod_timer(&k->timer, jiffies + msecs_to_jiffies(frame_ms * frames));
	return 0;
}
