#!/bin/sh
# Bring up the laptop side of the camera's USB-RNDIS link (after every camera reboot the interface gets a new name; the
# old one may linger without a carrier, so each enx* is tried until the camera answers). Needs `sudo ip`.
# When a network of this computer already holds the camera's address or the laptop's address there (a home network
# 192.168.1.x), the camera's interface goes into a network namespace of its own, `microcam`: this computer's routes stay
# as they are, and the tools run inside the namespace (camlib.py puts them there). The namespace stays until
# `sudo ip netns del microcam` or a reboot of this computer, and once it is there every camera interface goes into it.
# Outside a namespace the interface is taken out of NetworkManager's hands when nmcli is there (through `sudo` when
# NetworkManager refuses the user): left managed, NetworkManager takes the address off again within minutes.
# usage: cam-net.sh   -> prints the interface and whether the camera answers (addresses: docs/TOOLS.md)
eval "$(python3 "$(dirname "$0")/../hostconf.py" --sh)" || exit 1
C=$MICROCAM_CAMERA H=$MICROCAM_HOST
NS=microcam

# whether this shell runs inside the namespace; this computer's own network is then reached through nsenter
inside() { [ -e /run/netns/$NS ] && [ "$(stat -Lc %i /proc/self/ns/net)" = "$(stat -c %i /run/netns/$NS)" ]; }
if inside; then HOST="sudo nsenter -t 1 -n -m"; else HOST=; fi

# another network of this computer holds the camera's address (a route to it that needs no gateway) or the laptop's
conflict() {
  case "$(ip -4 route get "$C" 2>/dev/null | head -1)" in
  *" via "*|*" dev enx"*) ;;
  *" dev "*) return 0 ;;
  esac
  ip -4 -o addr show | grep -v ' enx' | grep -q " inet $H/"
}

if [ -e /run/netns/$NS ] || conflict; then
  [ -e /run/netns/$NS ] || { sudo ip netns add $NS && sudo ip -n $NS link set lo up || exit 1; }
  # only the camera's own interfaces (USB 0ac8:3420) leave this computer's network: an enx* may be a network adapter
  CAMS='for d in /sys/class/net/enx*; do [ "$(cat $d/device/../idVendor 2>/dev/null):$(cat $d/device/../idProduct 2>/dev/null)" = 0ac8:3420 ] && basename $d; done'
  for IF in $($HOST sh -c "$CAMS"); do
    if inside; then sudo nsenter -t 1 -n ip link set "$IF" netns $NS; else sudo ip link set "$IF" netns $NS; fi
  done
  if inside; then IP="sudo ip" X=; else IP="sudo ip -n $NS" X="sudo ip netns exec $NS"; fi
  WHERE=" (in the network namespace $NS)"
else
  IP="sudo ip" X= WHERE=
fi

IFS_=$($IP -br link | awk '/^enx/{print $1}')
[ -z "$IFS_" ] && { echo "no enx* network interface"; exit 1; }
for IF in $IFS_; do
  if [ -z "$WHERE" ] && command -v nmcli >/dev/null; then
    nmcli dev set "$IF" managed no >/dev/null 2>&1  # refused without a word where the user may not change devices
    nmcli -t -f GENERAL.STATE dev show "$IF" 2>/dev/null | grep -q unmanaged || sudo nmcli dev set "$IF" managed no >/dev/null 2>&1
  fi
  $IP -4 addr show "$IF" | grep -q "inet $H/" || $IP addr add "$H/24" dev "$IF"
  $IP link set "$IF" up
  sleep 1
  if $X ping -c1 -W2 -I "$IF" "$C" >/dev/null 2>&1; then
    for O in $IFS_; do [ "$O" = "$IF" ] || $IP addr del "$H/24" dev "$O" 2>/dev/null; done
    # another interface holding the same network takes the camera's route, and every tool loses it
    R=$($IP route get "$C" | sed -n 's/.* dev \([^ ]*\).*/\1/p;q')
    [ "$R" = "$IF" ] || { echo "$IF: camera answers, but the route to $C goes through $R: take $H off $R"; exit 1; }
    echo "$IF: camera answers$WHERE"; exit 0
  fi
done
echo "$(echo $IFS_ | tr ' ' ','): no answer from $C$WHERE"; exit 1
