#!/bin/bash
# Build our kernel for the YIZHAN 4K camera, Linux 7.3.6 for Mercury6, with every module of ours built for it, and the
# camera's device tree (kernel/camera.dts) appended. The configuration is camera_defconfig; mercury6.patch adds the SoC
# to mach-mstar and our drivers to the build (their sources in kernel/src, copied over the tree at each build),
# mercury6-a53.patch the Cortex-A53 entry that leaves the Secure state the boot loaders start the kernel in,
# microcam-log.patch builds the camera's log in (its source kmods/microcam-log, copied in at each build),
# msc313e-wdt.patch makes mainline's watchdog driver run the timer from its probe, uvc-pace.patch makes the UVC function
# send a frame faster than its interval. The same sources give the same image byte for byte: the build's date, user and
# host are fixed, the date being the kernel release's.
# `release`: the kernel of the release set (tools/install/release.py): no initramfs, its root the flash's rootfs (the
# command line in the DTB), the modules for miservice in DIR/obj-linux-7.3.6/modroot. It also gives the rehearsal image
# (rehearsal.img): the same zImage with the rehearsal's device tree (kernel/trial.py rehearsal: no flash device, the
# set's images in RAM).
# `rescue`: the same kernel with the rescue system as its initramfs: kernel/rescue as /init, busybox, omc-flash
# (target/armv7-unknown-linux-musleabihf/release) and the modules of the card and the USB network.
# A rescue image carries the regions it may write, whatever the card's set says: the four, or those named after
# `rescue` (the bench's: `rescue customer`).
# The result: DIR/kernel-out/release.img (rehearsal.img), rescue.img.
# usage: build.sh DIR release|rescue [REGION...]   DIR as rootfs/build.sh's, which must have run there (its compiler
#        and rootfs-out)
set -e
export LANG=C LC_ALL=C
HERE=$(cd "$(dirname "$0")" && pwd)
eval "$(python3 "$HERE/../tools/hostconf.py" --sh)"
DIR=${1:-$(dirname "$KTREE")}
DIR=$(cd "$DIR" && pwd)
SET=$2
case "$SET" in release|rescue) ;; *) echo "usage: build.sh DIR release|rescue [REGION...]"; exit 1 ;; esac
ONLY=${*:3}; ONLY=${ONLY:-KERNEL rootfs miservice customer}
X=$DIR/toolchain-9.1.0/bin/arm-linux-gnueabihf-
ROOTFS=$DIR/rootfs-out
V=7.3.6
K=$DIR/linux-$V
O=$DIR/obj-linux-$V
OUT=$DIR/kernel-out
J=-j$(nproc)
say() { if [ "$MICROCAM_PROGRESS" = at ]; then echo "@show $*"; else echo "$*"; fi; }
[ "$MICROCAM_PROGRESS" = at ] && echo "@stall 300"
[ -x "${X}gcc" ] && [ -x "$ROOTFS/bin/busybox" ] || { echo "build.sh: run rootfs/build.sh $DIR first"; exit 1; }

# the kernel release, checked by sha256, unpacked again whenever our patches change
f=$DIR/linux-$V.tar.xz
sum=8183d475a76a0faffa92d6cd500af421f589dfd0300a0f1060bb875e11d45723
if ! echo "$sum  $f" | sha256sum -c --status 2>/dev/null; then
  say "fetching linux-$V"
  curl -fsSL -o "$f.part" "https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$V.tar.xz"
  echo "$sum  $f.part" | sha256sum -c --status || { echo "build.sh: the sha256 of linux-$V.tar.xz is not $sum"; exit 1; }
  mv "$f.part" "$f"
