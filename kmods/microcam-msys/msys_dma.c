// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_msys — the DMA calls: a copy, a fill with a 32-bit pattern, a rectangle copy with line pitches. They run on
 * two BDMA channels (DT "fill", "copy") through the dmaengine API and return when the move is done: 0, or -1.
 *
 * Addresses are MIU addresses, the ones BDMA itself takes. From 0xFFFFFFFF up an address names a second MIU, which
 * Mercury6 does not have: such an address is refused in every call.
 */
#include <linux/module.h>
#include <linux/dmaengine.h>
#include <linux/completion.h>
#include <linux/slab.h>
#include <linux/gcd.h>
#include "msys.h"
#include "msys_linux.h"

static struct dma_chan *fill_ch, *copy_ch;

int msys_dma_init(struct device *dev)
{
	fill_ch = dma_request_chan(dev, "fill");
	if (IS_ERR(fill_ch))
		return PTR_ERR(fill_ch);
	copy_ch = dma_request_chan(dev, "copy");
	if (IS_ERR(copy_ch)) {
		dma_release_channel(fill_ch);
		return PTR_ERR(copy_ch);
	}
	return 0;
}

void msys_dma_exit(void)
{
	dma_release_channel(copy_ch);
	dma_release_channel(fill_ch);
}

static void moved(void *done)
{
	complete(done);
}

/* hand a prepared move to its channel and wait for its end */
static int run(struct dma_chan *ch, struct dma_async_tx_descriptor *tx)
{
	DECLARE_COMPLETION_ONSTACK(done);

	if (!tx)
		return -1;
	tx->callback = moved;
	tx->callback_param = &done;
	if (dma_submit_error(dmaengine_submit(tx)))
		return -1;
	dma_async_issue_pending(ch);
	wait_for_completion(&done);
	return 0;
}

static bool second_miu(u64 a)
{
	if (a < 0xFFFFFFFF)
		return false;
	pr_err("msys: DMA: the address %#llx names a second MIU, which this chip does not have\n", a);
	return true;
}

int msys_dma_copy(struct msys_dma_copy_rec *c)
{
	if (second_miu(c->src) || second_miu(c->dst))
		return -1;
	return run(copy_ch, dmaengine_prep_dma_memcpy(copy_ch, (u32)c->dst, (u32)c->src, c->len, DMA_PREP_INTERRUPT));
}
EXPORT_SYMBOL(msys_dma_copy);

/* the whole 32-bit pattern: mercury6-bdma's own fill, dmaengine's memset repeats a byte */
int msys_dma_fill(struct msys_dma_fill_rec *c)
{
	if (second_miu(c->dst))
		return -1;
	return run(fill_ch, mercury6_bdma_prep_fill(fill_ch, (u32)c->dst, c->pattern, c->len, DMA_PREP_INTERRUPT));
}
EXPORT_SYMBOL(msys_dma_fill);

/*
 * The chunks of LEN bytes from a point where both sides start a line: a chunk ends at every line end of either
 * side, and that side's gap follows it. Without T only counted.
 */
static int line_chunks(const struct msys_dma_blit_rec *b, u32 len, struct dma_interleaved_template *t)
{
	u32 at = 0, n = 0;

	while (at < len) {
		u32 s_end = (at / b->src_width + 1) * b->src_width;
		u32 d_end = (at / b->dst_width + 1) * b->dst_width;
		u32 end = min3(s_end, d_end, len);

		if (t) {
			t->sgl[n].size = end - at;
			t->sgl[n].src_icg = end == s_end ? b->src_pitch - b->src_width : 0;
			t->sgl[n].dst_icg = end == d_end ? b->dst_pitch - b->dst_width : 0;
		}
		n++;
		at = end;
	}
	return n;
}

/* LEN bytes of lines as one transfer: FRAMES repeats of a frame of FRAME bytes */
static int run_lines(const struct msys_dma_blit_rec *b, u64 src, u64 dst, u32 frame, u32 frames)
{
	struct dma_interleaved_template *t;
	int n = line_chunks(b, frame, NULL), ret;

	t = kzalloc(sizeof(*t) + n * sizeof(t->sgl[0]), GFP_KERNEL);
	if (!t)
		return -1;
	t->src_start = (u32)src;
	t->dst_start = (u32)dst;
	t->dir = DMA_MEM_TO_MEM;
	t->src_inc = t->dst_inc = true;
	t->src_sgl = t->dst_sgl = true;
	t->numf = frames;
	t->frame_size = line_chunks(b, frame, t);
	ret = run(copy_ch, dmaengine_prep_interleaved_dma(copy_ch, t, DMA_PREP_INTERRUPT));
	kfree(t);
	return ret;
}

/*
 * Lines read at the source's width and pitch and written at the destination's; a pitch of 0 on either side makes it
 * a plain copy of len bytes. The lines repeat every lcm of the two widths bytes: that many bytes are one frame of an
 * interleaved transfer, and a rest shorter than a frame is a second one.
 */
int msys_dma_blit(struct msys_dma_blit_rec *b)
{
	u64 lines_lcm;
	u32 frame, whole;

	if (second_miu(b->src) || second_miu(b->dst))
		return -1;
	if (!b->src_pitch || !b->dst_pitch)
		return run(copy_ch, dmaengine_prep_dma_memcpy(copy_ch, (u32)b->dst, (u32)b->src, b->len,
							      DMA_PREP_INTERRUPT));
	if (b->src_pitch < b->src_width || b->dst_pitch < b->dst_width) {
		pr_err("msys: blit: a pitch below its width (source %#x of %#x, destination %#x of %#x)\n",
		       b->src_pitch, b->src_width, b->dst_pitch, b->dst_width);
		dump_stack();
		return -1;
	}
	if (!b->src_width || !b->dst_width) {
		pr_err("msys: blit: lines of %#x and %#x bytes: a line needs a width\n", b->src_width, b->dst_width);
		return -1;
	}
	if (!b->len)
		return 0;
	lines_lcm = (u64)(b->src_width / gcd(b->src_width, b->dst_width)) * b->dst_width;
	frame = min_t(u64, lines_lcm, b->len);
	whole = b->len / frame * frame;
	if (run_lines(b, b->src, b->dst, frame, b->len / frame))
		return -1;
	if (whole == b->len)
		return 0;
	/* the rest starts where both sides start a line */
	return run_lines(b, b->src + whole / b->src_width * b->src_pitch, b->dst + whole / b->dst_width * b->dst_pitch,
			 b->len - whole, 1);
}
EXPORT_SYMBOL(msys_dma_blit);
