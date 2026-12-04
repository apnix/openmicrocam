// SPDX-License-Identifier: GPL-2.0
/*
 * BDMA of the SigmaStar SSC8836 (Mercury6) as a dmaengine provider.
 *
 * Four channels, each moving bytes from one port to another: memory to memory (memcpy), lines of one memory area to
 * lines of another (interleaved), a 32-bit pattern to memory (mercury6_bdma_prep_fill; memset is its case of one
 * byte repeated), and memory to the flash programmer's outside buffer (a slave transfer to the device, which waits
 * for the programmer to take the bytes: the flash driver starts the programmer after it issues the transfer). A
 * channel runs one transfer at a time and tells its end by its interrupt.
 *
 * The device addresses are what the DMA API gives: the bus's dma-ranges turn a physical address into the MIU address
 * BDMA reads and writes.
 *
 * Registers (docs/firmware/components/kernel-platform.md §9.2): 16-bit registers at 4-byte steps, a channel every
 * 0x20 registers.
 */
#include <linux/clk.h>
#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_dma.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <linux/dma/mercury6-bdma.h>

#include "virt-dma.h"

#define BDMA_CHANNELS	4
#define BDMA_CH_STRIDE	(0x20 * 4)

#define REG_CTRL	0x00
#define  CTRL_START	BIT(0)
#define  CTRL_STOP	BIT(4)
#define REG_STATUS	0x01	/* a 1 written clears */
#define  ST_BUSY	BIT(1)
#define  ST_IRQ		BIT(2)
#define  ST_DONE	BIT(3)
#define REG_PATH	0x02	/* source and destination: port 3:0 / 11:8, width 6:4 / 14:12 */
#define REG_MODE	0x03	/* bit 1 the interrupt; the memory each port reaches: 0 is MIU0 for both */
#define  MODE_IRQ	BIT(1)
#define REG_SRC		0x04	/* each address and the length: two registers, the low half first */
#define REG_DST		0x06
#define REG_LEN		0x08
#define REG_PATTERN	0x0a
#define REG_LINES	0x10	/* bit 0: lines on */
#define REG_LINE	0x12	/* the source's line width and pitch, then the destination's: 32 bits each */

#define PORT_MEM0	0x0
#define PORT_MEM1	0x1
#define PORT_PATTERN	0x4
#define PORT_PROGRAMMER	0xb
#define W4		2	/* widths: 4 or 16 bytes a beat */
#define W16		4
#define PATH(src, sw, dst, dw)	((src) | (sw) << 4 | (dst) << 8 | (dw) << 12)

#define PATH_COPY	PATH(PORT_MEM0, W16, PORT_MEM1, W16)
#define PATH_FILL	PATH(PORT_PATTERN, W4, PORT_MEM1, W16)
#define PATH_TO_FLASH	PATH(PORT_MEM0, W16, PORT_PROGRAMMER, W4)

struct bdma_desc {
	struct virt_dma_desc vd;
	u16 path;
	u32 src;	/* an address, or the pattern of a fill */
	u32 dst;
	u32 len;
	u32 lines[4];	/* source width, pitch, destination width, pitch; none: all 0 */
};

struct bdma_chan {
	struct virt_dma_chan vc;
	void __iomem *regs;
	struct bdma_desc *running;
};

struct bdma {
	struct dma_device dd;
	struct bdma_chan ch[BDMA_CHANNELS];
};

static struct bdma_chan *to_bchan(struct dma_chan *c)
{
	return container_of(c, struct bdma_chan, vc.chan);
}

static void wr(struct bdma_chan *ch, unsigned int reg, u16 val)
{
	writew(val, ch->regs + reg * 4);
}

static void wr32(struct bdma_chan *ch, unsigned int reg, u32 val)
{
	wr(ch, reg, val);
	wr(ch, reg + 1, val >> 16);
}

