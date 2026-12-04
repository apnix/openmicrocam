/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/kthread.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/semaphore.h>
#include <linux/jiffies.h>
#include <microcam_linux.h>
#include "frame.h"

enum { SENSOR_QUEUE_SIZE = 256, CHANNEL_QUEUE_SIZE = 32, SENSOR_WAIT_MS = 5000 };

typedef void (*sensor_work_fn)(struct isp_mid_abi *, u32, u32);

/* The sensor worker: the frame-done interrupt queues work, a thread runs it in order. */

/* A slot whose fn is NULL holds no work. */
struct sensor_job {
	sensor_work_fn fn;
	struct isp_mid_abi *mid;
	u32 sensor, event;
};

/* Lives in g_tIspMidHandler.sensor_worker. */
struct sensor_queue {
	struct isp_mutex lock;
	atomic_t pending;
	u32 head, tail;			/* the next slot to fill, the next to run */
	struct isp_sem wake;
	struct task_struct *thread;
	struct sensor_job *jobs;
};

/* From the interrupt, so without the lock; false when the ring is full or absent. */
static bool sensor_queue_add(struct sensor_queue *q, sensor_work_fn fn,
			     struct isp_mid_abi *mid, u32 sensor, u32 event)
{
	struct sensor_job *job;

	if (!q->jobs || atomic_read(&q->pending) >= SENSOR_QUEUE_SIZE)
		return false;
	job = &q->jobs[q->head];
	job->mid = mid;
	job->sensor = sensor;
	job->event = event;
	job->fn = fn;
	q->head = (q->head + 1) % SENSOR_QUEUE_SIZE;
	atomic_inc_return(&q->pending);
	up(&q->wake.sem);
	return true;
}

/* Move the oldest job into *job; false when none is ready. */
static bool sensor_queue_next(struct sensor_queue *q, struct sensor_job *job)
{
	struct sensor_job *slot;
	bool ready = false;

	mutex_lock(&q->lock.lock);
	if (atomic_read(&q->pending) > 0) {
		slot = &q->jobs[q->tail];
		ready = slot->fn != NULL;
		if (ready) {
			*job = *slot;
			slot->fn = NULL;
			q->tail = (q->tail + 1) % SENSOR_QUEUE_SIZE;
			atomic_dec_return(&q->pending);
		}
	}
	mutex_unlock(&q->lock.lock);
	return ready;
}

static int sensor_queue_main(void *data)
{
	struct sensor_queue *q = data;
	struct sensor_job job;

	while (!kthread_should_stop()) {
		if (down_timeout(&q->wake.sem, msecs_to_jiffies(SENSOR_WAIT_MS)))
			continue;
		while (sensor_queue_next(q, &job))
			job.fn(job.mid, job.sensor, job.event);
	}
	return 0;
}

/* Forget the pending work without running it. */
static void sensor_queue_clear(struct sensor_queue *q)
{
	mutex_lock(&q->lock.lock);
	if (q->jobs)
		memset(q->jobs, 0, SENSOR_QUEUE_SIZE * sizeof(*q->jobs));
	q->head = q->tail = 0;
	atomic_set(&q->pending, 0);
	mutex_unlock(&q->lock.lock);
}

void isp_frame_start_work_thread(struct sensor_queue *q)
{
	BUILD_BUG_ON(sizeof(*q) != sizeof(g_tIspMidHandler.sensor_worker));
	if (!q)
		return;
	mutex_init(&q->lock.lock);
	q->jobs = kvcalloc(SENSOR_QUEUE_SIZE, sizeof(*q->jobs), GFP_KERNEL);
	q->head = q->tail = 0;
	atomic_set(&q->pending, 0);
	sema_init(&q->wake.sem, 0);
	q->thread = isp_worker_run(sensor_queue_main, q, "IspMidThreadWq");
}

void isp_frame_stop_work_thread(struct sensor_queue *q)
{
	if (!q)
		return;
	isp_worker_stop(q->thread);
	q->thread = NULL;
	if (q->jobs)
		kvfree(q->jobs);
	q->jobs = NULL;
	mutex_destroy(&q->lock.lock);
}

void isp_frame_sensor_done_irq(void *ctx)
{
	u32 event = (uintptr_t)ctx;
	struct isp_mid_abi *mid = &g_tIspMidHandler;
	u32 vif = 0;
	u8 group = 0, sensor = 0, link, dev;

	if (event >= 0x10)
		return;

	DrvVif_GetVifChnByPipe(event & 7, &vif);
	dev = DrvVif_ChnID2DevID(vif);
	DrvVif_Dev2GroupID(dev, &group);
	DrvVif_GetDev2SNRPadID(group, dev, &sensor, &link);
	if (sensor < 4 && vif < 16)
		sensor_queue_add((void *)mid->sensor_worker, isp_frame_sensor_done, mid, sensor, event);
}

