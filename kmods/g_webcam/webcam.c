// SPDX-License-Identifier: GPL-2.0
/*
 * g_webcam: the camera as one USB device with one configuration of three functions, in this order (microcamd finds
 * the video interfaces by their numbers): a network (RNDIS, interfaces 0 and 1), the video (UVC, 2 and 3) and the SD
 * card (mass storage, 4). The UVC descriptors are uvc.toml's, laid out by gen_desc.py into yz_desc.h; microcamd reads
 * their list from the parameter `formats`. The card's LUN starts without a medium: microcamd puts the card's block
 * device into lun0/file and takes it out again.
 * One source for the camera's 4.9 and our 7.3; what differs between them is in webcam_linux.h.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/usb/composite.h>
#include "webcam_linux.h"
#include "yz_desc.h"

/* the device as the stock camera shows itself (docs/firmware/components/usb-gadget.md §4.3) */
#define YZ_VENDOR	0x0ac8
#define YZ_PRODUCT	0x3420
#define YZ_RELEASE	0x0010
#define YZ_VIDEO_NAME	"4K Camera"
/* the video endpoint's bytes per microframe: three transactions of 1024 */
#define YZ_VIDEO_PAYLOAD	3072

static int formats_show(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%s", yz_format_list);
}

static const struct kernel_param_ops formats_ops = { .get = formats_show };
module_param_cb(formats, &formats_ops, NULL, 0444);
MODULE_PARM_DESC(formats, "the UVC formats and frames, as microcamd reads them");

enum { STR_MANUFACTURER, STR_PRODUCT, STR_CONFIG };

static struct usb_string strings[] = {
	[STR_MANUFACTURER].s = "Linux Foundation",
	[STR_PRODUCT].s = "Webcam gadget",
	[STR_CONFIG].s = "Video",
	{ }
};

static struct usb_gadget_strings strings_en = { .language = 0x0409, .strings = strings };
static struct usb_gadget_strings *device_strings[] = { &strings_en, NULL };

static struct usb_device_descriptor device_desc = {
	.bLength = USB_DT_DEVICE_SIZE,
	.bDescriptorType = USB_DT_DEVICE,
	/* several functions, one of them with an interface association: the IAD class triple */
	.bDeviceClass = USB_CLASS_MISC,
	.bDeviceSubClass = 0x02,
	.bDeviceProtocol = 0x01,
	.idVendor = cpu_to_le16(YZ_VENDOR),
	.idProduct = cpu_to_le16(YZ_PRODUCT),
	.bcdDevice = cpu_to_le16(YZ_RELEASE),
};

static struct usb_configuration config = {
	.label = "Video",
	.bConfigurationValue = 1,
	.bmAttributes = USB_CONFIG_ATT_SELFPOWER,
	.MaxPower = 2,
};

/* the three functions in their interface order, each an instance of a function driver and its function */
enum { NET, VIDEO, CARD, FUNCTIONS };
static const char *const function_names[FUNCTIONS] = { "rndis", "uvc", "mass_storage" };
static struct usb_function_instance *instances[FUNCTIONS];
static struct usb_function *functions[FUNCTIONS];

static void video_setup(struct usb_function_instance *fi)
{
	struct f_uvc_opts *opts = container_of(fi, struct f_uvc_opts, func_inst);

	webcam_uvc_name(opts, YZ_VIDEO_NAME);
	webcam_uvc_interrupt_ep(opts);
	opts->streaming_interval = 1;
	opts->streaming_maxpacket = YZ_VIDEO_PAYLOAD;
	opts->streaming_maxburst = 0;
	opts->fs_control = (const struct uvc_descriptor_header * const *)yz_control;
	opts->ss_control = (const struct uvc_descriptor_header * const *)yz_control;
	opts->fs_streaming = (const struct uvc_descriptor_header * const *)yz_streaming;
	opts->hs_streaming = (const struct uvc_descriptor_header * const *)yz_streaming;
	opts->ss_streaming = (const struct uvc_descriptor_header * const *)yz_streaming;
}

/* one removable LUN without a medium; the device's own sysfs entries hold its file */
static int card_setup(struct usb_function_instance *fi, struct usb_composite_dev *cdev)
{
	struct fsg_opts *opts = fsg_opts_from_func_inst(fi);
	struct fsg_config lun = { .nluns = 1, .can_stall = 1, .fsg_num_buffers = 2 };
	int err;

	lun.luns[0].removable = 1;
	opts->no_configfs = true;
	err = fsg_common_set_num_buffers(opts->common, lun.fsg_num_buffers);
	if (!err)
		err = fsg_common_set_cdev(opts->common, cdev, lun.can_stall);
	if (err)
		return err;
	fsg_common_set_sysfs(opts->common, true);
	err = fsg_common_create_luns(opts->common, &lun);
	if (!err)
		fsg_common_set_inquiry_string(opts->common, NULL, NULL);
	return err;
}

static void put_all(void)
{
	int i;

	for (i = FUNCTIONS - 1; i >= 0; i--) {
		if (!IS_ERR_OR_NULL(functions[i]))
			usb_put_function(functions[i]);
		if (!IS_ERR_OR_NULL(instances[i]))
			usb_put_function_instance(instances[i]);
		functions[i] = NULL;
		instances[i] = NULL;
	}
	webcam_uvc_formats_free();
}

static int add_functions(struct usb_configuration *c)
{
	int i, err;

	for (i = 0; i < FUNCTIONS; i++) {
		functions[i] = usb_get_function(instances[i]);
		if (IS_ERR(functions[i]))
			return PTR_ERR(functions[i]);
		err = usb_add_function(c, functions[i]);
		if (err)
			return err;
	}
	return 0;
}

static int webcam_bind(struct usb_composite_dev *cdev)
{
	int i, err;

	err = usb_string_ids_tab(cdev, strings);
	if (err)
		return err;
	device_desc.iManufacturer = strings[STR_MANUFACTURER].id;
	device_desc.iProduct = strings[STR_PRODUCT].id;
	config.iConfiguration = strings[STR_CONFIG].id;

	for (i = 0; i < FUNCTIONS; i++) {
		instances[i] = usb_get_function_instance(function_names[i]);
		if (IS_ERR(instances[i])) {
			err = PTR_ERR(instances[i]);
			goto fail;
		}
	}
	video_setup(instances[VIDEO]);
	err = webcam_uvc_formats(container_of(instances[VIDEO], struct f_uvc_opts, func_inst), yz_streaming,
				 yz_frame_buffer);
	if (!err)
		err = card_setup(instances[CARD], cdev);
	if (!err)
		err = usb_add_config(cdev, &config, add_functions);
	if (!err)
		return 0;
fail:
	put_all();
	return err;
}

static int webcam_unbind(struct usb_composite_dev *cdev)
{
	put_all();
	return 0;
}

static struct usb_composite_driver webcam_driver = {
	.name = "g_webcam",
	.dev = &device_desc,
	.strings = device_strings,
	.max_speed = USB_SPEED_HIGH,
	.bind = webcam_bind,
	.unbind = webcam_unbind,
};

module_usb_composite_driver(webcam_driver);
MODULE_DESCRIPTION("The YIZHAN 4K camera's USB device: network, video and SD card");
MODULE_LICENSE("GPL");