/* under the channel's lock: the next issued descriptor, if the channel is idle */
static void bdma_start_next(struct bdma_chan *ch)
{
	struct virt_dma_desc *vd = vchan_next_desc(&ch->vc);
	struct bdma_desc *d;
	bool fill, lines;
	unsigned int i;

	if (ch->running || !vd)
		return;
	list_del(&vd->node);
	d = container_of(vd, struct bdma_desc, vd);
	ch->running = d;

	/* the start takes what the registers hold: they go in address order after the status is cleared */
	fill = d->path == PATH_FILL;
	lines = d->lines[0] || d->lines[2];
	wr(ch, REG_STATUS, ST_BUSY | ST_IRQ | ST_DONE);
	wr(ch, REG_PATH, d->path);
	wr(ch, REG_MODE, MODE_IRQ);
	wr32(ch, REG_SRC, fill ? 0 : d->src);
	wr32(ch, REG_DST, d->dst);
	wr32(ch, REG_LEN, d->len);
	if (fill)
		wr32(ch, REG_PATTERN, d->src);
	wr(ch, REG_LINES, lines);
	for (i = 0; lines && i < ARRAY_SIZE(d->lines); i++)
		wr32(ch, REG_LINE + 2 * i, d->lines[i]);
	wr(ch, REG_CTRL, CTRL_START);
}

static irqreturn_t bdma_irq(int irq, void *data)
{
	struct bdma_chan *ch = data;
	u16 st = readw(ch->regs + REG_STATUS * 4);

	if (!(st & (ST_IRQ | ST_DONE)))
		return IRQ_NONE;
	wr(ch, REG_MODE, 0);
	wr(ch, REG_STATUS, ST_IRQ | ST_DONE);

	spin_lock(&ch->vc.lock);
	if (ch->running) {
		vchan_cookie_complete(&ch->running->vd);
		ch->running = NULL;
	}
	bdma_start_next(ch);
	spin_unlock(&ch->vc.lock);
	return IRQ_HANDLED;
}

static struct bdma_desc *bdma_desc_new(u16 path, u32 src, u32 dst, size_t len)
{
	struct bdma_desc *d;

	if (!len || len > U32_MAX)
		return NULL;
	d = kzalloc(sizeof(*d), GFP_NOWAIT);
	if (!d)
		return NULL;
	d->path = path;
	d->src = src;
	d->dst = dst;
	d->len = len;
	return d;
}

static struct dma_async_tx_descriptor *bdma_prep(struct dma_chan *c, u16 path, u32 src, u32 dst, size_t len,
						 unsigned long flags)
{
	struct bdma_desc *d = bdma_desc_new(path, src, dst, len);

	return d ? vchan_tx_prep(&to_bchan(c)->vc, &d->vd, flags) : NULL;
}

static struct dma_async_tx_descriptor *bdma_prep_memcpy(struct dma_chan *c, dma_addr_t dst, dma_addr_t src,
							size_t len, unsigned long flags)
{
	return bdma_prep(c, PATH_COPY, src, dst, len, flags);
}

struct dma_async_tx_descriptor *mercury6_bdma_prep_fill(struct dma_chan *c, dma_addr_t dst, u32 pattern, size_t len,
							 unsigned long flags)
{
	if (c->device->device_prep_dma_memcpy != bdma_prep_memcpy)	/* not a channel of ours */
		return NULL;
	return bdma_prep(c, PATH_FILL, pattern, dst, len, flags);
}
EXPORT_SYMBOL_GPL(mercury6_bdma_prep_fill);

/* dmaengine's memset: the low byte of VALUE in every byte */
static struct dma_async_tx_descriptor *bdma_prep_memset(struct dma_chan *c, dma_addr_t dst, int value, size_t len,
							unsigned long flags)
{
	return mercury6_bdma_prep_fill(c, dst, (u8)value * 0x01010101u, len, flags);
}

/*
 * One side's lines, read from the template: a line ends where that side's gap follows a chunk; every line has one
 * width and one gap. A side without gaps is one run of bytes: width and pitch 0. False: the side is not made of
 * equal lines.
 */
