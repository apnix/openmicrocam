// SPDX-License-Identifier: MIT-0 OR GPL-2.0
#include <linux/mutex.h>
#include <linux/string.h>
#include "dec_priv.h"

static DEFINE_MUTEX(display_lock);

static int command_error(int ret, u32 reason, int failure)
{
	if (!ret || ret == W5_TIMEOUT)
		return ret;
	if (reason == 0x40)
		return W5_MEMORY_ACCESS;
	if (reason == 0x20000)
		return W5_TIMEOUT;
	return failure;
}

int dec_issue_picture(u32 cmd, u32 opt)
{
	u32 reason;
	int ret = w5_op_issue(cmd, opt, &reason);

	if (ret == W5_QUEUE_FULL)
		return ret;
	return command_error(ret, reason, W5_FAIL);
}

int dec_query(u32 option)
{
	u32 reason;
	int ret = w5_op_issue(DEC_QUERY, option, &reason);

	if (option != 2)
		return ret ? W5_QUERY_FAIL : W5_OK;
	if (ret == W5_NOT_READY)
		return ret;
	return command_error(ret, reason, W5_QUERY_FAIL);
}

int w5dec_create(struct w5dec_state *d)
{
	const struct dec_open *o = &d->open;
	int ret;

	if (d->idx < 0 || d->idx >= W5_INSTANCES)
		return W5_BAD_HANDLE;
	if ((o->codec != CODEC_AVC && o->codec != CODEC_HEVC) || !o->queue_depth)
		return W5_BAD_PARAM;

	w5_op_begin(dec_instance(d));
	/* the stream ring and its byte order, the firmware's work buffer, the picture queue, where pictures go */
	w5_wr(0x11c, lower_32_bits(o->es_vpu));
	w5_wr(0x120, o->es_size);
	w5_wr(0x124, dec_endian(d));
	w5_wr(0x114, lower_32_bits(o->work_vpu));
	w5_wr(0x118, o->work_size);
	w5_wr(0x13c, o->queue_depth - 1);
	w5_wr(0x130, o->out_mode);
	ret = w5_op_issue(DEC_CREATE, ~0u, NULL);
	if (!ret) {
		d->rd = lower_32_bits(o->es_vpu);
		d->wr = d->rd;
		d->stream_flags = 0;
		d->sram_flags = 0;
		d->rd_pending = false;
		d->sequence = (struct dec_seq) { };
		d->seq_pending = false;
		memset(d->frame, 0, sizeof(d->frame));
	}
	w5_op_end();
	return ret == W5_OK || ret == W5_TIMEOUT ? ret : W5_FAIL;
}

void dec_es_args(const struct w5dec_state *d)
{
	w5_wr(0x118, d->rd);
	w5_wr(0x11c, d->wr);
	w5_wr(0x120, BIT(31) | (d->open.input_mode == 2) | d->stream_flags);
}

int dec_read_pointer(struct w5dec_state *d)
{
	int ret = dec_query(5);

	if (!ret)
		d->rd = w5_rd(0x11c);
	return ret;
}

int w5dec_bs_set(struct w5dec_state *d, u64 wr, u32 len, bool end)
{
	u32 flags = end ? BIT(1) : 0;
	int ret = W5_OK;

	w5_op_begin(-1);
	if (len) {
		if (d->open.input_mode != 2) {
			w5_wr(0x110, dec_instance(d));
			w5_wr(0x118, lower_32_bits(wr));
			w5_wr(0x11c, len);
			w5_wr(0x120, dec_endian(d) | flags);
			ret = w5_op_issue(DEC_UPDATE_BS, ~0u, NULL);
		}
	} else if (!d->open.input_mode) {	/* the stream's flags only: the write pointer stays where it is */
		w5_wr(0x110, dec_instance(d));
		w5_wr(0x11c, lower_32_bits(wr));
		w5_wr(0x120, dec_endian(d) | flags);
		ret = w5_op_issue(DEC_UPDATE_BS, ~0u, NULL);
	}
	if (!ret) {
		d->wr = lower_32_bits(wr);
		d->stream_flags = flags;
	}
	w5_op_end();
	return ret;
}

