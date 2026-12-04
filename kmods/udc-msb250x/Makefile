# udc-msb250x: the USB device controller driver of the YIZHAN 4K camera (SigmaStar SSC8836 / Mercury6), for the camera's
# 4.9.227 kernel and for our 7.3 (licence: LICENSE). Build: kmods/build-ko.sh kmods/udc-msb250x (4.9), kernel/build.sh (7.3).
# The 4.9 tree must have CONFIG_CACHE_L2X0 off (so no OUTER_CACHE/ARM_HEAVY_MB): the camera kernel has no outer cache and
# does not export arm_heavy_mb, which readb/writeb barriers would otherwise import.
# It must have CONFIG_CMA + CONFIG_DMA_CMA on (the camera boots with cma=2M): without them struct device lacks cma_area and
# of_node sits 4 bytes earlier than in the camera kernel, and the probe reads a null of_node (irq 0).
# Check after a config change: of_node must sit at 0x170 in struct device, as in the camera kernel.
# It must have CONFIG_USB_GADGET=m: without it linux/usb/gadget.h turns usb_ep_set_maxpacket_limit into an empty inline,
# every endpoint keeps maxpacket 0 and ep0 answers descriptor reads with empty packets (host: error -71).
# `nm -u udc-msb250x.ko` must list usb_ep_set_maxpacket_limit.
ccflags-y += -march=armv7-a -I$(src)
obj-m := udc-msb250x.o
udc-msb250x-y := core.o ep0.o ep.o dma.o trace.o
