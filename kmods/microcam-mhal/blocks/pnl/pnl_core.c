// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Panel HAL (PNL) core: lifecycle, sysfs attributes, slot management, and
 * exported ABI entry points for SigmaStar SSC8836 / Mercury6.
 */
#include <linux/bug.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mm.h>
#include <microcam_linux.h>

#include "pnl_internal.h"

/* ---- Global state ---- */

static struct pnl_slot pnl_slots[PNL_MAX_SLOTS];

static struct {
	int init_refs;
	dev_t dev_num;
	struct class *cls;
	bool own_cls;
	struct device *dev;
	u32 dbg_mask;
} pnl_drv;

/* ---- Internal helpers ---- */

static struct pnl_slot *pnl_check_slot(void *ctx)
{
	struct pnl_slot *slot = ctx;

	if (!slot)
		return NULL;
	if (slot < &pnl_slots[0] || slot >= &pnl_slots[PNL_MAX_SLOTS])
		return NULL;
	if (!slot->in_use)
		return NULL;
	return slot;
}

bool pnl_sibling_is_dsi(const struct pnl_slot *slot)
{
	int i;

	for (i = 0; i < PNL_MAX_SLOTS; i++) {
		if (pnl_slots[i].in_use && pnl_slots[i].slot_id == (slot->slot_id ^ 1U) &&
		    pnl_slots[i].create_link == PNL_LINK_MIPI_DSI)
			return true;
	}
	return false;
}

static u32 pnl_clamp_bit_depth(u32 mode)
{
	return (mode <= PNL_BITS_8) ? mode : PNL_BITS_565;
}

static u32 pnl_clamp_rgb_dtype(u32 dtype)
{
	return (dtype <= 19U) ? dtype : 0U;
}

/* A link code past the last one the ABI names reads as TTL. */
static u32 pnl_clamp_link(u32 link)
{
	return (link <= PNL_LINK_TTL_SPI) ? link : PNL_LINK_TTL;
}

/* ---- Sysfs attributes (dbgmg, clk) ---- */

static ssize_t pnl_sysfs_dbg_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE,
			 "------------------- PNL DBGMG ------------------- \n"
			 "DbgLvl: 0x%08x\n"
			 "  NONE:   0x00000000\n"
			 "   DRV:   0x00000001\n"
			 "   HAL:   0x00000002\n"
			 "MODULE:   0x00000004\n"
			 "  CTX :   0x00000008\n",
			 pnl_drv.dbg_mask);
}

/*
 * dbgmg takes exactly one space-free field. Its last character (the newline echo adds) is dropped
 * and the rest is read with kstrtol in base 16; a text the kernel rejects keeps the mask in force.
 */
static ssize_t pnl_sysfs_dbg_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	size_t len = strnlen(buf, count);
	char *field;
	size_t i;
	long val;

	for (i = 0; i < len; i++) {
		if (buf[i] == ' ') {
			pr_info("mpnl: dbgmg takes one hex level\n");
			return count;
		}
	}

	field = kmalloc(len + 1U, GFP_KERNEL);
	if (!field)
		return count;
	memcpy(field, buf, len);
	field[len ? len - 1U : 0U] = '\0';
	if (kstrtol(field, 16, &val) == 0)
		pnl_drv.dbg_mask = (u32)val;
	kfree(field);
	pr_info("mpnl: debug level %x\n", pnl_drv.dbg_mask);
	return count;
}

static ssize_t pnl_sysfs_clk_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	u16 reg = pnl_rd16(PNL_BANK_CLKGEN, PNL_REG_CLK_DSI);

	return scnprintf(buf, PAGE_SIZE, "mipi_tx_dsi: enable %u, rate index %u\n",
			 (reg & PNL_CLK_DSI_GATE) ? 0U : 1U,
			 (reg & PNL_CLK_DSI_MUX_MASK) >> PNL_CLK_DSI_MUX_SHIFT);
}

static ssize_t pnl_sysfs_clk_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	return count;
}

static struct device_attribute pnl_attr_dbgmg =
	__ATTR(dbgmg, 0644, pnl_sysfs_dbg_show, pnl_sysfs_dbg_store);
static struct device_attribute pnl_attr_clk =
	__ATTR(clk, 0644, pnl_sysfs_clk_show, pnl_sysfs_clk_store);