u32 w5dec_bs_room(struct w5dec_state *d, u32 *rd)
{
	const struct dec_open *o = &d->open;
	int ret;

	w5_wr(0x110, dec_instance(d));
	ret = dec_query(5);
	*rd = d->rd_pending ? 0 : (ret ? d->rd : w5_rd(0x11c));
	/* picture-end input fills up to the ring's end; a stream ring keeps one byte between the pointers */
	if (o->input_mode == 2)
		return lower_32_bits(o->es_vpu) + o->es_size - d->wr;
	if (*rd > d->wr)
		return *rd - d->wr - 1;
	return o->es_size - (d->wr - *rd) - 1;
}

int w5dec_rd_set(struct w5dec_state *d, u64 rd, bool update_wr)
{
	int ret = W5_OK;

	w5_op_begin(-1);
	if (d->open.input_mode != 2) {
		w5_wr(0x110, dec_instance(d));
		w5_wr(0x11c, lower_32_bits(rd));
		ret = dec_query(8);
	}
	if (!ret) {
		d->rd = lower_32_bits(rd);
		d->rd_pending = d->open.input_mode == 2;
		if (update_wr)
			d->wr = d->rd;
	}
	w5_op_end();
	return ret;
}

int w5dec_init_seq(struct w5dec_state *d)
{
	int ret;

	w5_op_begin(dec_instance(d));
	dec_es_args(d);
	w5_wr(0x12c, 0);
	ret = dec_issue_picture(DEC_INIT_SEQ, 1);
	if (!ret) {
		d->rd_pending = false;
		d->seq_pending = true;
	}
	w5_op_end();
	return ret;
}

int w5dec_wait_irq(u32 timeout_ms, u32 *reason)
{
	u32 start = w5_ms();

	do {
		if (!w5_rd(0x44))
			continue;
		w5_op_begin(-1);
		*reason = w5_rd(0x44) ? w5_rd(0x4c) : 0;
		if (*reason) {		/* an interrupt with no reason yet is waited on */
			w5_wr(0x34, *reason);
			w5_wr(0x3c, 1);
			w5_op_end();
			return W5_OK;
		}
		w5_op_end();
	} while (w5_ms() - start < timeout_ms);
	return W5_TIMEOUT;
}

void w5dec_clear_irq(u32 reason)
{
	w5_op_begin(-1);
	w5_wr(0x30, w5_rd(0x30) & ~reason);
	w5_op_end();
}

int w5dec_flush(struct w5dec_state *d)
{
	u32 reason;
	/* an instance not yet open has no picture queue to name */
	int ret = w5_cmd(dec_instance(d), DEC_FLUSH, dec_standard(d) == 0xffff ? 0 : 7, &reason);

	if (ret && reason == 0x1000)
		return W5_STILL_RUNNING;
	return command_error(ret, reason, W5_QUERY_FAIL);
}

int w5dec_disp_flag(struct w5dec_state *d, u32 set, u32 clear)
{
	int ret;

	mutex_lock(&display_lock);
	w5_op_begin(dec_instance(d));
	w5_wr(0x118, set);
	w5_wr(0x11c, clear);
	ret = dec_query(3);
	if (!ret && clear)
		d->held = w5_rd(0x17c);
	w5_op_end();
	mutex_unlock(&display_lock);
	return ret;
}

int w5dec_vlc(struct w5dec_state *d, u64 vlc_vpu, u32 size)
{
	int ret;

	w5_op_begin(dec_instance(d));
	w5_wr(0x11c, lower_32_bits(vlc_vpu));
	w5_wr(0x120, size);
	ret = w5_op_issue(DEC_VLC, ~0u, NULL);
	w5_op_end();
	return ret ? W5_FAIL : W5_OK;
}

int w5dec_vlc_info(struct w5dec_state *d, u64 *vlc_vpu, u32 *size)
{
	int ret;

	w5_op_begin(dec_instance(d));
	ret = dec_query(9);
	if (!ret) {
		*vlc_vpu = w5_rd(0x11c);
		*size = ALIGN(w5_rd(0x120), 0x1000);
	}
	w5_op_end();
	return ret;
}

int w5dec_destroy(struct w5dec_state *d)
{
	u32 reason;
	int ret;

	if (w5_in_reset())		/* the VPU's clocks are off: its registers are not touched */
		return W5_OK;
	ret = w5_cmd(dec_instance(d), DEC_DESTROY, ~0u, &reason);
	if (ret == W5_FAIL && reason == 0x1000)
		return W5_STILL_RUNNING;
	return command_error(ret, reason, W5_FAIL);
}
