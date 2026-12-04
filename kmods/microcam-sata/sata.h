// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sata — shared definitions of the host part (sata_host.c) and the PHY part (sata_phy.c).
 * The hardware: docs/firmware/components/kernel-drivers.md §5.2.
 */
#ifndef MICROCAM_SATA_H
#define MICROCAM_SATA_H

#include <linux/types.h>
#include <linux/io.h>
#include <linux/timer.h>
#include <linux/libata.h>

struct ahci_host_priv;

#include "sata_linux.h"

/* The camera's /sys/class/mstar, the vendor's msys driver's. */
struct class *msys_get_sysfs_class(void);

/*
 * What hpriv->plat_data points to. The kernel's own SATA hooks (ahci_port_apply_hd_link,
 * ahci_port_phy_fsm_reset, ss_sata_ssc_enable) read the four fields from hd_link on at these
 * offsets; the rest is ours.
 */
struct sata_dev {
	struct device *dev;		/* 0x00 */
	void __iomem *hba;		/* 0x04: AHCI global registers */
	void __iomem *port;		/* 0x08: port 0 registers (DT "ahci_port0") */
	void __iomem *misc;		/* 0x0c: SATA_MISC bank (DT "ahci_misc") */
	struct device *ctl;		/* 0x10: /sys/class/mstar/sstar_sata */
	dev_t ctl_region;		/* 0x14 */
	u32 phy_setting;		/* 0x18: DT phy_setting, PHY-D 0x12; 0 = 0x4200 */
	struct ahci_host_priv *hp;	/* 0x1c: libahci's resources; it owns the DT clocks */
	bool powered;			/* 0x20 */
	u32 hd_link;			/* 0x24: the speed the link votes chose, 0 = none */
	u32 phy_mode;			/* 0x28: the DT phy_mode, 0..2 = Gen1..Gen3 */
	u32 first_oob;			/* 0x2c */
	bool ssc;			/* 0x30: DT ssc_mode != 0 */
};

/* The PHY's signal settings the control files show and change. */
struct sata_signal {
	u32 gen;		/* test pattern generation: 0, 1, 2 = 1.5, 3.0, 6.0 Gbit/s */
	bool pattern_set;	/* the cts_pattern file was written */
	u32 pattern;		/* CTS pattern: HFTP, MFTP, LFTP, LBP, SSOP */
	bool level_set;		/* the de_emphasis file was written */
	u32 level;		/* amplitude 0.4 .. 1.1 V in 0.1 V steps */
	u32 deemph;		/* 1: Gen3 de-emphasis, 0: amplitude only */
	u32 db;			/* de-emphasis -1.5, -2.5, -3.5 dB */
};

extern struct sata_signal sata_sig;
extern u32 sata_votes[4];

int sata_start(struct sata_dev *sd);
void sata_stop(void *data);
u32 sata_vote_speed(struct sata_dev *sd);
void sata_set_gen(u32 gen);
void sata_set_level(void);
void sata_set_pattern(void);
void sata_apply_dt_signal(const u32 vpp[2], const u32 deemph[3]);

#endif