static void pnl_register_sysfs_dev(void)
{
	/* Without a number of its own the device still comes up, on number 0. */
	if (alloc_chrdev_region(&pnl_drv.dev_num, 0, 1, "mpnl") < 0)
		pnl_drv.dev_num = 0;

	pnl_drv.cls = msys_get_sysfs_class();
	if (!pnl_drv.cls) {
		pnl_drv.cls = class_create("m_pnl_class");
		pnl_drv.own_cls = true;
	}
	pnl_drv.dev = device_create(pnl_drv.cls, NULL, pnl_drv.dev_num, NULL,
				    "mpnl");
	if (!IS_ERR_OR_NULL(pnl_drv.dev)) {
		device_create_file(pnl_drv.dev, &pnl_attr_dbgmg);
		device_create_file(pnl_drv.dev, &pnl_attr_clk);
	}
}

/* ---- start and stop, called by the module's load and unload ---- */

int pnl_module_init(void)
{
	BUILD_BUG_ON(sizeof(struct pnl_legacy_param_abi) != 0x94);
	BUILD_BUG_ON(sizeof(struct pnl_dsi_cfg_abi) != 0x4C);
	BUILD_BUG_ON(sizeof(struct pnl_timing_abi) != 0x1A);
	BUILD_BUG_ON(sizeof(struct pnl_unified_param_abi) != 0xD4);
	BUILD_BUG_ON(offsetof(struct pnl_unified_param_abi, inv_dclk) != 0x34);
	BUILD_BUG_ON(offsetof(struct pnl_unified_param_abi, ssc_step) != 0x46);
	BUILD_BUG_ON(offsetof(struct pnl_unified_param_abi, mcu) != 0x50);
	BUILD_BUG_ON(offsetof(struct pnl_unified_param_abi, mpd) != 0x84);

	if (pnl_drv.init_refs++ == 0)
		pnl_register_sysfs_dev();
	return 0;
}

void pnl_module_exit(void)
{
	if (pnl_drv.init_refs <= 0)
		return;
	if (--pnl_drv.init_refs > 0)
		return;

	/* The number stays reserved until the device that carries it is gone. */
	if (!IS_ERR_OR_NULL(pnl_drv.dev)) {
		device_remove_file(pnl_drv.dev, &pnl_attr_clk);
		device_remove_file(pnl_drv.dev, &pnl_attr_dbgmg);
		device_destroy(pnl_drv.cls, pnl_drv.dev_num);
	}
	if (pnl_drv.own_cls && !IS_ERR_OR_NULL(pnl_drv.cls))
		class_destroy(pnl_drv.cls);
	pnl_drv.own_cls = false;
	if (pnl_drv.dev_num) {
		unregister_chrdev_region(pnl_drv.dev_num, 1);
		pnl_drv.dev_num = 0;
	}
	pnl_drv.dev = NULL;
	pnl_drv.cls = NULL;
}

/* ---- Exported OS memory wrappers ---- */

void *DrvPnlOsMemAlloc(u32 size)
{
	return kvzalloc(size, GFP_KERNEL);
}
EXPORT_SYMBOL(DrvPnlOsMemAlloc);

void DrvPnlOsMemRelease(void *ptr)
{
	kvfree(ptr);
}
EXPORT_SYMBOL(DrvPnlOsMemRelease);

/* ---- Exported instance lifecycle ---- */

u8 MhalPnlCreateInstanceEx(void **ctx_out, u32 link_type, u16 id)
{
	struct pnl_slot *slot = NULL;
	int i;

	if (!ctx_out)
		return 0U;

	/* Only two timing generators exist: a rejected call takes no slot. */
	if (id >= PNL_MAX_SLOTS) {
		*ctx_out = NULL;
		return 0U;
	}

	for (i = 0; i < PNL_MAX_SLOTS; i++) {
		if (!pnl_slots[i].in_use) {
			slot = &pnl_slots[i];
			break;
		}
	}

	if (!slot) {
		*ctx_out = NULL;
		return 0U;
	}

	memset(slot, 0, sizeof(*slot));
	slot->in_use = true;
	slot->slot_id = (u8)id;
	slot->create_link = link_type;
	*ctx_out = slot;

	pnl_hw_init_pads();
	return 1U;
}
EXPORT_SYMBOL(MhalPnlCreateInstanceEx);

