#!/usr/bin/env bash
# FreeSync 2 HDR Native ("FreeSync Premium Pro" HDR) on CachyOS / Arch + KDE Plasma 6.8.3 + amdgpu.
# See README.md. Undo with ./uninstall.sh.
#
#  1. amdgpu_fspp kernel module via DKMS (rebuilt for every new kernel), loaded at boot
#  2. kwin 6.8.3-3.9 = Arch's kwin + kwin/kwin-6.8.3-freesync-hdr.patch (built here if needed)
#  3. a pacman hook that warns when a KWin update replaces the patched build
set -euo pipefail
trap 'echo "!! failed at line $LINENO: $BASH_COMMAND" >&2' ERR
DIR="$(cd "$(dirname "$0")" && pwd)"
VER=1.0
KWIN_WANT=6.8.3
KVER=$(uname -r)

command -v dkms >/dev/null || { echo "dkms is required: sudo pacman -S dkms"; exit 1; }
[ -d "/usr/lib/modules/$KVER/build" ] || { echo "kernel headers for $KVER are missing (e.g. linux-cachyos-headers)"; exit 1; }
have=$(pacman -Q kwin | cut -d' ' -f2)
case "$have" in "$KWIN_WANT"-*) ;; *) echo "kwin/ is patched for kwin $KWIN_WANT, but kwin $have is installed"; exit 1 ;; esac

PKG=$(ls "$DIR"/kwin/kwin-"$KWIN_WANT"-*.pkg.tar.zst 2>/dev/null | head -1 || true)
if [ -z "$PKG" ]; then
  echo "== building kwin $KWIN_WANT with the FreeSync HDR patch (makepkg, ~10 min)"
  # --skippgpcheck: the KDE tarball is still verified by its sha256sum in the PKGBUILD
  (cd "$DIR/kwin" && makepkg -s --skippgpcheck)
  PKG=$(ls "$DIR"/kwin/kwin-"$KWIN_WANT"-*.pkg.tar.zst | head -1)
fi

sudo -v
echo "== 1/3 amdgpu_fspp via DKMS"
sudo rm -rf "/usr/src/amdgpu-fspp-$VER"
sudo install -d "/usr/src/amdgpu-fspp-$VER"
sudo install -m644 "$DIR/amdgpu-fspp/amdgpu_fspp.c" "$DIR/amdgpu-fspp/dkms.conf" "/usr/src/amdgpu-fspp-$VER/"
printf 'obj-m := amdgpu_fspp.o\n' | sudo tee "/usr/src/amdgpu-fspp-$VER/Makefile" >/dev/null
sudo dkms remove "amdgpu-fspp/$VER" --all >/dev/null 2>&1 || true
sudo dkms install "amdgpu-fspp/$VER"
echo amdgpu_fspp | sudo tee /etc/modules-load.d/amdgpu-fspp.conf >/dev/null
sudo rmmod amdgpu_fspp 2>/dev/null || true
sudo modprobe amdgpu_fspp

echo "== 2/3 patched kwin ($(basename "$PKG"))"
sudo pacman -U --noconfirm "$PKG"

echo "== 3/3 pacman hook"
sudo install -d /etc/pacman.d/hooks
sudo tee /etc/pacman.d/hooks/zz-kwin-freesync-hdr.hook >/dev/null <<'EOF'
[Trigger]
Operation = Upgrade
Type = Package
Target = kwin

[Action]
Description = Checking KWin FreeSync HDR patch...
When = PostTransaction
Exec = /bin/sh -c 'v=$(pacman -Q kwin | cut -d" " -f2); case "$v" in *.9) ;; *) echo "WARNING: kwin $v replaced the FreeSync-HDR build. HDR falls back to normal PQ HDR until the patch is rebuilt for this KWin version.";; esac'
EOF

# the earlier full amdgpu test build (has an fs2_hdr parameter) is no longer needed
if modinfo -k "$KVER" -F parm "/usr/lib/modules/$KVER/updates/amdgpu.ko" 2>/dev/null | grep -q '^fs2_hdr:'; then
  echo "== removing the old amdgpu test build from updates/"
  sudo rm -f "/usr/lib/modules/$KVER/updates/amdgpu.ko"
  sudo depmod -a "$KVER"
  sudo mkinitcpio -P
fi

echo
echo "amdgpu:      $(modinfo -n amdgpu)"
echo "amdgpu_fspp: $(modinfo -n amdgpu_fspp)"
echo "== done. Log out and back in (or reboot), keep HDR enabled, then check:"
echo "   $DIR/amdgpu-fspp/fspp.sh status    -> native_requested Y, rewrites counting up"