static bool bdma_side_lines(struct dma_interleaved_template *t, bool dst, u32 *width, u32 *pitch)
{
	size_t pos = 0, end = 0, gap = 0;
	int i;

	*width = *pitch = 0;
	if (!(dst ? t->dst_sgl : t->src_sgl))
		return true;
	for (i = 0; i < t->frame_size; i++) {
		size_t g = dst ? dmaengine_get_dst_icg(t, &t->sgl[i]) : dmaengine_get_src_icg(t, &t->sgl[i]);

		pos += t->sgl[i].size;
		if (end && pos > end)
			return false;		/* a line end without its gap */
		if (!g) {
			if (pos == end)
				return false;
			continue;
		}
		if (!end) {
			*width = pos;
			gap = g;
		} else if (pos != end || g != gap) {
			return false;
		}
		end = pos + *width;
	}
	/* the next frame goes on where this one stopped: a frame of whole lines, or one frame */
	if (*width && t->numf > 1 && pos % *width)
		return false;
	if (*width && (*width > U32_MAX || *width + gap > U32_MAX))
		return false;
	if (*width)
		*pitch = *width + gap;
	return true;
}

/*
 * Lines of memory to lines of memory: BDMA reads lines of one width at one pitch and writes lines of another width
 * at another pitch, LEN bytes in all; the last line on either side may be a part of one.
 */
static struct dma_async_tx_descriptor *bdma_prep_interleaved(struct dma_chan *c, struct dma_interleaved_template *t,
							     unsigned long flags)
{
	struct bdma_desc *d;
	size_t len = 0;
	u32 l[4];
	int i;

	if (t->dir != DMA_MEM_TO_MEM || !t->src_inc || !t->dst_inc || !t->numf || !t->frame_size)
		return NULL;
	if (!bdma_side_lines(t, false, &l[0], &l[1]) || !bdma_side_lines(t, true, &l[2], &l[3]))
		return NULL;
	for (i = 0; i < t->frame_size; i++)
		len += t->sgl[i].size;
	if (len > U32_MAX / t->numf)
		return NULL;
	d = bdma_desc_new(PATH_COPY, t->src_start, t->dst_start, len * t->numf);
	if (!d)
		return NULL;
	/* a side of one run of bytes: one line of the whole length */
	if (l[0] || l[2]) {
		for (i = 0; i < 4; i += 2)
			if (!l[i])
				l[i] = l[i + 1] = d->len;
		memcpy(d->lines, l, sizeof(l));
	}
	return vchan_tx_prep(&to_bchan(c)->vc, &d->vd, flags);
}

/* memory to the flash programmer: one buffer; the programmer's port has no address */
static struct dma_async_tx_descriptor *bdma_prep_slave_sg(struct dma_chan *c, struct scatterlist *sgl,
							  unsigned int sg_len, enum dma_transfer_direction dir,
							  unsigned long flags, void *context)
{
	if (dir != DMA_MEM_TO_DEV || sg_len != 1)
		return NULL;
	return bdma_prep(c, PATH_TO_FLASH, sg_dma_address(sgl), 0, sg_dma_len(sgl), flags);
}

static int bdma_config(struct dma_chan *c, struct dma_slave_config *cfg)
{
	return 0;
}

static void bdma_issue_pending(struct dma_chan *c)
{
	struct bdma_chan *ch = to_bchan(c);
	unsigned long flags;

	spin_lock_irqsave(&ch->vc.lock, flags);
	if (vchan_issue_pending(&ch->vc))
		bdma_start_next(ch);
	spin_unlock_irqrestore(&ch->vc.lock, flags);
}

static int bdma_terminate_all(struct dma_chan *c)
{
	struct bdma_chan *ch = to_bchan(c);
	unsigned long flags;
	LIST_HEAD(head);

	spin_lock_irqsave(&ch->vc.lock, flags);
	if (ch->running) {
		wr(ch, REG_MODE, 0);
		wr(ch, REG_CTRL, CTRL_STOP);
		wr(ch, REG_STATUS, ST_BUSY | ST_IRQ | ST_DONE);
		vchan_terminate_vdesc(&ch->running->vd);
		ch->running = NULL;
	}
	vchan_get_all_descriptors(&ch->vc, &head);
	spin_unlock_irqrestore(&ch->vc.lock, flags);
	vchan_dma_desc_free_list(&ch->vc, &head);
	return 0;
}