u8 MhalPnlCreateInstance(void **ctx_out, u32 link_type)
{
	return MhalPnlCreateInstanceEx(ctx_out, link_type, 0U);
}
EXPORT_SYMBOL(MhalPnlCreateInstance);

u8 MhalPnlDestroyInstance(void *ctx)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);

	if (!slot)
		return 0U;

	pnl_hw_disable_rgb();
	memset(slot, 0, sizeof(*slot));
	return 1U;
}
EXPORT_SYMBOL(MhalPnlDestroyInstance);

/* ---- Exported legacy configuration API ---- */

u8 MhalPnlSetParamConfig(void *ctx, void *cfg)
{
	if (!pnl_check_slot(ctx) || !cfg)
		return 0U;

	/* Legacy parameter query is a no-op returning success on Mercury6. */
	return 1U;
}
EXPORT_SYMBOL(MhalPnlSetParamConfig);

u8 MhalPnlGetParamConfig(void *ctx, void *cfg)
{
	struct pnl_legacy_param_abi *dst = cfg;

	if (!pnl_check_slot(ctx) || !dst)
		return 0U;

	/*
	 * The legacy set stores nothing, so every setting reads as zero.
	 * panel_name, align_pad0 and padding bytes stay the caller's.
	 */
	dst->dither = 0;
	dst->link_type = 0;
	dst->dual_port = 0;
	dst->swap_port = 0;
	dst->swap_odd_ml = 0;
	dst->swap_even_ml = 0;
	dst->swap_odd_rb = 0;
	dst->swap_even_rb = 0;
	dst->swap_lvds_pol = 0;
	dst->swap_lvds_ch = 0;
	dst->pdp_10bit = 0;
	dst->lvds_ti_mode = 0;
	dst->dclk_delay = 0;
	dst->inv_dclk = 0;
	dst->inv_de = 0;
	dst->inv_hsync = 0;
	dst->inv_vsync = 0;
	dst->dclk_cur = 0;
	dst->de_cur = 0;
	dst->odd_data_cur = 0;
	dst->even_data_cur = 0;
	dst->on_timing1 = 0;
	dst->on_timing2 = 0;
	dst->off_timing1 = 0;
	dst->off_timing2 = 0;
	dst->hsync_width = 0;
	dst->hsync_bp = 0;
	dst->vsync_width = 0;
	dst->vsync_bp = 0;
	dst->hstart = 0;
	dst->vstart = 0;
	dst->width = 0;
	dst->height = 0;
	dst->max_htotal = 0;
	dst->htotal = 0;
	dst->min_htotal = 0;
	dst->max_vtotal = 0;
	dst->vtotal = 0;
	dst->min_vtotal = 0;
	dst->max_dclk = 0;
	dst->dclk = 0;
	dst->min_dclk = 0;
	dst->ssc_step = 0;
	dst->ssc_span = 0;
	dst->pwm_per_l = 0;
	dst->pwm_per_h = 0;
	dst->pwm_duty = 0;
	dst->deinter_mode = 0;
	dst->aspect_ratio = 0;
	dst->lvds_tx_swap = 0;
	dst->ti_bit_mode = 0;
	dst->output_bit_mode = 0;
	/* Default RGB channel order maps zeroed slots to R=1, G=2, B=3. */
	dst->swap_r = 1;
	dst->swap_g = 2;
	dst->swap_b = 3;
	dst->swap_ml = 0;
	dst->double_clk = 0;
	dst->max_set = 0;
	dst->min_set = 0;
	dst->out_timing_mode = 0;
	dst->noise_dith = 0;
	dst->ch[0] = 0;
	dst->ch[1] = 0;
	dst->ch[2] = 0;
	dst->ch[3] = 0;
	dst->ch[4] = 0;
	dst->packet_type = 0;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetParamConfig);

u8 MhalPnlSetMipiDsiConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);

	if (!slot || !cfg)
		return 0U;

	return pnl_dsi_apply_legacy(slot, cfg) ? 1U : 0U;
}
EXPORT_SYMBOL(MhalPnlSetMipiDsiConfig);

u8 MhalPnlGetMipiDsiConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);
	struct pnl_dsi_cfg_abi *dst = cfg;
	const struct pnl_dsi_cfg_abi *src;
	int i;

	if (!slot || !dst)
		return 0U;

	src = &slot->dsi;
	dst->hs_trail = src->hs_trail;
	dst->hs_prpr = src->hs_prpr;
	dst->hs_zero = src->hs_zero;
	dst->clk_hs_prpr = src->clk_hs_prpr;
	dst->clk_hs_exit = src->clk_hs_exit;
	dst->clk_trail = src->clk_trail;
	dst->clk_zero = src->clk_zero;
	dst->clk_hs_post = src->clk_hs_post;
	dst->da_hs_exit = src->da_hs_exit;
	dst->cont_det = src->cont_det;
	dst->lpx = src->lpx;
	dst->ta_get = src->ta_get;
	dst->ta_sure = src->ta_sure;
	dst->ta_go = src->ta_go;
	dst->hactive = src->hactive;
	dst->hpw = src->hpw;
	dst->hbp = src->hbp;
	dst->hfp = src->hfp;
	dst->vactive = src->vactive;
	dst->vpw = src->vpw;
	dst->vbp = src->vbp;
	dst->vfp = src->vfp;
	dst->bllp = src->bllp;
	dst->fps = src->fps;
	dst->lane_num = src->lane_num;
	dst->pix_fmt = src->pix_fmt;
	dst->ctrl_mode = src->ctrl_mode;
	dst->cmd_buf = src->cmd_buf;
	dst->cmd_buf_size = src->cmd_buf_size;
	dst->sync_calibrate = src->sync_calibrate;
	dst->vir_hsync_st = src->vir_hsync_st;
	dst->vir_hsync_end = src->vir_hsync_end;
	dst->vsync_ref = src->vsync_ref;
	dst->data_clk_skew = src->data_clk_skew;
	for (i = 0; i < 5; i++)
		dst->pol_ch[i] = src->pol_ch[i];
	dst->packet_type = src->packet_type;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetMipiDsiConfig);

u8 MhalPnlSetSscConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);

	if (!slot || !cfg)
		return 0U;
	return pnl_lcd_set_ssc(slot, cfg) ? 1U : 0U;
}
EXPORT_SYMBOL(MhalPnlSetSscConfig);

u8 MhalPnlSetTimingConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);
	const struct pnl_timing_abi *in = cfg;

	if (!slot || !in)
		return 0U;

	slot->timing = *in;
	pnl_lcd_apply_timing(in->hsw, in->hbp, in->vsw, in->vbp,
			     in->width, in->height, in->htotal, in->vtotal,
			     false);
	return 1U;
}
EXPORT_SYMBOL(MhalPnlSetTimingConfig);

u8 MhalPnlGetTimingConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);
	struct pnl_timing_abi *out = cfg;

	if (!slot || !out)
		return 0U;

	*out = slot->timing;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetTimingConfig);

u8 MhalPnlSetPowerConfig(void *ctx, void *cfg)
{
	return 0U;
}
EXPORT_SYMBOL(MhalPnlSetPowerConfig);

u8 MhalPnlGetPowerConfig(void *ctx, void *cfg)
{
	struct pnl_power_abi *out = cfg;

	if (!pnl_check_slot(ctx) || !out)
		return 0U;
	out->on = 0;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetPowerConfig);

u8 MhalPnlSetBackLightOnOffConfig(void *ctx, void *cfg)
{
	return 0U;
}
EXPORT_SYMBOL(MhalPnlSetBackLightOnOffConfig);

u8 MhalPnlGetBackLightOnOffConfig(void *ctx, void *cfg)
{
	struct pnl_bl_onoff_abi *out = cfg;

	if (!pnl_check_slot(ctx) || !out)
		return 0U;
	out->on = 0;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetBackLightOnOffConfig);

u8 MhalPnlSetBackLightLevelConfig(void *ctx, void *cfg)
{
	return 0U;
}
EXPORT_SYMBOL(MhalPnlSetBackLightLevelConfig);

u8 MhalPnlGetBackLightLevelConfig(void *ctx, void *cfg)
{
	struct pnl_bl_level_abi *out = cfg;

	if (!pnl_check_slot(ctx) || !out)
		return 0U;
	out->duty = 0;
	out->period = 0;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetBackLightLevelConfig);

