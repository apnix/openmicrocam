/* SPDX-License-Identifier: MIT-0 */
/*
 * Internal declarations shared between mi_hdmi.c and edid.c.
 */
#ifndef MI_HDMI_EDID_H
#define MI_HDMI_EDID_H

#include <stdint.h>

/* MI_HDMI error codes (module 0x0B, level 2). */
#define HDMI_ERR_PARAM      ((int32_t)0xA00B2003u)
#define HDMI_ERR_EDID_DATA  ((int32_t)0xA00B21E7u)
#define HDMI_ERR_EDID_PARSE ((int32_t)0xA00B21E8u)

#define HDMI_TIMING_COUNT 48u
#define HDMI_EDID_MAX_BYTES 512u

/* Layout of MI_HDMI_Edid_t (0x208 bytes). */
struct hdmi_edid_blob {
	uint8_t valid;
	uint8_t pad[3];
	uint32_t length;
	uint8_t data[HDMI_EDID_MAX_BYTES];
};

/* Layout of MI_HDMI_SinkInfo_t (0xa8 bytes, verified against the binary ABI). */
struct hdmi_sink_info {
	uint8_t connected;                     /* +0x00 */
	uint8_t support_hdmi;                  /* +0x01 */
	uint8_t pad0[2];                       /* +0x02 */
	uint32_t native_timing;                /* +0x04 */
	uint8_t video_fmt[HDMI_TIMING_COUNT];  /* +0x08 */
	uint8_t support_ycbcr444;              /* +0x38 */
	uint8_t support_ycbcr422;              /* +0x39 */
	uint8_t support_ycbcr;                 /* +0x3a */
	uint8_t support_xvycc601;              /* +0x3b */
	uint8_t support_xvycc709;              /* +0x3c */
	uint8_t md_bit;                        /* +0x3d */
	uint8_t audio_fmt[14];                 /* +0x3e */
	uint32_t audio_sample_rate[9];         /* +0x4c */
	uint32_t max_pcm_channels;             /* +0x70 */
	uint8_t speaker;                       /* +0x74 */
	uint8_t mfg_name[4];                   /* +0x75 */
	uint8_t pad1[3];                       /* +0x79 */
	uint32_t product_code;                 /* +0x7c */
	uint32_t serial_number;                /* +0x80 */
	uint32_t mfg_week;                     /* +0x84 */
	uint32_t mfg_year;                     /* +0x88 */
	uint8_t version;                       /* +0x8c */
	uint8_t revision;                      /* +0x8d */
	uint8_t ext_block_num;                 /* +0x8e */
	uint8_t ieee_oui[3];                   /* +0x8f */
	uint8_t phy_addr_a;                    /* +0x92 */
	uint8_t phy_addr_b;                    /* +0x93 */
	uint8_t phy_addr_c;                    /* +0x94 */
	uint8_t phy_addr_d;                    /* +0x95 */
	uint8_t support_dvi_dual;              /* +0x96 */
	uint8_t deep_color_ycbcr444;           /* +0x97 */
	uint8_t deep_color_30bit;              /* +0x98 */
	uint8_t deep_color_36bit;              /* +0x99 */
	uint8_t deep_color_48bit;              /* +0x9a */
	uint8_t support_ai;                    /* +0x9b */
	uint32_t max_tmds_clock;               /* +0x9c */
	uint8_t i_latency_present;             /* +0xa0 */
	uint8_t latency_present;               /* +0xa1 */
	uint8_t hdmi_video_present;            /* +0xa2 */
	uint8_t video_latency;                 /* +0xa3 */
	uint8_t audio_latency;                 /* +0xa4 */
	uint8_t i_video_latency;               /* +0xa5 */
	uint8_t i_audio_latency;               /* +0xa6 */
	uint8_t pad2;                          /* +0xa7 */
};

_Static_assert(sizeof(struct hdmi_edid_blob) == 0x208, "hdmi_edid_blob size");
_Static_assert(sizeof(struct hdmi_sink_info) == 0xa8, "hdmi_sink_info size");

/* Kernel probe used by edid.c for the driver capability pass (ioctl 0x0d). */
int32_t hdmi_query_timing_support(uint32_t timing, uint8_t *supported);

/* Parse a raw EDID buffer into `info` and filter timings against the kernel driver. */
int32_t hdmi_parse_edid(const uint8_t *edid, struct hdmi_sink_info *info);

#endif
