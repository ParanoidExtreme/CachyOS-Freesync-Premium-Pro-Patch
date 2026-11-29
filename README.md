# FreeSync Premium Pro HDR (FreeSync 2 HDR Native) on CachyOS + KDE Plasma

A stopgap that gets AMD's **FreeSync 2 HDR Native** mode, the HDR part of *FreeSync Premium Pro*, working on Linux with an AMD GPU and KDE Plasma (KWin 6.8.3). Until the upstream work lands, this is the only way to stop FreeSync Premium Pro monitors from running their own HDR tone mapping on Linux.

> **Status:** experimental. Developed and tested on one setup (see [Tested on](#tested-on)). It uses a kprobe hook and a patched KWin build, so read [How it works](#how-it-works) before installing.

## The problem

Samsung Odyssey OLED G9 (G93SD), HDR on, OSD **Peak Brightness = High**:

| | SDR content / desktop |
|---|---|
| **Windows 11** (AMD) | Unchanged (paper white stays at the SDR brightness setting). HDR highlights get brighter. |
| **Linux** (KWin, Hyprland; AMD *and* NVIDIA) | The whole screen gets darker, more so the more of the screen is bright (white page vs dark page). Up to ~half the brightness. |

## Root cause

When a monitor supports FreeSync Premium Pro, the AMD Windows driver doesn't send normal HDR10 (BT.2020 + PQ). It tone-maps the image itself and sends it in **FreeSync 2 HDR Native** mode:

- picture: **gamma 2.2 in the panel's native primaries**, scaled to the panel's luminance range
- FreeSync infopacket (DP SDP, AMD OUI `00 00 1A`) **v2** with
  - `PB6 bit 3` *Native Color Active*
  - `PB9 bit 2` *Gamma 2.2 EOTF Active*

The monitor then switches off its own HDR processing. Linux compositors can only send HDR10/PQ, so the monitor keeps tone-mapping. In Peak Brightness *High* (a "Peak 1000"-style mode), the monitor's tone mapping dims mid-tones depending on how much of the screen is bright. That's [known behaviour of gen-3 QD-OLED Peak 1000 modes](https://www.dell.com/community/en/conversations/alienware-desktops/aw3225qf-and-likely-other-gen-3-qd-oled-models-hdr-peak-1000-bad-pq-tracking-compared-to-displayhdr-true-black/66152fca154e7047b7f5096f).

How this was confirmed:

- On Windows, turning off FreeSync Premium Pro and re-enabling HDR reproduces the Linux dimming exactly.
- On Linux, sending *Native Color + Gamma 2.2* (this repo's hook) makes the monitor stop dimming completely.

Things that made **no difference** on Linux, ruled out along the way:

- HDR static metadata: MaxCLL / MaxFALL / mastering luminance at 0, 248, 400 or 993 nits
- bit depth (8–16 bpc)
- the monitor's own ABL (it happens with a 10 % window too)
- OSD *HDR Tone Mapping* Active/Static
- a v2 FreeSync packet with only the PQ bit, or with *Native Color + PQ*. The OSD then shows "FreeSync Premium **Pro**", but it still dims, because the picture has to be gamma 2.2 native.

## How it works

Two parts, matching the upstream design by Xaver Hugl (KWin's HDR developer):

1. **`amdgpu-fspp/amdgpu_fspp.c`, kernel side** (instead of the unmerged kernel patch).
   An out-of-tree module that changes nothing in amdgpu itself:
   - a **kprobe** on `drm_connector_atomic_hdr_metadata_equal()` (DRM core, public structs) records, **per CRTC**, whether the compositor commits HDR metadata with **EOTF 0**. That's how patched KWin asks for FreeSync HDR.
   - a **kprobe** on `amdgpu_dm_update_freesync_state_on_stream()` records which CRTC each stream belongs to. `struct dm_crtc_state` starts with the public `struct drm_crtc_state`.
   - a **kretprobe** on `mod_freesync_build_vrr_infopacket()`. For a CRTC that requested FreeSync HDR, it turns the DP FreeSync packet into v2 with *Native Color + Gamma 2.2* and fixes the checksum, the same packet amdgpu builds for `TRANSFER_FUNC_GAMMA_22`. In every other case the packet stays untouched.
   - **ABI check at load:** the module refuses to load unless amdgpu's machine code matches its assumptions. The builder must write the AMD OUI through `r9` (`movw $0x1a,0x6(%r9)`), and the caller must take the stream in `rdx` (`test %rdx,%rdx`). If it doesn't load, KWin's FreeSync HDR mode stays off and HDR works as usual (PQ), so a compiler change can never leave a wrong picture. The stream-to-CRTC mapping is also checked on every frame.
   - Installed via **DKMS**, so it's rebuilt for every kernel update, and loaded at boot. Unloading it restores stock behaviour on the next frame.
2. **`kwin/kwin-6.8.3-freesync-hdr.patch`, compositor side.** A port of KWin [MR !8423](https://invent.kde.org/plasma/kwin/-/merge_requests/8423) ("use the FreeSync 2 HDR mode of the display, if supported") to KWin 6.8.3. With HDR enabled, KWin renders gamma 2.2 in native primaries over the display's luminance range, and sends HDR metadata with EOTF 0. Changes compared to the MR:
   - the capability is enabled when the kernel property exists **or** the `amdgpu_fspp` module is loaded (DP outputs only), **and** the EDID has an AMD VSDB (OUI `00-00-1A`) of **version ≥ 2**, i.e. FreeSync Premium Pro. That replaces upstream's `FIXME`, which enabled it for any HDR EDID. `KWIN_DRM_FREESYNC_HDR=0|1` forces the kernel-support part off or on. Without the module, KWin falls back to normal PQ HDR.
   - no commit failure when the (unmerged) `FreeSync HDR Mode` kernel property is missing
   - the native-mode peak respects KDE's *peak brightness override* (HDR calibration)
   - the capability bit moved to `1 << 20` (bit 19 is `Disable` in 6.8.3)

Upstream work this is based on:

- kernel: *drm, amdgpu: add the "FreeSync HDR Mode" connector property* + 2 prep patches (amd-gfx, Nov 2025: [1](http://www.mail-archive.com/amd-gfx@lists.freedesktop.org/msg132208.html) [2](http://www.mail-archive.com/amd-gfx@lists.freedesktop.org/msg132205.html) [3](http://www.mail-archive.com/amd-gfx@lists.freedesktop.org/msg132207.html)), not merged
- KWin: [MR !8423](https://invent.kde.org/plasma/kwin/-/merge_requests/8423), draft, "waiting on upstream"
- EDID detection of FreeSync HDR: [libdisplay-info#51](https://gitlab.freedesktop.org/emersion/libdisplay-info/-/issues/51)

## Requirements

- Arch-based distro with an AMD GPU (amdgpu) and a **DisplayPort** FreeSync Premium Pro monitor
- KDE Plasma with **kwin 6.8.3** (the patch is version-specific)
- `dkms`, kernel headers for the running kernel, `base-devel` (for makepkg)

## Install

```bash
git clone https://github.com/ParanoidExtreme/CachyOS-Freesync-Premium-Pro-Patch.git
cd CachyOS-Freesync-Premium-Pro-Patch
./install.sh
```

The script builds the patched KWin package (~10 min, `makepkg -s` asks to install missing build dependencies). It then installs the DKMS module, the KWin package and a pacman hook. Log out and back in (or reboot) with HDR enabled.

Check it's active:

```bash
./amdgpu-fspp/fspp.sh status
```

`native_requested` should be `Y` and `rewrites` should keep counting up. If the module isn't loaded, run `sudo dmesg | grep amdgpu_fspp` to see whether the ABI check refused it. The monitor's OSD *Information* page shows *FreeSync Premium Pro*.

**Calibrate.** In native mode the display maps the signal differently, so redo the HDR calibration (System Settings → Display → HDR → Calibrate). The peak you set is used as the native-mode peak.

## Uninstall

```bash
./uninstall.sh
```

This removes the module, the hook and the pacman hook, and reinstalls the repository kwin. Log out/in afterwards.

## Updates

- **Kernel:** DKMS rebuilds `amdgpu_fspp` automatically.
- **KWin:** a KWin update replaces the patched build. The pacman hook prints a warning, and HDR falls back to normal PQ HDR (dimming in *High* again) until the patch is ported to the new version and rebuilt: update `kwin/PKGBUILD` from [Arch's kwin](https://gitlab.archlinux.org/archlinux/packaging/packages/kwin) and re-apply the patch.

## Diagnostics

- `amdgpu-fspp/fspp.sh status` shows the module state, `map_misses` (frames where the CRTC had to be taken from the per-stream cache) and the last FreeSync packet sent, e.g.
  `hb 00 83 1b 08 | sb0-12 .. 1a 00 00 00 00 0f f0 f0 04 ..`, which is v2, PB6 `0x0f` (incl. Native Color) and PB9 `0x04` (Gamma 2.2).
- `amdgpu-fspp/fspp.sh manual=1 pb6_or=0x08 pb9_and=0xdf pb9_or=0x04 only_hdr=0` sets raw bits by hand for experiments (`manual=0` goes back to auto).
- `tools/hdrmeta.py [/dev/dri/cardN] [DP-N]` decodes the `HDR_OUTPUT_METADATA`, Colorspace and bpc the compositor is sending.

## Caveats

- **DisplayPort only.** HDMI FreeSync packets are left alone.
- Multi-monitor: tracked per CRTC (up to 8). A FreeSync Premium Pro OLED in FreeSync HDR mode and another FreeSync monitor in SDR or PQ HDR each get the right packet. Not tested with more than one monitor yet.
- The hooks rely on argument registers (`rdx` / `rsi` / `r9`). They're verified at load (see above), and the packet is only written after confirming it's an AMD FreeSync DP SDP.
- The AMD VSDB check only looks in CTA-861 extension blocks, not in DisplayID-embedded CTA blocks.

## Tested on

CachyOS, kernel `7.3.5-2-cachyos` (clang/ThinLTO), KWin/Plasma 6.8.3, Radeon RX 9070 XT, Samsung Odyssey OLED G9 G93SD (`LS49DG934SUXEN`, firmware M-D9349GGAB-1005.0) over DisplayPort at 5120×1440 @ 240 Hz.

## Credits & license

- FreeSync 2 HDR design and the KWin changes: **Xaver Hugl** (KWin MR !8423 and the amdgpu patches above).
- FreeSync infopacket layout: AMD's open-source Display Core (`modules/freesync/freesync.c`).
- `amdgpu_fspp` is GPL-2.0 (see `LICENSE`). The KWin patch is derived from KWin and follows KWin's license (GPL-2.0-or-later).
