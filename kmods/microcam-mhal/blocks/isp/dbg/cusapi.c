/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * /dev/ispmid_cusapi debug character device [R isp-2-ispmid-mload-ispscl.md §9].
 */
#include "dbg.h"
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/mutex.h>

struct cusapi_client {
	struct list_head link;
	wait_queue_head_t waitq;
	u32 pending;
	u32 head_len;
	u32 data_len;
	u8 payload[16];
};

static LIST_HEAD(cusapi_clients);
static struct miscdevice cusapi_dev;
static DEFINE_MUTEX(cusapi_lock);

static int cusapi_open(struct inode *inode, struct file *filp)
{
	struct cusapi_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOENT;

	init_waitqueue_head(&client->waitq);
	mutex_lock(&cusapi_lock);
	list_add(&client->link, &cusapi_clients);
	mutex_unlock(&cusapi_lock);

	filp->private_data = client;
	return 0;
}

static int cusapi_release(struct inode *inode, struct file *filp)
{
	struct cusapi_client *client = filp->private_data;

	mutex_lock(&cusapi_lock);
	list_del(&client->link);
	mutex_unlock(&cusapi_lock);
	kfree(client);
	return 0;
}

static unsigned int cusapi_poll(struct file *filp, poll_table *wait)
{
	struct cusapi_client *client = filp->private_data;
	unsigned int mask = 0;

	poll_wait(filp, &client->waitq, wait);
	if (client->pending) {
		client->pending = 0;
		mask = POLLIN | POLLRDNORM;
	}
	return mask;
}

static ssize_t cusapi_read(struct file *filp, char __user *ubuf, size_t len, loff_t *ppos)
{
	struct cusapi_client *client = filp->private_data;
	size_t avail, n;

	mutex_lock(&cusapi_lock);
	avail = client->head_len + client->data_len;
	n = len < avail ? len : avail;
	if (n && copy_to_user(ubuf, &client->head_len, n))
		len = 0;
	mutex_unlock(&cusapi_lock);
	return len;
}

static ssize_t cusapi_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *ppos)
{
	struct cusapi_client *client = filp->private_data;
	size_t avail, n;

	mutex_lock(&cusapi_lock);
	avail = client->head_len + client->data_len;
	n = len < avail ? len : avail;
	if (n && copy_from_user(&client->head_len, ubuf, n))
		len = 0;
	mutex_unlock(&cusapi_lock);
	return len;
}

static const struct file_operations cusapi_fops = {
	.owner = THIS_MODULE,
	.open = cusapi_open,
	.release = cusapi_release,
	.poll = cusapi_poll,
	.read = cusapi_read,
	.write = cusapi_write,
};

void isp_dbg_add_node(void)
{
	cusapi_dev.minor = MISC_DYNAMIC_MINOR;
	cusapi_dev.name = "ispmid_cusapi";
	cusapi_dev.fops = &cusapi_fops;
	cusapi_dev.parent = NULL;
	misc_register(&cusapi_dev);
}
