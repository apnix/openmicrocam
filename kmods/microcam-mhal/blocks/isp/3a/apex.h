/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_ISP_3A_APEX_H
#define MICROCAM_ISP_3A_APEX_H

#include <linux/types.h>

struct isp_apex_exposure {
	s32 tv;
	s32 sensor_sv;
	s32 digital_sv;
	s32 av;
	s32 bv;
};

struct isp_plain_to_apex {
	u16 f_number_x10;
	u32 shutter_us;
	u32 iso;
	u32 lv_x10;
	struct isp_apex_exposure exposure;
};

struct isp_apex_to_plain {
	u32 reserved;
	u16 f_number_x10;
	u32 shutter_us;
	u32 gain;
	s32 lv_x10;
	u32 reserved2;
	struct isp_apex_exposure exposure;
};

/* Exposure values use Q14. The integer logarithm accepts indices 0 through 2560. */
s32 isp_apex_log2(u32 index);
s32 isp_apex_aperture(u16 f_number_x10);
u32 isp_apex_exp2(u32 log_value);
u16 isp_apex_fnumber_x10(u32 av);
s32 isp_apex_usec_to_tv(u32 shutter_us);
u32 isp_apex_tv_to_usec(u32 tv);
s32 isp_apex_gain_to_sv(u32 gain);
s32 isp_apex_iso_to_sv(u32 iso);
u32 isp_apex_sv_to_gain(u32 sv);
void isp_apex_from_plain(struct isp_plain_to_apex *values);

int ae_grid_cell_compare(const void *left, const void *right);

#endif
