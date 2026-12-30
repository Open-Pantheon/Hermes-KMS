# Changelog

All notable changes to Hermes-KMS are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## Versioning

The canonical version lives in the driver source as three defines in
[`kernel/hermes-kms/hermes_kms_drv.h`](kernel/hermes-kms/hermes_kms_drv.h):

```c
#define HERMES_KMS_DRIVER_MAJOR 0
#define HERMES_KMS_DRIVER_MINOR 5
#define HERMES_KMS_DRIVER_PATCH 0
```

The `GET_VERSION` ioctl and generated DKMS/package versions read these defines.
The checked-in DKMS and PKGBUILD defaults must be updated with them;
`scripts/check-release-version.sh` verifies that all three agree. A release is
cut after validation by pushing an annotated git tag `vMAJOR.MINOR.PATCH`;
the release workflow prepares a draft with packages pinned to that commit.

While the major version is `0`, the UAPI and on-disk/ioctl interfaces are still
subject to change between minor releases.

## [Unreleased]

### Added
- Cards and their render nodes offer DRM timeline syncobjs, for
  [explicit sync](docs/driver-design.md#explicit-sync). wlroots compositors offer
  it to clients only if every card they drive has them, so one Hermes-KMS card
  took it from the whole session, other monitors included. Seen with labwc
  0.20.3 in a VM. Hyprland's Aquamarine asks for them before it uses fences for
  its own commits.
- `ACQUIRE_FRAME` and `ACQUIRE_FRAME2` say which part of the framebuffer is on
  screen (`HERMES_KMS_CAP_FRAME_CROP`). A compositor may draw several outputs into
  one framebuffer, and a client could not tell which part was its own. The OBS
  source and `hermes-kmsctl` use it. The fields were reserved before, so the ABI
  and the UAPI version stay the same.
- A client can say how bright the screen is that the picture ends up on, for each
  session: `SET_OUTPUT` takes the peak, frame-average and minimum luminance for the
  monitor's EDID (`HERMES_KMS_CAP_HDR_LUMINANCE`), also while the output is
  connected. Until now there was one peak for all cards, set when the module
  loads. configfs cards have `hdr_max_luminance`,
  `hdr_max_frame_average_luminance` and `hdr_min_luminance`, and `hermes-kmsctl`
  has `--hdr-luminance`. Older clients keep working, and `hdr_reference_peak_nits`
  stays as the default.
- `scripts/vm-fuzz-test.sh` uses the whole driver at random for a minute:
  compositors commit, clients capture and cards come and go, some of it wrong on
  purpose, on a kernel that checks memory, locking and leaks. It found three of
  the bugs below. `HERMES_FUZZ_SECONDS` and `HERMES_FUZZ_SEED` change the run.
- Stock Hyprland shows its desktop on Hermes-KMS displays without a CPU copy. The
  compositor package adds a "Hyprland (Hermes-KMS)" login session, which starts
  it through [`hermes-kms-hyprland`](docs/compositors.md#hermes-kms-hyprland)
  and a preload for its Aquamarine library. The preload also says when frames
  are copied after all, and why. Tested in VMs only.
- The [compositor VM test](docs/compositor-vms.md#nine-more-compositors) also covers
  KWin, GNOME, Cinnamon, Weston, labwc, Cage, Wayfire and SwayFX. It checks the
  picture in the buffer that the driver returns, and not only in a stream.
- [`strict_modifiers`](docs/configfs.md#strict-layouts), per card and as a module
  parameter, refuses buffers whose layout the card doesn't list or that name
  none. A compositor whose GPU can't draw into a linear buffer then copies,
  instead of sending a layout the capture consumer can't import. Off by default.
- [Variable refresh rate](docs/driver-design.md#variable-refresh-rate) on
  virtual outputs. The compositor can switch each CRTC between fixed and
  adaptive pacing with `VRR_ENABLED`. Fixed refresh remains the default.
- [Per-format scanout modifiers](docs/configfs.md#per-format-scanout-modifiers)
  on configfs cards. The paired KWin probe can generate a candidate list
  from verified GBM, EGL, PRIME and pixel results.
- UAPI v20 reports PRIME imports and their exporter with each frame and in
  status. An implicitly laid out import now reports `DRM_FORMAT_MOD_INVALID`.
  The existing frame and status ioctl sizes are unchanged.
- [NVIDIA scanout diagnostics](docs/nvidia.md) check GBM allocations, the
  original DMA-BUF, complete EGL/CUDA images and cached imports across
  processes. The KWin pairing preload retries explicit NVIDIA allocations
  without physical scanout and the launcher preserves KWin's SHM workaround.
- An OBS Studio source, "Hermes-KMS Display" (`make obs-plugin`), which connects
  a virtual display of its own or joins an existing session, and imports frames
  on the GPU with the cursor and HDR10. [docs/obs.md](docs/obs.md) also lists
  the steps for other hosts.
- An optional DRM writeback connector per output (`writeback=1`, or the configfs
  attribute; `HERMES_KMS_CAP_WRITEBACK_CONNECTOR`). A commit can have the
  composed picture, cursor included, copied by the CPU into a linear
  framebuffer in `XRGB8888`, `XRGB2101010` or `XBGR2101010`, with a completion
  fence. It passes IGT's `kms_writeback`. Off by default, and capture is
  unchanged. See [docs/writeback.md](docs/writeback.md).
- `scripts/vm-flip-events-test.sh` checks that each flip gets one event across
  changes of refresh rate and size and with the output going off and on.
- `hermes-kms-display` creates, saves and restores configfs displays, and
  `hermes-kms-displays.service` restores the saved ones at boot. A restored
  display has the same EDID and settings, whatever the module's parameters are
  by then. See [docs/display-profiles.md](docs/display-profiles.md).
- `scripts/vm-color-pipeline-test.sh` compares captured SDR and HDR10 pixels with
  what was drawn, encodes them as HEVC from the colour state the driver reports,
  and checks the bitstream's colour description and the decoded colours.
  [docs/hdr-capture.md](docs/hdr-capture.md#from-frame-colour-to-bitstream) has
  the mapping from a frame's colour to H.273 code points and HEVC metadata.
- Tracepoints in the `hermes_kms` group for frame commits, acquires, DMA-BUF
  exports, hold releases, sessions, revocations, late vblanks and hotplugs, to
  see a frame next to the compositor's and the GPU's events. They never carry a
  session token. See [docs/driver-design.md](docs/driver-design.md#tracepoints).
- KUnit tests for exact modes, what the kernel's EDID parser makes of a card,
  damage clips, session tokens and the DMA-BUF export cache. They are built
  into the module only with `HERMES_KMS_KUNIT=1`; `scripts/vm-kunit-test.sh`
  runs them in a guest.
- `GET_DAMAGE` (`HERMES_KMS_CAP_DAMAGE_REGIONS`) returns what changed between
  two frames up to 16 apart, as up to 16 rectangles. A consumer that skipped
  frames had to process the whole screen; it now gets the regions of every
  frame in between. `hermeskms_frame_damage()` wraps it and falls back to the
  frame's own rectangle on older drivers. The history ends with the session.
  With Weston, a reader taking every fourth frame processes 2 to 23 % of the
  screen instead of all of it. See [docs/damage.md](docs/damage.md).
- UAPI v19 adds event notifications for event loops (`HERMES_KMS_CAP_EVENTS`,
  `DRM_IOCTL_HERMES_KMS_EVENTS`). A descriptor that subscribes reports
  `EPOLLPRI` while something changed on its output, so one epoll loop can
  serve every output. `FETCH` reports frames, cursor updates, connection,
  mode and colour changes, revocation and card removal. Each kind is reported
  once since the last fetch, so nothing queues or overflows, and revocation
  and removal are never lost. `EVENTS_PUBLIC` lets a descriptor without a
  session watch an output connect. The `events` guest test covers it. See
  [docs/events.md](docs/events.md).
- libhermeskms, a C library for capture consumers (`make lib`,
  `make install-lib`, `pkg-config libhermeskms`). It identifies the device,
  binds to a session and runs the wait, acquire and release cycle. A frame
  closes all its descriptors when it is released, and the release result says
  whether the read can be used. `HERMESKMS_ACQUIRE_HOLD` uses `RELEASE_FRAME`
  where the driver has it and gives an ordinary frame where it does not, so
  one code path serves UAPI v17 and v18 drivers. `make check-lib` and the
  `libhermeskms` guest test, which also runs against the last driver without
  `RELEASE_FRAME`, cover it. On UAPI v19 drivers `hermeskms_subscribe()` and
  `hermeskms_fetch_events()` drive an event loop over several outputs, and
  report a removed card as `HERMES_KMS_EVENT_DEVICE_REMOVED`. See
  [docs/libhermeskms.md](docs/libhermeskms.md).
- UAPI v18 adds optional primary-buffer retention. A DMA-BUF acquire with
  `HERMES_KMS_FRAME_REQUEST_HOLD` returns a receipt for `RELEASE_FRAME`.
  The replacing flip may wait one extra vblank. Consumers must discard
  expired reads. Ordinary acquires and existing ioctl sizes stay unchanged.
  The VM benchmark compares both paths with `--release-matrix`.
- UAPI v17 adds fractional refresh through `HERMES_KMS_CAP_REFRESH_MILLIHZ`.
  `SET_OUTPUT` accepts millihertz when `HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ`
  is set. `GET_STATUS` reports the requested and active rates in millihertz
  while preserving the original whole-Hz fields and ioctl sizes.
  `hermes-kmsctl hold` and `enable` accept decimals and ratios such as
  `1920x1080@59.940` and `1920x1080@60000/1001`.
- `scripts/vm-run-tests.sh` runs the GPU-less validation scripts, each in its
  own virtme-ng guest, and fails a test when the guest kernel printed a
  warning, a lockdep report or a sanitizer report during it. CI runs it on a
  kernel built with KASAN, UBSAN, lockdep and kmemleak
  (`scripts/vm-build-kernel.sh`), so the module is now loaded and exercised on
  every pull request.
- The guest tests include IGT's DRM core and generic KMS tests
  (`scripts/vm-igt-test.sh`), compared subtest by subtest with
  `tests/igt-expected.txt`. CI builds the IGT release the results were recorded
  with (`scripts/vm-build-igt.sh`).
- `tests/capture-bench` measures what capture costs on the driver's side, with
  no GPU: it flips between one to eight buffers, driver-allocated or imported,
  and gives percentiles for the commit, the consumer's wakeup, `ACQUIRE_FRAME`,
  the fence and closing the descriptors, plus whether each buffer kept its
  DMA-BUF. `scripts/vm-capture-bench.sh` runs the standard configurations and
  can record them as JSON; the guest tests run it as `capture-bench`.
- `docs/buffer-lifetime.md` sets out what a consumer may assume about captured
  buffers. It measures how long a consumer can read a frame before the
  compositor draws into its buffer again (about one refresh period per
  swapchain buffer), and proposes an opt-in, bounded release contract. The
  UAPI is unchanged.
- The guest tests include `scripts/vm-session-isolation-test.sh`. It checks
  that a session reaches neither another output or card nor the session that
  replaces it. It also checks that forged tokens are refused and counted, that
  every request refuses reserved words and unknown flags, and that a revoked
  consumer loses every protected call while the DMA-BUFs it already holds stay
  readable, as documented. Other checks cover which uid may claim an output,
  and removing a card through configfs while it is captured.
  Its stress phase runs binds, acquires, waits, rotations, revocations and
  session restarts from eight threads at once.
- Per-consumer tokens (uapi 16, capability `HERMES_KMS_CAP_CONSUMER_TOKENS`),
  so an owner can revoke one consumer and leave the others running.
  `SESSION_ACCESS(ISSUE_TOKEN)` gives the owner a further token to hand to one
  consumer, numbered by a `token_id` that is not reused within the session; up
  to 16 can be live at once. `BIND` accepts it like the session token and
  returns the `token_id` it bound with. `QUERY_TOKEN` counts the descriptors
  bound with one token, and `REVOKE_TOKEN` drops only those: their waits end
  with `EACCES`, while the other consumers, the owner and the stream carry on.
  `REVOKE_BINDINGS` now retires every consumer token too. `GET_METRICS` adds
  `consumer_token_issue_count` and `consumer_token_revoke_count`. The new
  `token_id` and `bound_count` fields come from reserved words of
  `struct drm_hermes_kms_session_access`, whose size is unchanged; older
  drivers reject the new operations and a non-zero `token_id` with `-EINVAL`.
  `tools/hermes_session.h` wraps the three operations, and
  `hermes-kmsctl hold --control` accepts `issue PATH`, `query ID` and
  `revoke-token ID`. The session isolation and lifecycle tests cover them.
- `docs/kwin-gpu-pairing.md` records why stock KWin renders a Hermes-KMS card
  in software or copies its frames through the CPU at 8 bits per colour, what
  KWin 6.8 and master would need to allocate the card's output on the
  rendering GPU, and that libdrm folds several Hermes-KMS cards into one
  device. The KWin preload stays the supported path for 10-bit output.
- `hermes_kms_stats` counts how often the driver could hand out the DMA-BUF it had
  exported for a buffer before (`export_cache_frame_hit`, `_miss`, and the same for
  the cursor), and the documentation says what the timeouts of `WAIT_FRAME` and
  `WAIT_UPDATE` promise. By Hobbler7 (#43).

### Changed
- `ACQUIRE_FRAME` and `ACQUIRE_CURSOR` update their statistics under the lock that
  the export holds already, and the sync_file of an idle buffer uses the kernel's
  shared signalled fence instead of allocating one. The timestamp inside that
  fence no longer is the frame's; the reply still has it. By Hobbler7 (#43).
- Mode probes and polling for a first frame no longer write to the kernel log
  each time. Turn on DRM's debug messages to see them.
- The kernel module is built from one source file per subsystem, sharing
  `hermes_kms_drv.h`, instead of one 6,900-line `hermes_kms.c`; the
  [driver design](docs/driver-design.md#source-layout) lists what each holds.
  The module name, its parameters and the UAPI are unchanged. The version
  defines moved to the header with the rest.

### Fixed

- In libhermeskms, a signal interrupting `hermeskms_frame_wait()` no longer
  restarts the full timeout. Repeated signals could keep a reader waiting
  indefinitely even with a finite timeout.
- An output stays usable when a client reconnects it as SDR-only
  (`SET_OUTPUT_SDR_ONLY`) while it shows HDR. The driver refused every later
  commit that carried the old HDR state along, so the compositor could neither
  flip nor turn the output off, and unloading the module ended in kernel
  warnings. Only commits that ask for HDR are refused now. A commit that turns an
  output off also works when it leaves PQ metadata without the BT.2020 colorspace.
- `EVENTS`, `WAIT_FRAME` and `WAIT_UPDATE` report `SCANOUT_ACTIVE` like
  `GET_STATUS`, which no longer waits for a commit in progress.
- `GET_CAPS` and the EDID of a static card no longer recommend a mode that the card
  refuses, such as the default 1920x1080 with `max_width=1280`. The initial mode
  is brought into range when the module is loaded.
- An output that comes back in the mode it had offers its modes again. If anything
  had probed the connector while it was disconnected, it read connected without a
  single mode until the next probe.
- The first frame of a session is no longer lost when the compositor commits it
  as soon as the connector reads connected. On a desktop where nothing moved, the
  client then waited for a picture that never came.
- Removing a card while its compositor closes it no longer prints a kernel
  warning about a framebuffer that could not be removed.
- A DRM master could set modes whose timings overflow the kernel's 32-bit
  arithmetic, and the vblank timer then took up to half a CPU. Modes are checked
  in 64 bits against `max_refresh_hz`, and interlaced and double-scanned modes and
  those below 0.5 Hz are refused.
- `non_desktop=1` still marks the connector after a probe, which used to set the
  property back to 0.
- Creating a configfs card works when the module is loaded with `async_probe=1`.
  It failed with `ENODEV`.
- Hiding a plane with an `IN_FENCE_FD` no longer waits for that fence, or makes
  the kernel print a warning.
- On Ubuntu 24.04 (systemd 255), the user at the desktop could open the private
  render nodes of session cards and of cards with an `access_uid`, read-write,
  while the configured user lost access. `hermes-kms-setup` then failed with
  "missing read-only ACL". The udev rules no longer depend on how systemd treats
  a tag that was taken back.
- The seat broker's service starts on Debian and Ubuntu, which install `seatd`
  in `/usr/sbin`. It was skipped there without an error.
- A sleeping virtual display keeps its session while dropping the last
  frame and cursor from capture. Wake restores both and requests a full
  refresh. The OBS source stops retrying the same missing frame while idle.
- DRM now reports pre-multiplied cursor alpha and an opaque primary plane
  through the standard pixel blend mode property.
- A failed copy of a frame or cursor reply leaves no DMA-BUF or sync_file
  descriptors open. Frame capture also releases any hold created for the
  failed request. The driver rechecks session access before installing files.
- Removing a live configfs card drains connector updates and prevents late
  requests from restarting its vblank timer, including with VRR enabled.
- Packed 32-bit clients using UAPI v10 or earlier receive the fourth damage
  coordinate (`damage_y2`) along with the other three.
- `GETFB2` no longer calls an imported buffer linear when the compositor named no
  layout. Screen grabbers that use it could misread such a buffer. Capture now
  reports a cursor image of unknown layout as `DRM_FORMAT_MOD_INVALID` too, as it
  does for frames.
- `scanout_modifiers` no longer takes compressed layouts that need memory planes
  of their own (AMD DCC before GFX12, most Intel CCS). A card advertised them
  and then refused every buffer a compositor allocated with them.
- The GPU-pairing preload allocates only on the GPU it reported to the
  compositor. It remembers that GPU's PCI address and checks the render node
  after opening it. Before, a node renumbered in between could lead it to
  another GPU. If the paired GPU is gone, KWin takes its unmodified path.
- A configfs card's `hdr_enable` reads as 0 when the inherited HDR default does
  not fit its mode range. It read as 1 while the card advertised SDR, and
  writing that 1 back made the card fail to enable.
- The preferred mode now uses the nearest kHz pixel clock for the requested
  refresh at every width. Previously only widths rounded down by CVT got
  this correction, so 1920×1080 at 144 Hz could run at 143.905 Hz.

- `ADDFB2` with `DRM_MODE_FB_MODIFIERS` refuses `DRM_FORMAT_MOD_INVALID` with
  `EINVAL`. That value names no layout, so the framebuffer could not tell a
  capture consumer how to read the buffer. IGT's `kms_addfb_basic`
  `addfb25-bad-modifier` found it.
- An atomic commit that turns the CRTC off and leaves the primary plane on it
  is accepted. The plane's check validated the CRTC's mode, which an off CRTC
  does not have, and failed the commit with `EINVAL`. IGT's `kms_vblank`
  `ts-continuation-modeset` found it.
- A compositor that scans out driver-allocated buffers in turn (double or
  triple buffering) no longer makes every `ACQUIRE_FRAME` export a new DMA-BUF.
  The export cache kept one buffer per plane, so each flip replaced it, and a
  consumer that keeps its imports had to import the buffer again on every
  frame. The cache now keeps the DMA-BUFs of the last eight buffer objects
  scanned out, and lets go of a buffer once the compositor has freed it.
  Buffers imported from a GPU already came back as the DMA-BUF they were
  imported from.
- `hermes-kmsctl hold` gives up DRM master before it turns the output on and
  publishes its session file. It used to keep the master it got as the
  card's first opener until after publishing, so a compositor that started
  as soon as the session file appeared could be refused master (`EBUSY`)
  and then saw the output without modes.
- `SESSION_ACCESS(BIND)` from a session's own owner, with the session's
  token, no longer counts the owner in `GET_STATUS.bound_fd_count`, which
  promises to leave the owner out. The bind still succeeds, and still refuses
  a wrong token, but records nothing: the owner already has access.
- Failure messages from the guest tests are no longer lost or shown out of
  place. virtme-ng relays a guest's stderr apart from its stdout, out of order,
  and can drop the first lines, so `scripts/vm-guest-run.sh` now sends both
  through one stream.
- The validation scripts' kernel log checks ignored case, so lines that are
  not kernel reports failed them: ACPI's "Warning: Processor Platform Limit
  event" notice, or `debug` in a path on the kernel command line. They now
  match the kernel's own reports, which are upper case (`WARNING:`, `BUG:`).
- `vm-access-unload-test.sh` reloads the module through `modprobe`, so on a
  host with Hermes-KMS installed it tested the installed module instead of
  the one being built. Guests started by `vm-run-tests.sh` see only the
  module under test.
- `vm-systemd-broker-test.sh` waits up to ten seconds for the broker's socket
  instead of one, which a slow guest needed.
- Fedora: upgrading the RPM left the previous module installed (#44). DKMS
  refuses to touch a version whose source is gone, so the old one could not be
  removed and the new one was built but never installed, while `dnf` reported
  success. Anyone who upgraded from 0.4.1 to 0.5.0 this way still runs 0.4.1,
  without the fix for GHSA-x7w7-h6g7-44p6. Installing this package also
  repairs those systems.
- Fedora: replacing the package with one of the same version, as the Hermes
  installer does for a newer commit, installed the new sources but kept the
  module built from the old ones.
- Fedora: the package builds the module for every installed kernel that has
  its headers, not only for the running one, and ends with an error that names
  the kernels left without it.

## [0.5.0] - 2026-12-16

UAPI is **15**. Hermes needs no change to keep working with it: version 15
only adds the SDR-only flag below, and older consumers never set it. Hermes
0.8.1 and newer know UAPI 15; Hermes 0.8.0 knows UAPI 14 and says in its
preflight that the driver is newer. Upgrade
from 0.4.1 by installing the new packages and rebooting; do not unload the
module under a running compositor.

Highlights: virtual displays advertise HDR10 by default, an output can be
connected as SDR only, KWin can render on the GPU with the new compositor
package, the module builds on Linux 7.4, and several descriptor and lifecycle
fixes that 0.4.1 lacks.

### Added
- `hermes-kms-kwin --session` starts a whole Plasma desktop's KWin with the
  GPU-pairing preload, so the Hermes-KMS host display gets 10-bit frames from
  the GPU instead of KWin's 8-bit CPU copy. `hermes-kms-compositor` installs a
  `plasma-kwin_wayland.service` drop-in that uses it. It is off by default
  (beta): a first line of `enabled` in `~/.config/hermes-kms/kwin-session`
  turns it on for that user at their next login.
  If anything it needs is missing, or KWin crashes twice in a row with it,
  KWin starts unchanged. The preload now
  removes itself from `LD_PRELOAD`, so apps started by KWin don't load it.
- Load-time option `hdr_reference_peak_nits` (100-10000, default 0). When set,
  the HDR EDID extension declares that reference peak and frame-average
  luminance, so KWin can build its HDR output metadata from it. The default
  leaves those EDID fields unspecified, as before (#33, #34).
- `libhermes-kms-gpu-pair.so`, a compositor preload that pairs a Hermes-KMS
  card with the real GPU. Stock KWin otherwise renders a Hermes-KMS output
  with a CPU copy into an 8-bit buffer; with the preload it renders on the GPU
  and scans out on the card, ten-bit and HDR included. Gamescope does not need
  it (#31).
- `hermes-kms-kwin` starts stock KWin on a Hermes-KMS card with the preload,
  and `hermes-kms-kwin --check` tells a host whether that path is usable.
  See [compositors on Hermes-KMS cards](docs/compositors.md) (#31).
- A `hermes-kms-compositor` package for Arch, Debian/Ubuntu and Fedora that
  ships the preload and `hermes-kms-kwin`. It is optional and
  architecture-specific; the DKMS and seatd packages stay architecture-free.
- `SET_OUTPUT` takes `HERMES_KMS_SET_OUTPUT_SDR_ONLY` (uapi 15, capability
  `HERMES_KMS_CAP_SDR_ONLY_OUTPUT`). On a card loaded with `hdr_enable`, the
  output connects as an SDR monitor: its EDID is the base block without the
  HDR extension, and commits with HDR metadata or a BT2020 colorspace are
  refused. A host can then give a client that asked for SDR an SDR session
  even when the compositor (Gamescope with Steam, for one) turns HDR on
  whenever the monitor offers it. Changing the flag on a connected output
  re-probes the connector and sends a hotplug. Older drivers reject the flag
  with `-EINVAL`.

### Changed
- Virtual displays advertise HDR10 by default. Automatic EDID depth uses ten
  bits with HDR and eight with SDR. The compositor selects the active mode,
  and `hdr_enable=0` requests the previous SDR advertisement.
- Refer to Hermes consistently in the EGL/CUDA validation tool and driver test diagnostics.
- The Arch PKGBUILD is `x86_64` overall, with the DKMS source and seat broker
  split packages still `any`, so makepkg accepts the compositor package.

### Fixed
- dkms.conf no longer sets `CLEAN`, which DKMS 3.1 and later ignore and warn
  about ("Deprecated feature: CLEAN") on every build; DKMS starts each build
  from a fresh copy of the source either way.

- A card whose probe failed while publishing its first sysfs attribute gives
  its output numbers back. It kept them, so a later card could not use them
  and a fixed `serial_base` could conflict with outputs that no longer
  existed.

- Upgrading the Fedora RPM unregisters the old version from DKMS. The
  package removed its DKMS registration only when it was erased, so an upgrade
  left the previous version registered with its source gone, and DKMS kept
  trying to build it for new kernels. The incoming package now drops every
  other registered version when it is installed, which also cleans up after an
  upgrade from 0.4.1.

- Connecting an output is limited to the configured Hermes account. Each
  device has a root-writable `hermes_kms_control_uid` attribute, which the
  packaged udev helper sets from `/etc/hermes-kms/session-user`; a configfs
  card's `access_uid` serves when it is unset. Other accounts that can open
  the render node still capture with a session token but get `EACCES` from
  `SET_OUTPUT`. Hosts without a configured account keep the earlier behaviour.

- Frame and cursor DMA-BUFs exported from driver-owned buffers are read-only
  files. Capture consumers only read them.

- scRGB HDR games can create a swapchain inside an isolated Gamescope session.
  The primary plane now also offers `XBGR16161616F` and `ABGR16161616F`.
  Gamescope accepts client buffers only in formats the plane offers, and Mesa's
  WSI only lists a swapchain format the compositor accepts, so
  `R16G16B16A16_SFLOAT` with `EXTENDED_SRGB_LINEAR` (the HDR path most DX12
  games take through vkd3d-proton) failed with `VK_ERROR_INITIALIZATION_FAILED`,
  and some games crashed on the failure. Gamescope still composites these
  buffers into its `2101010` output, so the captured frame format does not
  change.

- A connector's status in sysfs follows the output when it is connected or
  disconnected. DRM only refreshed it on a probe, so a session card whose
  compositor had exited kept reading `connected` after its output was turned
  off (or its owner closed the card). The driver now stores the detected state
  before announcing the hotplug, whether or not `hotplug_events` is on.

- The output index userspace chooses with SELECT_OUTPUT or SESSION_ACCESS is
  clamped with `array_index_nospec()` before it selects an output, so a
  mispredicted bounds check cannot read past the output array speculatively.

- ACQUIRE_FRAME, ACQUIRE_FRAME2 and ACQUIRE_CURSOR install the descriptors
  they return only once the whole call has succeeded. They installed each
  DMA-BUF and sync_file at once and closed them by number when a later step
  failed, which could close a file another thread of the caller had opened
  under that number in between. Descriptors are now reserved as they are
  exported, then installed together or given back.

- The 32-bit ACQUIRE_FRAME path does the same. A 32-bit client on a 64-bit
  kernel still had its descriptors installed before the reply was copied back,
  and closed by number if that copy failed. They now stay reserved until the
  reply has reached the caller.

- The module builds on Linux 7.4. That release removed `.reset` from
  `struct drm_crtc_funcs` and `struct drm_plane_funcs` in favour of the
  `atomic_create_state` callback added in 7.3, and `drm_mode_config_reset()`
  now builds CRTC and plane state only through the new callback, so DKMS failed
  on the missing member and helpers (#23, @RealCortana).
  - The CRTC and both planes use `drm_atomic_helper_crtc_create_state()` and
    `drm_atomic_helper_plane_create_state()` where the target kernel has the
    callback, and keep `drm_atomic_helper_*_reset()` where it does not. The
    connector keeps `.reset` everywhere.
  - Whether each table has the callback is decided by grepping the target
    kernel's own `include/drm/drm_crtc.h` and `include/drm/drm_plane.h` from
    kbuild rather than by comparing `LINUX_VERSION_CODE`, so a tree that
    backported it builds too; the version comparison (7.3) is the fallback for
    when those headers cannot be read. On 7.3, which has both callbacks,
    `drm_mode_config_reset()` accepts either and the create-state helpers are
    the same as in 7.4.

## [0.4.1] - 2026-11-02

UAPI remains **14**, unchanged from 0.4.0. This is a maintenance release.

### Packaging

- Add native Fedora RPM and Ubuntu/Debian DEB packages for the DKMS core
  driver and optional private-seat broker. Verify their source payloads,
  dependencies and DKMS lifecycle hooks in CI and attach them to the
  reviewable release draft with unified SHA-256 checksums.
- Build both Arch/CachyOS split packages in CI, pin release builds to the exact
  source commit, validate the packaged DKMS source and ship source/recipe
  artifacts with SHA-256 checksums. A tag produces a draft release only after
  all CI jobs pass.

### Documentation

- Refresh README, architecture, HDR and roadmap for UAPI v14, current read-only
  capture access, VT-free private brokers, generic configfs display profiles,
  the current EDID conformity baseline and NVIDIA import limitations. Add a
  complete configfs attribute reference and links to the upstream APIs.

### Fixed

- Fix the 32-bit compat `GET_STATUS` path reading eight bytes beyond the
  native kernel stack structure. Copy the 48-byte v10 tail beginning at
  `bound_fd_count`, preserving the historical layout without a UAPI bump.
- Build with the target kernel's `hrtimer_setup()` when `hrtimer_init()` is
  unavailable, including Linux 6.17/6.18 without the DRM-owned vblank timer.
  Older kernels retain the original initialization path (#12, @SOVLOOKUP).
- Render-node access is read-only for both active-seat and explicitly assigned
  users. Hermes-KMS private ioctls, DMA-BUF export and sync-file export work on
  an `O_RDONLY` fd, whereas Chromium/Electron discover candidate render GPUs by
  opening them `O_RDWR`. Keeping the POSIX ACL mask at `r--` therefore prevents
  those applications from selecting this capture-only device without reviving
  the `EACCES` failure from #6. The host node remains `root:root`, logind still
  selects the active seat user, and the ACL helper now grants assigned private
  cards `r--` rather than `rw-`.
- The private seat brokers (`hermes-kms-seatd@.service`) no longer bind to a
  virtual terminal. seatd is VT-bound by default, so each broker adopted the
  VT active on seat0 - the host's - and changed its switching, keyboard and
  graphics/text mode as isolated sessions opened and closed; a desktop started
  with `startx` on tty1 was switched to text mode under it (Hermes#57). The
  unit now sets `SEATD_VTBOUND=0` and drops `CAP_SYS_TTY_CONFIG`, which only
  those VT ioctls needed.

## [0.4.0] - 2026-09-22

### Added

- `huge_gem`, an experimental module parameter (default off, load-time only)
  that backs dumb buffers with a `huge=within_size` tmpfs, so they come in
  2 MiB folios where memory allows, on kernels that have
  `drm_gem_huge_mnt_create()`. It exists to test the NVIDIA finding in
  `tools/hermes-egl-import-check/README.md`: NVIDIA's EGL import of these
  buffers samples correct pixels only for the first ~2 MiB contiguous run, and
  `huge_gem` makes those runs cover the buffer. It does not reduce CPU mapping
  faults: a DMA-BUF mapping is not 2 MiB aligned, so the kernel still maps it
  one 4 KiB page at a time.
- `hermes-sysmem-import-check --verify` reads the whole imported buffer back
  through the GPU instead of stopping at a successful `eglCreateImage`, and
  reports where the correct prefix ends and which page was read instead.
  `--thp` and `--hugetlb` back the buffer with 2 MiB pages, and `--gpu` picks
  the render node, so the same control can tell whether an importer depends
  on physical contiguity.

- HDR advertisement from the virtual output, behind the new `hdr_enable` module
  parameter (default off, load-time only). A compositor needs several signals
  together before it treats an output as HDR-capable, so `hdr_enable` gates them
  as one unit and never a subset: the synthetic EDID gains a CTA-861 extension
  carrying an HDR Static Metadata Data Block (PQ) and a BT2020 Colorimetry Data
  Block, and the connector gains the `HDR_OUTPUT_METADATA` and `Colorspace`
  properties. [`docs/driver-design.md`](docs/driver-design.md) explains why each
  one is required and how KWin's two-gate chain consumes them.

  Advertisement does not activate HDR -- that stays the compositor's decision --
  and it is only half the path; the colour metadata entry below carries the other
  half. `tests/edid.c` covers the generated EDID bytes, both block checksums and
  the published EDID length under `make check`.

- Per-frame colour metadata in capture UAPI version 14. The new
  `ACQUIRE_FRAME2` returns the framebuffer and a `drm_hermes_kms_frame_color`
  snapshot from the same atomic transaction. Its flags distinguish valid colour,
  committed Type-1 static HDR metadata and full-range RGB. Legacy
  `ACQUIRE_FRAME` remains unchanged and binary-compatible, while
  `HERMES_KMS_CAP_FRAME_COLOR` advertises the extended command.

  Colour-only commits are capture updates: they advance `frame_sequence`, wake
  `WAIT_FRAME` and invalidate damage so consumers reprocess the whole frame under
  the new transfer function. The driver serializes those commits with primary
  flips, preventing a nonblocking transaction from pairing one framebuffer with
  another transaction's colour state. It also rejects malformed metadata,
  unsupported EOTFs and PQ metadata without BT.2020 RGB.

- `tools/hermes-hdr-metadata-test` commits Colorspace and `HDR_OUTPUT_METADATA`
  the way a compositor does, then reads them back through `ACQUIRE_FRAME2` -- with
  no GPU and no compositor, so the delivery path is covered rather than inferred
  from the advertisement. It checks that the committed mastering metadata returns
  field for field, that the legacy ioctl remains compatible, that a metadata-only
  change advances the sequence and clears stale HDR, that a
  descriptor id other than Static Metadata Type 1 is refused at commit time
  instead of accepted and silently dropped, and that disabling the output clears
  the latched state. `scripts/vm-hdr-test.sh` runs it as its fourth phase.
  `tests/hdr-capture.c` additionally covers authorization, DMA-BUF and sync-file
  export, `TEST_ONLY`, wait semantics, invalid metadata, repeated nonblocking
  transitions and concurrent framebuffer/colour acquisition.

- `hermes-kmsctl hold --control PATH` creates a private FIFO and reads `rotate`
  and `revoke` from it, which is the only way the command line can reach those
  operations: the owner's authorization is the descriptor that claimed the
  output, so a second invocation opens a different `drm_file` and gets `EACCES`.
  `rotate` republishes `--session-file` atomically and leaves running consumers
  bound; `revoke` drops every binding and removes the file. `hermes_session.h`
  gains `hermes_session_replace_file()`, `hermes_session_refresh_owner_token()`
  and `hermes_session_unbind()`.

- Per-card render-node access. A card created through configfs can name the
  uid it belongs to with `access_uid`; the driver publishes it as the
  `hermes_kms_access_uid` sysfs attribute and the packaged
  `92-hermes-kms-access.rules` keeps that card root-only while a short-lived
  udev helper grants only the named account a read/write ACL. The packaged pool
  grants its configured consumer the same ACL on private render nodes. An
  unresolvable account remains denied, and no numeric `OWNER` is assigned.

- UAPI v13 session-capability lifecycle. `SESSION_ACCESS(ROTATE_TOKEN)` replaces
  a session's token while every existing binding keeps working, and
  `SESSION_ACCESS(REVOKE_BINDINGS)` additionally drops every bound descriptor at
  once — failing their next protected ioctl and waking blocked waits with
  `EACCES` — while ownership, the session ID and the scanout survive. It rotates
  the token too, since a revocation that left the old one usable would not be
  one. Previously the only answer to a leaked token was disabling the output,
  which ends the stream. Announced as `HERMES_KMS_CAP_SESSION_LIFECYCLE`.
- Binding visibility. `GET_STATUS.bound_fd_count` reports how many descriptors
  are bound to the live session, and `GET_METRICS` adds `bind_count`,
  `bind_reject_count`, `unbind_count` and `binding_revoke_count`. An owner that
  authorized one worker and sees two is looking at a leak. All from reserved
  slots, so both structures keep their size.
- `GET_METRICS.cross_session_buffer_export_count` records frames exported while
  the same buffer object was also another session's scanout. Mirroring makes
  this legitimate, so it is counted rather than refused, but a DMA-BUF fd cannot
  be recalled and those consumers are therefore not isolated from each other.

- Runtime card creation and removal through configfs. `mkdir
  /sys/kernel/config/hermes-kms/<name>`, set `outputs`, `role` and
  `session_index`, then write `enabled`; `card` and `render_node` report the
  nodes the card received. Cards no longer have to come from a pool fixed at
  module load, and a project that only wants a virtual display can create one
  without writing ioctl code. Announced as
  `HERMES_KMS_CAP_DYNAMIC_DEVICES` (UAPI v12, no struct changes): with it set,
  `GET_IDENTITY.device_count` is the live count and `device_index` values are
  neither dense nor stable across a card being recreated. Output names and EDID
  serials are now allocated module-wide so they stay unique across independently
  created cards, and removal uses `drm_dev_unplug()` so a compositor still
  holding the card sees `ENODEV` rather than a device being torn down.

- Ten-bit scanout formats. The primary plane now also offers `XRGB2101010`,
  `ARGB2101010`, `XBGR2101010` and `ABGR2101010`, the prerequisite for wide
  gamut and HDR composition. They stay inert until `color_depth=` raises the
  depth the synthetic EDID advertises, since a compositor will not drive an
  output deeper than its sink claims to accept.
- Configurable mode envelope. `min_width`, `min_height`, `max_width`,
  `max_height` and `max_refresh_hz` replace the compiled-in 640x480..3840x2160
  limits, and the default maximum rises to 7680x4320 so ultrawide and 8K clients
  are no longer rejected outright. `GET_CAPS` reports the configured values.
- Synthetic EDID is now generated per output from those limits instead of being
  a fixed blob. It moves to EDID 1.4 and declares a continuous-frequency
  display, which is what makes `drm_get_monitor_range()` publish the refresh
  range at all, and its range limits descriptor uses 1.4's +255 kHz offset flag
  so rates above 255 kHz can finally be stated. `physical_width_mm` and
  `physical_height_mm` optionally publish a panel size for compositor scaling.
  `tests/edid.c` covers the generated bytes in `make check`.
- Scanout modifier pass-through. The primary plane now implements
  `format_mod_supported` and accepts any DRM format modifier, because the driver
  only latches and re-exports the compositor's buffer and never samples a pixel.
  Previously the DRM core's linear-only default rejected a tiled or compressed
  scanout at atomic check time, forcing the compositor to render into a detiled
  target. The new `scanout_modifiers=` module parameter additionally publishes up
  to 15 extra layouts through the primary plane's `IN_FORMATS`, which is what an
  IN_FORMATS-driven compositor (KWin, wlroots) negotiates from; the default
  remains linear-only, so behaviour is unchanged until it is set. The cursor
  plane deliberately stays linear-only.
- UAPI v11 generic session-capability handoff. An output owner obtains a random,
  opaque 128-bit token and can authorize separate capture fds with an atomic
  token/session/output bind. Closing or disabling the owner revokes the session.
  The mechanism is deliberately independent of Hermes, Steam, executable names,
  UIDs and process relationships so other projects can use the driver unchanged.
- UAPI v11 separate cursor capture. `HERMES_KMS_CAP_CURSOR_CAPTURE`,
  `GET_IDENTITY.cursor_plane_id`, `WAIT_UPDATE`, and `ACQUIRE_CURSOR` expose
  cursor position, hotspot, clipped destination/source geometry, visibility,
  image/state sequences, ARGB8888 DMA-BUFs, and explicit sync_file fences
  without advancing the primary-frame stream on cursor-only motion.
- The cursor probe can bind through the generic session helper and exercise the
  cursor wait/acquire, fence, DMA-BUF mapping, and cursor-only sequence contract
  at runtime.
- `vblank_count` and `vblank_overrun_count` are now public UAPI metrics, using
  previously reserved words without changing the metrics struct size.
- CI builds the kernel module and optional diagnostic tools, checks packaged
  configuration syntax, and compiles/runs `tests/uapi-abi.c` for native x86-64
  and i386 userspace ABIs.
- UAPI v10 host-compatible session pools. `session_devices=N` creates one
  seat0 host card plus N private session cards and reports explicit
  host/session roles and stable private-seat indices without changing the
  identity struct size.
- `hermes-kms-setup` configures the recommended four-session pool and assigns
  broker sockets to the Hermes service uid with one privileged invocation. It
  also removes legacy manual broker enablement and stops instances outside the
  configured pool.
- `scripts/vm-session-pool-test.sh` validates host/private roles, stable
  indices, udev seat assignment, and automatic systemd broker wants.
- A dedicated polkit action gives the one-click setup a scoped, localized
  authentication prompt.
- `scripts/vm-setup-helper-test.sh` validates persistent setup, exact broker
  restarts, and the safe reboot-required upgrade path.
- `scripts/vm-systemd-broker-test.sh` validates the actual packaged systemd
  unit, its hardening, and configured-user socket ownership.

### Changed

- The seat broker unit gains `SystemCallFilter=@system-service @mount` and
  `ProcSubset=pid`, and narrows `RestrictNamespaces` from `yes` to `mnt` for the
  launcher's own unshare.

- `insecure_legacy_unbound_access` is load-time only (`0444`) instead of
  runtime-writable, and logs a warning when set. At `0600` root could widen
  every output's capture access on a live system mid-session, with nothing in
  the log to show for it.

- The default `make` target builds only the kernel module. Developers can use
  `make full` to opt into diagnostic tools and their libdrm/VAAPI/GBM/EGL/GL
  dependencies.
- Active-session status, frame acquisition, waits and metrics now require the
  owner fd or a fd bound with the generic UAPI v11 session capability. A
  root-only `insecure_legacy_unbound_access=1` migration switch can restore old
  behavior for diagnostics, but is disabled by default.
- External consumers are documented as a first-class integration path. They
  validate a candidate node with core `DRM_IOCTL_VERSION` before private ioctls,
  and can install the syscall-note UAPI plus the application-neutral,
  MIT-licensed session helper without installing Hermes application code.
- The Arch/CachyOS build now splits the DKMS driver from the optional `seatd`
  broker. The driver defaults to one disconnected host card; configuring the
  broker creates the requested private pool. No scanout memory is allocated
  until a client owns a card.
- Role-aware udev rules keep the host card on seat0 and automatically start
  only the broker instances corresponding to private cards.
- `make dkms-install` now installs module-load/modprobe defaults and core udev
  rules; `INSTALL_BROKER=1` also installs the broker units and setup helper.
  It detects an already-loaded older module and asks for a reboot instead of
  implying that the new DKMS build is active.
- Private broker sockets can be owned directly by the configured Hermes user,
  removing the logout/login and supplementary `seat` group requirement.

### Fixed

- A default DKMS install no longer leaves the host render node inaccessible to
  Hermes. The root-owned host node gets the active local session's `uaccess`
  ACL; private cards remain restricted to the configured consumer. The setup
  helper and package upgrade remove the old numeric `OWNER` rule, which udev
  warns is deprecated for non-system accounts.
- `hermes-kms-unload` detaches static cards before trying `modprobe -r`, so
  desktop processes receive a removal event and can release DRM descriptors
  held after Hermes exits. If an opener ignores removal, it reports the blocker
  and leaves the cards detached; `hermes-kms-rebind` restores them on request.

- `hermes-kmsctl` no longer ignores arguments a command does not take. Options
  have to precede the command, so `hold 1280x720@60 --session-file X` held an
  output and published nothing, with no sign the flag had been dropped.

- The packaged seat broker could not start at all. Its launcher guarded against
  a direct host-namespace invocation by comparing `/proc/self/ns/mnt` with
  `/proc/1/ns/mnt`, and reading another process's namespace link needs
  `PTRACE_MODE_READ` and therefore `CAP_SYS_PTRACE` — which the unit
  deliberately does not grant, so the check rejected the very service it was
  written for. The launcher now creates its own private mount namespace instead
  of verifying one, which removes the check, the capability requirement and the
  failure together, and makes a direct root invocation safe rather than merely
  refused.

- The private-seat udev rule no longer has its `TAG-="uaccess"` silently undone.
  systemd's `70-uaccess.rules` adds `TAG+="uaccess"` to every DRM card and sorts
  after any `70-hermes-*` name, so the removal never survived to
  `73-seat-late.rules`, which is what runs the uaccess builtin. The file is now
  `72-hermes-kms-session-seats.rules`, between the two. `make
  install-runtime-udev` removes the stale `70-` copy from earlier installs.
- `scripts/hermes-export-stress.c` no longer counts `-ESTALE` as a failure.
  `ESTALE` is the documented answer when a flip lands between latching frame
  metadata and installing the fds, and the consumer is expected to retry, which
  the harness already did. Counting it made a healthy run report roughly twenty
  failures out of eight million acquires, so the stress test always failed and
  carried no signal. Stale retries are now reported separately.

- GNOME/Mutter can now use the Hermes cursor plane. The driver no longer sets
  `DRIVER_CURSOR_HOTSPOT`, whose opt-in client capability caused the DRM core to
  hide the plane from ordinary compositors; cursor coordinates remain standard
  universal-plane coordinates and the optional hotspot metadata stays invalid
  unless a future protocol supplies it explicitly.
- Cursor framebuffers smaller than a display mode are no longer rejected by
  the DRM core. `mode_config.min_width/min_height` describe every framebuffer,
  so setting them to the 640x480 minimum mode made Mutter's 256x256 ARGB cursor
  fail both `ADDFB2` and legacy `ADDFB` with `-EINVAL` before `fb_create`.
  Framebuffer minima are now 1x1 while connector modes and `SET_OUTPUT` retain
  the 640x480 limit; the imported-scanout regression tool pins this exact case.
- Active primary and cursor planes now provide the no-op `atomic_update` and
  `atomic_disable` hooks required by `drm_atomic_helper_commit_planes()`. A
  previous bookkeeping refactor left those callable slots NULL and could jump
  to address zero on the first active commit.
- Capture damage is no longer reused unsafely after a consumer skips a frame.
  Consecutive new sequences may carry the compositor's clip, re-acquiring the
  same sequence returns a valid empty rectangle, first/gapped acquisitions fall
  back to the full frame, and cursor-only atomic commits no longer advance the
  primary-frame sequence.
- Primary and cursor state from one atomic commit are latched before a single
  waiter wake. `WAIT_UPDATE` returns a coherent current snapshot while retaining
  independent frame and cursor sequence spaces, so consumers never have to
  infer that unrelated sequence numbers form one transaction ID.
- DMA-BUF and sync_file export revalidates the selected session and buffer
  generation before installing fds. A replacement race returns `-ESTALE` for a
  bounded latest-state retry instead of pairing stale metadata with a new fd.
- Frame and dual-stream waits revalidate authorization on timeout and poll
  paths, so session revocation wins with `-EACCES` rather than being mistaken
  for an ordinary timeout.
- Public structs now use explicitly aligned 64-bit fields and `GET_STATUS`
  replaces LP64-only implicit padding with a named reserved word. Newly compiled
  32-bit and 64-bit userspace therefore uses the same ioctl encodings.

### Validated

- Public UAPI sizes, alignment-sensitive offsets, and encoded ioctl values are
  identical for newly compiled x86-64 and i386 clients under UAPI v11,
  including the cursor acquire and dual-stream wait structures.
- The existing UAPI v7, multi-output, explicit `devices=N`, simultaneous DRM
  master, DMA-BUF, and two-Weston VM regressions still pass under UAPI v10.
- The synthetic EDID is decoded by a real parser, not only by its own test.
  `make check-edid-conformity` runs `edid-decode` over the same bytes
  `tests/edid.c` generates, for all four configurations (base, `color_depth=10`,
  `hdr_enable=1`, and both together), and compares the `--check` findings
  against `tests/edid-conformity.expected`. The EDID does not pass `--check`
  clean and `docs/driver-design.md` records why; what this pins is that the set
  of findings cannot grow silently. Rule coverage varies between `edid-decode`
  releases, so only the recording version compares the full set — every other
  version still enforces that the parser decodes the blocks, that neither
  checksum is wrong, and that the findings HDR adds are the expected ones. The
  check SKIPs when `edid-decode` is absent, so it is safe in `make check` on
  machines and CI images without v4l-utils.
- `scripts/vm-hdr-test.sh` validates the HDR advertisement headlessly, with no
  GPU and no compositor: that the module loads with `hdr_enable=1` at all (the
  property-attach helper changed return type between 7.1 and 7.2), that the
  published EDID is 128 bytes disabled and 256 enabled, and that `Colorspace`
  and `HDR_OUTPUT_METADATA` appear on the connector only when enabled.

## [0.3.2] - 2026-08-22

### Fixed

- The module builds again on Linux 7.2. That release renamed
  `struct drm_atomic_state` to `struct drm_atomic_commit` — the object was
  always one commit's worth of state, never the device's entire state — and
  retyped every atomic helper callback with it. The four CRTC and four plane
  callbacks here still took the old type, so DKMS failed with 15
  `-Wincompatible-function-pointer-types` and `-Wincompatible-pointer-types`
  errors and left users on 7.2 with no virtual display at all (Hermes#26).
  - The callbacks now use the current upstream name, and a compat `#define`
    maps it back to `drm_atomic_state` on older kernels. Nothing else about
    those callbacks changed between the two spellings.
  - Which name to use is decided by grepping the target kernel's own
    `include/drm/drm_atomic.h` from kbuild rather than by comparing
    `LINUX_VERSION_CODE`, so a tree that backported the rename builds too; the
    version comparison is the fallback for when that header cannot be read.
  - Verified both ways: against the 7.1 headers the driver builds warning-free
    as before, and against a copy of them with the rename applied it builds
    warning-free where the unpatched source produces exactly the 15 reported
    errors.
- Scanning out of a buffer the driver did not allocate no longer produces a
  DMA-BUF the consumer cannot import. A compositor that renders on the real GPU
  can import that buffer into this device and scan out of it directly rather
  than drawing into a dumb buffer we allocated — Mutter does this where KWin
  does not. `gem_prime_import` then hands us a shmem object with
  `import_attach` set and no shmem file behind it, and `ACQUIRE_FRAME`
  re-exported that object with `drm_gem_prime_export()`, producing a DMA-BUF
  whose pages cannot be pinned.
  - The consumer only discovered this on attach, far from the cause:
    `drm_gem_map_attach()` → `drm_gem_shmem_pin_locked()` warns on
    `drm_gem_is_imported()`, `drm_gem_get_pages()` rejects the NULL `filp` with
    `-EINVAL`, and the user sees `EGL_BAD_ALLOC` out of `eglCreateImage()` — a
    black stream with working audio and input (Hermes#22).
  - An imported scanout object now hands back the DMA-BUF it was imported from,
    which is the buffer the GPU already understands.
  - `tools/hermes-imported-scanout-test` builds the situation without a GPU or
    a compositor, using udmabuf, and reads the frame back. Before the fix it is
    killed touching the returned buffer; after it, the data arrives intact.
- Buffers are no longer refused by GPUs that pad a linear surface's height.
  An importer recomputes the surface layout from the geometry and rejects a
  buffer smaller than that layout needs rather than reading past its end —
  radeonsi does this in `si_texture_from_winsys_buffer()`, comparing the
  buffer against `surface.total_size`, which `ac_surface.c` derives from a
  padded height (`surf_slice_size = pitch * surf_height * bpe`). The dumb
  buffer covered only `pitch x height` rounded to a page, so it imported on
  hardware that pads by nothing and was rejected on hardware that pads.
  This stayed invisible because the common resolutions have heights that are
  already aligned — 720, 1080 and 1440 all are — and surfaced on an unusual
  one: a client at 1600x1068 fell 24576 bytes short.
  - The backing height is now padded to 16 rows. The visible height is
    untouched and only the allocation grows, by at most 15 rows: 60 KiB at
    1080p, 230 KiB on a 4K buffer, and nothing at all for the resolutions
    that were already aligned.
- A stale `/etc/modprobe.d/hermes-kms.conf` no longer silently keeps virtual
  outputs connected at boot. The package installs its default to
  `/usr/lib/modprobe.d/hermes-kms.conf`, but `/etc/modprobe.d` overrides
  `/usr/lib/modprobe.d`, so an `initial_enabled=1` written there by an older
  package — or by hand, following older setup instructions — masks the shipped
  `initial_enabled=0`, and no upgrade can undo it because the package does not
  own that file. A connector then comes up connected before Hermes owns it and
  the compositor extends the desktop onto a virtual output nobody streams to,
  which the user sees as a black screen in display settings.
  - The package now reports the offending file on install and upgrade, with the
    two ways to resolve it.
  - The driver logs a `drm_warn` at probe when `initial_enabled` is set, naming
    `/etc/modprobe.d` as the place to look, so the cause shows up in `dmesg`
    instead of only in display settings.

## [0.3.1] - 2026-08-04

### Fixed

- The synthetic EDID now reaches userspace. `drm_connector_init()` attaches the
  EDID property to every connector type except VIRTUAL and WRITEBACK, and
  Hermes-KMS uses VIRTUAL, so every `drm_edid_connector_update()` failed with
  `-EINVAL` and the connector's sysfs `edid` read back empty. The failure is
  only visible with `drm.debug` enabled, so the block had been publishing
  nothing since it was added — the identity KWin looks for, the range limits and
  the per-output serial were all inert.
- The EDID range limits no longer cap the display at 75 Hz. They stated
  23-75 Hz, 15-150 kHz and 300 MHz while the driver accepts up to
  `HERMES_KMS_MAX_REFRESH_HZ` (240), so once the EDID was actually published
  they would have rejected every mode above 75 Hz, including the 1080p120 the
  CVT path synthesises correctly. They now state 240 Hz, 255 kHz and 1200 MHz;
  255 kHz is the most a 1.3 range descriptor holds without the 1.4 offset flags,
  which covers up to 1440p144.
- The EDID's detailed timing described a 1600x900 mm panel — a 72" display —
  which skews the DPI a compositor derives from it. It now describes a 24"
  1080p panel.

### Added

- Support for image-based distributions (Bazzite, Silverblue, SteamOS and other
  bootc/ostree systems), where DKMS cannot work: it rebuilds the module on the
  installed system whenever the kernel changes, and there `/usr` is read-only at
  runtime, so that moment never arrives. `packaging/bazzite/Containerfile` builds
  the module into the image instead, compiling it against the image's kernel and
  installing it to `/usr/lib/modules/<kver>/extra` the way akmods and the
  ublue-os kmod images do. It fails the build rather than ship an image whose
  module cannot be resolved, and takes an optional MOK for signing — Bazzite
  enforces Secure Boot, which will not load an unsigned out-of-tree module.
- `make modules-install` and `make install-configs`, the DKMS-free halves of an
  install: one places a built module and runs `depmod`, the other puts the module
  options, autoload entry, session-seat udev rule and seatd helper under `/usr`
  so they survive a read-only root. Both honour `DESTDIR`. `depmod` resolves
  modules through `lib/modules`, which only matches `usr/lib/modules` on a
  merged-`/usr` root, so on a staging `DESTDIR` it is skipped with a note rather
  than failing an otherwise complete build.

## [0.3.0] - 2026-07-29

### Added

- UAPI v9 multi-device prototype. The new `devices=` module parameter creates
  up to eight independent Hermes DRM cards, each with its own DRM-master domain
  and `outputs=` pipelines. Identity discovery now reports stable
  `device_index`/`device_count`, and capabilities advertise
  `HERMES_KMS_CAP_MULTI_DEVICE`.
- `scripts/vm-multi-device-test.sh` validates two simultaneous DRM masters,
  different modes, distinct owner/framebuffer/DMA-BUF channels, independent
  disconnect, and clean teardown in a disposable virtme-ng guest.
- Packaged per-device `hermes-kms-seatd@.service` instances expose private
  seatd sockets for independent compositors. A disposable VM test starts two
  brokers and two Weston DRM sessions concurrently and validates distinct
  scanout modes.

### Changed

- Output names and EDID serials are globally unique across all module-created
  devices. Existing `devices=1` behavior and UAPI structure sizes remain
  compatible.
- Requested visible widths are no longer rounded down to CVT's eight-pixel
  character-cell boundary. For example, a requested 854x480 scanout remains
  854x480 while its dumb-buffer pitch is padded independently for DMA-BUF and
  VAAPI import.
- The default single device retains the legacy platform path and host seat.
  Packaged multi-device cards receive stable `hermes-kms-1..8` udev/libseat
  assignments for independent compositors and matching virtual input devices.
- Packaged module defaults now use `initial_enabled=0`, leaving connectors
  disconnected until a streaming session owns them.

### Validated

- Two Weston DRM compositors run concurrently through separate private seat
  brokers on two Hermes cards, with independent 854x480 and 1920x1080
  scanouts as the unprivileged Hermes user
  (`scripts/vm-multi-compositor-test.sh`).
- The multi-device VM regression drives one card at the non-eight-aligned
  854x480 mode and verifies requested, active, and exported frame sizes remain
  854x480 while the XRGB8888 pitch is independently padded to 3584 bytes.

### Not yet validated

- Running two simultaneous Moonlight clients on the real host.
- Per-session input seats and audio routing; these are Hermes userspace
  concerns rather than part of the DRM UAPI.

## [0.2.0] - 2026-07-28

### Added

- Prototype support for 1–8 independent virtual outputs on one DRM device
  (`outputs=`, default 1 for compatibility), each with its own connector, CRTC,
  planes, software vblank timer, owner session, framebuffer channel, waitqueue,
  metrics, and DMA-BUF export cache. Multiple outputs remain opt-in until the
  Hermes host integration manages every connector.
- UAPI v8 `SELECT_OUTPUT` binding. A new DRM fd remains bound to output 0 for
  compatibility; updated clients bind one fd per concurrent output.
- Stable per-output identities (`HERMES-1`, `HERMES-2`, ...) and distinct EDID
  serials so compositors can persist each virtual monitor separately.
- `hermes-kmsctl --output N` and `hermes-kmsctl outputs`.
- Disposable virtme-ng tests for concurrent modeset, ownership, DMA-BUF
  export, independent disconnect (`scripts/vm-multi-output-test.sh`), and
  compatibility with an unmodified v0.1.2 client
  (`scripts/vm-uapi-v7-compat-test.sh`).

### Validation

- Builds against CachyOS kernel `7.0.9-1-cachyos` with kbuild `W=1`.
- The control tool builds with `-Wall -Wextra`.
- Three consecutive virtme-ng runs validated two simultaneous atomic modesets
  at different resolutions, distinct owner fds and framebuffers, DMA-BUF +
  sync_file export from both outputs, independent disconnect, clean unload,
  and no kernel splat.
- The unmodified v0.1.2 `hermes-kmsctl` binary was tested against UAPI v8: its
  existing ioctls still operate on `HERMES-1`, while `HERMES-2` remains
  independent.
- Existing VM regressions pass after the refactor: software vblank pacing at
  60/120/144 Hz with zero overruns, plus a 5-second/4-thread export stress
  (4,652,791 acquires, 299 flips, zero errors/splats, clean unload). The short
  stress run did not use KASAN or SLUB debug.
- KWin compositor adoption/recovery and real encoder integration are not yet
  runtime-validated for multiple outputs.

## [0.1.2] - 2026-06-30

First tagged release. The driver is functional and validated end-to-end on
KWin + VAAPI, but this is still an early `0.x` release — expect rough edges,
narrow compositor/encoder coverage, and bugs in untested configurations. See
the warning at the bottom of this entry.

### Added

- Out-of-tree DRM/KMS kernel module (`hermes_kms.ko`) exposing a virtual
  `HERMES-1` connector with a synthetic EDID.
- Explicit CRTC/encoder/plane modeset driven by a software vblank timer at
  60/120/144 Hz for deterministic frame pacing (lockdep-clean).
- Render node (`DRIVER_RENDER`) so a capture consumer can pull frames without
  taking DRM master; every Hermes ioctl is `DRM_RENDER_ALLOW`.
- Zero-copy frame consumption: DMA-BUF + `sync_file` export of the tracked
  scanout framebuffer, with no CPU readback (~8 us/frame `ACQUIRE_FRAME` on
  KWin at 720p, constant across resolutions).
- Cursor plane and `FB_DAMAGE_CLIPS` damage tracking.
- Owner-fd session lifecycle, stable output identity, and strict atomic check.
- DRM ioctl UAPI: version / identity / caps / status / set-output / acquire /
  wait / metrics, documented in
  [`include/uapi/drm/hermes_kms_drm.h`](include/uapi/drm/hermes_kms_drm.h).
- debugfs telemetry for the session and frame pipeline.
- End-to-end zero-copy path validated on VAAPI (XRGB8888, linear).
- DKMS packaging plus Arch/CachyOS PKGBUILD and udev/modprobe integration.
- Reference userspace tools: `hermes-kmsctl` and `hermes-kms-import-check`.

### Known limitations

- Only the **VAAPI** import path is validated end-to-end. NVENC/AMF DMA-BUF
  import is not yet tested.
- Only **RGB** scanout (XRGB8888, linear). NV12/P010 and HDR are not
  implemented; the encoder does RGB→NV12 on the real GPU today.
- Validated primarily on **KWin**; wlroots/GNOME and other compositors are
  largely untested.
- Compositor recovery is limited to owner-fd disconnect and hotplug handling.
- No real DRM writeback connector (intentionally out of scope for now).

> **Early-release warning.** This is one of the first releases of Hermes-KMS.
> Even though it is tagged as a release, the driver is in early development and
> may contain bugs and unexpected behavior, including on untested compositors,
> encoders, and kernel versions. It is a kernel module — a crash can take down
> your graphics session. Do not run it on a machine where you cannot tolerate
> an unstable display stack, and please report issues you hit.

[0.4.0]: https://github.com/Open-Pantheon/Hermes-KMS/releases/tag/v0.4.0
[0.3.2]: https://github.com/Open-Pantheon/Hermes-KMS/releases/tag/v0.3.2
[0.3.1]: https://github.com/Open-Pantheon/Hermes-KMS/releases/tag/v0.3.1
[0.3.0]: https://github.com/Open-Pantheon/Hermes-KMS/releases/tag/v0.3.0
[0.2.0]: https://github.com/Open-Pantheon/Hermes-KMS/releases/tag/v0.2.0
[0.1.2]: https://github.com/Open-Pantheon/Hermes-KMS/releases/tag/v0.1.2
