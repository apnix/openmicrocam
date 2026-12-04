#!/bin/sh
# Prepare a Linux 4.9.227 tree for building OpenMicroCam's kernel modules against the YIZHAN 4K camera's stock kernel:
# vanilla 4.9.227 from kernel.org (checked by sha256), kernel-4.9.227.patch and kernel-4.9.227.defconfig beside this
# script, `make modules_prepare`, then a probe module checks what the stock kernel and modules show: the vermagic string,
# Thumb-2 code, and structure layouts read in the stock Image, its modules and its slab caches.
# usage: prepare-ktree.sh [DIR]  → DIR/linux-4.9.227; DIR defaults to the directory of KTREE (work/build here), and a
#        DIR of your own is then named by KTREE=DIR/linux-4.9.227 (docs/TOOLS.md «Settings»)
# Needs the arm-linux-gnueabihf cross gcc, make, gcc, flex, bison, bc, curl, xz, patch. Re-running it reuses the download.
set -e
V=4.9.227
SHA=38c485b411a14e825f8a66a5c2e64f1480397325a5f692b4929f68d228070c5f
URL=https://cdn.kernel.org/pub/linux/kernel/v4.x/linux-$V.tar.xz
HERE=$(cd "$(dirname "$0")" && pwd)
eval "$(python3 "$HERE/../hostconf.py" --sh)"
DIR=${1:-$(dirname "$KTREE")}
mkdir -p "$DIR"; DIR=$(cd "$DIR" && pwd)
T=$DIR/linux-$V.tar.xz
K=$DIR/linux-$V
M="make -s -C $K ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf-"
if ! echo "$SHA  $T" | sha256sum -c --status 2>/dev/null; then
  echo "fetching $URL"
  curl -fL --progress-bar -o "$T.part" "$URL"
  echo "$SHA  $T.part" | sha256sum -c --status || { echo "prepare-ktree: the download's sha256 is not $SHA"; exit 1; }
  mv "$T.part" "$T"
fi
[ -d "$K" ] || { echo "unpacking"; tar -xf "$T" -C "$DIR"; }
grep -q ARCH_MERCURY6 "$K/arch/arm/Kconfig" || patch -d "$K" -p1 -N -s < "$HERE/kernel-$V.patch"
cp "$HERE/kernel-$V.defconfig" "$K/.config"   # kconfig reads its own comment lines and skips the rest
$M olddefconfig >/dev/null 2>&1
for want in 'CONFIG_PREEMPT=y' 'CONFIG_THUMB2_KERNEL=y' 'CONFIG_ARM_MODULE_PLTS=y' '# CONFIG_MODVERSIONS is not set' \
            '# CONFIG_CACHE_L2X0 is not set' 'CONFIG_DMA_CMA=y' 'CONFIG_USB_GADGET=m' 'CONFIG_DEBUG_SPINLOCK=y' \
            'CONFIG_ARCH_MERCURY6=y' 'CONFIG_ARM_LPAE=y' 'CONFIG_HIGHMEM=y' 'CONFIG_LBDAF=y' 'CONFIG_DEBUG_RT_MUTEXES=y' \
            'CONFIG_PM_OPP=y'; do
  grep -qx "$want" "$K/.config" || { echo "prepare-ktree: the config lost «$want»"; exit 1; }
done
echo "modules_prepare"
$M modules_prepare 2>&1 | grep -E 'error|Error' && exit 1
# the probe: refuses to build unless the code is Thumb-2 and the layouts are the stock kernel's
P=$(mktemp -d)
trap 'rm -rf "$P"' EXIT
cat > "$P/probe.c" <<'C'
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/mm_types.h>
#include <linux/irq.h>
#include <linux/buffer_head.h>
#include <linux/netdevice.h>
#include <linux/rtmutex.h>
#include <net/tcp.h>
#ifndef __thumb2__
#error "not Thumb-2 code: the -march probe fell back to armv5t"
#endif
static int __init probe_init(void)
{
	/* the stock modules' vermagic and their module structure */
	BUILD_BUG_ON(sizeof(struct module) != 512);
	BUILD_BUG_ON(offsetof(struct module, init) != 0xe8);
	BUILD_BUG_ON(offsetof(struct module, exit) != 0x1dc);
	/* mi_sys.ko MI_SYS_IMPL_Va2Pa: current->mm, its mmap_sem, find_vma's vm_start / vm_end (LPAE) */
	BUILD_BUG_ON(offsetof(struct task_struct, mm) != 0x230);
	BUILD_BUG_ON(offsetof(struct mm_struct, mmap_sem) != 0x4c);
	BUILD_BUG_ON(offsetof(struct vm_area_struct, vm_end) != 4);
	/* the Image: set_bh_page (LBDAF), dev_get_iflink (wireless extensions), irq_cpu_online (the vendor callback),
	 * debug_rt_mutex_init (DEBUG_RT_MUTEXES) */
	BUILD_BUG_ON(offsetof(struct buffer_head, b_data) != 28);
	BUILD_BUG_ON(offsetof(struct net_device, netdev_ops) != 312);
	BUILD_BUG_ON(offsetof(struct irq_chip, irq_cpu_online) != 72);
	BUILD_BUG_ON(offsetof(struct irq_chip, flags) != 136);
	BUILD_BUG_ON(offsetof(struct rt_mutex, name) != 32);
	/* the camera's /sys/kernel/slab/<cache>/object_size: inode_cache, sighand_cache, TCP */
	BUILD_BUG_ON(sizeof(struct inode) != 408);
	BUILD_BUG_ON(sizeof(struct sighand_struct) != 1324);
	BUILD_BUG_ON(sizeof(struct tcp_sock) != 1552);
	return 0;
}
module_init(probe_init);
MODULE_LICENSE("GPL");
C
echo 'obj-m := probe.o' > "$P/Kbuild"
$M M="$P" modules >"$P/log" 2>&1 || { grep -E 'error' "$P/log" | head -5; echo "prepare-ktree: the tree differs from the stock kernel"; exit 1; }
VM=$(modinfo -F vermagic "$P/probe.ko" | sed 's/ *$//')
[ "$VM" = "4.9.227 SMP preempt mod_unload ARMv7 thumb2 p2v8" ] || { echo "prepare-ktree: vermagic «$VM»"; exit 1; }
echo "ready: $K, vermagic «$VM», Thumb-2, the stock kernel's layouts"
