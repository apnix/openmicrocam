// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* VENC wrapper block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

unsigned int mhal_param_venc_avbr_md_down_ratio;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", AVBR_MD_DOWN_SPEED_RATIO,
		    mhal_param_venc_avbr_md_down_ratio, uint, 0644);

unsigned int mhal_param_venc_avbr_motion_resp = 5U;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", AVBR_MOTION_RESPONSE_LEVEL,
		    mhal_param_venc_avbr_motion_resp, uint, 0644);

unsigned int mhal_param_venc_avbr_sad_thd = 2U;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", AVBR_SAD_THD,
		    mhal_param_venc_avbr_sad_thd, uint, 0644);

unsigned int mhal_param_venc_avbr_still_comp;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", AVBR_STILL_BITRATE_COMPENSATE,
		    mhal_param_venc_avbr_still_comp, uint, 0644);

unsigned int mhal_param_venc_change_rc_force_i = 1U;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", CHANGE_RC_MODEL_FORCE_I,
		    mhal_param_venc_change_rc_force_i, uint, 0644);

unsigned int mhal_param_venc_gradient_model_lvl;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", GRADIENT_MODEL_LEVEL,
		    mhal_param_venc_gradient_model_lvl, uint, 0644);

unsigned int mhal_param_venc_rc_bitrate_tol = 6U;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", RC_BITRATE_TOLERANCE,
		    mhal_param_venc_rc_bitrate_tol, uint, 0644);

unsigned int mhal_param_venc_rc_scene_recover;
MHAL_PARAM_PREFIXED("drv_venc_wrapper", RC_SCENE_RECOVER_PATCH,
		    mhal_param_venc_rc_scene_recover, uint, 0644);