u8 MhalPnlSetDrvCurrentConfig(void *ctx, void *cfg)
{
	struct pnl_drv_current_abi *inout = cfg;

	if (!pnl_check_slot(ctx) || !inout)
		return 0U;

	/* ABI quirk: caller buffer is overwritten with zero before failing. */
	inout->val = 0;
	return 0U;
}
EXPORT_SYMBOL(MhalPnlSetDrvCurrentConfig);

u8 MhalPnlSetTestPatternConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);
	const struct pnl_test_pat_abi *in = cfg;

	if (!slot || !in)
		return 0U;

	pnl_lcd_apply_test_pattern(slot, in);
	return 1U;
}
EXPORT_SYMBOL(MhalPnlSetTestPatternConfig);

u8 MhalPnlSetDebugLevel(void *level)
{
	if (!level)
		return 0U;

	pnl_drv.dbg_mask = *(const u32 *)level;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlSetDebugLevel);

/* ---- Exported unified configuration API ---- */

u8 MhalPnlSetUnifiedParamConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);
	const struct pnl_unified_param_abi *in = cfg;

	if (!slot || !in)
		return 0U;

	slot->unified = *in;
	slot->unified.link_type = pnl_clamp_link(in->link_type);
	slot->unified.output_bit_mode = pnl_clamp_bit_depth(in->output_bit_mode);
	slot->unified.rgb_dtype = pnl_clamp_rgb_dtype(in->rgb_dtype);
	pnl_dsi_fold_codes(&slot->unified.mpd.lane_num, &slot->unified.mpd.pix_fmt,
			   &slot->unified.mpd.ctrl_mode, &slot->unified.mpd.packet_type);
	pnl_lcd_apply_unified(slot);
	return 1U;
}
EXPORT_SYMBOL(MhalPnlSetUnifiedParamConfig);

