# OpenMicroCam — open firmware for the YIZHAN 4K microscope camera (XHU4012)

> **OpenMicroCam 1.0 beta.** This branch, `1.0-own-linux7`, is where release 1.0 is being built: all of the camera's
> software our own, on a Linux 7 kernel. It works on the tested camera, is not fully tested yet and will still change;
> the released firmware is `main`.

![OpenMicroCam — open firmware for the YIZHAN 4K (XHU4012) HDMI/USB microscope camera, SigmaStar SSC8836, GC8613: the camera and its picture with the on-screen menu](docs/images/yizhan-4k-microscope-camera-openmicrocam.png)

OpenMicroCam is an independent open firmware for the **YIZHAN 4K** HDMI/USB microscope camera, built on the SigmaStar
SSC8836 (Mercury6) with a GalaxyCore GC8613 sensor. It began with a sensor driver of its own — the stock one has a single
mode — and grew into a daemon, `microcamd`, that takes the place of the vendor's application: live video to HDMI and USB
(UVC), an on-screen menu, photos and recording.

> **Status:** in this branch the camera boots on our modules and libraries and shows its picture on HDMI and USB. What is
> described below works on the tested camera with `main`. The documentation, the install scripts and the tools are still
> being tidied up.

## This branch: 1.0 beta

Release 1.0 is prepared here in the open: every part of the camera's software our own, on a Linux 7 kernel. What it
brings:

- **Our own kernel modules in place of SigmaStar's closed ones:** the MI modules and every hardware block under them
  (sensor input, ISP, scaler, display, HDMI, video and JPEG codecs, audio), the framebuffer, the USB gadget, the SD,
  SATA, I2C, msys and voltage drivers.
- **Our own user libraries** in place of the vendor's `libmi_*`, its OS layer, its 3A and ISP algorithm libraries and
  its IQ file format: a program written for the vendor's libraries runs on ours unchanged.
- **A current Linux kernel (7.3)** in place of the stock 4.9: the Mercury6 clocks, pins, RTC, NOR flash, DMA and memory
  controller drivers written for it.
- **busybox and glibc built from their sources.**
- **A test for every part** that runs the same calls on ours and on the vendor's, function by function, on a computer.

## How it differs from the stock firmware

The stock firmware captures only 4K at 30 frames a second: its sensor driver has no other mode. The 60 frames of 1080p on
HDMI it advertises are each frame repeated. OpenMicroCam has a sensor driver of its own with a mode for each output, and
every frame in a second is a real one.

| | Stock | OpenMicroCam |
|---|---|---|
| USB | 4K, 2K, 1080p — up to 30 fps | 4K up to 45, 2K up to 66, 1080p up to 120 fps |
| HDMI | 4K30; 1080p60 from 30 real frames | 4K30, 2K60, 1080p60 |
| Recording | 4K30 and 1080p30, 10 Mbit/s | 4K up to 25, 2K up to 50, 1080p up to 100 fps; 4K at 20 Mbit/s |

- **Low latency over USB:** in H.264 4K a frame reaches the computer in about 40 ms.
- **The monitor is not reset:** the stream to the computer starts and stops without interrupting the picture on the monitor.
- **Recording does not stop the rest:** it runs beside the stream and the monitor, and a photo can be taken while recording.
- **Sharper in motion:** the noise reduction that smears texture in motion on the stock firmware is off.
- **The menu in the USB video:** seen on the monitor and on the computer alike.

## Supported hardware

| | |
|---|---|
| Tested camera | YIZHAN 4K, model XHU4012 — sold as «YIZHAN 4K 60MP UHD … HDMI Type-C» digital microscope camera; the housing reads «YIZHAN 4K ULTRA HD» |
| Board | marked «oseecam WS03 V5.0 2023.09.16» |
| SoC | SigmaStar SSC8836 (Mercury6) |
| Sensor | GalaxyCore GC8613, 1/2.7" — sellers' listings name it «IMX415» or «IMX415L»; the 1/2.7" size in a listing gives it away (Sony's IMX415 is 1/2.8") |
| Flash | 16 MB SPI NOR |

Other 4K microscope cameras on the same SigmaStar platform are probable candidates, none of them tested. A camera sold
under another name may carry a different board, sensor or stock firmware version. The exact marks and the candidates:
[docs/HARDWARE.md](docs/HARDWARE.md).

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — how `microcamd` is built: its blocks, the pipeline model, the data paths.
- [docs/HARDWARE.md](docs/HARDWARE.md) — the tested camera with its exact marks, and untested candidates.
- [docs/INSTALL.md](docs/INSTALL.md) — dump your camera, check it, build, install, and back to stock, all over its USB
  cable; the stock camera's shell login is its known default, `root` / `ws123321`.
- [docs/firmware/INDEX.md](docs/firmware/INDEX.md) — the specification of the camera's stock firmware, component by
  component: boot chain, kernel, SigmaStar MI and mhal media stack, ISP, codecs, the vendor's applications.

## How to install

In this branch OpenMicroCam runs on our Linux 7.3 kernel. A few files of the stock firmware it still uses are not in
this repository — the codec's and the IPU's firmware, the image tuning file, the media configuration files and the
vendor's `config_tool`: the build takes them from a dump of your own camera, so the dump comes first.
The boot logo stays the vendor's: the installer does not write the flash region U-Boot shows it from yet.
[docs/INSTALL.md](docs/INSTALL.md) takes you through it on a computer with Linux, the camera connected over USB: save
the original firmware, build, install, and restore the original firmware; also with a microSD card and over the serial
console.
