/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_ISP_STATS_H
#define MICROCAM_ISP_STATS_H

#include "../hal/hal.h"
#include <mhal/core.h>
#include "../mid/channel.h"

/* A field of a record the user API hands over as bytes (the AF and RGBIR settings), by its offset. */
#define STATS_AT(base, off, type) (*(type *)((u8 *)(base) + (off)))


static inline struct isp_channel *stats_channel(u32 id)
{
	return id < ARRAY_SIZE(g_tIspMidHandler.channel) ? g_tIspMidHandler.channel[id] : NULL;
}

static inline struct stats_dma *stats_dma(struct isp_channel *channel)
{
	return &channel->stats;
}

int isp_stats_alloc(const struct isp_open_attr *attr, struct isp_channel *channel);
int isp_stats_free(struct isp_channel *channel);
void isp_stats_start_3a(u32 channel, struct isp_attr *attr);
void isp_stats_stop_3a(void);
size_t isp_stats_read_ae(u32 ch, u32 slot, size_t size, void *out, u32 *nx, u32 *ny);
size_t isp_stats_read_awb(u32 ch, u32 slot, size_t size, void *out, u32 *nx, u32 *ny);
size_t isp_stats_read_histogram(u32 ch, u32 slot, size_t size, void *out);
size_t isp_stats_get_channel_af(u32 ch, size_t size, void *out, u32 index);
size_t isp_stats_read_rgbir_histogram(u32 ch, size_t size, void *out);

int isp_mid_is_frame_mode(u32 mode);

int isp_dma_set_noise_stats_address(struct isp_hal *hal, u32 miu);
int isp_stats_hw_set_ae_row_irq(struct isp_hal *hal, u32 rows);
int isp_stats_hw_route_ae(struct isp_hal *hal, u32 source);
int isp_stats_hw_route_awb(struct isp_hal *hal, u32 source);
int isp_stats_hw_route_histogram(struct isp_hal *hal, u32 source);
int isp_stats_hw_route_af(struct isp_hal *hal, u32 source);
int isp_stats_hw_enable_ae(struct isp_hal *hal, u32 on);
int isp_stats_hw_enable_awb(struct isp_hal *hal, u32 on);
int isp_stats_hw_enable_histogram(struct isp_hal *hal, u32 on, int window);
int isp_stats_hw_enable_af(struct isp_hal *hal, u32 on, int defaults);
int isp_stats_hw_set_ae_awb_mode(struct isp_hal *hal, u32 mode);
int isp_stats_hw_set_histogram_windows(struct isp_hal *hal, const u16 *coords, int window);
int isp_stats_hw_enable_rgbir(struct isp_hal *hal, u32 on);
int isp_stats_hw_set_rgbir_windows(struct isp_hal *hal, const u16 *cfg);

int isp_stats_read_af(u32 channel, struct isp_cus_af_statistics *stats);

void isp_stats_hw_configure_af_filter(struct isp_hal *hal, struct isp_attr *attr);
void isp_stats_hw_configure_af_square_filter(struct isp_hal *hal, struct isp_attr *attr);
void isp_stats_hw_configure_af_luma_weights(struct isp_hal *hal, struct isp_attr *attr);
void isp_stats_hw_configure_af_prefilter(struct isp_hal *hal, const struct isp_attr *attr);
void isp_stats_hw_configure_af_luma_map(struct isp_hal *hal, struct isp_attr *attr);
void isp_stats_hw_configure_af_ldg(struct isp_hal *hal, struct isp_attr *attr);

u32 isp_stats_af_window(void *isp, const struct isp_af_windows *af, u32 index);

/* af.c */
struct isp_hal;
int isp_stats_hw_set_af_mode(void);
int isp_stats_hw_read_af(void);
int isp_stats_hw_af_window_count(struct isp_hal *hal, u32 *count);

/* dma.c */
u32 isp_stats_hw_ae_offset(u32 slot);
u32 isp_stats_hw_ae_size(void);
u32 isp_stats_hw_ae_buffer(const struct isp_hal *hal, u32 slot);
u32 isp_stats_hw_awb_size(void);
u32 isp_stats_hw_awb_buffer(const struct isp_hal *hal, u32 slot);
u32 isp_stats_hw_histogram_size(void);
u32 isp_stats_hw_histogram_buffer(const struct isp_hal *hal, u32 slot);
u32 isp_stats_hw_af_size(void);
u32 isp_stats_hw_af_offset(void);
u32 isp_stats_hw_af_buffer(const struct isp_hal *hal);
u32 isp_stats_hw_rgbir_size(void);
u32 isp_stats_hw_rgbir_offset(void);
u32 isp_stats_hw_rgbir_buffer(const struct isp_hal *hal);
u32 isp_stats_hw_noise_size(void);
u32 isp_stats_hw_noise_offset(void);
u32 isp_stats_hw_noise_buffer(const struct isp_hal *hal);
int isp_stats_hw_select_mload_miu(void);
int isp_stats_hw_select_miu(void);

/* grid.c */
int isp_stats_hw_set_ae_grid(void);
int isp_stats_hw_read_ae(void);
int isp_stats_hw_read_awb(void);
int isp_stats_hw_read_ae_window(struct isp_hal *hal, u16 *dims);
int isp_stats_hw_enable_rgbir_monitor(struct isp_hal *hal);
int isp_stats_hw_set_rgbir_config(struct isp_hal *hal, const u8 *cfg);
int isp_stats_hw_read_rgbir_windows(struct isp_hal *hal, u16 *cfg);

/* read.c */
int isp_stats_capture_3a(u32 type, void *out);

/* windows.c */
struct isp_cus_af_mode;
int isp_stats_set_af_roi_mode(u32 ch, const struct isp_cus_af_mode *mode);
int isp_stats_read_af_roi_mode(u32 ch, struct isp_cus_af_mode *mode);
int isp_stats_set_af_luma_weights(u32 ch, const void *value);
int isp_stats_read_af_luma_weights(u32 ch, void *value);
int isp_stats_set_af_source(u32 ch, const u32 *source);
int isp_stats_read_af_source(u32 ch, u32 *source);
int isp_stats_set_af_windows(u32 ch, const u32 *coords, u32 index);
int isp_stats_read_af_windows(u32 ch, u32 *coords, u32 index);
int isp_stats_set_af_filter(u32 ch, const void *value);
int isp_stats_read_af_filter(u32 ch, void *value);
int isp_stats_set_af_square_filter(u32 ch, const void *value);
int isp_stats_read_af_square_filter(u32 ch, void *value);
int isp_stats_set_af_prefilter(u32 ch, const void *value);
int isp_stats_read_af_prefilter(u32 ch, void *value);
int isp_stats_set_af_luma_map(u32 ch, const void *value);
int isp_stats_read_af_luma_map(u32 ch, void *value);
int isp_stats_set_af_ldg(u32 ch, const void *value);
int isp_stats_read_af_ldg(u32 ch, void *value);
int isp_stats_set_ae_grid(u32 ch, u32 columns, u32 rows);
int isp_stats_set_awb_grid(u32 ch, u32 columns, u32 rows, u8 ratio);
int isp_stats_read_awb_grid(u32 ch, u32 *columns, u32 *rows, u8 *ratio);
int isp_stats_set_ae_bounds(u32 ch, const u32 *rect);
int isp_stats_set_awb_bounds(u32 ch, const u32 *rect);
int isp_stats_set_histogram_windows(u32 ch, const u16 *window);
int isp_stats_read_histogram_windows(u32 ch, u16 *window);

#endif
