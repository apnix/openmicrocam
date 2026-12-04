/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ISP driver thread [R isp-1-hal.md §3.4]. The interrupt puts {fn, data, event
 * argument} into a ring of 256; the thread runs them in order. Adding takes no lock (it
 * runs in the interrupt); taking a job and flushing hold the queue mutex.
 */
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/semaphore.h>
#include <linux/jiffies.h>
#include <microcam_linux.h>
#include "hal.h"

#define WQ_SLOTS	256
#define WQ_WAIT_MS	5000

/* An ISP worker: a kernel thread at the real-time priority the vendor gives its workers (99). */
struct task_struct *isp_worker_run(int (*fn)(void *), void *arg, const char *name)
{
	struct sched_attr rt = { .size = sizeof(rt), .sched_policy = SCHED_RR, .sched_priority = 99 };
	struct task_struct *t = kthread_run(fn, arg, "%s", name);

	if (IS_ERR(t))
		return NULL;
	get_task_struct(t);	/* the worker may end before its stop */
	sched_setattr_nocheck(t, &rt);
	return t;
}

void isp_worker_stop(struct task_struct *t)
{
	if (!t)
		return;
	kthread_stop(t);
	put_task_struct(t);
}

/* A slot whose fn is NULL holds no job. */
struct wq_job {
	isp_event_fn fn;
	void *data;
	u32 event_arg;
};

static struct isp_wq {
	struct isp_mutex lock;
	atomic_t pending;
	u32 head, tail;			/* the next slot to fill, the next to run */
	struct isp_sem wake;
	struct task_struct *thread;
	struct wq_job *jobs;
	u8 stop;
	u32 wakeups, runs, timeouts;
} isp_wq;

/* Called in the interrupt, so without the lock; -1 when the ring is full or absent. */
int isp_drv_queue_irq_work(isp_event_fn fn, void *data, u32 event_arg)
{
	struct isp_wq *q = &isp_wq;
	struct wq_job *job;

	if (!fn || !q->jobs || atomic_read(&q->pending) >= WQ_SLOTS)
		return -1;
	job = &q->jobs[q->head];
	job->data = data;
	job->event_arg = event_arg;
	job->fn = fn;
	q->head = (q->head + 1) % WQ_SLOTS;
	atomic_inc_return(&q->pending);
	up(&q->wake.sem);
	return 0;
}

/* Move the oldest job into *job; false when none is ready. */
static bool wq_next(struct isp_wq *q, struct wq_job *job)
{
	struct wq_job *slot;
	bool ready = false;

	mutex_lock(&q->lock.lock);
	if (atomic_read(&q->pending) > 0) {
		slot = &q->jobs[q->tail];
		ready = slot->fn != NULL;
		if (ready) {
			*job = *slot;
			slot->fn = NULL;
			q->tail = (q->tail + 1) % WQ_SLOTS;
			atomic_dec_return(&q->pending);
		}
	}
	mutex_unlock(&q->lock.lock);
	return ready;
}

static int wq_main(void *arg)
{
	struct isp_wq *q = arg;
	struct wq_job job;

	while (q->stop != 1) {
		if (down_timeout(&q->wake.sem, msecs_to_jiffies(WQ_WAIT_MS))) {
			q->timeouts++;
			continue;
		}
		q->wakeups++;
		while (wq_next(q, &job)) {
			q->runs++;
			job.fn(job.data, job.event_arg);
		}
	}
	printk("isp worker: stopped (stop=%d)\n", q->stop);
	return 0;
}

/* Forget every pending job without running it. */
void IspDriverThreadWqFlush(void)
{
	struct isp_wq *q = &isp_wq;

	mutex_lock(&q->lock.lock);
	if (q->jobs)
		memset(q->jobs, 0, WQ_SLOTS * sizeof(*q->jobs));
	q->head = q->tail = 0;
	atomic_set(&q->pending, 0);
	mutex_unlock(&q->lock.lock);
}
EXPORT_SYMBOL(IspDriverThreadWqFlush);

u32 IspDriverThreadWqStatusNumWorks(void)
{
	return atomic_read(&isp_wq.pending);
}
EXPORT_SYMBOL(IspDriverThreadWqStatusNumWorks);

u32 IspDriverThreadWqStatusWorkCounter(void)
{
	return isp_wq.wakeups;
}
EXPORT_SYMBOL(IspDriverThreadWqStatusWorkCounter);

u32 IspDriverThreadWqStatusFuncCounter(void)
{
	return isp_wq.runs;
}
EXPORT_SYMBOL(IspDriverThreadWqStatusFuncCounter);

u32 IspDriverThreadWqStatusTimeoutCounter(void)
{
	return isp_wq.timeouts;
}
EXPORT_SYMBOL(IspDriverThreadWqStatusTimeoutCounter);

void IspDriverEarlyInit(void)
{
	struct isp_wq *q = &isp_wq;

	mutex_init(&q->lock.lock);
	q->jobs = kvzalloc(WQ_SLOTS * sizeof(*q->jobs), GFP_KERNEL);
	if (q->jobs)
		memset(q->jobs, 0, WQ_SLOTS * sizeof(*q->jobs));
	else
		printk("isp worker: no memory for the queue\n");
	sema_init(&q->wake.sem, 0);
	atomic_set(&q->pending, 0);
	q->stop = 0;
	q->thread = isp_worker_run(wq_main, q, "IspDriverThreadWq");
}
EXPORT_SYMBOL(IspDriverEarlyInit);

/* The worker leaves its loop on stop; isp_worker_stop waits for it. */
void IspDriverFinalRelease(void)
{
	struct isp_wq *q = &isp_wq;

	q->stop = 1;
	up(&q->wake.sem);
	isp_worker_stop(q->thread);
	q->thread = NULL;
	q->stop = 0;
	if (q->jobs) {
		kvfree(q->jobs);
		q->jobs = NULL;
	}
	mutex_destroy(&q->lock.lock);
}
EXPORT_SYMBOL(IspDriverFinalRelease);
