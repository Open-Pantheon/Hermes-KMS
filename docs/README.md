# Hermes-KMS documentation

[Project overview](../README.md) · [Changelog](../CHANGELOG.md) · [Release notes](releases/v0.5.0.md)

## Get started

| Task | Guide |
| --- | --- |
| Build or install the driver | [Installation and packages](installation.md) · [Installer contract](installer-contract.md) |
| Create a virtual display | [Configfs](configfs.md) · [Saved display profiles](display-profiles.md) |
| Connect a compositor | [Gamescope, KWin and Hyprland](compositors.md) · [Wayland VM tests](compositor-vms.md) · [KWin GPU pairing](kwin-gpu-pairing.md) |
| Capture in OBS Studio | [OBS source](obs.md) |
| Run checks or reproduce a bug | [Tests and benchmarks](testing.md) · [NVIDIA diagnostics](nvidia.md) |

## Develop a capture client

- Start with [libhermeskms](libhermeskms.md) or the [DRM ioctl reference](uapi.md).
- Handle [buffer lifetime](buffer-lifetime.md), [events](events.md) and
  [damage regions](damage.md).
- Interpret [HDR and colour metadata](hdr-capture.md) or request a
  [writeback framebuffer](writeback.md).
- Test [GPU scanout](../tools/hermes-gpu-scanout-test/README.md),
  [EGL and CUDA import](../tools/hermes-egl-import-check/README.md) and
  [cache coherence](../tools/hermes-import-cache-check/README.md).

## Work on the driver

- [Driver design and source layout](driver-design.md)
- [Roadmap](roadmap.md) · [Upstream strategy](upstreaming.md) · [References](references.md)
- [Pesquisa técnica e histórico do backlog em português](research.pt-BR.md)

## Features

- out-of-tree kernel module: `hermes_kms.ko`;
- independent fixed and [variable refresh](driver-design.md#variable-refresh-rate)
  on each virtual output, controlled by the compositor through DRM;
- cursor plane so the compositor offloads pointer motion, plus a separately
  sequenced cursor-capture stream for consumers that composite it themselves;
- damage tracking (`FB_DAMAGE_CLIPS`) forwarded to the capture consumer via
  `ACQUIRE_FRAME`;
- render node for masterless, zero-copy frame consumption;
- synthetic EDID 1.4 so compositors treat `HERMES-1` as a normal
  continuous-frequency monitor, with range limits derived from the configured
  mode envelope;
- 1–8 independent outputs on one DRM card (`outputs=`, default 1 for
  compatibility), with separate KMS pipelines, sessions, frame channels, and
  EDID serials;
- runtime card creation through configfs
  (`mkdir /sys/kernel/config/hermes-kms/<name>`), with displays that can be
  [saved and restored at boot](display-profiles.md), so a host adds and
  removes virtual displays on demand instead of drawing from a pool fixed at module
  load. Role and session index are settable before the card exists, so a
  dynamic card lands on the same seat and broker a pool card would, and the
  `card`/`render_node` attributes report the nodes it received. Runtime cards
  also support per-card display profiles and generic/custom EDID identity;
- per-card render-node ACLs (`access_uid`), so several mutually untrusted
  consumers can each hold their own card instead of sharing the one uid the
  packaged pool grants every Hermes node;
- 0–8 static DRM cards (`devices=`, default 1; 0 for configfs-only use), each with its own
  DRM-master domain so separate compositors can back separate graphical
  sessions. The legacy `devices=N outputs=1` layout remains available;
- UAPI v10 automatic session pools (`session_devices=1..8`). A pool adds one
  host card that remains on seat0 plus the requested private cards, so the
  existing host-desktop path and isolated sessions can coexist without
  reloading the module. The core package defaults to no private cards; the
  optional setup helper defaults to four inert session cards.
  Scanout buffers are allocated only while a client owns a card;
- role-aware udev rules map only private cards to stable
  `hermes-kms-1..8` seats and ask systemd to start the matching private seat
  broker automatically;
- preferred mode synthesized from CVT timings and re-probed on `SET_OUTPUT`.
  The driver preserves the requested visible size, including widths such as
  854 pixels, and rounds the pixel clock to the nearest kHz for the requested
  refresh. UAPI v17 accepts fractional rates in millihertz. Framebuffer pitch
  stays independently aligned for DMA-BUF.
- eight- and ten-bit scanout formats (`XRGB8888`/`ARGB8888` and the `2101010`
  variants), with the advertised EDID depth selected by `color_depth=`, plus
  `XBGR16161616F`/`ABGR16161616F` so clients can use scRGB HDR swapchains;
- HDR10 advertisement by default, adding a
  CTA-861 EDID extension (HDR Static Metadata + BT2020 Colorimetry data blocks)
  and the `HDR_OUTPUT_METADATA` and `Colorspace` connector properties as one
  unit, plus UAPI v14 `ACQUIRE_FRAME2` for atomic frame/colour snapshots;
  see [HDR advertisement](testing.md#hdr-advertisement) and the
  [HDR capture contract](hdr-capture.md);
- tiled and compressed scanout pass-through with optional
  [per-format modifier lists](configfs.md#per-format-scanout-modifiers)
  for compositor negotiation;
- DMA-BUF export of the tracked scanout framebuffer; each buffer object keeps
  its DMA-BUF across frames, so a consumer imports each of the compositor's
  swapchain buffers once;
- real `dma_resv` write fence exported as a sync_file;
- UAPI v11 generic, opaque session-capability handoff between an output owner
  and one or more capture fds, with no application/process-name coupling;
- token rotation and one-shot revocation of every binding, so an owner can cut
  off a consumer without tearing down its stream, plus live binding counts and
  bind/reject/revoke metrics;
- per-consumer tokens (UAPI v16): up to 16 tokens per session, each counted and
  revocable on its own, so one consumer can be cut off while the rest run on;
- fixed-layout DRM ioctls for frame acquisition, damage, synchronization and
  metrics, including vblank and late-vblank counters;
- debugfs telemetry at `/sys/kernel/debug/dri/<n>/hermes_kms_stats`;
- debug/control tool: `tools/hermes-kmsctl/hermes-kmsctl`, whose `hold` accepts
  `--control PATH` to rotate or revoke the session capability, and to issue,
  count and revoke consumer tokens, while it runs;
- configurable mode envelope, 640x480 through 7680x4320 at up to 240 Hz by
  default with 1920x1080 preferred, reported through `GET_CAPS` and reflected in
  the synthetic EDID's range limits;
- optional reported physical panel size, so a compositor can derive a scale.
