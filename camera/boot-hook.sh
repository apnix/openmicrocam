# OpenMicroCam boot hook for the YIZHAN 4K camera's own /customer/demo.sh, which sources it as its second line and calls
# microcam_start just before the line that would start the vendor's application (camera/install.sh puts both lines in and
# takes them out again). The rest of the camera's boot script runs as the vendor wrote it; this hook changes it only
#   - as the stock module list is loaded: an insmod wrapper puts each of our MI modules (microcam_NAME.ko in
#     /customer/microcam) in place of the vendor's mi_NAME.ko, and loads ours that have no vendor counterpart; so with
#     fbdev.ko and mhal.ko (microcam_fbdev.ko, microcam_mhal.ko);
#   - our user libraries (/customer/microcam/lib) come before the vendor's /config/lib for the programs it starts;
#   - before the first of them: the camera's log (microcam_log.ko), which every kernel message goes to and the serial
#     console gets only the urgent ones from;
#   - the login, when `install.py access` (the serial fallback) set one: /customer/shadow.custom over the read-only
#     /etc/shadow; without it the camera keeps its stock login;
#   - at microcam_start: microcamd starts instead of the vendor's application, and demo.sh ends there; the SD card
#     script's name (U-Boot's SdUpgradeImage) is set back to H161X.bin when it is not, as the rest of demo.sh would.
# A file MICROCAM-STOCK in the SD card's root leaves the boot the vendor's own but for the camera's log, loaded before the
# card can be read (no other module of ours, no login, the vendor's application). A camera without microcamd on its flash
# runs the vendor's application on our modules and libraries, without the log.
# A file NAME.stock in /customer/fast gives the next boot the vendor's mi_NAME.ko (consumed by it): the compare testers'
# way onto the stock module. Switches in /customer/fast: NAME.ok = always, NAME.try = the next boot only (consumed by it):
#   microcam  start microcamd (app-start.sh)
#   udc       our USB controller driver; usb.try tries udc-msb250x.try.ko and g_webcam.try.ko (udc-insmod.sh)
#   enabled   our sensor driver /customer/fast/drv_ms_cus_gc8613_MIPI.ko; drv.try names another driver file there
# A trial boot (drv.try, usb.try) reboots by itself, back onto the usual set, when 100 s after start the laptop has not
# configured the camera's USB device.
# A trial set: files of ours in /customer/microcam/next (modules, lib/) stand before the usual ones for the boot that
# next.try gives, which takes the file off before its first module loads, so a power-on after it is on the usual set; a
# file there may be a link to the SD card (/mnt), read once the card is mounted (microcam_decide). That
# boot reboots at once on a kernel oops or soft lockup, opens the hardware watchdog before its first module and feeds it
# while the boot goes on: a step (a module's load, the way to microcamd) that takes 30 s stops the feeding, and the
# watchdog resets the camera. Just before microcamd starts the device is closed for it, the timer running, and microcamd
# opens and feeds it. The boot reboots 240 s after its start unless the laptop confirmed the set (/tmp/microcam-next.ok).
# An early driver of ours (microcam_ehci.ko, microcam_sdmmc.ko, microcam_sata.ko: the USB host, the SD card, SATA, loaded
# before the card or the laptop can be reached) loads only from the trial set, on flash, and only with the watchdog open:
# the usual set keeps the vendor's, so the next power-on after a failed trial needs neither the card nor USB.
MICROCAM_DIR=/customer/microcam
FASTDIR=/customer/fast
MICROCAM_STOCK=
MICROCAM_NEXT=
MICROCAM_ARMED=
MICROCAM_FEEDER=
if [ -f $FASTDIR/next.try ] && [ -d $MICROCAM_DIR/next ]; then
  rm -f $FASTDIR/next.try; sync
  MICROCAM_NEXT=$MICROCAM_DIR/next
  echo 1 > /proc/sys/kernel/panic_on_oops; echo 1 > /proc/sys/kernel/softlockup_panic; echo 5 > /proc/sys/kernel/panic
  # the boot's step (microcam_step) and the watchdog's feeder: fed while the step changes, closed at microcamd's start
  MICROCAM_STEP=0; echo 0 > /tmp/microcam-boot.step; rm -f /tmp/microcam-boot.armed /tmp/microcam-boot.handed
  ( exec 3>/dev/watchdog0 && echo . >&3 || exit 1; : > /tmp/microcam-boot.armed; LAST=; n=0
    while [ ! -e /tmp/microcam-boot.handed ] && [ $n -lt 30 ]; do
      read S < /tmp/microcam-boot.step; if [ "$S" = "$LAST" ]; then n=$((n + 1)); else LAST=$S; n=0; fi
      echo . >&3; sleep 1
    done
    [ -e /tmp/microcam-boot.handed ] || echo "<3>microcam-boot: step $LAST stuck 30 s, watchdog no longer fed" > /dev/kmsg ) &
  MICROCAM_FEEDER=$!
  # no module before the watchdog is open and fed once: that happens in the feeder, so the boot waits for it (1 s at most)
  i=0; while [ ! -e /tmp/microcam-boot.armed ] && [ $i -lt 20 ] && kill -0 $MICROCAM_FEEDER 2>/dev/null; do usleep 50000; i=$((i + 1)); done
  if [ -e /tmp/microcam-boot.armed ]; then MICROCAM_ARMED=1
  else echo "<3>microcam-boot: watchdog not open, the early drivers stay the vendor's" > /dev/kmsg; fi
  ( sleep 240; [ -f /tmp/microcam-next.ok ] || { echo "<3>microcam-boot: trial set not confirmed, reboot" > /dev/kmsg; reboot -f; } ) &
  echo "<6>microcam-boot: trial set $MICROCAM_NEXT" > /dev/kmsg
