// SPDX-License-Identifier: GPL-2.0
/*
 * The SPI NOR flash of the SigmaStar SSC8836 (Mercury6) as an SPI memory controller for the spi-nor core.
 *
 * Two parts of the SoC reach the flash: the serial programmer in the PM domain, which sends one to three short SPI
 * commands with a few bytes out and in, and the read window at 0x14000000, through which the flash reads like memory
 * once the read command is chosen. Commands go through the programmer; the read path is the window. A page is more than
 * the programmer's registers hold: its bytes come from the programmer's outside buffer, which BDMA fills from a DMA
 * buffer while the programmer sends write enable, the page program and the status reads until the flash is done.
 *
 * Which partition may be written is the partition parser's (drivers/mtd/parsers/mxp.c), not the controller's.
 *
 * Registers (docs/firmware/components/kernel-platform.md §9.1, §9.2): 16-bit registers at 4-byte steps.
 */
#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mtd/spi-nor.h>
#include <linux/platform_device.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>

/* the programmer: bytes out at 0x60.., bytes in at 0x65.., two bytes per register, the low one first */
#define PRG_OUT		0x60
#define PRG_OUT_MAX	15	/* bytes of the first command: a 4-bit count */
#define PRG_IN		0x65
#define PRG_IN_MAX	10
#define PRG_OUT_COUNT	0x6a	/* bits 3:0 first command, 7:4 second, 11:8 third */
#define PRG_IN_COUNT	0x6b
#define PRG_CTRL	0x6c
#define  PRG_CTRL_ON	(BIT(0) | BIT(1) | BIT(2))	/* enable, out of reset, done flag; one command */
#define  PRG_CTRL_THREE	(BIT(15) | BIT(14))		/* the second and the third command on */
#define  PRG_CTRL_POLL	(BIT(13) | 2 << 11)		/* the third is the status command, sent until not busy */
#define PRG_GO		0x6d
#define PRG_DONE	0x6e
#define PRG_DONE_CLEAR	0x6f
#define PRG_EXT_LEN	0x78	/* the bytes the outside buffer gives */
#define PRG_EXT		0x79	/* bits 7:0 the out byte it stands in for, 11:8 its mode, bit 12 on */
#define  PRG_EXT_ON	(1 << 8 | BIT(12))
/* the window's read command, in the bank after the programmer's */
#define WIN_READ	0x72
#define  WIN_READ_MASK	GENMASK(3, 0)
#define  WIN_READ_03	0x0
#define  WIN_READ_0B	0x1
/* the serial interface of the RIU: a key that gives the flash pins to the window (not to its own byte engine) */
#define SIF_KEY		0x00
#define  SIF_KEY_WINDOW	0x5555

#define PRG_TIMEOUT_US	100000
#define PAGE_BYTES	256

struct m6flash {
	void __iomem *prg;
	void __iomem *win_ctl;
	void __iomem *sif;
	void __iomem *win;
	resource_size_t win_size;
	struct dma_chan *dma;
	u8 *page;		/* the DMA buffer a page is programmed from */
	dma_addr_t page_dma;
};

static u16 rd(void __iomem *base, unsigned int reg)
{
	return readw(base + reg * 4);
}

static void wr(void __iomem *base, unsigned int reg, u16 val)
{
	writew(val, base + reg * 4);
}

/* byte i of a byte-wide buffer laid over 16-bit registers from FIRST */
static void put_byte(void __iomem *base, unsigned int first, unsigned int i, u8 b)
{
	unsigned int reg = first + i / 2;
	u16 v = rd(base, reg);

	v = i & 1 ? (v & 0x00ff) | b << 8 : (v & 0xff00) | b;
	wr(base, reg, v);
}

static u8 get_byte(void __iomem *base, unsigned int first, unsigned int i)
{
	return rd(base, first + i / 2) >> (i & 1 ? 8 : 0);
}

static unsigned int op_head(const struct spi_mem_op *op)
{
	return op->cmd.nbytes + op->addr.nbytes + op->dummy.nbytes;
}

static bool m6flash_supports_op(struct spi_mem *mem, const struct spi_mem_op *op)
{
	if (!spi_mem_default_supports_op(mem, op))
		return false;
	if (op->cmd.nbytes != 1 || op_head(op) > PRG_OUT_MAX)
		return false;
	return op->data.dir != SPI_MEM_DATA_OUT || op_head(op) < PRG_OUT_MAX;
}

static int m6flash_adjust_op_size(struct spi_mem *mem, struct spi_mem_op *op)
{
	unsigned int room = op->data.dir == SPI_MEM_DATA_IN ? PRG_IN_MAX : PRG_OUT_MAX - op_head(op);

	if (op->data.nbytes > room)
		op->data.nbytes = room;
	return 0;
}

