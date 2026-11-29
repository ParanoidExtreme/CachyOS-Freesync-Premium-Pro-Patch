#!/usr/bin/env bash
# Undo install.sh: repository kwin, no amdgpu_fspp module, no pacman hook. Log out/reboot afterwards.
set -euo pipefail
VER=1.0
sudo -v
sudo rm -f /etc/modules-load.d/amdgpu-fspp.conf /etc/pacman.d/hooks/zz-kwin-freesync-hdr.hook
sudo rmmod amdgpu_fspp 2>/dev/null || true
sudo dkms remove "amdgpu-fspp/$VER" --all 2>/dev/null || true
sudo rm -rf "/usr/src/amdgpu-fspp-$VER"
sudo pacman -S --noconfirm kwin   # back to the repository kwin
echo "== done. Log out and back in (or reboot)."
