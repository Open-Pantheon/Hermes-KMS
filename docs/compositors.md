# Compositors on Hermes-KMS cards

A Hermes-KMS card is a display with no render engine. The compositor that
drives it renders on a real GPU and hands each finished frame to the card. How
it gets the frame there decides whether 10-bit and HDR reach the card, and
whether a CPU copy runs every frame. This page covers Gamescope and KWin on
physical GPUs, and Hyprland, which has only run in VMs so far.
See the [VM test matrix](compositor-vms.md) for COSMIC, Hyprland, Sway,
niri, MangoWM and Umbriel with Hermes and Hestia, and for GNOME, Cinnamon,
labwc, Wayfire, Cage, SwayFX, Weston and KWin.

Tested on one machine (RX 9070 XT, Linux 7.3, KWin 6.8.3, Gamescope 3.17,
Hermes-KMS 0.4.1 with `hdr_enable=Y color_depth=10`). Other GPUs, drivers and
compositor versions have not been tested.

## Gamescope

Gamescope needs nothing extra. It composites with Vulkan on the GPU it is
given, allocates its output images with the modifiers the card's primary plane
advertises (`IN_FORMATS`), and imports them into the card with
`drmPrimeFDToHandle` and `drmModeAddFB2WithModifiers`. On the test machine it
scanned out 10-bit `XR30` with HDR metadata on a Hermes-KMS session card.

## KWin

On the tested PCI GPU, stock KWin 6.8 can render in software or copy the
composited frame through the CPU. Its platform-device matching rule excludes
the PCI GPU as the Hermes-KMS card's local renderer. The CPU copy path only
supports 8 bits per colour, even with HDR enabled. See the
[upstream investigation](kwin-gpu-pairing.md) for the allocation and import
paths, multi-card enumeration and the differences on KWin master.

`/usr/lib/hermes-kms/libhermes-kms-gpu-pair.so` fixes this inside KWin. It is
loaded with `LD_PRELOAD` and acts only on Hermes-KMS cards:

