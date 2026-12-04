/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The debug consoles' common part: a written line read once, a command looked up by its word. */
#include "dbg.h"
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

int dbg_line_read(struct dbg_line *line, const char __user *ubuf, size_t len, const char *dev)
{
	memset(line, 0, sizeof(*line));
	line->text = vmalloc(len + 1);
	if (!line->text)
		return -ENOMEM;
	if (copy_from_user(line->text, ubuf, len)) {
		if (isp_mid_log_mask() & 2)
			printk("[%s] copy user data failed!!!\n", dev);
		dbg_line_free(line);
		return -EFAULT;
	}
	line->text[len] = '\0';
	sscanf(line->text, "%31s %d %d %d %d", line->name,
	       &line->arg[0], &line->arg[1], &line->arg[2], &line->arg[3]);
	return 0;
}

void dbg_line_free(struct dbg_line *line)
{
	vfree(line->text);
	line->text = NULL;
}

const struct dbg_cmd *dbg_cmd_find(const struct dbg_cmd *cmds, size_t n, const char *name)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (!strcmp(cmds[i].name, name))
			return &cmds[i];
	return NULL;
}