u8 MhalPnlGetUnifiedParamConfig(void *ctx, void *cfg)
{
	struct pnl_slot *slot = pnl_check_slot(ctx);
	struct pnl_unified_param_abi *dst = cfg;
	const struct pnl_unified_param_abi *src;
	int i;

	if (!slot || !dst)
		return 0U;

	src = &slot->unified;
	dst->link_type = src->link_type;
	dst->flag_tgn_timing = src->flag_tgn_timing;
	dst->flag_tgn_polarity = src->flag_tgn_polarity;
	dst->flag_tgn_rgb_swap = src->flag_tgn_rgb_swap;
	dst->flag_tgn_bit_mode = src->flag_tgn_bit_mode;
	dst->flag_tgn_fixed_dclk = src->flag_tgn_fixed_dclk;
	dst->flag_tgn_ssc = src->flag_tgn_ssc;
	dst->flag_tgn_padmux = src->flag_tgn_padmux;
	dst->flag_mcu_phase = src->flag_mcu_phase;
	dst->flag_mcu_polarity = src->flag_mcu_polarity;
	dst->flag_mcu_rs_pol = src->flag_mcu_rs_pol;
	dst->flag_mcu_config = src->flag_mcu_config;
	dst->flag_rgb_data = src->flag_rgb_data;
	dst->flag_rgb_delta = src->flag_rgb_delta;
	dst->flag_mpd = src->flag_mpd;

	dst->tgn.hsw = src->tgn.hsw;
	dst->tgn.hbp = src->tgn.hbp;
	dst->tgn.vsw = src->tgn.vsw;
	dst->tgn.vbp = src->tgn.vbp;
	dst->tgn.hstart = src->tgn.hstart;
	dst->tgn.vstart = src->tgn.vstart;
	dst->tgn.hactive = src->tgn.hactive;
	dst->tgn.vactive = src->tgn.vactive;
	dst->tgn.htotal = src->tgn.htotal;
	dst->tgn.vtotal = src->tgn.vtotal;
	dst->tgn.dclk_hz = src->tgn.dclk_hz;

	dst->inv_dclk = src->inv_dclk;
	dst->inv_de = src->inv_de;
	dst->inv_hsync = src->inv_hsync;
	dst->inv_vsync = src->inv_vsync;
	dst->swap_r = src->swap_r;
	dst->swap_g = src->swap_g;
	dst->swap_b = src->swap_b;
	dst->swap_ml = src->swap_ml;
	dst->output_bit_mode = src->output_bit_mode;
	dst->fixed_dclk = src->fixed_dclk;
	dst->ssc_step = src->ssc_step;
	dst->ssc_span = src->ssc_span;
	dst->padmux = src->padmux;
	dst->mcu_phase = src->mcu_phase;
	dst->mcu_polarity = src->mcu_polarity;
	dst->mcu_rs_pol = src->mcu_rs_pol;

	dst->mcu.hactive = src->mcu.hactive;
	dst->mcu.vactive = src->mcu.vactive;
	dst->mcu.wr_cnt = src->mcu.wr_cnt;
	dst->mcu.cs_lead_rw = src->mcu.cs_lead_rw;
	dst->mcu.rs_lead_cs = src->mcu.rs_lead_cs;
	dst->mcu.mcu_type = src->mcu.mcu_type;
	dst->mcu.bus_cfg = src->mcu.bus_cfg;
	dst->mcu.init_cmd = src->mcu.init_cmd;
	dst->mcu.init_cmd_size = src->mcu.init_cmd_size;
	dst->mcu.auto_cmd = src->mcu.auto_cmd;
	dst->mcu.auto_cmd_size = src->mcu.auto_cmd_size;

	dst->rgb_dswap = src->rgb_dswap;
	dst->rgb_dtype = src->rgb_dtype;
	dst->delta_odd = src->delta_odd;
	dst->delta_even = src->delta_even;

	dst->mpd.hs_trail = src->mpd.hs_trail;
	dst->mpd.hs_prpr = src->mpd.hs_prpr;
	dst->mpd.hs_zero = src->mpd.hs_zero;
	dst->mpd.clk_hs_prpr = src->mpd.clk_hs_prpr;
	dst->mpd.clk_hs_exit = src->mpd.clk_hs_exit;
	dst->mpd.clk_trail = src->mpd.clk_trail;
	dst->mpd.clk_zero = src->mpd.clk_zero;
	dst->mpd.clk_hs_post = src->mpd.clk_hs_post;
	dst->mpd.da_hs_exit = src->mpd.da_hs_exit;
	dst->mpd.cont_det = src->mpd.cont_det;
	dst->mpd.lpx = src->mpd.lpx;
	dst->mpd.ta_get = src->mpd.ta_get;
	dst->mpd.ta_sure = src->mpd.ta_sure;
	dst->mpd.ta_go = src->mpd.ta_go;
	dst->mpd.hactive = src->mpd.hactive;
	dst->mpd.hpw = src->mpd.hpw;
	dst->mpd.hbp = src->mpd.hbp;
	dst->mpd.hfp = src->mpd.hfp;
	dst->mpd.vactive = src->mpd.vactive;
	dst->mpd.vpw = src->mpd.vpw;
	dst->mpd.vbp = src->mpd.vbp;
	dst->mpd.vfp = src->mpd.vfp;
	dst->mpd.bllp = src->mpd.bllp;
	dst->mpd.fps = src->mpd.fps;
	dst->mpd.lane_num = src->mpd.lane_num;
	dst->mpd.pix_fmt = src->mpd.pix_fmt;
	dst->mpd.ctrl_mode = src->mpd.ctrl_mode;
	dst->mpd.cmd_buf = src->mpd.cmd_buf;
	dst->mpd.cmd_buf_size = src->mpd.cmd_buf_size;
	dst->mpd.sync_calibrate = src->mpd.sync_calibrate;
	dst->mpd.vir_hsync_st = src->mpd.vir_hsync_st;
	dst->mpd.vir_hsync_end = src->mpd.vir_hsync_end;
	dst->mpd.vsync_ref = src->mpd.vsync_ref;
	dst->mpd.data_clk_skew = src->mpd.data_clk_skew;
	for (i = 0; i < 5; i++) {
		dst->mpd.pol_ch[i] = src->mpd.pol_ch[i];
		dst->mpd.swap_ch[i] = src->mpd.swap_ch[i];
	}
	dst->mpd.packet_type = src->mpd.packet_type;
	return 1U;
}
EXPORT_SYMBOL(MhalPnlGetUnifiedParamConfig);
