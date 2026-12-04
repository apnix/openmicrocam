#!/bin/bash
# Build the YIZHAN 4K camera's busybox and glibc from source, as the stock rootfs has them: busybox 1.20.2 in its
# defconfig, glibc 2.30 for armhf, both built by GCC 9.1.0 for ARMv7-A, Thumb-2, VFPv3-D16, hard float — the
# compiler and code the stock files show. First a cross toolchain from GNU sources (binutils 2.33.1, GCC 9.1.0, glibc
# 2.30, the camera kernel's headers), then busybox with it; every download is checked by sha256. The glibc files come
# out byte for byte the stock ones but for their build-id.
# The result is DIR/rootfs-out: bin/busybox and lib/ with the stock rootfs's file names (docs/firmware/blobs.md).
# usage: build.sh [DIR]   DIR defaults to the directory of KTREE (work/build here), as prepare-ktree.sh's; a step
#        already done is kept.
# Needs gcc, g++, make, m4, gawk, python3, curl, xz, bzip2, the gmp, mpfr and mpc headers.
set -e
export LANG=C LC_ALL=C
HERE=$(cd "$(dirname "$0")" && pwd)
eval "$(python3 "$HERE/../tools/hostconf.py" --sh)"
DIR=${1:-$(dirname "$KTREE")}
mkdir -p "$DIR"; DIR=$(cd "$DIR" && pwd)
TC=$DIR/toolchain-9.1.0          # the cross toolchain
SR=$TC/arm-linux-gnueabihf/libc  # its sysroot: the camera's glibc and kernel headers
OUT=$DIR/rootfs-out
TGT=arm-linux-gnueabihf
J=-j$(nproc)
# GCC 9, binutils 2.33 and bison 3.0 are older C and C++ than today's host compilers accept by default
export CC="gcc -std=gnu11" CXX="g++ -std=gnu++98"
export PATH=$TC/bin:$PATH
say() { if [ "$MICROCAM_PROGRESS" = at ]; then echo "@show $*"; else echo "$*"; fi; }
[ "$MICROCAM_PROGRESS" = at ] && echo "@stall 300"

# NAME URL SHA256: download into DIR once, unpack into DIR/NAME
fetch() {
  local f=$DIR/$(basename "$2")
  if ! echo "$3  $f" | sha256sum -c --status 2>/dev/null; then
    say "fetching $2"
    curl -fsSL -o "$f.part" "$2"
    echo "$3  $f.part" | sha256sum -c --status || { echo "build.sh: the sha256 of $2 is not $3"; exit 1; }
    mv "$f.part" "$f"
  fi
  [ -d "$DIR/$1" ] || tar -xf "$f" -C "$DIR"
}
# NAME: run "${@:2}" in DIR/obj-NAME, its output in DIR/obj-NAME.log, unless DIR/obj-NAME/.done exists; with
# progress lines on, a line every 30 s while it runs
step() {
  local n=$1 o=$DIR/obj-$1; shift
  [ -f "$o/.done" ] && return
  say "building $n"
  rm -rf "$o"; mkdir -p "$o"
  ( cd "$o" && "$@" ) 2>&1 | awk -v out="$o.log" -v n="$n" -v at="$MICROCAM_PROGRESS" \
    '{ print > out } at == "at" && systime() - t >= 30 { t = systime(); print "@show building " n ", log line " NR; fflush() }'
  [ "${PIPESTATUS[0]}" = 0 ] || { tail -30 "$o.log"; echo "build.sh: failed, the log: $o.log"; exit 1; }
  touch "$o/.done"
}

fetch binutils-2.33.1 https://ftp.gnu.org/gnu/binutils/binutils-2.33.1.tar.xz \
  ab66fc2d1c3ec0359b8e08843c9f33b63e8707efdff5e4cc5c200eae24722cbf
fetch gcc-9.1.0 https://ftp.gnu.org/gnu/gcc/gcc-9.1.0/gcc-9.1.0.tar.xz \
  79a66834e96a6050d8fe78db2c3b32fb285b230b855d0a66288235bc04b327a0
fetch glibc-2.30 https://ftp.gnu.org/gnu/glibc/glibc-2.30.tar.xz \
  e2c4114e569afbe7edbc29131a43be833850ab9a459d81beb2588016d2bbb8af
fetch linux-4.9.227 https://cdn.kernel.org/pub/linux/kernel/v4.x/linux-4.9.227.tar.xz \
  38c485b411a14e825f8a66a5c2e64f1480397325a5f692b4929f68d228070c5f
fetch bison-3.0.4 https://ftp.gnu.org/gnu/bison/bison-3.0.4.tar.xz \
  a72428c7917bdf9fa93cb8181c971b6e22834125848cf1d03ce10b1bb0716fe1
fetch make-4.3 https://ftp.gnu.org/gnu/make/make-4.3.tar.gz \
  e05fdde47c5f7ca45cb697e973894ff4f5d79e13b750ed57d7b66d8defc78e19
fetch busybox-1.20.2 https://busybox.net/downloads/busybox-1.20.2.tar.bz2 \
  eb13ff01dae5618ead2ef6f92ba879e9e0390f9583bd545d8789d27cf39b6882

# the stock code: ARMv7-A in Thumb-2 with VFPv3-D16, hard-float calls (readelf -A of the stock files), a GNU build-id
# note in every file
GCCCONF="--target=$TGT --prefix=$TC --with-sysroot=$SR --with-arch=armv7-a --with-fpu=vfpv3-d16 --with-float=hard \
  --with-mode=thumb --enable-linker-build-id --disable-multilib --disable-nls --enable-languages=c --disable-libsanitizer --disable-libssp \
  --disable-libgomp --disable-libitm --disable-libquadmath --disable-libvtv --disable-libmpx --disable-libatomic"

