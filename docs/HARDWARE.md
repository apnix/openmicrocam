# Supported hardware — the YIZHAN 4K HDMI/USB microscope camera

OpenMicroCam is developed and tested on one camera: the **YIZHAN 4K** HDMI/USB microscope camera, built on the SigmaStar
SSC8836 ("Mercury6") SoC with a GalaxyCore GC8613 image sensor. Every other camera on this platform is at best a
candidate: none is tested, and the same firmware is not proven to run on any other label.

## The tested camera

| mark | value |
|---|---|
| product | sold as «YIZHAN 4K 60MP UHD … HDMI Type-C» digital microscope camera, model **XHU4012** in the listing; the housing reads «YIZHAN 4K ULTRA HD» |
| main board | silkscreen **«oseecam WS03 V5.0 2023.09.16»**; HDMI, SD card and sensor on flat cables (sensor FPC «MIPI 4Lane»); 24 MHz crystal |
| SoC | SigmaStar **SSC8836** (Mercury6, SDK "Tiramisu"), device-tree model `MERCURY6 SSC019A-S01A-S`; 2 × Cortex-A53; 256 MB DRAM. The package marking under the heatsink is not read |
| sensor | GalaxyCore **GC8613**, variant YN (register 0x03f2 = 0x03; chip id 0x03f0 / 0x03f1 = 0x86 / 0x13), I2C bus 1, 7-bit address 0x10. Sellers' listings call it «IMX415» or «IMX415L»; the camera does not carry that Sony part, and the listing's 60 MP is not the sensor's resolution (8 MP, 3840 × 2160). How to tell from a listing: it says «IMX415» or «IMX415L» together with a 1/2.7" sensor size — this camera's listing does [R listing, 2026-11-12] — while Sony's IMX415 is a 1/2.8" part and the GC8613 a 1/2.7" one [S Sony's product flyer; lens and camera datasheets naming the GC8613] |
| flash | 16 MiB SPI NOR, Zbit ZB25VQ128 |
| power | over USB-C, the same port as the data [S owner, 2026-11-12] |
| serial console | a 7-pad group near the J1 connector (RX / GND / 3.3 V; TX on the middle pad), 115200 8N1; the fallback way in ([SHELL-ACCESS.md](SHELL-ACCESS.md)) |
| USB identity, stock | composite device `0ac8:3420`, strings «Linux Foundation» / «Webcam gadget», interface «4K Camera»; UVC camera plus an RNDIS network (camera at 192.168.1.100, a shell over telnet, stock login `root` / `ws123321` [S a public video of this camera; R its hash in the dump's `/etc/shadow`]); with a microSD card in, the stock firmware does not come up on USB as either |

![YIZHAN 4K microscope camera main board oseecam WS03 V5.0, front: SigmaStar SSC8836 under the heatsink, HDMI OUT, SD](images/yizhan-4k-microscope-camera-board-oseecam-ws03-front.jpg)

The main board, front: the silkscreen «oseecam WS03 V5.0 2023.09.16», the SigmaStar SSC8836 under the heatsink, the HDMI OUT
and SD connectors, the 24 MHz crystal, the serial console pads by J1.

![YIZHAN 4K microscope camera main board oseecam WS03, back: SPI NOR flash Zbit ZB25VQ128, MIPI 4Lane sensor connector](images/yizhan-4k-microscope-camera-board-oseecam-ws03-back.jpg)

The back: the 16 MB SPI NOR flash Zbit ZB25VQ128 that holds the firmware, the «MIPI 4Lane» connector of the GC8613 sensor's
flat cable.

More photos of the camera inside: [`images/inside/`](images/inside/).

The stock firmware it was tested with:

| part | build |
|---|---|
| IPL | `MVX4##m6##ga0090c8IPL_###########XVM` |
| U-Boot | 2015.01 «M6», built 2025-06-03 |
| kernel | Linux 4.9.227 `#44 SMP PREEMPT Thu Mar 5 18:01:23 CST 2026`, gcc 9.1.0; release tag `MVX4##M6##gc8e0e527dKL_LX409##[BR:WS_H1605_NOR_8836_IMX662]` |
| MI media stack | `project_commit.7251436 sdk_commit.80327e1 build_time.20220721` |
| stock sensor driver | `MVX3M6__g2029d13af-dirty`, tree `Tiramisu_DLS00V012_8836_UVC`, built 2025-09-20 |
| application version | `/customer/version.txt` = `W11861322604301` |
| NOR image | 16 MiB; its sha256 and every part's: [`stock-parts.tsv`](../tools/install/stock-parts.tsv) |

OpenMicroCam builds against these exact vendor parts: its build links against the media libraries of that build, and
the camera's system takes from the dump the vendor data its parts open (the video encoder's and the IPU's firmware, the
media stack's configuration files). [`tools/install/stock-parts.tsv`](../tools/install/stock-parts.tsv) lists every
vendor file and flash region with its checksum, [`firmware/blobs.md`](firmware/blobs.md) what each is; a camera whose
files differ is a different firmware build.

What of the installation ([INSTALL.md](INSTALL.md)) has been tried on this camera, OpenMicroCam 1.0 (Linux 7.3.6). In
every install, update and restore below a microSD card was in the camera, which the installer armed as the way back
before its first write; on the stock firmware the card was mounted by hand.

| step | tried |
|---|---|
| `install.py dump` | yes, on a camera running the stock kernel with OpenMicroCam 0.9.x: each part equal to the camera's second read; on the stock firmware itself, not yet |
| unpack the dump, check it (`unpack-dump.py`, `checkparts.py`) | yes: 227 of 227 files equal to the earlier unpack, 186 of 186 parts same |
| the build | each part, built and installed on the camera; from a fresh clone, by [INSTALL.md](INSTALL.md) alone, not yet |
| `install.py install` from the stock firmware | yes, with a test copy of the stock firmware whose card hook and one boot-loader setting line were taken out: 2 min 24 s; Linux 7.3.6 from the flash, `microcamd` running, the settings and login carried |
| `install.py install` from OpenMicroCam 0.9.x | yes: 226 flash blocks written and read back in 63 s; a cold boot in about 21 s; USB MJPEG 3840 × 2160 at 43.8 fps; `cam check smoke` passes but for one case (H.264 at 424 × 240 refused), which fails the same on 0.9.x |
| `install.py install` with no card in the camera | not yet |
| an update, `install.py install --release` | yes, four without a power cut: 1 min 26 s to 2 min 12 s each; the settings and login unchanged after the first |
| a power cut during an update | yes, two: 28 s and 50 s after the camera stopped its system; at the next power-on the card finished the write, OpenMicroCam started |
| `/customer` erased | yes: at the next power-on the card wrote it whole in 15 s, the settings kept, OpenMicroCam started |
| `install.py confirm`, `install.py dump --complete` | yes |
| `install.py restore` | yes, to the test copy of the stock firmware: the flash equal to it, the stock firmware started with video; to the stock firmware itself, not yet |
| the rescue card: `install.py rescue --card`'s files | yes, put on the card through the camera on 0.9.x: the flash written from them and read back, 0.9.x started; copied to the card on a computer, or to the stock firmware (`--set capture`), not yet |
| `install.py dump --card` | yes, its files put on the card through the camera: `FLASH.BIN` in about 1 min |
| over the serial console: `install.py dump --serial`, `restore-region.sh` | yes: the full 16 MB in 17 s, CRC32 and sha256 equal to the first dump; `customer` erased, written and read back in 38 s |
| with a microSD card in, the stock firmware on USB | a storage gadget only (`0525:a4a5`), no camera and no network |

## Candidates — not tested

Cameras that share the platform or the maker. None is tested; listed so owners know where to look, not as supported.

| camera | what it shares | what differs or is unknown |
|---|---|---|
| OSEECAM H1605 / H1605-C (the board maker's own 4K HDMI + USB camera) | the kernel's release tag names `WS_H1605`; the same USB resolution list | the H1605-C page names a Sony sensor |
| Yizhan XHU4006 | the same vendor application and MI SDK build, the same «Mercury6» machine | IMX678 sensor, SPI NAND flash, another board |
| PHONEFIX «4K-C1» and other listings with the same specification text (42 × 42 × 46 mm, 1/2.7", 4K30 HDMI) | the listing text and the housing | board not seen |

What a camera with another label but the same board would most likely differ in: the sensor (another driver and IQ file),
the flash type and layout (NAND boards use another loader), the MI build (struct sizes and ids change) and the kernel
build (our modules would not load). `tools/install/checkparts.py` on a dump of it tells which.
