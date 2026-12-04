/* sdmmccompare.py: the platform device and driver, the power management ops, the MMC host, its ops, requests,
 * commands, data and scatterlists, the card's state, the sysfs attributes, an interrupt's chip. */
#include "klayout.h"
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mmc/card.h>
#include <linux/mmc/core.h>
#include <linux/mmc/host.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/sysfs.h>

KL(SZ_PLATFORM_DEV, sizeof(struct platform_device));
KL(PDEV_DEV, offsetof(struct platform_device, dev));
KL(DEV_KOBJ, offsetof(struct device, kobj));
KL(DEV_DRVDATA, offsetof(struct device, driver_data));
KL(DEV_OF_NODE, offsetof(struct device, of_node));

KL(PDRV_PROBE, offsetof(struct platform_driver, probe));
KL(PDRV_REMOVE, offsetof(struct platform_driver, remove));
KL(PDRV_DRIVER, offsetof(struct platform_driver, driver));
KL(DRV_NAME, offsetof(struct device_driver, name));
KL(DRV_OF_MATCH, offsetof(struct device_driver, of_match_table));
KL(DRV_PM, offsetof(struct device_driver, pm));
KL(OF_COMPAT, offsetof(struct of_device_id, compatible));
KL(PM_PREPARE, offsetof(struct dev_pm_ops, prepare));
KL(PM_COMPLETE, offsetof(struct dev_pm_ops, complete));
KL(PM_SUSPEND, offsetof(struct dev_pm_ops, suspend));
KL(PM_RESUME, offsetof(struct dev_pm_ops, resume));
KL(PM_RT_SUSPEND, offsetof(struct dev_pm_ops, runtime_suspend));
KL(PM_RT_RESUME, offsetof(struct dev_pm_ops, runtime_resume));

KL(SZ_MMC_HOST, sizeof(struct mmc_host));
KL(MMC_OPS, offsetof(struct mmc_host, ops));
KL(MMC_F_MIN, offsetof(struct mmc_host, f_min));
KL(MMC_F_MAX, offsetof(struct mmc_host, f_max));
KL(MMC_OCR, offsetof(struct mmc_host, ocr_avail));
KL(MMC_CAPS, offsetof(struct mmc_host, caps));
KL(MMC_CAPS2, offsetof(struct mmc_host, caps2));
KL(MMC_MAX_SEG_SIZE, offsetof(struct mmc_host, max_seg_size));
KL(MMC_MAX_SEGS, offsetof(struct mmc_host, max_segs));
KL(MMC_MAX_REQ_SIZE, offsetof(struct mmc_host, max_req_size));
KL(MMC_MAX_BLK_SIZE, offsetof(struct mmc_host, max_blk_size));
KL(MMC_MAX_BLK_COUNT, offsetof(struct mmc_host, max_blk_count));
KL(MMC_IOS, offsetof(struct mmc_host, ios));
KL(IOS_CLOCK, offsetof(struct mmc_ios, clock));
KL(IOS_POWER_MODE, offsetof(struct mmc_ios, power_mode));
KL(IOS_BUS_WIDTH, offsetof(struct mmc_ios, bus_width));
KL(IOS_TIMING, offsetof(struct mmc_ios, timing));
KL(IOS_SIGNAL_VOLTAGE, offsetof(struct mmc_ios, signal_voltage));
KL(MMC_CARD, offsetof(struct mmc_host, card));
KL(MMC_SDIO_THREAD, offsetof(struct mmc_host, sdio_irq_thread));
KL(MMC_SDIO_PENDING, offsetof(struct mmc_host, sdio_irq_pending));
KL(CARD_STATE, offsetof(struct mmc_card, state));

KL(OPS_REQUEST, offsetof(struct mmc_host_ops, request));
KL(OPS_SET_IOS, offsetof(struct mmc_host_ops, set_ios));
KL(OPS_GET_RO, offsetof(struct mmc_host_ops, get_ro));
KL(OPS_GET_CD, offsetof(struct mmc_host_ops, get_cd));
KL(OPS_ENABLE_SDIO_IRQ, offsetof(struct mmc_host_ops, enable_sdio_irq));
KL(OPS_START_SIG_VOLT, offsetof(struct mmc_host_ops, start_signal_voltage_switch));
KL(OPS_EXEC_TUNING, offsetof(struct mmc_host_ops, execute_tuning));

KL(ATTR_GRP_ATTRS, offsetof(struct attribute_group, attrs));
KL(DEV_ATTR_NAME, offsetof(struct device_attribute, attr.name));
KL(DEV_ATTR_MODE, offsetof(struct device_attribute, attr.mode));
KL(DEV_ATTR_SHOW, offsetof(struct device_attribute, show));
KL(DEV_ATTR_STORE, offsetof(struct device_attribute, store));

