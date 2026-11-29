#!/usr/bin/env bash
# amdgpu_fspp helper (runtime only, nothing is written to disk).
#   ./fspp.sh load             load the hook (stock packet from amdgpu is rewritten)
#   ./fspp.sh unload           remove it (stock behaviour on the next frame)
#   ./fspp.sh status           show settings and the last packet sent
#   ./fspp.sh manual=1 pb6_or=0x08 pb9_and=0xdf pb9_or=0x04 ...   raw bits (manual=0: auto)
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
P=/sys/module/amdgpu_fspp/parameters

status() {
  [ -d "$P" ] || { echo "amdgpu_fspp not loaded"; return; }
  for f in enable manual native_requested only_hdr force_v2 pb6_or pb9_or pb9_and pb10 rewrites map_misses; do
    v=$(cat "$P/$f"); case $f in pb*) [ "$v" -ge 0 ] 2>/dev/null && v=$(printf '0x%02x' "$v");; esac
    printf '%-9s %s\n' "$f" "$v"
  done
  echo "last      $(cat "$P/last")"
}

case "${1:-status}" in
  load)
    # DKMS-installed module if present, else a locally built one (make in this directory)
    sudo modprobe amdgpu_fspp 2>/dev/null || sudo insmod "$DIR/amdgpu_fspp.ko"; sleep 1; status ;;
  unload) sudo rmmod amdgpu_fspp; echo "unloaded" ;;
  status) status ;;
  *=*)
    for kv in "$@"; do k=${kv%%=*}; v=${kv#*=}
      case $k in enable|manual|only_hdr|force_v2) ;; *) v=$((v));; esac
      echo "$v" | sudo tee "$P/$k" >/dev/null
    done
    sleep 0.5; status ;;
  *) sed -n '2,7p' "$0"; exit 1 ;;
esac