# binutils 2.33.1: 2.32 writes other Thumb PLT entries than the stock libraries have
step binutils sh -c "$DIR/binutils-2.33.1/configure --target=$TGT --prefix=$TC --with-sysroot=$SR --disable-multilib \
  --disable-nls --disable-werror --disable-gdb --disable-gold --disable-gprof --disable-sim &&
  make $J MAKEINFO=true && make install MAKEINFO=true"
# the headers of the camera's kernel, Linux 4.9.227
step headers make -C "$DIR/linux-4.9.227" ARCH=arm INSTALL_HDR_PATH="$SR/usr" headers_install
# glibc 2.30's makefiles loop forever under GNU make 4.4 (stdio-common): make 4.3 for it
step make sh -c "$DIR/make-4.3/configure --prefix=$TC --disable-nls && make $J && make install"
# glibc generates its plural-forms parser (intl/plural.c) with bison; the stock libc's is bison 3.0.4's. Its gnulib
# reads stdio internals glibc 2.28 hid: the two lines below adapt it, as Linux From Scratch does for gnulib of that time
grep -q _IO_IN_BACKUP "$DIR/bison-3.0.4/lib/stdio-impl.h" || {
  sed -i 's/IO_ftrylockfile/IO_EOF_SEEN/' "$DIR"/bison-3.0.4/lib/*.c
  echo '#define _IO_IN_BACKUP 0x100' >> "$DIR/bison-3.0.4/lib/stdio-impl.h"; }
step bison sh -c "$DIR/bison-3.0.4/configure --prefix=$TC --disable-nls && make $J && make install"
# a first GCC without a C library, enough to build glibc
step gcc1 sh -c "$DIR/gcc-9.1.0/configure $GCCCONF --without-headers --with-newlib --with-glibc-version=2.30 \
  --disable-shared --disable-threads --disable-decimal-float && make $J all-gcc all-target-libgcc &&
  make install-gcc install-target-libgcc"
# glibc as the stock one is configured: the old RPC interface exported (clnt_create@@GLIBC_2.4 in the stock libc)
step glibc sh -c "CC=$TC/bin/$TGT-gcc CXX=false BUILD_CC='$CC' $DIR/glibc-2.30/configure --host=$TGT --build=x86_64-linux-gnu \
  --prefix=/usr --with-headers=$SR/usr/include --enable-kernel=3.2 --enable-obsolete-rpc && $TC/bin/make $J &&
  $TC/bin/make install install_root=$SR"
# the full GCC on that glibc: libgcc_s, and the compiler busybox is built with
step gcc2 sh -c "$DIR/gcc-9.1.0/configure $GCCCONF --enable-shared --enable-threads=posix && make $J && make install"
# busybox in its defconfig: the stock binary's 352 applets and all its texts are defconfig's. The stock binary is
# position-independent code (with -fPIC its .text and .rodata come within 32 bytes of the stock ones); this one is not:
# 45 KB smaller, the same behaviour. busybox-1.20.2.patch includes <sys/resource.h>, which glibc 2.30 no longer brings
# in through <sys/wait.h>
grep -q 'sys/resource.h' "$DIR/busybox-1.20.2/include/libbb.h" ||
  patch -d "$DIR/busybox-1.20.2" -p1 -N -s < "$HERE/busybox-1.20.2.patch"
step busybox sh -c "make -C $DIR/busybox-1.20.2 O=\$PWD HOSTCC='$CC' defconfig &&
  make $J HOSTCC='$CC' CROSS_COMPILE=$TC/bin/$TGT-"

# the stock rootfs's file names (docs/firmware/blobs.md «rootfs libraries»): NAME FILE, FILE glibc's; a name whose
# FILE another name already took is a link to it (where the stock rootfs has a second copy, here too); stripped as
# the stock files are
say "collecting $OUT"
rm -rf "$OUT"; mkdir -p "$OUT/bin" "$OUT/lib"
cp "$DIR/obj-busybox/busybox" "$OUT/bin/"
declare -A got
while read -r name file; do
  if [ -n "${got[$file]}" ]; then ln -s "${got[$file]}" "$OUT/lib/$name"; else
    cp "$SR/lib/$file" "$OUT/lib/$name"; $TC/bin/$TGT-strip "$OUT/lib/$name"; got[$file]=$name; fi
done <<'LIST'
ld-2.30.so ld-2.30.so
ld-linux-armhf.so.3 ld-2.30.so
libc-2.30.so libc-2.30.so
libc.so.6 libc-2.30.so
libm-2.30.so libm-2.30.so
libm.so.6 libm-2.30.so
libpthread-2.30.so libpthread-2.30.so
libpthread.so.0 libpthread-2.30.so
libdl-2.30.so libdl-2.30.so
libdl.so.2 libdl-2.30.so
librt-2.30.so librt-2.30.so
librt.so.1 librt-2.30.so
libresolv-2.30.so libresolv-2.30.so
libresolv.so.2 libresolv-2.30.so
libutil.so.1 libutil-2.30.so
libutil.so libutil-2.30.so
libcrypt.so.1 libcrypt-2.30.so
libcrypt.so libcrypt-2.30.so
libnss_compat.so.2 libnss_compat-2.30.so
libnss_files.so.2 libnss_files-2.30.so
libpcprofile.so libpcprofile.so
LIST
# GCC's unwinder, as the stock rootfs has it: the vendor's config_tool needs it (without it mi_sys loads no
# config.ini, and the display has no timing table)
cp "$TC/$TGT/lib/libgcc_s.so.1" "$OUT/lib/"; $TC/bin/$TGT-strip "$OUT/lib/libgcc_s.so.1"
