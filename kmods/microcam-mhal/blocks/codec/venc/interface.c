// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* MFE and MHE entry points, and the encoder half of the interrupt. */
#include <linux/export.h>
#include <linux/errno.h>
#include "venc_priv.h"

int venc_on_irq(void *owner, const struct w5_irq *q, struct codec_event *rec)
{
	struct ve_inst *v = owner;
	u64 rd = 0, wr = 0;

	rec->owner = v;
	rec->in = 0;
	rec->out = 0;
	rec->bytes = 0;
	rec->w7 = 0;
	rec->w8 = 0;
	rec->w9 = 0;
	v->interrupts++;
	switch (q->reason) {
	/* the phase CheckInstanceStatus reports: picture done 2, buffer full 1, a piece 0, the 0x1000 drop 3 */
	case W5_IRQ_PIC:
		rec->kind = 0;
		v->phase = 2;
		v->irq_time = ve_now();
		v->done_irqs++;
		return 0;
	case W5_IRQ_QUEUE_DONE:
		rec->kind = 8;
		v->error_irqs++;
		v->drop = true;
		v->phase = 3;
		return 0;
	case W5_IRQ_BS:
	case W5_IRQ_LOW_LATENCY:
	case W5_IRQ_PARTIAL:
		if (q->reason != W5_IRQ_PARTIAL)
			v->bs_selector = q->reason == W5_IRQ_LOW_LATENCY ? 2 : 1;
		w5enc_bs(&v->cmd, v->bs_selector, &rd, &wr);
		rec->in = v->last_input;
		v->phase = q->reason == W5_IRQ_BS;
		if (q->reason == W5_IRQ_PARTIAL) {
			rec->kind = 7;
		} else {
			rec->kind = q->reason == W5_IRQ_BS ? 1 : 3;
			rec->out = rd;
			rec->bytes = wr >= rd ? wr - rd : rd - wr;
			v->output_full = true;
		}
		return 0;
	default:
		return -ENOENT;
	}
}

int ve_add_output(void *dev, const void *p)
{
	struct ve_inst *v;
	int i, ret;

	if (!dev || !p)
		return VE_NULL;
	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		v = ve_at(i);
		if (!v || !READ_ONCE(v->output_full))
			continue;
		if (!ve_header(p, 0x20, 1)) {
			ret = VE_ARG;
		} else {
			ret = w5enc_bs_update(&v->cmd, ve_get64(p, 8), ve_get(p, 0));
			if (!ret) {
				WRITE_ONCE(v->output_full, false);
				ve_es_piece(v, true);
			}
			ret = ret ? VE_REPORT : VE_OK;
		}
		goto unlock;
	}
	ret = VE_NO_CHANNEL;
unlock:
	codec_unlock();
	return ret;
}

int ve_poll(void *dev, struct codec_event *event)
{
	int ret;

	if (!dev || !event)
		return VE_ARG;
	ret = codec_irq_run(true, event);
	if (ret != CODEC_ENC) {
		event->kind = 5;
		event->in = 0;
		event->out = 0;
		event->bytes = 0;
		event->w7 = 0;
		event->w8 = 0;
		event->w9 = 0;
		return VE_ARG;
	}
	return VE_OK;
}

static int query_buffers(struct ve_inst *v, void *p)
{
	if (!v || !p)
		return VE_NULL;
	ve_put(p, 0x18, 0);
	ve_put(p, 0x28, 0);
	ve_put(p, 0x2c, 0);
	ve_put(p, 0xcc, 0);
	return VE_OK;
}

static int cancel(struct ve_inst *v)
{
	if (!v)
		return VE_NULL;
	v->cancel++;
	return VE_OK;
}

static int status(struct ve_inst *v, u32 *phase)
{
	if (!v || !phase)
		return VE_NULL;
	*phase = READ_ONCE(v->phase);
	return VE_OK;
}

int MHAL_NEON_VENC_ACCMAP(const u8 *map, u32 size, u32 *out)
{
	u32 sum = 0;

	while (size--)
		sum += *map++ & 63;
	*out = sum;
	return VE_OK;
}
EXPORT_SYMBOL(MHAL_NEON_VENC_ACCMAP);

/* each export with its prototype, as no header of ours declares the prefixes' calls */
#define VE_ENTRY(prefix, name, args, expr) \
	int prefix##name args; \
	int prefix##name args { return (expr); } \
	EXPORT_SYMBOL(prefix##name)

/* the codec is the prefix's: CreateInstance has two arguments (MFE H.264, MHE H.265) */
#define VE_EXPORTS(prefix, codec) \
	VE_ENTRY(prefix, CreateInstance, (void *d, void **v), ve_create(d, v, codec)); \
	VE_ENTRY(prefix, DestroyInstance, (struct ve_inst *v), ve_destroy(v)); \
	VE_ENTRY(prefix, SetParam, (struct ve_inst *v, u32 id, const void *p), ve_set(v, id, p)); \
	VE_ENTRY(prefix, GetParam, (struct ve_inst *v, u32 id, void *p), ve_get_param(v, id, p)); \
	VE_ENTRY(prefix, EncodeOneFrame, (struct ve_inst *v, void *p), ve_encode(v, p)); \
	VE_ENTRY(prefix, EncodeFrameDone, (struct ve_inst *v, void *p), ve_done(v, p)); \
	VE_ENTRY(prefix, QueryBufSize, (struct ve_inst *v, void *p), query_buffers(v, p)); \
	VE_ENTRY(prefix, IsrProc, (void *d), VE_OK); \
	VE_ENTRY(prefix, GetEngStatus, (void *d, struct codec_event *p), ve_poll(d, p)); \
	VE_ENTRY(prefix, EncodeAddOutBuff, (void *d, const void *p), ve_add_output(d, p)); \
	VE_ENTRY(prefix, EncodeCancel, (struct ve_inst *v), cancel(v)); \
	VE_ENTRY(prefix, CheckInstanceStatus, (struct ve_inst *v, u32 *p), status(v, p))

VE_EXPORTS(MHAL_MFE_, 0);
VE_EXPORTS(MHAL_MHE_, 1);