fi

# the trial boot's next step, which keeps the watchdog fed
microcam_step() {
  [ -n "$MICROCAM_NEXT" ] || return 0
  MICROCAM_STEP=$((MICROCAM_STEP + 1)); echo "$MICROCAM_STEP $1" > /tmp/microcam-boot.step
}

# a file of ours: the trial set's when it has one
microcam_file() { if [ -n "$MICROCAM_NEXT" ] && [ -f $MICROCAM_NEXT/$1 ]; then echo $MICROCAM_NEXT/$1; else echo $MICROCAM_DIR/$1; fi; }

# decided once, at the first module of ours: by then the card is detected and mdev mounts it on /mnt
microcam_decide() {
  [ -n "$MICROCAM_STOCK" ] && return 0
  MICROCAM_STOCK=0
  if [ -e /dev/mmcblk0 ]; then
    for i in 1 2 3 4 5 6 7 8 9 10; do grep -q ' /mnt ' /proc/mounts && break; usleep 200000; done
    [ -f /mnt/MICROCAM-STOCK ] && MICROCAM_STOCK=1
  fi
  [ $MICROCAM_STOCK = 1 ] && return 0
  [ -f /customer/shadow.custom ] && mount -o bind /customer/shadow.custom /etc/shadow
  return 0
}

# a stock module's line (NAME.ko after its prefix): ours, microcam_NAME.ko, in its place when it is installed; the stock
# one when ours does not load (every module above it needs one of the two) or when a tester asks for it for one boot
# (NAME.stock)
microcam_swap() {
  NAME=$1; shift; OURS=$(microcam_file microcam_$NAME.ko)
  if [ $MICROCAM_STOCK = 0 ] && [ -f $OURS ]; then
    if [ -f $FASTDIR/$NAME.stock ]; then
      rm -f $FASTDIR/$NAME.stock; sync
    else
      VENDOR=$1; shift
      command insmod $OURS "$@" && return 0
      set -- "$VENDOR" "$@"
    fi
  fi
  command insmod "$@"
}

# an early driver's line (NAME: ehci, sdmmc, sata): ours from the trial set when the watchdog is open, the vendor's when
# ours does not load
microcam_early() {
  NAME=$1; shift; OURS=$MICROCAM_NEXT/microcam_$NAME.ko
  if [ -n "$MICROCAM_ARMED" ] && [ -f $OURS ]; then
    VENDOR=$1; shift
    if command insmod $OURS "$@"; then echo "<6>microcam-boot: early $NAME ours" > /dev/kmsg; return 0; fi
    echo "<3>microcam-boot: early $NAME ours did not load, the vendor's" > /dev/kmsg
    set -- "$VENDOR" "$@"
  fi
  command insmod "$@"
}

