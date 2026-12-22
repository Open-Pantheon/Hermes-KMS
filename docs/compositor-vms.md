# Hermes-KMS and Hermes in six Wayland compositors

Tested on 2026-12-23 with Hermes-KMS 0.4.1 (`6de0c26`, UAPI 20),
Hermes 0.8.0 (`e82e5e8`) and the Hestia CLI 0.1.0 (`973f1ef`).
Each compositor ran in its own disposable virtme-ng / QEMU guest on
Linux 7.3.9-1-cachyos. The guest had one VirtIO GPU with VirGL, one Hermes
card and seatd. The host supplied Mesa 26.3.2 and an AMD GPU for EGL.
No GPU was passed through. These results do not cover NVIDIA, physical
display hotplug, audio, input, sustained frame rate, VRR or HDR.

## What reached the client

The table records individual runs. Each sequence pair brackets a short
animation on the Hermes output. Each positive row also passed DMA-BUF and
sync-file acquisition. Hestia decoded a 1280×720 H.264 stream over loopback
and saved a frame. We checked the four quadrant centers for red, green,
blue and yellow in that order. The compositor also had a QEMU monitor, so
a successful connection or a nonblack frame alone could give a false positive.

| Compositor | Sequence | DRM scanout | Capture of the existing Hermes output | Decoded colors |
| --- | --- | --- | --- | --- |
| COSMIC 1.12.0 | 3 → 77 | AB30, local | Generic DRM `kms`, guest-only capability | Pass |
| Hyprland 0.57.2, Aquamarine 0.16.0 stock | 0 → 0 | Connector advertised, no frame | Unavailable | No KMS image |
| Hyprland 0.57.2, experimental Aquamarine | 27 → 153 | XR24, imported | Wayland `wlr` | Pass |
| Sway 1.12 | 2 → 67 | XR24, imported | Wayland `wlr` | Pass |
| niri 26.04 | 3 → 147 | XR24, imported | Wayland `wlr` | Pass |
| MangoWM 0.19.16 | 2 → 75 | XR24, imported | Wayland `wlr` | Pass |
| Umbriel 1.1.0 | 1 → 76 | XR24, imported | Wayland `wlr` | Pass |

Imported frames reported `virtio_gpu`. The modifier was implicit on niri
and patched Hyprland, linear on the other four. No end-to-end zero-copy
claim follows from these imports. The stream used the software encoder at a
requested 60 fps and 4500 kbit/s for six seconds. Some runs dropped frames.
Some parallel runs also hit a host timeout during VM shutdown after the
snapshot had been verified. Run the guests sequentially and record the
launcher exit status separately from the image check.

With software-only rendering, Sway's Pixman backend produced frames on
the card, but the server rejected shared-memory-only screencopy. MangoWM
failed to initialize EGL in that configuration. Both passed with VirGL.

### Who owns the display

- In the table, `hermes-kmsctl hold` owns the display throughout. Hermes uses
  `virtual_display_backend=none` and Hestia requests an existing display.
  The latter matters because Hestia's default request can override app settings.
- In separate tests with the probe released, Hermes created its own virtual
  display on Sway, niri, COSMIC, MangoWM and Umbriel. The server logged
  `Hermes-KMS CPU-copy capture ready` and rejected software encoding with
  HTTP 503. This build requires VA-API or NVENC for that path. The guest
  provided neither encoder. A complete stream through the private Hermes-KMS
  capture API remains unverified.
- On Hyprland, a virtual display request selected `HEADLESS-1`. Stock
  Hyprland streamed the expected pattern there with only VirtIO in
  `AQ_DRM_DEVICES`. In a control run with the pattern on the Hermes card,
  the snapshot from `HEADLESS-1` failed the color check as expected.
  Keep `XDG_RUNTIME_DIR` short enough for Hyprland's control socket.

### Hyprland without a patch

