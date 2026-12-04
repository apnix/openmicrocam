// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * mhal.ko's load and unload: its parts started in order and stopped in the reverse order.
 * Specification: docs/firmware/components/mhal-core.md §3.1–§3.3.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include <mhal/core.h>
#include <mhal/isrcb.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* The table's starts answer and its stops do not: the parts whose functions differ, wrapped. */
static int start_rgn(void)
{
	RgnSysfsInit();
	return 0;
}

static int start_divp(void)
{
	DRV_DIVP_PROC_Init();
	return 0;
}

static int start_mipitx(void)
{
	_DrvMipiTxCsiModuleInit();
	return 0;
}

static void stop_vif(void)
{
	DrvVif_Deinit();
}

static void stop_ldc(void)
{
	DRV_LDC_DeInit_KernelModule();
}

/*
 * The parts of mhal in the order they start; they stop in the reverse order. The interrupt-callback table comes
 * first, as the capture parts register into it; then the parts follow the image from the sensor to the outputs.
 * ISP starts before ISPMID, whose start asks ISP for its handle.
 */
static const struct {
	int (*start)(void);
	void (*stop)(void);
} parts[] = {
	{ ISRCB_EarlyInit, NULL },
	{ mstar_sensorif_init_driver, mstar_sensorif_exit_driver },
	{ mstar_csi_init, mstar_csi_exit },
	{ DrvVif_Init, stop_vif },
	{ mload_init, mload_cleanup },
	{ isp_hal_driver_start, isp_hal_driver_stop },
	{ IspScl_Driver_Init, IspScl_Driver_Exit },
	{ isp_mid_driver_start, isp_mid_driver_stop },
	{ _DrvSclVpeModuleInit, _DrvSclVpeModuleDeInit },
	{ DRV_LDC_Init_KernelModule, stop_ldc },
	{ start_divp, DRV_DIVP_PROC_DeInit },
	{ start_rgn, RgnSysfsDeInit },
	{ _DrvGeModuleInit, DrvGeModuleExit },
	{ drv_venc_init, drv_venc_exit },
	{ DrvJPDModuleInit, DrvJPDModuleExit },
	{ pnl_module_init, pnl_module_exit },
	{ _DrvHdmitxModuleInit, _DrvHdmitxModuleDeInit },
	{ start_mipitx, mipitx_module_exit },
	{ _DrvDispModuleInit, _DrvDispModuleDeInit },
};

/* stop the first n parts, the last started first */
static void stop_parts(size_t n)
{
	while (n--) {
		if (parts[n].stop)
			parts[n].stop();
	}
}

/* A part whose start fails stops the parts started before it and fails the load with its error. */
static int __init mhal_boot(void)
{
	size_t i;
	int err;

	pr_info("mhal: driver loaded\n");
	for (i = 0; i < ARRAY_SIZE(parts); i++) {
		err = parts[i].start();
		if (err < 0) {
			pr_err("mhal: part %zu did not start (%d), the %zu before it stopped\n", i, err, i);
			stop_parts(i);
			return err;
		}
	}
	return 0;
}

static void __exit mhal_shutdown(void)
{
	pr_info("mhal: driver unloaded\n");
	stop_parts(ARRAY_SIZE(parts));
}

module_init(mhal_boot);
module_exit(mhal_shutdown);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("OpenMicroCam");
MODULE_DESCRIPTION("MHal");