# a stock MI module's line (mi_NAME.ko)
microcam_mi() {
  NAME=${1##*/mi_}; microcam_swap ${NAME%.ko} "$@"
}

# the stock list's insmod lines come through here
insmod() {
  microcam_step "${1##*/}"
  case "$1" in
  */ehci-hcd.ko) microcam_early ehci "$@"; return ;;
  */kdrv_sdmmc.ko) microcam_early sdmmc "$@"; return ;;
  */mdrv-sata-host.ko) microcam_early sata "$@"; return ;;
  */mi_*.ko)
    microcam_decide
    microcam_mi "$@"
    # ours without a vendor counterpart, once the MI modules it calls into are in
    case "$1" in */mi_vdisp.ko)
      CANVAS=$(microcam_file microcam_canvas.ko)
      [ $MICROCAM_STOCK = 0 ] && [ -f $CANVAS ] && command insmod $CANVAS ;;
    esac
    return 0 ;;
  */fbdev.ko)
    microcam_decide
    microcam_swap fbdev "$@"
    return ;;
  */mhal.ko)
    microcam_decide
    microcam_swap mhal "$@"
    return ;;
  */gc8613_MIPI.ko)
    microcam_decide
    DRV=$1
    if [ $MICROCAM_STOCK = 0 ] && [ -f $FASTDIR/enabled ] && [ -f $FASTDIR/drv_ms_cus_gc8613_MIPI.ko ]; then
      OURS=$FASTDIR/drv_ms_cus_gc8613_MIPI.ko
      if [ -f $FASTDIR/drv.try ]; then OURS=$FASTDIR/$(cat $FASTDIR/drv.try); rm -f $FASTDIR/drv.try; sync; TRIAL=1; fi
      shift
      # the vendor's driver when ours does not load: no sensor driver at all leaves the camera without video
      if command insmod $OURS "$@"; then DRV=$OURS; return 0; fi
      set -- "$DRV" "$@"
    fi ;;
  */udc-msb250x.ko)
    microcam_decide
    # udc-insmod.sh picks the driver and loads it with insmod, which is this function again: its own calls go through
    if [ -z "$MICROCAM_UDC" ] && [ $MICROCAM_STOCK = 0 ] && [ -f $MICROCAM_DIR/udc-insmod.sh ]; then
      MICROCAM_UDC=1; . $MICROCAM_DIR/udc-insmod.sh; MICROCAM_UDC=; return 0
    fi ;;
  esac
  command insmod "$@"
}

# where demo.sh would start the vendor's application: microcamd instead, and the end of demo.sh
microcam_start() {
  microcam_decide
  [ $MICROCAM_STOCK = 0 ] && [ -f $MICROCAM_DIR/app-start.sh ] || return 0
  # our libraries ahead of the vendor's: microcamd's and the menu's RUNPATH /config/lib comes after this path
  [ -d $MICROCAM_DIR/lib ] && export LD_LIBRARY_PATH=$MICROCAM_DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
  [ -n "$MICROCAM_NEXT" ] && [ -d $MICROCAM_NEXT/lib ] && export LD_LIBRARY_PATH=$MICROCAM_NEXT/lib:$LD_LIBRARY_PATH
  # the trial boot's feeder closes the watchdog (one opener at a time) and microcamd opens it at its start; the timer runs
  # meanwhile, so a hang on the way (the gadget's load) resets the camera
  if [ -n "$MICROCAM_FEEDER" ]; then : > /tmp/microcam-boot.handed; wait $MICROCAM_FEEDER; MICROCAM_FEEDER=; fi
  . $MICROCAM_DIR/app-start.sh    # MICROCAM=1 when it started microcamd
  [ -n "$MICROCAM" ] || return 0
  # scaler clock 432 → 480 MHz: at 432 the scaler cannot write a 3840-wide output at the line time of the fast 4K modes
  echo 480000000 > /sys/devices/virtual/mstar/mscl/clk
  # the card script's name: a U-Boot reset saves another one, and demo.sh's line that puts it back does not run now
  [ "$(/etc/fw_printenv SdUpgradeImage 2>/dev/null)" = SdUpgradeImage=H161X.bin ] || /etc/fw_setenv SdUpgradeImage H161X.bin
  if [ -n "$TRIAL" ]; then
    (sleep 100
     # the host's SET_CONFIGURATION makes the controller's state "configured": the gadget bound and the laptop sees it
     # (a loaded g_webcam and usb0's address are there also when the gadget's bind failed)
     if grep -qxF configured /sys/class/udc/*/state 2>/dev/null; then echo ok > $FASTDIR/trial.log
     else echo "usb device not configured by the host, reboot" > $FASTDIR/trial.log; sync; reboot; fi) &
  fi
  exit 0
}

# the camera's log (microcam_log.ko) in the DRAM above Linux (256 MiB at 0x20000000; LX_MEM is Linux's part): every
# kernel message from the boot on (a new console gets the kernel's buffer only up to the console level, so that opens
# first), the serial console getting only what the log passes on; without it KERN_ERR stays off the serial console:
# written synchronously at 115200 baud, an error reported per frame there holds the USB stream below its rate
# loaded as the hook is sourced, before the vendor's first module (on a trial boot after the watchdog is open);
# MICROCAM-STOCK, read only once the card is up, does not keep it out
if [ -f $MICROCAM_DIR/microcamd.xz ]; then
  LOG=$(microcam_file microcam_log.ko); microcam_step microcam_log.ko
  LX=$(sed -n 's/.*LX_MEM=\(0x[0-9a-fA-F]*\).*/\1/p' /proc/cmdline)
  echo 8 > /proc/sys/kernel/printk
  [ -f $LOG ] && [ -n "$LX" ] && command insmod $LOG base=$((0x20000000 + LX)) size=$((0x10000000 - LX)) ||
    echo 3 > /proc/sys/kernel/printk
fi
