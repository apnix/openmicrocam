// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Procfs view (/proc/audio/ai and /proc/audio/ao) for the AUDIO block of
 * mhal.ko on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/audio.md §5.6.
 */
#include "audio_priv.h"

#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <microcam_linux.h>

static void render_dev_list(struct seq_file *m, const char *hdr,
			    const struct aud_pcm_status *slots, u32 count)
{
	u32 i;

	seq_printf(m, "\n[%s]\n", hdr);
	for (i = 0; i < count; i++) {
		seq_printf(m, "--------\n");
		seq_printf(m, "Dev ID       = %d\n", i);
		seq_printf(m, "Enable       = %d\n", slots[i].enabled);
		seq_printf(m, "SampleRate   = %u\n", slots[i].rate_hz);
		seq_printf(m, "Channel      = %d\n", slots[i].channels);
		seq_printf(m, "BitWidth     = %d\n", slots[i].bit_width);
	}
}

static int aud_ai_seq_show(struct seq_file *m, void *v)
{
	(void)v;
	render_dev_list(m, "AUDIO AI", aud_state.pcm_ai, AUD_AI_DEV_COUNT);
	return 0;
}

static int aud_ao_seq_show(struct seq_file *m, void *v)
{
	(void)v;
	render_dev_list(m, "AUDIO AO", aud_state.pcm_ao, AUD_AO_DEV_COUNT);
	return 0;
}

static int aud_ai_proc_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, aud_ai_seq_show, NULL);
}

static int aud_ao_proc_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, aud_ao_seq_show, NULL);
}

static const struct proc_ops aud_ai_proc_fops =
	PROC_OPS_NO_OWNER(aud_ai_proc_open, seq_read, NULL, seq_lseek, single_release);

static const struct proc_ops aud_ao_proc_fops =
	PROC_OPS_NO_OWNER(aud_ao_proc_open, seq_read, NULL, seq_lseek, single_release);

void aud_proc_init(struct aud_ctx *c)
{
	struct proc_dir_entry *root;

	if (c->proc_root)
		return;
	root = proc_mkdir("audio", NULL);
	if (!root)
		return;

	if (!proc_create_data("ai", 0444, root, &aud_ai_proc_fops, NULL))
		goto drop_dir;
	if (!proc_create_data("ao", 0444, root, &aud_ao_proc_fops, NULL))
		goto drop_ai;
	c->proc_root = root;
	return;

drop_ai:
	remove_proc_entry("ai", root);
drop_dir:
	remove_proc_entry("audio", NULL);
}

void aud_proc_deinit(struct aud_ctx *c)
{
	if (!c->proc_root)
		return;
	remove_proc_entry("ao", c->proc_root);
	remove_proc_entry("ai", c->proc_root);
	remove_proc_entry("audio", NULL);
	c->proc_root = NULL;
}