- it reports each Hermes-KMS card to KWin (and only to KWin's own library) as
  part of the chosen GPU, so KWin pairs them;
- it gives KWin a GBM device on the GPU render node when KWin asks for one on
  the card, so buffers are allocated where they are rendered;
- it lists every Hermes-KMS card separately (libdrm otherwise merges cards that
  share a bus identity).

With it, KWin allocates the card's buffers on the GPU and scans them out
directly. On the test machine KWin scanned out a 2992x1344 10-bit `AB30`
framebuffer in BT.2020/PQ with no CPU copy.

For NVIDIA, see [scanout and capture](nvidia.md) before advertising tiled
layouts. The pairing preload can retry an explicit render allocation when
physical scanout is refused. The launcher also defaults
`KWIN_DISABLE_UDMABUF_IMPORT=1` on NVIDIA for SHM clients.

### hermes-kms-kwin

`/usr/lib/hermes-kms/hermes-kms-kwin` starts stock KWin that way:

```sh
/usr/lib/hermes-kms/hermes-kms-kwin --card /dev/dri/card3 --dir "$XDG_RUNTIME_DIR/my-session/kwin" \
    -- kwin_wayland_wrapper --drm --xwayland --no-lockscreen my-session-script
```

| Option | Meaning |
| --- | --- |
| `--card CARD` | The Hermes-KMS card KWin drives. Must be readable and writable by the user (see below). |
| `--gpu RENDER` | The GPU render node KWin renders on. Default: the first render node that is not Hermes-KMS. |
| `--dir DIR` | A private directory (created `0700`) for the staged KWin. |
| `--preload LIB` | Default `/usr/lib/hermes-kms/libhermes-kms-gpu-pair.so`. |
| `--logind` | Keep the caller's logind session instead of KWin's no-logind mode. |
| `--check` | Validate the card, GPU, preload and KWin, print them, and exit. Use it to decide whether to fall back. |

Exit status 3 means something required is missing or unsuitable. A host can run
`--check` first and fall back to its SDR path when it fails.

What it does:

1. It copies the installed `kwin_wayland` into `DIR/real/kwin_wayland`, as a
   plain byte copy. The packaged binary carries file capabilities
   (`CAP_SYS_NICE`), which make the dynamic loader ignore `LD_PRELOAD`; the copy
   has none. It keeps the name `kwin_wayland` because KWin's own Qt platform
   plugin only loads for an executable with that name.
2. It writes a `kwin_wayland` launcher in `DIR` and puts `DIR` first on `PATH`,
   so `kwin_wayland_wrapper` (which starts `kwin_wayland` from `PATH`, and again
   after a crash) starts the copy with:
   - `KWIN_DRM_DEVICES=RENDER:CARD` and `KWIN_RENDER_NODES=RENDER`;
   - `HERMES_KMS_PAIR_GPU=RENDER` and `LD_PRELOAD=` the preload;
   - `XDG_SESSION_ID=none` unless `--logind` is given.
3. It runs the command. KWin itself sees the original `PATH`.

Requirements and limits:

- **Card access.** Session cards' primary nodes are root-only, and their seats
  are not registered with logind, so KWin opens the card directly in its
  no-logind mode. The caller must give the user read and write access to that
  one card. Hermes does this with an owner-only node in a private `/dev`
  namespace, mounted over the card's `/dev/dri/cardN` name, because KWin
  reopens that name for DRM lease clients such as Xwayland.
- **One GPU.** The preload allocates only on the GPU it reported to KWin,
  recognized by its PCI address even if its render node was renumbered since.
  If that GPU is gone, KWin takes its unmodified path.
- **A black display on one card.** With `--card`, KWin 6.8.4 may never light the
  display while the pointer is all there is to draw.
  [Seen in VMs](compositor-vms.md#nine-more-compositors), and not yet checked on
  a physical GPU. `KWIN_FORCE_SW_CURSOR=1` in the environment avoids it, at the
  price of a pointer drawn into the frame.
- **No real-time scheduling.** The copy has no `CAP_SYS_NICE`, so KWin cannot
  raise its own scheduling priority.
- **Environment.** KWin passes its environment to what it starts. The preload
  removes itself from `LD_PRELOAD` once loaded; unset `KWIN_DRM_DEVICES`,
  `KWIN_RENDER_NODES`, `HERMES_KMS_PAIR_GPU` and `XDG_SESSION_ID` in the
  session you start inside it.
- **HDR** uses the card's default HDR10 advertisement. Enable HDR for the
  output in a standalone KWin session with `kscreen-doctor`. Hermes can
  activate it when an HDR client starts streaming.
- **Capture** works as for any compositor: the frames are on the card, so
  `ACQUIRE_FRAME2` returns them with their colour state
  ([HDR capture contract](hdr-capture.md)).

### Whole desktop sessions

A normal Plasma desktop drives the Hermes-KMS host card next to the physical
monitors, and has the same 8-bit CPU copy on it. `--session` adds only the
preload: KWin keeps every card, its logind session and its own device choice.

```sh
/usr/lib/hermes-kms/hermes-kms-kwin --session -- /usr/bin/kwin_wayland_wrapper --xwayland
```

`--card` and `--logind` don't apply. `--dir` defaults to
`$XDG_RUNTIME_DIR/hermes-kms-kwin`. When no Hermes-KMS card is present, or the
GPU, preload or `kwin_wayland` is missing, it prints why and runs the command
unchanged, so the desktop still starts. `--session --check` prints the cards and
GPU it would use.

On Plasma, `hermes-kms-compositor` installs a drop-in for
`plasma-kwin_wayland.service` that does this for every user:

```ini
# /usr/lib/systemd/user/plasma-kwin_wayland.service.d/hermes-kms.conf
[Service]
ExecStart=
ExecStart=/usr/lib/hermes-kms/hermes-kms-kwin --session -- /usr/bin/kwin_wayland_wrapper --xwayland
```

It is off by default and in beta. To turn it on for one user, write `enabled` as
the first line of `~/.config/hermes-kms/kwin-session` (Hermes does this from its
settings), then log out and log in again: it only applies at the next login.
`disabled`, anything else, or no file leaves KWin unchanged. To remove it
for everyone, mask it with an empty file of the same name in
`/etc/systemd/user/plasma-kwin_wayland.service.d/`. The drop-in assumes Plasma's
own `ExecStart` line, `/usr/bin/kwin_wayland_wrapper --xwayland`; check yours with
`systemctl --user cat plasma-kwin_wayland.service`. The login screen starts its
own KWin and is not covered.

If KWin crashes twice in a row with the pairing (`kwin_wayland_wrapper` restarts
it after each crash), the next start is stock KWin and the desktop comes up
without the pairing. It stays that way, at later logins too, until
`$XDG_RUNTIME_DIR/hermes-kms-kwin/crashed` is deleted or the machine restarts.
The journal of `plasma-kwin_wayland.service` says when this happened.

KWin then runs without real-time scheduling, as above. To confirm, read the
Hermes-KMS card's primary plane format with HDR on:
`sudo grep -A8 'plane\[' /sys/kernel/debug/dri/*/state` should show a 10-bit
format (`AR30`, `AB30` or `XR30`) instead of `AR24`. On the test machine the host
card's primary plane showed `AR30` with KWin 6.8.4.

Debugging: `HERMES_KMS_PAIR_DEBUG=1` logs the preload's decisions, and
`HERMES_KMS_PAIR_TRACE=1` prints the objects and properties of every atomic
commit a Hermes-KMS card rejects.

A KWin change that lets a display-only device import buffers from the primary
GPU would make the preload unnecessary. Until KWin has one, the preload is the
supported way.

## Hyprland

Stock Hyprland connects a Hermes-KMS display but never shows a frame on it.
Aquamarine, its backend library, draws on the main GPU and then blits the frame
with the other card's own renderer, and a Hermes-KMS card has none.

Aquamarine also has a path for display-only cards, which hands the main GPU's
buffer to the card by dma-buf. That is the path without a copy, but Aquamarine
takes it only for cards whose DRM driver is called `evdi`. The preload
`libhermes-kms-aquamarine.so` gives it that name for Hermes-KMS cards. Only
Aquamarine gets this answer, and nothing installed is changed.

### hermes-kms-hyprland

The compositor package installs a login session, **Hyprland (Hermes-KMS)**, next
to the stock one. It runs:

```sh
/usr/lib/hermes-kms/hermes-kms-hyprland -- start-hyprland
```

- Run `hermes-kms-hyprland --check` to see the GPU, the cards and the preload it
  would use. For a private session card, add `--card CARD`, and `--gpu GPU` if
  the first GPU is not the one to draw on.
- If the preload is missing, or `Hyprland` has file capabilities, which make the
  dynamic loader ignore it, the launcher says so and starts Hyprland unchanged.
- After a crash, `start-hyprland` brings Hyprland back in safe mode. The preload
  does nothing there. Hermes-KMS displays stay black until the next login.
- With uwsm, put the launcher in the `Exec` line of a copy of
  `hyprland.desktop`. An `LD_PRELOAD` in uwsm's environment files would also
  reach other user services.

The pointer is drawn into the frame on these displays. Capture sees it there,
and not as a separate cursor.

### When the copy comes back

Aquamarine copies each frame through system memory when the card refuses the
GPU's buffer. The picture is right, but it costs CPU time, and capture gets a
buffer the GPU doesn't own. Aquamarine goes on copying until Hyprland restarts.
The preload reports it once, on Hyprland's standard error, with the reason. To
check a running display:

```sh
hermes-kmsctl --device /dev/dri/cardN status | grep framebuffer_
```

`framebuffer_imported=true` with the GPU's driver as the exporter means no copy.

Aquamarine asks the GPU for a linear buffer, which every Hermes-KMS card takes.
If the GPU can't draw into one, which NVIDIA's may not, Aquamarine picks a layout
from the list of the GPU's **own** display, not from the card's.

| What Aquamarine offers | What happens |
| --- | --- |
| One plane, not in `scanout_modifiers` | The card takes it: no copy. The frame's modifier names the layout, and the capture consumer must be able to import it. |
| The same, with an Aquamarine newer than 0.16.0 | Aquamarine checks the card's list first and copies. Add the layout to [`scanout_modifiers`](configfs.md#per-format-scanout-modifiers). |
| Extra planes for compression (AMD DCC before GFX12, Intel CCS) | The card refuses it, listed or not: a copy. |
| Anything unlisted, or without a modifier, on a card with `strict_modifiers=1` | The card refuses it: a copy. |

Set [`strict_modifiers`](configfs.md#strict-layouts) when the consumer can't
import what the GPU produces: a slower picture instead of none.

With Hyprland's `render:direct_scanout`, a fullscreen program's own buffer is
offered to the card in the same way. By Aquamarine's source, one refused buffer
starts the copying for that card, so leave the option off here.

**Tested** with stock Hyprland 0.57.2 and Aquamarine 0.16.0
[in VMs](compositor-vms.md#hyprland-without-a-patch) with a virtual GPU. Physical
GPUs, NVIDIA, HDR and 10-bit output have not been tested.
