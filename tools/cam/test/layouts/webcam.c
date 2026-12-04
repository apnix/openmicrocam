/* webcamcompare.py: the UVC function's options g_webcam fills, as each kernel's f_uvc lays them out. */
#include "klayout.h"
#include <linux/version.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
#define CONFIG_SS_GADGET 1	/* as g_webcam's Kbuild builds it for the camera's usb_f_uvc */
#include <g_webcam/linux-4.9/u_uvc.h>
KL(UVC_NAME, offsetof(struct f_uvc_opts, streaming_name));
#else
#include <u_uvc.h>
KL(UVC_NAME, offsetof(struct f_uvc_opts, function_name));
KL(UVC_INTERRUPT_EP, offsetof(struct f_uvc_opts, enable_interrupt_ep));
#endif
KL(UVC_OPTS_SIZE, sizeof(struct f_uvc_opts));
KL(USB_STRING_SIZE, sizeof(struct usb_string));
KL(USB_STRING_S, offsetof(struct usb_string, s));