static void bdma_synchronize(struct dma_chan *c)
{
	vchan_synchronize(&to_bchan(c)->vc);
}

static enum dma_status bdma_tx_status(struct dma_chan *c, dma_cookie_t cookie, struct dma_tx_state *state)
{
	return dma_cookie_status(c, cookie, state);
}

static void bdma_free_desc(struct virt_dma_desc *vd)
{
	kfree(container_of(vd, struct bdma_desc, vd));
}

static void bdma_free_chan_resources(struct dma_chan *c)
{
	vchan_free_chan_resources(&to_bchan(c)->vc);
}

static int bdma_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dma_device *dd;
	void __iomem *regs;
	struct clk *clk;
	struct bdma *b;
	int i, ret;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(regs))
		return PTR_ERR(regs);
	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	dd = &b->dd;
	dd->dev = dev;
	INIT_LIST_HEAD(&dd->channels);
	dma_cap_set(DMA_MEMCPY, dd->cap_mask);
	dma_cap_set(DMA_MEMSET, dd->cap_mask);
	dma_cap_set(DMA_INTERLEAVE, dd->cap_mask);
	dma_cap_set(DMA_SLAVE, dd->cap_mask);
	dd->directions = BIT(DMA_MEM_TO_DEV) | BIT(DMA_MEM_TO_MEM);
	dd->src_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_16_BYTES);
	dd->dst_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_4_BYTES);
	dd->residue_granularity = DMA_RESIDUE_GRANULARITY_DESCRIPTOR;
	/* 16-byte beats on the memory side: both ends and the length 16-byte aligned, as the boot loader keeps them */
	dd->copy_align = DMAENGINE_ALIGN_16_BYTES;
	dd->fill_align = DMAENGINE_ALIGN_16_BYTES;
	dd->device_prep_dma_memcpy = bdma_prep_memcpy;
	dd->device_prep_dma_memset = bdma_prep_memset;
	dd->device_prep_interleaved_dma = bdma_prep_interleaved;
	dd->device_prep_slave_sg = bdma_prep_slave_sg;
	dd->device_config = bdma_config;
	dd->device_issue_pending = bdma_issue_pending;
	dd->device_terminate_all = bdma_terminate_all;
	dd->device_synchronize = bdma_synchronize;
	dd->device_tx_status = bdma_tx_status;
	dd->device_free_chan_resources = bdma_free_chan_resources;

	for (i = 0; i < BDMA_CHANNELS; i++) {
		struct bdma_chan *ch = &b->ch[i];
		int irq = platform_get_irq(pdev, i);

		if (irq < 0)
			return irq;
		ch->regs = regs + i * BDMA_CH_STRIDE;
		wr(ch, REG_MODE, 0);
		wr(ch, REG_STATUS, ST_BUSY | ST_IRQ | ST_DONE);
		ret = devm_request_irq(dev, irq, bdma_irq, 0, dev_name(dev), ch);
		if (ret)
			return ret;
		ch->vc.desc_free = bdma_free_desc;
		vchan_init(&ch->vc, dd);
	}

	ret = dmaenginem_async_device_register(dd);
	if (ret)
		return ret;
	return of_dma_controller_register(dev->of_node, of_dma_xlate_by_chan_id, dd);
}

static void bdma_remove(struct platform_device *pdev)
{
	of_dma_controller_free(pdev->dev.of_node);
}

static const struct of_device_id bdma_of_match[] = {
	{ .compatible = "sstar,mercury6-bdma" },
	{ }
};
MODULE_DEVICE_TABLE(of, bdma_of_match);

static struct platform_driver bdma_driver = {
	.probe = bdma_probe,
	.remove = bdma_remove,
	.driver = {
		.name = "mercury6-bdma",
		.of_match_table = bdma_of_match,
	},
};
module_platform_driver(bdma_driver);

MODULE_DESCRIPTION("SigmaStar Mercury6 BDMA");
MODULE_LICENSE("GPL");
