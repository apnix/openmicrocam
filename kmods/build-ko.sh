#!/bin/sh
# Build a kernel module directory against the prepared 4.9.227 tree ($KTREE, tools/install/prepare-ktree.sh: the camera
# kernel's configuration and structure layouts, vermagic "4.9.227 SMP preempt mod_unload ARMv7 thumb2 p2v8").
# Usage: build-ko.sh <module dir> ; the .ko is also copied to $MICROCAM_STAGE. Settings: docs/TOOLS.md «Settings».
set -e
eval "$(python3 "$(dirname "$0")/../tools/hostconf.py" --sh)"
K=${KTREE:?KTREE=<the prepared linux-4.9.227 tree>}
ST=${MICROCAM_STAGE:-$(cd "$(dirname "$0")/.." && pwd)/stage}
D=$(cd "$1" && pwd)
mkdir -p "$ST"
# a failed build stops here: a .ko left from an earlier build is never staged in its place
rm -f "$D"/*.ko
rc=0; make -C "$K" M="$D" ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules > "$D/.build.log" 2>&1 || rc=$?
grep -v 'Symbol version dump' "$D/.build.log" || true; rm -f "$D/.build.log"
[ $rc = 0 ] || { echo "build-ko: make failed ($rc)" >&2; exit $rc; }
for f in "$D"/*.ko; do
  cp "$f" "$ST/"
  echo "== $(basename "$f")"; modinfo "$f" | grep -E 'vermagic|depends'
  arm-linux-gnueabihf-nm -u "$f" | sort
done
