/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The gadget function interfaces g_webcam uses that differ between the camera's 4.9.227 and our 7.3, each written
 * here once; webcam.c uses only these names.
 */
#ifndef WEBCAM_LINUX_H
#define WEBCAM_LINUX_H

#include <linux/version.h>
#include "u_uvc.h"
#include "f_mass_storage.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
/* the camera's usb_f_uvc (the vendor's build, its options as linux-4.9/u_uvc.h lays them out) takes the stream's name
 * for its video node and interface in a 32-byte buffer of its instance, which it frees with the instance; its
 * VideoControl interrupt endpoint is on by its own module parameter; the formats come from the streaming descriptors
 * alone */
#define UVC_NAME_SIZE	32
#define webcam_uvc_name(opts, name)	strscpy((char *)(opts)->streaming_name, (name), UVC_NAME_SIZE)
#define webcam_uvc_interrupt_ep(opts)	do { } while (0)
static inline int webcam_uvc_formats(struct f_uvc_opts *opts, struct uvc_descriptor_header **streaming,
				     const u32 *buffers)
{
	return 0;
}
static inline void webcam_uvc_formats_free(void)
{
}
#else
/* mainline f_uvc names its interface association with function_name, makes the VideoControl interrupt endpoint only
 * when asked, and answers the V4L2 format and frame queries from a list of format and frame objects beside the
 * descriptors (uvc_formats.c builds it from them), whose buffer size it allocates its frame buffers by */
#include "uvc_configfs.h"
#define webcam_uvc_name(opts, name)	strscpy((opts)->function_name, (name), sizeof((opts)->function_name))
#define webcam_uvc_interrupt_ep(opts)	((opts)->enable_interrupt_ep = true)
int webcam_uvc_formats(struct f_uvc_opts *opts, struct uvc_descriptor_header **streaming, const u32 *buffers);
void webcam_uvc_formats_free(void);
#endif

#endif
