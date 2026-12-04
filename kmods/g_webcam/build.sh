#!/bin/sh
# Build g_webcam.ko, the camera's USB device (network, video, SD card), with the UVC descriptors gen_desc.py lays out
# from uvc.toml, against $KTREE (the camera's 4.9; kernel/build.sh builds it for 7.3).
# The module shows microcamd its format list (/sys/module/g_webcam/parameters/formats): MJPEG 4K45 by default, the SD
# card as a mass-storage LUN. It goes to /customer/microcam/g_webcam.ko on the camera, from $MICROCAM_STAGE.
# usage: build.sh   (settings: docs/TOOLS.md)
set -e
cd "$(dirname "$0")"
eval "$(python3 ../../tools/hostconf.py --sh)"
K=${KTREE:?KTREE=<the prepared linux-4.9.227 tree>}
ST=${MICROCAM_STAGE:-$(cd ../.. && pwd)/stage}
python3 gen_desc.py yz_desc.h
LOG=$(make -C "$K" M="$PWD" ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules 2>&1) || { echo "$LOG"; exit 1; }
echo "$LOG" | grep -E 'warning: .*yz' || true
mkdir -p "$ST" && cp g_webcam.ko "$ST/"
sha256sum g_webcam.ko