/* the command's opcode, address and dummy bytes from out byte N on; returns the byte after them */
static unsigned int put_head(struct m6flash *f, unsigned int n, const struct spi_mem_op *op)
{
	unsigned int i;

	put_byte(f->prg, PRG_OUT, n++, op->cmd.opcode);
	for (i = op->addr.nbytes; i--; )
		put_byte(f->prg, PRG_OUT, n++, op->addr.val >> (8 * i));
	for (i = 0; i < op->dummy.nbytes; i++)
		put_byte(f->prg, PRG_OUT, n++, 0);
	return n;
}

static int m6flash_go(struct m6flash *f, u16 ctrl)
{
	u16 done;
	int ret;

	wr(f->prg, PRG_CTRL, ctrl);
	wr(f->prg, PRG_GO, 1);
	ret = readw_poll_timeout(f->prg + PRG_DONE * 4, done, done & 1, 0, PRG_TIMEOUT_US);
	wr(f->prg, PRG_DONE_CLEAR, 1);
	return ret;
}

/* one command through the programmer: the head and any bytes out, then the bytes in */
static int m6flash_exec_op(struct spi_mem *mem, const struct spi_mem_op *op)
{
	struct m6flash *f = spi_controller_get_devdata(mem->spi->controller);
	bool out = op->data.dir == SPI_MEM_DATA_OUT;
	unsigned int n, i;
	int ret;

	if (op_head(op) + (out ? op->data.nbytes : 0) > PRG_OUT_MAX ||
	    (!out && op->data.nbytes > PRG_IN_MAX))
		return -EINVAL;

	n = put_head(f, 0, op);
	for (i = 0; out && i < op->data.nbytes; i++)
		put_byte(f->prg, PRG_OUT, n++, ((const u8 *)op->data.buf.out)[i]);

	wr(f->prg, PRG_OUT_COUNT, n);
	wr(f->prg, PRG_IN_COUNT, out ? 0 : op->data.nbytes);
	ret = m6flash_go(f, PRG_CTRL_ON);
	if (ret || op->data.dir != SPI_MEM_DATA_IN)
		return ret;

	for (i = 0; i < op->data.nbytes; i++)
		((u8 *)op->data.buf.in)[i] = get_byte(f->prg, PRG_IN, i);
	return 0;
}

/* the window serves reads with a 3-byte address, by READ (0x03) or by FAST_READ (0x0B, one dummy byte) */
static int m6flash_dirmap_create(struct spi_mem_dirmap_desc *desc)
{
	struct m6flash *f = spi_controller_get_devdata(desc->mem->spi->controller);
	const struct spi_mem_op *op = desc->info.op_tmpl;
	u16 mode;

	/* a page program by BDMA: the page program command (0x02) with a 3-byte address */
	if (op->data.dir == SPI_MEM_DATA_OUT)
		return op->cmd.opcode == 0x02 && op->addr.nbytes == 3 && !op->dummy.nbytes ?
			0 : -EOPNOTSUPP;
	if (op->data.dir != SPI_MEM_DATA_IN || op->addr.nbytes != 3 ||
	    desc->info.offset + desc->info.length > f->win_size)
		return -EOPNOTSUPP;
	if (op->cmd.opcode == 0x03 && !op->dummy.nbytes)
		mode = WIN_READ_03;
	else if (op->cmd.opcode == 0x0b && op->dummy.nbytes == 1)
		mode = WIN_READ_0B;
	else
		return -EOPNOTSUPP;

	wr(f->sif, SIF_KEY, SIF_KEY_WINDOW);
	wr(f->win_ctl, WIN_READ, (rd(f->win_ctl, WIN_READ) & ~WIN_READ_MASK) | mode);
	return 0;
}

static ssize_t m6flash_dirmap_read(struct spi_mem_dirmap_desc *desc, u64 offs, size_t len, void *buf)
{
	struct m6flash *f = spi_controller_get_devdata(desc->mem->spi->controller);

	memcpy_fromio(buf, f->win + desc->info.offset + offs, len);
	return len;
}

static void m6flash_page_sent(void *done)
{
	complete(done);
}

/*
 * Up to the end of the page OFFS is in: BDMA is set to give the bytes and waits; the programmer sends write enable,
 * the page program, whose data the outside buffer gives in place of the out byte after its head, and the status
 * command until the flash is no longer busy.
 */
