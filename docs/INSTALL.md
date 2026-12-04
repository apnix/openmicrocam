# Installing OpenMicroCam on the YIZHAN 4K microscope camera

For the YIZHAN 4K HDMI/USB microscope camera (SigmaStar SSC8836 / Mercury6, GC8613); the tested board and firmware are in
[HARDWARE.md](HARDWARE.md).

You need Linux (Debian/Ubuntu); Windows and macOS are not tried. The camera is connected to the computer over USB, with
no microSD card in it: with a card in, the stock firmware shows the camera only as a USB drive, without the network
the installer works over. Run every command from the repository's root; what the commands make is kept in `work/` and
`target/`.

## Save the original firmware

The copy of the camera's flash is what the build takes from the camera and the way back to the original firmware.

Install what unpacks the copy:

```sh
sudo apt install squashfs-tools pipx && pipx install jefferson
```

Take the copy: the installer reads the flash over the camera's USB network, checks each part against a second read by
the camera, and checks that the camera carries the firmware OpenMicroCam is tested with.

```sh
tools/install/install.py dump
```

After a successful run the copy is in `work/records/<the camera's MAC address>/`, and `work/dump` holds it unpacked
for the build.

## Build OpenMicroCam

The build makes the camera's whole system from source: the cross compiler, the root file system, Linux with our drivers
and modules, the media libraries, `microcamd` and the program that writes the flash.

```sh
tools/install-toolchain.sh                                                     # Rust, zig, the ARM cross compiler
sudo apt install make gcc g++ m4 gawk bzip2 libgmp-dev libmpfr-dev libmpc-dev flex bison bc mtd-utils
export PATH=$HOME/.cargo/bin:$HOME/.local/bin:$PATH
tools/mk-linklibs.sh                                                           # the copy's media libraries, for linking
rootfs/build.sh                                                                # the cross compiler, busybox and glibc
cargo zigbuild --release --target armv7-unknown-linux-gnueabihf.2.30           # microcamd and its menu
cargo zigbuild --release -p omc-flash --target armv7-unknown-linux-musleabihf  # omc-flash, the flash writer
for l in libs/*/; do make -C $l; done                                          # the media libraries
kernel/build.sh work/build release                                             # Linux 7.3.6 and our modules
kernel/build.sh work/build rescue                                              # the rescue card's system
```

The first `rootfs/build.sh` downloads and builds a compiler; a second run keeps what is built already.

## Install OpenMicroCam

The installer saves your settings and the camera's login from the camera, makes the flash images from the build, and
sends them to the camera; the camera then stops its system, writes the parts of its flash that differ, reads each part
back and restarts into OpenMicroCam.

```sh
tools/install/install.py install
```

The camera leaves USB for about 2 minutes. Do not cut its power then; if the power is cut, the rescue card brings the
camera back (below).

Power the camera off and on, and check that it shows video. Then mark the install as proven: it becomes the one the
rescue card writes back.

```sh
tools/install/install.py confirm --set 1.0beta
```

The stock firmware does not show the last 832 KiB of the flash; OpenMicroCam does. Add them to the copy of the
original firmware, so that the copy is the whole flash:

```sh
tools/install/install.py dump --complete
```

## Update OpenMicroCam

An update is an install of a new build under a new name. Build again, then install it with a name of your own (here
`1.0.1`): a name not used before on this camera, with no `-`, `/` or space, not starting or ending with a dot.

```sh
tools/install/install.py install --release 1.0.1
```

Power the camera off and on, check that it shows video, and mark the update as proven:

```sh
tools/install/install.py confirm --set 1.0.1
```

## Restore the original firmware

The installer writes the copy taken by `install.py dump` back to the flash in the same way, and the camera restarts
into the original firmware.

```sh
tools/install/install.py restore
```

From then on the camera's login is the vendor's again.

## If the camera does not start: the rescue card

A microSD card brings back a camera that does not start, also after a power cut during an install or an update: at
power-on the camera's boot loader starts a small system from the card, which writes the flash again.

Make the card's files: by default the last proven install, with `--set capture` the original firmware.

```sh
tools/install/install.py rescue --card work/card/rescue
```

Copy everything from `work/card/rescue` to the root of a FAT32 card: `RESCUE.IMG`, the `SET` folder, `H161X.bin`
and `SigmastarUpgrade.bin`. If the card already has files with these names, replace them. Put the card into the
camera and power it on: the camera writes its flash and restarts. A card left in does nothing at the next power-on.
After a rescue to the original firmware, take the card out: with a card in, the stock firmware is only a USB drive.

## Other ways

### Save the firmware with a microSD card

When the camera's login is refused, a microSD card can carry the copy of the flash instead of the network. The card
must be formatted as FAT32.

1. Run this command. It creates the `work/card/dump` folder with three files.

   ```sh
   tools/install/install.py dump --card
   ```
2. Copy these three files to the root of the card. If the card already has files with these names, replace them.
3. Insert the card into the camera, power it on and wait for it to boot. The camera writes its flash to `FLASH.BIN`
   on the card.
4. Copy `FLASH.BIN` from the card back to `work/card/dump`.
5. Run the same command again. It checks the copy and saves it as `install.py dump` does.

   ```sh
   tools/install/install.py dump --card
   ```

### Over the serial console (UART)

When neither the network nor the rescue card works, the serial console saves the camera's firmware and writes the
original firmware back. The console carries only the commands for the camera's boot loader: sending the firmware itself
over it would take too long, so a microSD card carries it. How to connect to the console:
[SHELL-ACCESS.md](SHELL-ACCESS.md).

You need a card of 1 GB or more. The firmware is written straight to the card, bypassing the file system: no files
appear on the card, and any data stored in that place is destroyed. Use a card with no data you need, and format it
afterwards.

First start the console bridge in a separate terminal and leave it running.

```sh
python3 tools/cam/uart.py bridge
```

**Save the camera's firmware**

1. Insert the card into the camera and run this command.

   ```sh
   tools/install/install.py dump --serial
   ```
2. If the command asks, power the camera off and on. The camera writes its firmware to the card; this takes about
   20 seconds.
3. Power the camera off, move the card to a card reader and run the command again with the card's device (for example
   `/dev/sdb`). It reads the firmware from the card, checks it and saves it as `install.py dump` does.

   ```sh
   tools/install/install.py dump --serial --reader /dev/sdX
   ```

**Write the original firmware back**

1. Insert the card into a card reader and run this command. It writes the saved firmware to the card.

   ```sh
   tools/install/restore-region.sh /dev/sdX
   ```
2. Move the card to the camera and run this command. It writes the firmware to the camera.

   ```sh
   tools/install/restore-region.sh
   ```
3. If the command asks, power the camera off and on. Do not touch the power while the write is in progress.

To write only one part of the firmware instead of all of it, add its name in the second step, for example
`tools/install/restore-region.sh customer`. The parts: `KERNEL`, `rootfs`, `miservice`, `customer`, `MISC`.
