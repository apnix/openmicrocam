// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sata — on the 4.9 kernel only (Kbuild): libahci's DMA areas in the bus addresses the
 * SATA master sees, as sata_linux.h says.
 */
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/scatterlist.h>
#include <linux/dma-mapping.h>

#include "sata.h"

/*
 * The SATA master sees DRAM at its MIU address, not at the CPU's physical one. libahci's own
 * port_start and qc_prep give it physical addresses, so these two are ours; the layout of a
 * port's area (command list, received FISes, 32 command tables) is the one libahci's other
 * operations index.
 */
#define CMD_LIST	(32 * 32)
#define FIS_AREA	256
#define TBL_HDR		0x80
#define TBL_SIZE	(TBL_HDR + 168 * 16)

static dma_addr_t bus(dma_addr_t a)
{
	return Chip_Phys_to_MIU(a);
}

int sata_port_start(struct ata_port *ap)
{
	struct device *dev = ap->host->dev;
	struct ahci_host_priv *hp = ap->host->private_data;
	struct ahci_port_priv *pp;
	size_t fis;
	dma_addr_t dma;
	void *mem;

	BUILD_BUG_ON(sizeof(struct ahci_port_priv) != 0x180);
	BUILD_BUG_ON(offsetof(struct ahci_port_priv, irq_desc) != 0x17c);
	BUILD_BUG_ON(offsetof(struct ahci_host_priv, plat_data) != 0x5c);

	pp = devm_kzalloc(dev, sizeof(*pp), GFP_KERNEL);
	if (!pp)
		return -ENOMEM;
	if (ap->host->n_ports > 1) {
		pp->irq_desc = devm_kzalloc(dev, 8, GFP_KERNEL);
		if (!pp->irq_desc) {
			devm_kfree(dev, pp);
			return -ENOMEM;
		}
		snprintf(pp->irq_desc, 8, "%s%d", dev_driver_string(dev), ap->port_no);
	}

	/* FIS-based switching: a FIS area for each of 16 port-multiplier devices */
	if ((hp->cap & HOST_CAP_FBS) && sata_pmp_supported(ap)) {
		u32 cmd = readl(hp->mmio + 0x100 + ap->port_no * 0x80 + PORT_CMD);

		if (cmd & PORT_CMD_FBSCP) {
			pp->fbs_supported = true;
		} else if (hp->flags & AHCI_HFLAG_YES_FBS) {
			dev_info(dev, "port %d: FBS taken as supported\n", ap->port_no);
			pp->fbs_supported = true;
		} else {
			dev_warn(dev, "port %d: no FBS\n", ap->port_no);
		}
	}
	fis = pp->fbs_supported ? 16 * FIS_AREA : FIS_AREA;

	mem = dmam_alloc_coherent(dev, CMD_LIST + fis + 32 * TBL_SIZE, &dma, GFP_KERNEL);
	if (!mem)
		return -ENOMEM;
	memset(mem, 0, CMD_LIST + fis + 32 * TBL_SIZE);
	dma = bus(dma);
	pp->cmd_slot = mem;
	pp->cmd_slot_dma = dma;
	pp->rx_fis = mem + CMD_LIST;
	pp->rx_fis_dma = dma + CMD_LIST;
	pp->cmd_tbl = mem + CMD_LIST + fis;
	pp->cmd_tbl_dma = dma + CMD_LIST + fis;
	pp->intr_mask = DEF_PORT_IRQ;

	ap->private_data = pp;
	return ahci_port_resume(ap);
}

/* A command's table: the FIS, the ATAPI packet, the scatter list in bus addresses; then its slot. */
void sata_qc_prep(struct ata_queued_cmd *qc)
{
	struct ahci_port_priv *pp = qc->ap->private_data;
	u8 *tbl = pp->cmd_tbl + qc->tag * TBL_SIZE;
	struct ahci_sg *prd = (struct ahci_sg *)(tbl + TBL_HDR);
	unsigned int pmp = qc->dev->link->pmp, n = 0, i;
	bool atapi = ata_is_atapi(qc->tf.protocol);
	struct scatterlist *sg;
	u32 opts;

	ata_tf_to_fis(&qc->tf, pmp, 1, tbl);
	if (atapi) {
		memset(tbl + AHCI_CMD_TBL_CDB, 0, 32);
		memcpy(tbl + AHCI_CMD_TBL_CDB, qc->cdb, qc->dev->cdb_len);
	}
	if (qc->flags & ATA_QCFLAG_DMAMAP) {
		for_each_sg(qc->sg, sg, qc->n_elem, i) {
			prd[n].addr = cpu_to_le32(bus(sg_dma_address(sg)));
			prd[n].addr_hi = 0;
			prd[n].flags_size = cpu_to_le32(sg_dma_len(sg) - 1);
			n++;
		}
	}
	opts = 5 | pmp << 12 | n << 16;			/* the FIS is 5 dwords */
	if (qc->tf.flags & ATA_TFLAG_WRITE)
		opts |= AHCI_CMD_WRITE;
	if (atapi)
		opts |= AHCI_CMD_ATAPI | AHCI_CMD_PREFETCH;
	ahci_fill_cmd_slot(pp, qc->tag, opts);
}
