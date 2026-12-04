/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Module parameters of mhal.ko (33 parameters, mhal-core.md §5).
 *
 * Each parameter-owning block has its own translation unit in core/params/.
 */
#ifndef MHAL_PARAMS_H
#define MHAL_PARAMS_H

#include <linux/moduleparam.h>

/* Register a dotted module parameter without adding a parmtype line in .modinfo. */
#define MHAL_PARAM_PREFIXED(prefix, pname, var, type, perm)		\
	param_check_##type(pname, &(var));				\
	__module_param_call(prefix ".", pname, &param_ops_##type,	\
			    &(var), perm, -1, 0)

#define MHAL_PARAM_STRING_PREFIXED(prefix, pname, buf, len, perm)	\
	static const struct kparam_string __mhal_pstr_##pname = {	\
		.maxlen = (len),					\
		.string = (buf),					\
	};								\
	__module_param_call(prefix ".", pname, &param_ops_string,	\
			    .str = &__mhal_pstr_##pname, perm, -1, 0)

/* INIT (core/params/init.c) */
extern char *mhal_param_module_version;

/* DIVP (core/params/divp.c) */
extern unsigned long mhal_param_divp_clk;

/* ISP (core/params/isp.c) */
extern int mhal_param_isp_clk_idx;
extern int mhal_param_isp_clk_rate;
extern int mhal_param_ispsclttl;

/* JPD (core/params/jpd.c) */
extern unsigned int mhal_param_jpd_prog_max_width;
extern unsigned int mhal_param_jpd_prog_max_height;
extern unsigned int mhal_param_jpd_prog_support;

/* LDC (core/params/ldc.c) */
extern int mhal_param_ldc_clk_idx;
extern int mhal_param_ldc_clk_rate;
extern int mhal_param_ldc_mask_tbl_en;
extern int mhal_param_ldc_idle_clk_div;
extern int mhal_param_ldc_work_clk_div;

/* RGN (core/params/rgn.c) */
extern unsigned long mhal_param_rgn_gop_osd_flag;
extern unsigned long mhal_param_rgn_gop_dma_thd;

/* VCODEC (core/params/vcodec.c) */
extern unsigned short mhal_param_vde_miu_pchn;
extern unsigned short mhal_param_ven_miu_pchn;
extern char mhal_param_codec_fw_path[128];

/* JPE (core/params/jpe.c) */
extern int mhal_param_jpe_perctx_fire_num;
extern unsigned short mhal_param_jpe_parallel_chn_inq;

/* VENC (core/params/venc.c) */
extern unsigned int mhal_param_venc_change_rc_force_i;
extern unsigned int mhal_param_venc_rc_bitrate_tol;
extern unsigned int mhal_param_venc_rc_scene_recover;
extern unsigned int mhal_param_venc_gradient_model_lvl;
extern unsigned int mhal_param_venc_avbr_still_comp;
extern unsigned int mhal_param_venc_avbr_md_down_ratio;
extern unsigned int mhal_param_venc_avbr_motion_resp;
extern unsigned int mhal_param_venc_avbr_sad_thd;

/* SCL (core/params/scl.c) */
extern int mhal_param_scl_clk_idx;
extern unsigned int mhal_param_scl_clk_rate;
extern unsigned int mhal_param_scl_od_level;
extern unsigned short mhal_param_scl_hist_ints;
extern unsigned short mhal_param_scl_hvsp_lpf;

#endif /* MHAL_PARAMS_H */