KL(MRQ_CMD, offsetof(struct mmc_request, cmd));
KL(MRQ_DATA, offsetof(struct mmc_request, data));
KL(MRQ_STOP, offsetof(struct mmc_request, stop));
KL(CMD_OPCODE, offsetof(struct mmc_command, opcode));
KL(CMD_ARG, offsetof(struct mmc_command, arg));
KL(CMD_RESP, offsetof(struct mmc_command, resp));
KL(CMD_FLAGS, offsetof(struct mmc_command, flags));
KL(CMD_ERROR, offsetof(struct mmc_command, error));
KL(DATA_BLKSZ, offsetof(struct mmc_data, blksz));
KL(DATA_BLOCKS, offsetof(struct mmc_data, blocks));
KL(DATA_ERROR, offsetof(struct mmc_data, error));
KL(DATA_FLAGS, offsetof(struct mmc_data, flags));
KL(DATA_XFERED, offsetof(struct mmc_data, bytes_xfered));
KL(DATA_SG_LEN, offsetof(struct mmc_data, sg_len));
KL(DATA_SG, offsetof(struct mmc_data, sg));
KL(SZ_SG, sizeof(struct scatterlist));
KL(SG_PAGE_LINK, offsetof(struct scatterlist, page_link));
KL(SG_OFFSET, offsetof(struct scatterlist, offset));
KL(SG_LENGTH, offsetof(struct scatterlist, length));
KL(SG_DMA_ADDR, offsetof(struct scatterlist, dma_address));
KL(SZ_DMA_ADDR, sizeof(dma_addr_t));

KL(SZ_IRQ_DATA, sizeof(struct irq_data));
KL(IRQ_DATA_CHIP, offsetof(struct irq_data, chip));
KL(SZ_IRQ_CHIP, sizeof(struct irq_chip));
KL(IRQ_CHIP_ACK, offsetof(struct irq_chip, irq_ack));
#ifdef IRQF_COND_ONESHOT
KL(IRQF_COND_ONESHOT, IRQF_COND_ONESHOT);
#else
KL(IRQF_COND_ONESHOT, 0);
#endif

/* The host's capability bits by name: their positions moved between the kernels. A name the kernel lacks is 0. */
KL(MMC_CAP_4_BIT_DATA, MMC_CAP_4_BIT_DATA);
KL(MMC_CAP_MMC_HIGHSPEED, MMC_CAP_MMC_HIGHSPEED);
KL(MMC_CAP_SD_HIGHSPEED, MMC_CAP_SD_HIGHSPEED);
KL(MMC_CAP_SDIO_IRQ, MMC_CAP_SDIO_IRQ);
KL(MMC_CAP_NEEDS_POLL, MMC_CAP_NEEDS_POLL);
KL(MMC_CAP_8_BIT_DATA, MMC_CAP_8_BIT_DATA);
KL(MMC_CAP_NONREMOVABLE, MMC_CAP_NONREMOVABLE);
KL(MMC_CAP_WAIT_WHILE_BUSY, MMC_CAP_WAIT_WHILE_BUSY);
KL(MMC_CAP_UHS_SDR12, MMC_CAP_UHS_SDR12);
KL(MMC_CAP_UHS_SDR25, MMC_CAP_UHS_SDR25);
KL(MMC_CAP_UHS_SDR50, MMC_CAP_UHS_SDR50);
KL(MMC_CAP_UHS_SDR104, MMC_CAP_UHS_SDR104);
KL(MMC_CAP_UHS_DDR50, MMC_CAP_UHS_DDR50);
KL(MMC_CAP_CMD23, MMC_CAP_CMD23);
KL(MMC_CAP2_NO_PRESCAN_POWERUP, MMC_CAP2_NO_PRESCAN_POWERUP);
KL(MMC_CAP2_NO_SDIO, MMC_CAP2_NO_SDIO);
KL(MMC_CAP2_NO_SD, MMC_CAP2_NO_SD);
KL(MMC_CAP2_NO_MMC, MMC_CAP2_NO_MMC);
KL(MMC_CAP2_CD_ACTIVE_HIGH, MMC_CAP2_CD_ACTIVE_HIGH);
KL(MMC_CAP2_RO_ACTIVE_HIGH, MMC_CAP2_RO_ACTIVE_HIGH);
#ifdef MMC_CAP_ERASE
KL(MMC_CAP_ERASE, MMC_CAP_ERASE);
#else
KL(MMC_CAP_ERASE, 0);
#endif