static ssize_t m6flash_dirmap_write(struct spi_mem_dirmap_desc *desc, u64 offs, size_t len, const void *buf)
{
	struct m6flash *f = spi_controller_get_devdata(desc->mem->spi->controller);
	struct spi_mem_op pp = *desc->info.op_tmpl;
	DECLARE_COMPLETION_ONSTACK(sent);
	struct dma_async_tx_descriptor *tx;
	unsigned int data;
	int ret;

	pp.addr.val = desc->info.offset + offs;
	if (pp.addr.val >> 24)
		return -EINVAL;
	len = min_t(size_t, len, PAGE_BYTES - pp.addr.val % PAGE_BYTES);
	memcpy(f->page, buf, len);

	tx = dmaengine_prep_slave_single(f->dma, f->page_dma, len, DMA_MEM_TO_DEV, DMA_PREP_INTERRUPT);
	if (!tx)
		return -EIO;
	tx->callback = m6flash_page_sent;
	tx->callback_param = &sent;
	if (dma_submit_error(dmaengine_submit(tx)))
		return -EIO;
	dma_async_issue_pending(f->dma);

	put_byte(f->prg, PRG_OUT, 0, SPINOR_OP_WREN);
	data = put_head(f, 1, &pp);
	put_byte(f->prg, PRG_OUT, data + 1, SPINOR_OP_RDSR);
	wr(f->prg, PRG_OUT_COUNT, 1 | data << 4 | 1 << 8);
	wr(f->prg, PRG_IN_COUNT, 1 << 8);
	wr(f->prg, PRG_EXT_LEN, len);
	wr(f->prg, PRG_EXT, PRG_EXT_ON | data);
	ret = m6flash_go(f, PRG_CTRL_ON | PRG_CTRL_THREE | PRG_CTRL_POLL);
	if (!wait_for_completion_timeout(&sent, usecs_to_jiffies(PRG_TIMEOUT_US)) && !ret)
		ret = -ETIMEDOUT;
	wr(f->prg, PRG_EXT_LEN, 0);
	wr(f->prg, PRG_EXT, 0);
	if (ret) {
		dmaengine_terminate_sync(f->dma);
		return ret;
	}
	return len;
}

static const struct spi_controller_mem_ops m6flash_mem_ops = {
	.supports_op = m6flash_supports_op,
	.adjust_op_size = m6flash_adjust_op_size,
	.exec_op = m6flash_exec_op,
	.dirmap_create = m6flash_dirmap_create,
	.dirmap_read = m6flash_dirmap_read,
	.dirmap_write = m6flash_dirmap_write,
};

static void m6flash_free_page(void *data)
{
	struct m6flash *f = data;

	dma_free_coherent(f->dma->device->dev, PAGE_BYTES, f->page, f->page_dma);
}

/* BDMA's channel and the page buffer, in memory its device reaches */
static int m6flash_get_dma(struct device *dev, struct m6flash *f)
{
	struct dma_chan *chan = devm_dma_request_chan(dev, "page");

	if (IS_ERR(chan))
		return PTR_ERR(chan);
	f->page = dma_alloc_coherent(chan->device->dev, PAGE_BYTES, &f->page_dma, GFP_KERNEL);
	if (!f->page)
		return -ENOMEM;
	f->dma = chan;
	return devm_add_action_or_reset(dev, m6flash_free_page, f);
}

static int m6flash_probe(struct platform_device *pdev)
{
	struct spi_controller *ctlr;
	struct resource *res;
	struct m6flash *f;
	int ret;

	ctlr = devm_spi_alloc_host(&pdev->dev, sizeof(*f));
	if (!ctlr)
		return -ENOMEM;
	f = spi_controller_get_devdata(ctlr);

	f->prg = devm_platform_ioremap_resource_byname(pdev, "programmer");
	if (IS_ERR(f->prg))
		return PTR_ERR(f->prg);
	f->win_ctl = devm_platform_ioremap_resource_byname(pdev, "window-control");
	if (IS_ERR(f->win_ctl))
		return PTR_ERR(f->win_ctl);
	f->sif = devm_platform_ioremap_resource_byname(pdev, "serial-interface");
	if (IS_ERR(f->sif))
		return PTR_ERR(f->sif);
	f->win = devm_platform_get_and_ioremap_resource(pdev, 3, &res);
	if (IS_ERR(f->win))
		return PTR_ERR(f->win);
	f->win_size = resource_size(res);
	ret = m6flash_get_dma(&pdev->dev, f);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "BDMA\n");

	ctlr->dev.of_node = pdev->dev.of_node;
	ctlr->bus_num = -1;
	ctlr->num_chipselect = 1;
	ctlr->mode_bits = 0;
	ctlr->mem_ops = &m6flash_mem_ops;
	return devm_spi_register_controller(&pdev->dev, ctlr);
}

static const struct of_device_id m6flash_of_match[] = {
	{ .compatible = "sstar,mercury6-flash" },
	{ }
};
MODULE_DEVICE_TABLE(of, m6flash_of_match);

static struct platform_driver m6flash_driver = {
	.probe = m6flash_probe,
	.driver = {
		.name = "mercury6-flash",
		.of_match_table = m6flash_of_match,
	},
};
module_platform_driver(m6flash_driver);

MODULE_DESCRIPTION("SigmaStar Mercury6 SPI NOR flash controller");
MODULE_LICENSE("GPL");