fi
ours=$(cat "$HERE"/*.patch | sha256sum)
if [ "$(cat "$K/.ours" 2>/dev/null)" != "$ours" ]; then
  rm -rf "$K"; tar -xf "$f" -C "$DIR"
  for p in "$HERE"/*.patch; do patch -d "$K" -p1 -s < "$p"; done
  echo "$ours" > "$K/.ours"
fi
cp "$HERE/../kmods/microcam-log/microcam_log.c" "$K/drivers/misc/microcam_log.c"
cp -r "$HERE/src/." "$K/"

export KBUILD_BUILD_TIMESTAMP="@$(stat -c %Y "$K/Makefile")" KBUILD_BUILD_USER=openmicrocam KBUILD_BUILD_HOST=build
export SOURCE_DATE_EPOCH=${KBUILD_BUILD_TIMESTAMP#@}
mk() { make -s -C "$K" O="$O" ARCH=arm CROSS_COMPILE="$X" "$@"; }
# MAKE TARGETS: the build's output in O/build.log, a line every 30 s while it runs with progress lines on
build() {
  mk $J "$@" 2>&1 | awk -v out="$O/build.log" -v at="$MICROCAM_PROGRESS" \
    '{ print >> out } at == "at" && systime() - t >= 30 { t = systime(); print "@show building the kernel, log line " NR; fflush() }'
  [ "${PIPESTATUS[0]}" = 0 ] || { tail -30 "$O/build.log"; echo "build.sh: failed, the log: $O/build.log"; exit 1; }
}

mkdir -p "$O" "$OUT"; : > "$O/build.log"
cp "$HERE/camera_defconfig" "$O/.config"

"$K/scripts/config" --file "$O/.config" --set-str INITRAMFS_SOURCE "$O/initramfs.list"
mk olddefconfig
say "building linux-$V's modules"
# with the kernel itself (vmlinux), whose exports the modules are checked against and whose list of built-in modules
# modules_install reads; the initramfs inside it is the last build's, or an empty one, until the modules are in it below
[ -e "$O/initramfs.list" ] || echo "dir /dev 0755 0 0" > "$O/initramfs.list"
build vmlinux
build modules
# our modules for this kernel, each from its kmods directory without the build output a 4.9 build left there, beside
# their shared border with Linux (kmods/include); the set's after them, each one's suppliers before it
rm -rf "$O/ext"; mkdir -p "$O/ext"; cp -r "$HERE/../kmods/include" "$O/ext/include"
mods="microcam-ehci udc-msb250x g_webcam microcam-sdmmc microcam-common microcam-miu microcam-msys microcam-voltage microcam-i2c microcam-mhal
  microcam-sys microcam-sensor microcam-mipitx microcam-gfx microcam-rgn microcam-scl microcam-vdec microcam-hdmi
  microcam-isp microcam-ipu microcam-shadow microcam-jpd microcam-ao microcam-ldc microcam-vif microcam-venc
  microcam-panel microcam-disp microcam-ai microcam-vdisp microcam-canvas microcam-fbdev gc8613"
syms=
for m in $mods; do
  rm -rf "$O/ext/$m"; mkdir -p "$O/ext/$m"
  tar -C "$HERE/../kmods/$m" --exclude='*.o' --exclude='*.ko' --exclude='.*.cmd' --exclude='*.mod*' \
    --exclude=modules.order --exclude=Module.symvers --exclude=.tmp_versions --exclude=yz_desc.h -c . | tar -C "$O/ext/$m" -x
  [ $m = g_webcam ] && python3 "$HERE/../kmods/g_webcam/gen_desc.py" "$O/ext/$m/yz_desc.h" >/dev/null
  build M="$O/ext/$m" KBUILD_EXTRA_SYMBOLS="$syms" modules
  syms="$syms $O/ext/$m/Module.symvers"
done
MR=$O/modroot; rm -rf "$MR"
mk INSTALL_MOD_PATH="$MR" modules_install
mkdir -p "$MR/lib/modules/$V/extra"; cp "$O"/ext/*/*.ko "$MR/lib/modules/$V/extra/"
# ours in modules.dep too, each with the modules whose symbols it takes
depmod -b "$MR" -F "$O/System.map" "$V"
# the early set: the USB gadget's modules with what they load, and the card's block device and file system, by symbol (modules.dep) and by name (the functions a
# legacy gadget asks for), ours beside them
early() {  # MODULE...: each module's file and its dependencies' files, relative to the modules directory
  awk -v want=" $* " 'BEGIN { FS = "[: ]+" } { n = $1; sub(/.*\//, "", n); sub(/\.ko$/, "", n); gsub(/-/, "_", n) }
    want ~ " " n " " { for (i = 1; i <= NF; i++) print $i }' "$MR/lib/modules/$V/modules.dep" | sort -u
}

# the rescue's initramfs: /init, busybox and its libraries (the program interpreter and what busybox needs, each name as the
# glibc files link it), the early modules; owned by root, the mode as written here
lib() {  # NAME: the library's line(s), a link to the file it names
  local t; t=$(readlink "$ROOTFS/lib/$1" || true)
  if [ -n "$t" ]; then echo "slink /lib/$1 $t 0777 0 0"; lib "$t"; else echo "file /lib/$1 $ROOTFS/lib/$1 0755 0 0"; fi
}
{
  echo "dir /dev 0755 0 0"; echo "nod /dev/console 0600 0 0 c 5 1"
  for d in proc sys bin lib; do echo "dir /$d 0755 0 0"; done
  echo "dir /tmp 0755 0 0"
  echo "file /init $HERE/rescue 0755 0 0"
  echo "file /bin/omc-flash $HERE/../target/armv7-unknown-linux-musleabihf/release/omc-flash 0755 0 0"
  echo "dir /etc 0755 0 0"; echo "$ONLY" > "$O/rescue-write"; echo "file /etc/rescue-write $O/rescue-write 0644 0 0"
  echo "file /bin/busybox $ROOTFS/bin/busybox 0755 0 0"
  lib ld-linux-armhf.so.3
  for n in $("${X}readelf" -d "$ROOTFS/bin/busybox" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do lib "$n"; done
  m=/lib/modules/$V
  echo "dir /lib/modules 0755 0 0"; echo "dir $m 0755 0 0"
  echo "file $m/modules.dep $MR$m/modules.dep 0644 0 0"
  extra="extra/microcam_usbphy.ko extra/microcam_sdmmc.ko extra/udc-msb250x.ko extra/g_webcam.ko"
  for f in $(early usb_f_rndis usb_f_uvc usb_f_mass_storage mmc_block vfat) $extra; do
    d=$m; for c in $(dirname "$f" | tr / ' '); do d=$d/$c; echo "dir $d 0755 0 0"; done
    echo "file $m/$f $MR$m/$f 0644 0 0"
  done | awk '!seen[$0]++'
} > "$O/initramfs.list"
# the release kernel has none: its root is the flash's
if [ "$SET" = release ]; then
  "$K/scripts/config" --file "$O/.config" --set-str INITRAMFS_SOURCE ""; mk olddefconfig
  say "building linux-$V, the zImage"
else
  say "building linux-$V, the zImage with its initramfs"
fi
build zImage

# the device tree, the camera log's place from camera/install.sh
read -r LOG_BASE LOG_SIZE <<< "$(python3 "$HERE/trial.py" log-region)"
"${X}gcc" -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp -I "$K/include" -DLOG_BASE="$LOG_BASE" -DLOG_SIZE="$LOG_SIZE" \
  $([ "$SET" = release ] && echo -DROOT_FLASH) \
  -o "$O/camera.dts.i" "$HERE/camera.dts"
"$O/scripts/dtc/dtc" -q -I dts -O dtb -o "$O/camera.dtb" "$O/camera.dts.i"

img=$SET
python3 "$HERE/trial.py" image "$O/arch/arm/boot/zImage" "$O/camera.dtb" "$O/System.map" "$OUT/$img.img" $img
sha256sum "$OUT/$img.img"
if [ "$SET" = release ]; then
  "${X}gcc" -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp -I "$K/include" -DLOG_BASE="$LOG_BASE" -DLOG_SIZE="$LOG_SIZE" \
    -DREHEARSAL $(python3 "$HERE/trial.py" rehearsal-span) -o "$O/rehearsal.dts.i" "$HERE/camera.dts"
  "$O/scripts/dtc/dtc" -q -I dts -O dtb -o "$O/rehearsal.dtb" "$O/rehearsal.dts.i"
  python3 "$HERE/trial.py" image "$O/arch/arm/boot/zImage" "$O/rehearsal.dtb" "$O/System.map" "$OUT/rehearsal.img" rehearsal
  sha256sum "$OUT/rehearsal.img"
fi
