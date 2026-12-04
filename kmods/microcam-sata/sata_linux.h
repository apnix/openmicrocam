// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sata — the border with Linux: what differs between the stock 4.9.227 kernel and the
 * current one (7.3) is said here and nowhere else.
 */
#ifndef MICROCAM_SATA_LINUX_H
#define MICROCAM_SATA_LINUX_H

#include <linux/version.h>
#include <linux/platform_device.h>
#include <linux/ahci_platform.h>
#include <microcam_linux.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

/*
 * The libahci structures this driver fills, laid out as the camera's 4.9.227 kernel has them
 * (drivers/ata/ahci.h is not in its module build tree). Only the fields we touch are named.
 */
struct ahci_cmd_hdr {
	__le32 opts, status, tbl_addr, tbl_addr_hi, reserved[4];
};

struct ahci_sg {
	__le32 addr, addr_hi, reserved, flags_size;
};

struct ahci_em_priv {
	enum sw_activity blink_policy;
	struct timer_list timer;
	unsigned long saved_activity, activity, led_state;
};

struct ahci_port_priv {
	struct ata_link *active_link;
	struct ahci_cmd_hdr *cmd_slot;
	dma_addr_t cmd_slot_dma;
	void *cmd_tbl;
	dma_addr_t cmd_tbl_dma;
	void *rx_fis;
	dma_addr_t rx_fis_dma;
	unsigned int ncq_saw_d2h:1, ncq_saw_dmas:1, ncq_saw_sdb:1;
	spinlock_t lock;
	u32 intr_mask;
	bool fbs_supported, fbs_enabled;
	int fbs_last_dev;
	struct ahci_em_priv em_priv[8];
	char *irq_desc;
};

struct ahci_host_priv {
	unsigned int flags;
	u32 force_port_map, mask_port_map;
	void __iomem *mmio;
	u32 cap, cap2, version, port_map;
	u32 saved_cap, saved_cap2, saved_port_map;
	u32 em_loc, em_buf_sz, em_msg_type;
	bool got_runtime_pm;
	struct clk *clks[5];
	struct regulator **target_pwrs;
	struct phy **phys;
	unsigned int nports;
	void *plat_data;
	unsigned int irq;
	void (*start_engine)(struct ata_port *ap);
	irqreturn_t (*irq_handler)(int irq, void *dev_instance);
	int (*get_irq_vector)(struct ata_host *host, int port);
};

/* The AHCI values this driver uses (the AHCI 1.3 register layout, libahci's flags). */
enum {
	HOST_CAP_FBS		= BIT(16),
	PORT_CMD		= 0x18,
	PORT_CMD_FBSCP		= BIT(22),
	DEF_PORT_IRQ		= BIT(30) | BIT(29) | BIT(28) | BIT(27) | BIT(23) | BIT(22) |
				  BIT(6) | BIT(5) | BIT(4) | BIT(3) | BIT(2) | BIT(1) | BIT(0),
	AHCI_HFLAG_YES_FBS	= BIT(14),
	AHCI_CMD_TBL_CDB	= 0x40,
	AHCI_CMD_ATAPI		= BIT(5),
	AHCI_CMD_WRITE		= BIT(6),
	AHCI_CMD_PREFETCH	= BIT(7),
};

extern struct ata_port_operations ahci_platform_ops;
extern struct device_attribute *ahci_shost_attrs[];
extern struct device_attribute *ahci_sdev_attrs[];
void ahci_fill_cmd_slot(struct ahci_port_priv *pp, unsigned int tag, u32 opts);
int ahci_port_resume(struct ata_port *ap);
phys_addr_t Chip_Phys_to_MIU(phys_addr_t phys);
/*
 * 4.9's DMA API gives the CPU's physical addresses, which the SATA master does not see: libahci's
 * DMA areas are laid out by our own port_start and qc_prep in bus addresses (sata_miu.c).
 */
int sata_port_start(struct ata_port *ap);
void sata_qc_prep(struct ata_queued_cmd *qc);
#define SATA_MIU_OPS		.qc_prep = sata_qc_prep, .port_start = sata_port_start,

/* The host's sysfs files were lists of attributes. */
#define SATA_SHT_FILES		.shost_attrs = ahci_shost_attrs, .sdev_attrs = ahci_sdev_attrs

#define sata_get_resources(pdev)	ahci_platform_get_resources(pdev)
/* libahci's DT clocks, NULL past the last. */
#define sata_clock(hp, i)	((i) < ARRAY_SIZE((hp)->clks) ? (hp)->clks[i] : NULL)
#define SATA_REMOVE_RET		int
#define sata_remove_one(pdev)	return ata_platform_remove_one(pdev)

#else

#include "ahci.h"

/* The soc bus's dma-ranges make the DMA API give bus addresses: libahci's own DMA areas serve. */
#define SATA_MIU_OPS

#define SATA_SHT_FILES		.shost_groups = ahci_shost_groups, .sdev_groups = ahci_sdev_groups

#define sata_get_resources(pdev)	ahci_platform_get_resources(pdev, 0)
#define sata_clock(hp, i)	((i) < (hp)->n_clks ? (hp)->clks[i].clk : NULL)
#define SATA_REMOVE_RET		void
#define sata_remove_one(pdev)	ata_platform_remove_one(pdev)

#endif

#endif
