/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * A channel's input into the ISP [R isp-1-hal.md §5.2]: format, size, the line-count
 * interrupts, the ACK tie and HDR, on the input pipe and, with HDR, on pipe 1 too.
 * The crop and the Bayer scaler are empty in this build and not called.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include "hal.h"

/* A turn of 90 or 270 degrees done after the 3DNR leaves the input unturned: its lines count along the crop's width. */
static bool lines_along_width(const struct isp_attr *in)
{
	u32 r = in->rotation;

	return (r == 1 || r == 3 || r == 6 || r == 7) && in->post_3dnr;
}

/* Format and size of one pipe; the output line count is the caller's. */
static void pipe_format(struct isp_hal *hal, u32 pipe, const struct isp_attr *in)
{
	isp_hal_set_bayer_order(hal, pipe, in->bayer_phase);
	isp_hal_set_input_type(hal, pipe, !in->yuv);
	isp_hal_set_input_size(hal, pipe, in->plane_w - 1, in->plane_h - 1);
}

int DrvIsp_InOutModeConfig(void *isp, const struct isp_attr *in)
{
	struct isp_hal *hal = isp ? ((struct isp_drv *)isp)->hal : NULL;
	u32 pipe = 0;

	if (!hal || !in)
		return -1;
	/* A YUV input in realtime comes on the YUV pipe. */
	if (in->yuv && !isp_drv_is_frame_mode(in->mode))
		pipe = isp_hal_yuv_pipe();

	pipe_format(hal, pipe, in);
	isp_hal_set_output_line_irq(hal, pipe, lines_along_width(in) ? in->in.width : in->in.height);
	isp_hal_set_input_line_irq(hal, in->in.height);
	if (in->yuv)
		isp_hal_set_yuv_order(hal, pipe, in->yuv_order);
	isp_hal_set_icpa_sync(hal, pipe, in->ack_tie);
	isp_hal_enable_hdr(hal, in->hdr_pipe);
	if (!in->hdr_pipe)
		return 0;

	pipe_format(hal, 1, in);
	isp_hal_set_output_line_irq(hal, 1, in->in.height);
	isp_hal_set_hdr_buffer_lines(hal, in->in.height);
	isp_hal_set_hdr_core_lines(hal, in->in.height);
	if (in->yuv)
		isp_hal_set_yuv_order(hal, 1, in->yuv_order);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_InOutModeConfig);