Repeated on 2026-12-23 with stock Hyprland 0.57.2 and Aquamarine 0.16.0, started
by [`hermes-kms-hyprland`](compositors.md#hermes-kms-hyprland) with its preload
instead of a changed library. The driver was the tree that added
`strict_modifiers`.

| Run | Sequence | DRM scanout | Decoded colors |
| --- | --- | --- | --- |
| No preload | 0 → 0 | No frame | No KMS image |
| Preload, given the card | 2 → 135 | XR24, imported from `virtio_gpu` | Pass |
| Preload, as a desktop session | 8 → 133 | XR24, imported from `virtio_gpu` | Pass |
| Preload, card with `strict_modifiers=1` | 11 → 137 | XR24, local and linear: copied by the CPU | Pass |

In the last run the card refused the guest's buffers, which name no layout, and
the preload reported the copy with that reason. In another run we killed
Hyprland with `SIGSEGV`. `start-hyprland` restarted it with `--safe-mode`, where
the preload stayed inactive and the Hermes output had no picture, as documented.

### Nine more compositors

Also on 2026-12-23, with stock packages on the same kind of guest. We took the
most used compositors that this page did not cover yet, by
[Arch's package statistics](https://pkgstats.archlinux.de/) of November 2026.
Those count Arch users only: GNOME is the default of Ubuntu, Fedora and Debian,
and Cinnamon that of Linux Mint.

| Compositor | Arch installs | DRM scanout | Picture | Stream |
| --- | ---: | --- | --- | --- |
| KWin 6.8.4, paired session | 44 % | AB30, imported | Pass | Not run |
| GNOME Shell 51.2 (Mutter) | 16 % | AR30, imported | Pass | Not possible here |
| Weston 15.0.1 | 9 % | XR24, imported | Pass | Not run |
| Cage 0.3.1 | 6 % | XR24, imported | Pass | Pass, `wlr` |
| labwc 0.20.3 | 3 % | XR24, imported | Pass | Pass, `wlr` |
| Cinnamon 6.8.5 (Muffin 6.8.7) | 3 % | XR24, imported | Pass | Not possible here |
| Wayfire 0.11.0 | 0.6 % | XR24, imported | Pass | Pass, `wlr` |
| SwayFX 0.6.2 | 0.6 % | XR24, imported | Pass | Pass, `wlr` |
| River 0.5.2 | 0.6 % | Background only | Not tested | Not run |

**Imported** means that the card scans out the GPU's own buffer, without a copy.
**Picture** is the test pattern read back by the GPU, with exact colours, from the
DMA-BUF that the driver hands to capture. labwc is also what Budgie and LXQt run on,
and Wayfire is under MATE's Wayland session.

- **Mutter and Muffin start by copying.** They switch to the GPU's buffer once
  an import has worked, after a moment. An early sample shows a local `XR30` or
  `XR24` buffer.
- **No stream of GNOME and Cinnamon.** They have no `wlr` capture. Hermes can
  read any compositor through `capture=kms`, but its software encoder path
  creates its GL context on the captured card. A Hermes-KMS card has no GL
  driver, so Mesa falls back to the CPU, which cannot see a VirGL buffer, and the
  stream is black. labwc gives the same black picture that way. A hardware
  encoder uses another path, which needs a physical GPU to test.
- **River needs a window manager.** In this version it is a separate program, and
  we found none in the Arch or CachyOS repositories. Without one River closes
  every layer surface.
- **KWin with one card only.** With nothing but `RENDER:CARD` in
  `KWIN_DRM_DEVICES`, as `hermes-kms-kwin --card` sets it, KWin 6.8.4 never lit
  the display. It is KWin's choice of planes: when the pointer is the only thing
  to draw, it
  [moves the pointer to the primary plane](https://github.com/KDE/kwin/blob/v6.8.4/src/compositor.cpp),
  and the card rightly refuses a 24×24 primary. It happens without our preload
  and with the 0.5.0 driver too. `KWIN_FORCE_SW_CURSOR=1` avoids it.

### Two compatibility findings

**Hyprland.** The preload above now does what this patch did. Stock Aquamarine
listed the HRM monitor but failed EGL
initialization for the secondary renderer and logged `initMgpu: no renderer`.
The [experimental one-line patch](patches/aquamarine-0.16-hermes-kms.patch)
routes the exact DRM driver name `hermes-kms` through Aquamarine 0.16's
existing display-only EVDI path. The guest imported VirtIO buffers.
The EVDI path also contains a CPU fallback. This experiment tests neither
that fallback nor compatibility with other Aquamarine versions.

**COSMIC.** The guest advertised wlr-output-management v4, COSMIC output
management v3, ext-image-copy-capture, the output image source and linux-dmabuf.
Hermes' [monitor enumeration](https://github.com/Open-Pantheon/Hermes/blob/e82e5e8d300307f5f8047c1926fd4d4420ef7746/src/platform/linux/wlgrab.cpp)
still checks `WLR_EXPORT_DMABUF` and logged `Missing Wayland wire for
wlr-export-dmabuf`. That internal flag is set by the screencopy listener.
The capture initialization code already considers the alternative protocols.
A follow-up in Hermes should use the same protocol checks in both places.
Generic DRM capture failed without framebuffer handles and passed with
`CAP_SYS_ADMIN` permitted on a temporary VM-local copy of Hermes.
This capability is broad. The test deliberately confines it to the guest.

The [FeiAiJie fork](https://github.com/FeiAiJie/Hermes/commit/7c124769cb6af01c295eed7942ab8d1b1a505390)
addresses isolated Weston sessions started from Hyprland. The
[hs-ye branch](https://github.com/hs-ye/Hermes/blob/0f0c917802802f789b89f28cc1543ed7d89b643e/src/platform/linux/wayland.cpp)
handles COSMIC output configuration and pointer placement.
[Ares](https://github.com/d3adb5/ares/blob/b94edd6b2a8baba25e0799f5c7b8005e02637af3/src/platform/linux/wlgrab.cpp)
also has the early protocol check. These were source comparisons. All
measurements above used the packaged Hermes binary.

## Repeat the existing-output test

Use an unprivileged checkout, a matching kernel build tree, KVM, virtme-ng
and QEMU with VirGL and EGL headless support. The guest uses the host's
read-only userland. It needs Bash, util-linux, seatd, D-Bus, wayland-info,
jq, curl, GTK4, gtk4-layer-shell, the selected compositor and its libraries.
Streaming also needs Hermes and the Hestia CLI with `stream --snapshot`.
The `kms` mode needs setcap and a guest capable of mounting tmpfs.
Run from the repository root. Choose a usable render node on the host.

```bash
make -j4 full
mkdir -p build
cc -O2 -o build/compositor-pattern tests/compositor-pattern.c \
    $(pkg-config --cflags --libs gtk4-layer-shell-0 gtk4)

run_compositor_vm() {
    vng --run --disable-microvm --memory 2400M --cpus 4 \
        --overlay-rwdir /lib/modules --append modprobe.blacklist=hermes_kms \
        --exec "bash scripts/vm-compositor-stream-test.sh $*" \
        --qemu-opts="-device virtio-gpu-gl-pci -display egl-headless,rendernode=/dev/dri/renderD128"
}
run_compositor_vm sway wlr
run_compositor_vm niri wlr
run_compositor_vm mango wlr
run_compositor_vm umbriel wlr
run_compositor_vm cosmic-comp kms
run_compositor_vm Hyprland scanout
```

Use `scanout` on any compositor to skip the server and client. The stock
Hyprland test is expected to fail on the affected build. The optional
third argument is an absolute guest-visible prefix containing `bin`,
`lib` and `share` for staged binaries. It defaults to `/usr`.
Wayland mode selects the monitor by its HRM description, then passes
its registry index to Hermes. Generic DRM enumerates planes separately.
If its order differs, set `HERMES_VM_KMS_INDEX` inside the guest command.
The pixel check fails if the wrong display was captured.

For stock Hyprland with the preload, build it and set `HERMES_VM_PRELOAD` to
`card` or `session` inside the guest. `HERMES_VM_STRICT=1` loads the driver with
strict layouts and expects the copy:

```bash
make tools aquamarine-preload
run_hyprland_vm() {
    vng --run --disable-microvm --memory 2400M --cpus 4 \
        --overlay-rwdir /lib/modules --append modprobe.blacklist=hermes_kms \
        --exec "$1 bash scripts/vm-compositor-stream-test.sh Hyprland ${2:-wlr}" \
        --qemu-opts="-device virtio-gpu-gl-pci -display egl-headless,rendernode=/dev/dri/renderD128"
}
run_hyprland_vm HERMES_VM_PRELOAD=card
run_hyprland_vm HERMES_VM_PRELOAD=session
run_hyprland_vm 'HERMES_VM_PRELOAD=card HERMES_VM_STRICT=1'
```

For compositors that are not installed, unpack their packages, and the
dependencies you lack, into one directory. `HERMES_VM_OVERLAY` lays its `usr` over
the guest's. GNOME and Cinnamon need a login session, so boot them with systemd:

```bash
vm() {
    vng --run --disable-microvm $1 --memory 2600M --cpus 4 \
        --overlay-rwdir /lib/modules --append modprobe.blacklist=hermes_kms \
        --exec "HERMES_VM_OVERLAY=$PWD/build/packages bash scripts/vm-compositor-stream-test.sh $2" \
        --qemu-opts="-device virtio-gpu-gl-pci -display egl-headless,rendernode=/dev/dri/renderD128"
}
vm '' 'labwc wlr'                      # also wayfire, cage, sway
vm '' 'kwin scanout'                   # also weston
vm --systemd 'gnome-shell scanout'     # also cinnamon
```

`HERMES_VM_SAVE=PREFIX` keeps the pictures and logs, if the guest can write there.

For the Aquamarine comparison, use an unmodified
[v0.16.0 checkout](https://github.com/hyprwm/aquamarine/tree/b77d67648336223a6c8fb88844ae316e7b72b574)
in `build/aquamarine` with its development dependencies installed.

```bash
patch -d build/aquamarine -p1 < docs/patches/aquamarine-0.16-hermes-kms.patch
cmake -S build/aquamarine -B build/aq-vm -GNinja -DCMAKE_BUILD_TYPE=Release
cmake --build build/aq-vm -j4
run_compositor_vm Hyprland wlr /usr "$PWD/build/aq-vm"
```

The fourth argument selects a library directory for the guest Hyprland
process only. Nothing is installed into the host's library directories.
