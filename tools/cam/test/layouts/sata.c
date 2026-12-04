/* satacompare.py: the platform driver, the SCSI host template, libata's host, port, device and command, libahci's
 * host record (on 4.9 the module's own copy of it). */
#include "klayout.h"
#include <linux/platform_device.h>
#include <linux/libata.h>
#include <scsi/scsi_host.h>
#include <microcam-sata/sata_linux.h>

KL(PDEV_SIZE, sizeof(struct platform_device));
KL(PDEV_DEV_OFF, offsetof(struct platform_device, dev));
KL(DEV_PDATA_OFF, offsetof(struct device, platform_data));
KL(DEV_DRVDATA_OFF, offsetof(struct device, driver_data));
KL(DEV_OFNODE_OFF, offsetof(struct device, of_node));
KL(PDRV_PROBE, offsetof(struct platform_driver, probe));
KL(PDRV_REMOVE, offsetof(struct platform_driver, remove));
KL(PDRV_NAME, offsetof(struct platform_driver, driver.name));
KL(PDRV_OF_MATCH, offsetof(struct platform_driver, driver.of_match_table));
KL(PDRV_PM, offsetof(struct platform_driver, driver.pm));
KL(PM_SUSPEND, offsetof(struct dev_pm_ops, suspend));
KL(PM_RESUME, offsetof(struct dev_pm_ops, resume));
KL(OFID_COMPAT, offsetof(struct of_device_id, compatible));
KL(SHT_NAME, offsetof(struct scsi_host_template, name));
KL(SHT_PROC, offsetof(struct scsi_host_template, proc_name));
KL(SHT_CANQ, offsetof(struct scsi_host_template, can_queue));
KL(SHT_THIS_ID, offsetof(struct scsi_host_template, this_id));
KL(SHT_SG, offsetof(struct scsi_host_template, sg_tablesize));
KL(SHT_SG_PROT, offsetof(struct scsi_host_template, sg_prot_tablesize));
KL(SHT_MAX_SEC, offsetof(struct scsi_host_template, max_sectors));
KL(SHT_DMA_BND, offsetof(struct scsi_host_template, dma_boundary));
KL(PI_FLAGS, offsetof(struct ata_port_info, flags));
KL(PI_LFLAGS, offsetof(struct ata_port_info, link_flags));
KL(PI_PIO, offsetof(struct ata_port_info, pio_mask));
KL(PI_MWDMA, offsetof(struct ata_port_info, mwdma_mask));
KL(PI_UDMA, offsetof(struct ata_port_info, udma_mask));
KL(PI_OPS, offsetof(struct ata_port_info, port_ops));
KL(OPS_QC_PREP, offsetof(struct ata_port_operations, qc_prep));
KL(OPS_PORT_START, offsetof(struct ata_port_operations, port_start));
KL(OPS_HOST_STOP, offsetof(struct ata_port_operations, host_stop));
KL(OPS_INHERITS, offsetof(struct ata_port_operations, inherits));
KL(HOST_DEV_OFF, offsetof(struct ata_host, dev));
KL(HOST_NPORTS_OFF, offsetof(struct ata_host, n_ports));
KL(HOST_PRIV_OFF, offsetof(struct ata_host, private_data));
KL(HPRIV_SIZE, sizeof(struct ahci_host_priv));
KL(HPRIV_FLAGS_OFF, offsetof(struct ahci_host_priv, flags));
KL(HPRIV_MMIO_OFF, offsetof(struct ahci_host_priv, mmio));
KL(HPRIV_CAP_OFF, offsetof(struct ahci_host_priv, cap));
KL(HPRIV_PDATA_OFF, offsetof(struct ahci_host_priv, plat_data));
KL(AP_SIZE, sizeof(struct ata_port));
KL(AP_FLAGS_OFF, offsetof(struct ata_port, flags));
KL(AP_PORTNO_OFF, offsetof(struct ata_port, port_no));
KL(AP_HOST_OFF, offsetof(struct ata_port, host));
KL(AP_PRIV_OFF, offsetof(struct ata_port, private_data));
KL(DEV_LINK_OFF, offsetof(struct ata_device, link));
KL(DEV_CDBLEN_OFF, offsetof(struct ata_device, cdb_len));
KL(LINK_PMP_OFF, offsetof(struct ata_link, pmp));
KL(QC_AP_OFF, offsetof(struct ata_queued_cmd, ap));
KL(QC_TF_FLAGS_OFF, offsetof(struct ata_queued_cmd, tf.flags));
KL(QC_TF_PROT_OFF, offsetof(struct ata_queued_cmd, tf.protocol));
KL(QC_CDB_OFF, offsetof(struct ata_queued_cmd, cdb));
KL(QC_FLAGS_OFF, offsetof(struct ata_queued_cmd, flags));
KL(QC_SG_OFF, offsetof(struct ata_queued_cmd, sg));
KL(HPRIV_CLKS_OFF, offsetof(struct ahci_host_priv, clks));
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
KL(HPRIV_NCLKS_OFF, -1);	/* 4.9: clks[] ends at its first NULL */
#else
KL(HPRIV_NCLKS_OFF, offsetof(struct ahci_host_priv, n_clks));	/* 7.3: clks a clk_bulk_data array */
#endif
