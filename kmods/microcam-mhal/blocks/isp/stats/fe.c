/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>
#include "../api/api.h"
#include "stats.h"

struct fe_client {
	struct list_head link;
	wait_queue_head_t wait;
	struct isp_fe_command command;
	u32 frame;
	u32 reopen;
	bool pending;
};

static LIST_HEAD(fe_clients);
static DEFINE_MUTEX(fe_lock);
static u32 fe_algorithms[3];
static struct isp_cus_af_statistics fe_af;

extern struct mutex isp_mid_mutex;

static int isp_stats_event_open(struct inode *inode, struct file *file)
{
	struct fe_client *client = kzalloc(sizeof(*client), GFP_KERNEL);

	if (!client)
		return -ENOENT;

	init_waitqueue_head(&client->wait);
	mutex_lock(&fe_lock);
	list_add(&client->link, &fe_clients);
	file->private_data = client;
	mutex_unlock(&fe_lock);
	return 0;
}

static int isp_stats_event_release(struct inode *inode, struct file *file)
{
	struct fe_client *client = file ? file->private_data : NULL;

	if (client) {
		mutex_lock(&fe_lock);
		list_del(&client->link);
		file->private_data = NULL;
		mutex_unlock(&fe_lock);
		kfree(client);
	}
	return 0;
}

static unsigned int isp_stats_event_poll(struct file *file, struct poll_table_struct *table)
{
	struct fe_client *client = file ? file->private_data : NULL;
	unsigned int ready = 0;

	if (!client || !table)
		return 0;

	poll_wait(file, &client->wait, table);
	mutex_lock(&fe_lock);
	if (client->pending) {
		client->pending = false;
		ready = POLLIN | POLLRDNORM;
	}
	mutex_unlock(&fe_lock);
	return ready;
}

static ssize_t isp_stats_event_write(struct file *file, const char __user *user, size_t count, loff_t *pos)
{
	struct fe_client *client = file ? file->private_data : NULL;
	struct isp_fe_command command;

	/*
	 * The write returns 0 whatever it takes; a command that does not arrive whole is not taken.
	 * Not copy_from_user: its clearing of a short copy calls __memzero, which the 4.9 kernel does not export.
	 */
	if (!client || !user || count < sizeof(command) ||
	    !access_ok(user, sizeof(command)) ||
	    __copy_from_user(&command, user, sizeof(command)))
		return 0;
	mutex_lock(&fe_lock);
	client->command = command;
	mutex_unlock(&fe_lock);
	return 0;
}

static ssize_t isp_stats_event_read(struct file *file, char __user *user, size_t count, loff_t *pos)
{
	struct fe_client *client = file ? file->private_data : NULL;
	struct isp_fe_event event;
	struct isp_fe_command command;
	struct isp_cus_af_info af_status = {};
	ssize_t result = 0;

	if (!client || !user)
		return 0;

	mutex_lock(&fe_lock);
	command = client->command;
	if (!command.mode) {
		event = (struct isp_fe_event) {
			.frame = client->frame,
			.ae = fe_algorithms[0],
			.awb = fe_algorithms[1],
			.af = fe_algorithms[2],
			.reopen = client->reopen,
		};
		client->frame = 0;
		client->reopen = 0;
	}
	mutex_unlock(&fe_lock);

	if (!command.mode)
		return copy_to_user(user, &event, min(count, sizeof(event))) ? 0 : count;
	if (command.mode != 2 && command.mode != 3)
		return 0;

	/* Close takes the outer lock. The frame worker publishes under the inner lock. */
	mutex_lock(&isp_mid_mutex);
	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	if (command.mode == 2) {
		if (isp_stats_read_af(command.channel, &fe_af))
			memset(&fe_af, 0, sizeof(fe_af));
		result = sizeof(fe_af) - copy_to_user(user, &fe_af, sizeof(fe_af));
	} else {
		if (stats_channel(command.channel))
			isp_api_read_af_state(command.channel, &af_status);
		result = sizeof(af_status) - copy_to_user(user, &af_status, sizeof(af_status));
	}
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	mutex_unlock(&isp_mid_mutex);
	return result;
}

static const struct file_operations fe_fops = {
	.owner = THIS_MODULE,
	.open = isp_stats_event_open,
	.release = isp_stats_event_release,
	.poll = isp_stats_event_poll,
	.read = isp_stats_event_read,
	.write = isp_stats_event_write,
};

static struct miscdevice fe_dev;

void isp_stats_add_event_device(void)
{
	fe_dev.minor = MISC_DYNAMIC_MINOR;
	fe_dev.name = "isp_fe";
	fe_dev.fops = &fe_fops;
	fe_dev.parent = NULL;
	misc_register(&fe_dev);
}

static void fe_wake(u32 frame, u32 reopen)
{
	struct fe_client *client;

	list_for_each_entry(client, &fe_clients, link) {
		client->frame |= frame;
		client->reopen |= reopen;
		client->pending = true;
		wake_up(&client->wait);
	}
}

static void isp_fe_frame(u32 channel)
{
	if (channel >= 32)
		return;

	mutex_lock(&fe_lock);
	fe_wake(BIT(channel), 0);
	mutex_unlock(&fe_lock);
}

static void isp_fe_algo(u32 channel, u32 algo, bool on)
{
	if (channel >= 32 || algo >= ARRAY_SIZE(fe_algorithms))
		return;

	mutex_lock(&fe_lock);
	if (on)
		fe_algorithms[algo] |= BIT(channel);
	else
		fe_algorithms[algo] &= ~BIT(channel);
	fe_wake(0, 0);
	mutex_unlock(&fe_lock);
}

static void isp_fe_reopen(u32 channel)
{
	if (channel >= 32)
		return;

	mutex_lock(&fe_lock);
	fe_wake(0, BIT(channel));
	mutex_unlock(&fe_lock);
}

/* Entry points the other ISP parts call by name. */
void isp_stats_signal_frame(u32 channel)
{
	isp_fe_frame(channel);
}

void isp_stats_signal_ready(u32 channel, u32 algo, u32 on)
{
	isp_fe_algo(channel, algo, on);
}

void isp_stats_reopen_events(u32 channel)
{
	isp_fe_reopen(channel);
}
