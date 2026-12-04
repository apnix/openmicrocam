// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Wave5 firmware log. A sysfs read prints a snapshot to the kernel log. */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/device.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/kthread.h>
#include <linux/printk.h>
#include "core_priv.h"

/*
 * The log as the VCPU lays it out: at 0x00 the log's own address and at 0x08 its record area's, both as the VCPU sees
 * them; the oldest record (0x20) and each record's next (0x08) are offsets into the record area, LOG_END after the
 * newest. A record: its number, its size with the header, the next one, the text from 0x10.
 */
enum {
	LOG_SELF = 0x00,
	LOG_AREA = 0x08,
	LOG_BUSY = 0x10,
	LOG_LENGTH = 0x14,
	LOG_FIRST = 0x20,
	LOG_MAGIC = 0x24,
	LOG_COUNT = 0x30,
	LOG_HEADER_END = 0x34,
	REC_NUMBER = 0x00,
	REC_SIZE = 0x04,
	REC_NEXT = 0x08,
	REC_TEXT = 0x10,
	LOG_SIGNATURE = 0xaa55,
};
#define LOG_END		0xffffffffu

static DEFINE_MUTEX(ramlog_lock);
static const u8 *live_log;
static u8 *closed_log;
static u32 log_size;
static struct task_struct *log_thread;

void codec_ramlog_attach(const struct w5_region *region)
{
	mutex_lock(&ramlog_lock);
	if (closed_log) {
		kvfree(closed_log);
		closed_log = NULL;
	}
	live_log = region->va;
	log_size = region->size;
	mutex_unlock(&ramlog_lock);
}

/* The reader can still use the last contents after the common buffer is freed. */
void codec_ramlog_detach(void)
{
	mutex_lock(&ramlog_lock);
	if (live_log) {
		closed_log = kvzalloc(log_size, GFP_KERNEL);
		if (closed_log)
			memcpy(closed_log, live_log, log_size);
		live_log = NULL;
	}
	mutex_unlock(&ramlog_lock);
}

static u8 *copy_log(u32 *size)
{
	const u8 *source;
	u8 *copy = NULL;

	mutex_lock(&ramlog_lock);
	source = live_log ?: closed_log;
	*size = log_size;
	if (source && *size >= LOG_HEADER_END) {
		copy = kvzalloc(*size, GFP_KERNEL);
		if (copy)
			memcpy(copy, source, *size);
	}
	mutex_unlock(&ramlog_lock);
	return copy;
}

static u32 log_word(const u8 *buf, u32 pos)
{
	return get_unaligned_le32(buf + pos);
}

static bool log_ready(const u8 *buf, u32 size)
{
	return !log_word(buf, LOG_BUSY) && log_word(buf, LOG_MAGIC) == LOG_SIGNATURE &&
	       log_word(buf, LOG_COUNT) && log_word(buf, LOG_LENGTH) >= LOG_HEADER_END &&
	       log_word(buf, LOG_LENGTH) <= size;
}

static void print_records(u8 *buf, u32 *last)
{
	u32 area = log_word(buf, LOG_AREA) - log_word(buf, LOG_SELF);
	u32 link = log_word(buf, LOG_FIRST);
	u32 count = log_word(buf, LOG_COUNT);
	u32 end = log_word(buf, LOG_LENGTH);
	u32 previous = 0, i;

	for (i = 0; link != LOG_END; i++) {
		u32 at, number, size;

		if (i == end / REC_TEXT || area < LOG_HEADER_END || area >= end || link >= end - area)
			goto malformed;
		at = area + link;
		if (end - at <= REC_TEXT)
			goto malformed;
		number = log_word(buf, at + REC_NUMBER);
		size = log_word(buf, at + REC_SIZE);
		if (size <= REC_TEXT || size > end - at || number > count || (i && number <= previous))
			goto malformed;
		buf[at + size - 1] = 0;		/* the text ends in its record; buf is the reader's copy */
		if (!last || number > *last)
			printk("%u:%s\n", number, buf + at + REC_TEXT);
		previous = number;
		link = log_word(buf, at + REC_NEXT);
	}
	if (last)
		*last = count;
	return;

malformed:
	if (last && previous > *last)
		*last = previous;
	printk("codec: invalid firmware log record\n");
}

static int poll_log(void *arg)
{
	u32 last = 0;

	while (!kthread_should_stop()) {
		u32 size;
		u8 *copy = copy_log(&size);

		if (copy) {
			if (log_ready(copy, size)) {
				if (log_word(copy, LOG_COUNT) < last)
					last = 0;
				print_records(copy, &last);
			}
			kvfree(copy);
		}
		msleep(300);
	}
	return 0;
}

ssize_t codec_ramlog_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	u32 size, retries = 0;
	u8 *copy = copy_log(&size);

	while (copy && log_word(copy, LOG_BUSY) && retries < 3) {
		kvfree(copy);
		msleep(100);
		retries++;
		copy = copy_log(&size);
	}
	if (!copy)
		return 0;
	if (log_ready(copy, size)) {
		print_records(copy, NULL);
	} else {
		printk("codec: firmware log header invalid after %u retries, magic %#x, records %u, region %u, length %u\n", retries, log_word(copy, LOG_MAGIC), log_word(copy, LOG_COUNT), size, log_word(copy, LOG_LENGTH));
		print_hex_dump(KERN_DEFAULT, "", DUMP_PREFIX_ADDRESS, 16, 1, copy, size, true);
	}
	kvfree(copy);
	return 0;
}

/* any write: the worker that prints new records every 300 ms started, or the running one stopped */
ssize_t codec_ramlog_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct task_struct *thread = NULL;

	mutex_lock(&ramlog_lock);
	if (log_thread) {
		thread = log_thread;
		log_thread = NULL;
	} else {
		log_thread = kthread_run(poll_log, NULL, "codec-ramlog");
		if (IS_ERR(log_thread))
			log_thread = NULL;
	}
	mutex_unlock(&ramlog_lock);
	if (thread)		/* the stopped one */
		kthread_stop(thread);
	return count;
}

void codec_ramlog_exit(void)
{
	/* Sysfs has drained the writes. Do not hold the mutex while the thread joins. */
	if (log_thread) {
		kthread_stop(log_thread);
		log_thread = NULL;
	}
	mutex_lock(&ramlog_lock);
	if (closed_log)
		kvfree(closed_log);
	closed_log = NULL;
	live_log = NULL;
	mutex_unlock(&ramlog_lock);
}