struct channel_item {
	u32 valid;
	u64 due;
	frame_work_fn fn;
	u32 type;
	u8 args[FRAME_WORK_BYTES];
	char name[32];
	u32 options;
};

int isp_frame_create_work(struct channel_queue *q)
{
	BUILD_BUG_ON(sizeof(struct channel_item) != 0x80);
	if (!q)
		return -1;
	mutex_init(&q->lock.lock);

	q->items = kvcalloc(CHANNEL_QUEUE_SIZE, sizeof(*q->items), GFP_KERNEL);
	q->next = 0;
	q->capacity = q->items ? CHANNEL_QUEUE_SIZE : 0;
	if (!q->items) {
		mutex_destroy(&q->lock.lock);
		return -1;
	}
	return 0;
}

int isp_frame_destroy_work(struct channel_queue *q)
{
	if (!q)
		return -1;
	if (!q->items)
		return 0;

	kvfree(q->items);
	q->items = NULL;
	q->capacity = q->next = 0;
	mutex_destroy(&q->lock.lock);
	return 0;
}

/* At the cursor, the first vacant entry is the oldest available position. */
static struct channel_item *find_slot(struct channel_queue *q, u64 due, u32 type,
				     const char *name, bool replay)
{
	struct channel_item *free = NULL;
	u32 i;

	for (i = q->capacity; i > 0; i--) {
		u32 pos = (q->next + i - 1) % q->capacity;
		struct channel_item *item = &q->items[pos];

		if (!item->valid)
			free = item;
		if ((item->valid || replay) && item->due == due && item->type == type &&
		    !strcmp(item->name, name))
			return item;
	}
	if (free)
		q->next = (free - q->items + 1) % q->capacity;
	return free;
}

int isp_frame_enqueue_work(void *queue, u64 due, frame_work_fn fn, u32 type,
		  const void *args, const char *name, u32 flags)
{
	struct channel_queue *q = queue;
	struct channel_item *item;

	if (!q || !q->capacity || !args)
		return -1;
	if (!name)
		name = "";

	mutex_lock(&q->lock.lock);
	item = find_slot(q, due, type, name, (u16)flags != 0);
	if (item) {
		item->due = due;
		item->fn = fn;
		item->type = type;
		item->options = flags >> 16;
		memcpy(item->args, args, sizeof(item->args));
		snprintf(item->name, sizeof(item->name), "%s", name);
		item->valid = true;
	}
	mutex_unlock(&q->lock.lock);
	return item ? 0 : -1;
}

int isp_frame_flush_work(void *queue)
{
	struct channel_queue *q = queue;
	u32 i;

	if (!q || !q->capacity)
		return -1;

	mutex_lock(&q->lock.lock);
	q->next = 0;
	for (i = 0; i < q->capacity; i++) {
		struct channel_item *item = &q->items[i];

		item->valid = false;
		item->due = 0;
		item->type = 0;
		item->fn = NULL;
		memset(item->name, 0, sizeof(item->name));
	}
	mutex_unlock(&q->lock.lock);
	return 0;
}

int isp_frame_run_work(void *queue, u32 unused, u64 frame, u32 types, u32 replay)
{
	struct channel_queue *q = queue;
	int result = -1;
	u32 i;

	if (!q || !q->capacity)
		return -1;

	mutex_lock(&q->lock.lock);
	for (i = 0; i < q->capacity; i++) {
		struct channel_item *item = &q->items[(q->next + i) % q->capacity];

		if (!(item->type & types) || (!item->valid && !replay) || item->due > frame)
			continue;
		if (item->due == frame) {
			mutex_unlock(&q->lock.lock);
			if (item->fn)
				item->fn(item->args);
			mutex_lock(&q->lock.lock);
			result = 0;
		}
		item->valid = false;
	}
	mutex_unlock(&q->lock.lock);
	return result;
}

int isp_frame_start_workers(struct isp_channel *ch)
{
	return ch ? isp_frame_create_work(&ch->work) : -1;
}

int isp_frame_drain_workers(struct isp_channel *ch, u32 keep_shared, u32 keep_ring)
{
	struct isp_mid_abi *mid = &g_tIspMidHandler;

	if (!ch)
		return -1;
	/* The shared queues feed the channel's: empty them first. */
	if (!keep_shared) {
		IspDriverThreadWqFlush();
		sensor_queue_clear((void *)mid->sensor_worker);
		if (!keep_ring)
			isp_fmode_ring_flush(mid->frame_ring);
	}
	isp_frame_flush_work(&ch->work);
	return 0;
}

int isp_frame_stop_workers(struct isp_channel *ch)
{
	return ch ? isp_frame_destroy_work(&ch->work) : -1;
}
