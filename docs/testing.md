# Test Hermes-KMS

Start with the [userspace checks](installation.md#build). For kernel tests,
prefer the [disposable VM runner](#disposable-vm-tests). It builds the
module from this tree and leaves the host driver in place. Run all examples
from the repository root.

## Local test commands

Loading an unsigned experimental kernel module can destabilize the session. Use
this only on a test machine. Two ways to drive the output are described below:
compositor-driven (real streaming) and isolated `modetest` (driver validation).

Inspect the driver with the control tool while it is loaded:

```bash
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_enabled=0 outputs=2
sleep 1
tools/hermes-kmsctl/hermes-kmsctl version
tools/hermes-kmsctl/hermes-kmsctl outputs
tools/hermes-kmsctl/hermes-kmsctl identity
tools/hermes-kmsctl/hermes-kmsctl --output 2 identity
tools/hermes-kmsctl/hermes-kmsctl caps
tools/hermes-kmsctl/hermes-kmsctl status
tools/hermes-kmsctl/hermes-kmsctl --verbose status
ls -l /dev/dri/
modetest -c
drm_info
journalctl -k -g hermes-kms
sudo scripts/hermes-kms-unload
```

A desktop compositor or Xwayland may keep the DRM card open after Hermes exits,
even when its connector is disconnected. `hermes-kms-unload` first unbinds the
cards (which sends a device-removal event), waits briefly, and then removes the
module. If a process keeps an old descriptor open, the script leaves the cards
detached and reports the earlier openers; close that process and rerun it. Use
`sudo hermes-kms-rebind` to restore detached cards without rebooting. Configfs
cards must be removed first, with `hermes-kms-display remove NAME` or by the
program that created them.

Active output state and capture are capability-protected. For command-line
diagnostics, keep an owner running in one terminal and publish its credential
to a same-UID, mode-0600 file under the user's runtime directory:

```bash
session_file="${XDG_RUNTIME_DIR:?}/hermes-kms-session"
tools/hermes-kmsctl/hermes-kmsctl --output 1 \
  --session-file "$session_file" hold 1920x1080@60
```

For fractional refresh, replace the mode above with `1920x1080@59.940` or
`1920x1080@60000/1001`. Both request 59940 mHz. The CLI accepts up to three
decimal places or a ratio of positive integers and rounds ratios to the nearest
millihertz. A fractional request requires `refresh_millihz=true` in `caps`.
Whole-Hz requests still work on older drivers.

While that command holds the owner fd open, use the file from another terminal:

```bash
session_file="${XDG_RUNTIME_DIR:?}/hermes-kms-session"
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" status
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" metrics
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" wait 0 1000
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" \
  frame --require-dmabuf --sync-file
```

From v17, `status` and `diagnose` report `requested_refresh_millihz` and
`active_refresh_millihz` alongside the rounded `requested` and `active` modes.
The active value is zero until scanout starts. It reflects the compositor's
chosen timings and can differ from the request due to pixel clock rounding.

`hermes-kmsctl` removes its diagnostic credential file when the owner exits.
Production consumers should normally transfer the token in memory over their
own trusted IPC rather than writing it to disk.

Optional initial mode/state parameters:

```bash
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_width=1920 initial_height=1080 initial_refresh_hz=60
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_enabled=1
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_enabled=0 outputs=2
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_enabled=0 devices=2 outputs=1
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_enabled=0 session_devices=4 outputs=1
```

### HDR advertisement

Hermes-KMS advertises HDR10 by default. The HDR advertisement includes the
CTA-861 HDR Static Metadata and BT2020 Colorimetry data blocks in the EDID, and
the `HDR_OUTPUT_METADATA` and `Colorspace` connector properties. All of them are
needed because compositors gate HDR behind a chain rather than a single signal;
[`docs/driver-design.md`](driver-design.md) walks through the KWin integration
used when implementing that chain and why each mechanism is load-bearing.

The compositor selects the output's active dynamic range. Automatic depth
(`color_depth=0`) advertises ten bits per primary with HDR and eight with SDR.
Set `hdr_enable=0` at module load to advertise SDR only, or configure these
attributes before creating a configfs card. The HDR profile needs a mode range
that includes 640×480 at 60 Hz.

UAPI v14 implements the capture side: `HERMES_KMS_CAP_FRAME_COLOR` advertises
`ACQUIRE_FRAME2`, which returns the frame and its committed colour/HDR metadata
as one snapshot. Colour-only changes advance the frame sequence and invalidate
damage. The old `ACQUIRE_FRAME` deliberately remains colour-blind and
binary-compatible; querying current connector properties separately is not a
safe replacement for frame-associated metadata.

Advertisement still does not activate HDR: the compositor chooses PQ/BT.2020.
Ten-bit storage alone is not HDR. The driver preserves RGB pixels and static
HDR10 metadata; it performs no RGB-to-P010 conversion, tone mapping or encoding.
A compatible consumer must do those steps and signal its client correctly.
See [docs/hdr-capture.md](hdr-capture.md) for flags, units, cursor constraints,
tests and end-to-end release gates, and
[Hermes's integration guide](https://github.com/Open-Pantheon/Hermes/blob/main/docs/hermes_kms_hdr.md)
for that consumer's setup and GPU paths.

### Private session brokers

Independent compositors use the packaged
`72-hermes-kms-session-seats.rules` and one private seat broker per session
device. The udev rule starts those instances as cards appear; users no longer
enable N units or join the `seat` group manually. `hermes-kms-setup` records
the Hermes service uid, removes persistent broker enablement left by older
prototype instructions, stops instances outside the configured pool, and
restarts the required brokers with sockets owned by that user.

The sockets are exposed as
`/run/hermes-kms-seatd/1/seatd.sock`,
`/run/hermes-kms-seatd/2/seatd.sock`, and so on. Each service runs the stock
`seatd` daemon inside its own mount namespace because the daemon has a
compile-time socket path and only permits one active compositor per daemon.
The packaged service sets `SEATD_VTBOUND=0`: private sessions have no host VT,
and allowing seatd to bind one can switch a `startx` desktop to text mode.
Keep the packaged setting when overriding or copying the service. The launcher
creates a private mount namespace even when invoked directly; that alone does
not set the service's VT environment for a hand-written launch command.
The pool's host-role card stays on seat0, so existing KWin/GNOME use is
unchanged. These private brokers are experimental session plumbing, not a
security boundary between mutually untrusted local users.

There are two ways to drive the output, for two different purposes.

### Compositor-driven (real streaming)

This is the normal owner-controlled path. Load the module disconnected, then
hold an output from the render node and let the desktop adopt its hotplug:

```bash
sudo modprobe hermes_kms initial_enabled=0
session_file="${XDG_RUNTIME_DIR:?}/hermes-kms-session"
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" hold 1920x1080@60
```

For an uninstalled source build, use `sudo insmod
kernel/hermes-kms/hermes_kms.ko initial_enabled=0` instead of `modprobe`.
The card must stay on the active logind seat so the compositor opens it; do
not install the dev seat-ignore rule for this. The compositor commits a
framebuffer, and the authorized consumer captures it through the render node.
`hold` calls `SET_OUTPUT` and keeps the owner fd alive without taking DRM master.
`initial_enabled=1` remains available for standalone modeset tests, but it does
not establish the capture owner's authorization.

### Isolated `modetest` (driver validation, no compositor)

To exercise the driver without a compositor, load it connected but silent so
`modetest` can take DRM master itself:

```bash
sudo insmod kernel/hermes-kms/hermes_kms.ko initial_enabled=1 hotplug_events=0
```

For this path the card must be kept off the compositor's seat, otherwise
KWin/Xwayland grab DRM master first. Install the development udev rule, which is
**isolated-testing only** — it removes the seat assignment, which also stops the
compositor from adopting the output:

```bash
sudo make install-dev-udev   # then log out/in once if KWin already opened the card
```

`scripts/test-driver-zero-copy.sh` automates this: it reloads an isolated
module, drives a `modetest` producer, and verifies the DMA-BUF/sync_file path.

## Disposable VM tests

`scripts/vm-run-tests.sh` runs the validation scripts below that need no GPU
or desktop, each in its own disposable [virtme-ng](https://github.com/arighi/virtme-ng)
guest, so nothing is loaded on the host. It builds the module and tools for the
kernel the guests boot, and fails a test when the guest kernel printed a
warning, a lockdep report or a sanitizer report while it ran. CI runs it on a
kernel built with KASAN, UBSAN, lockdep and kmemleak, which
`scripts/vm-build-kernel.sh` builds locally as well:

```bash
scripts/vm-run-tests.sh                        # the running kernel
scripts/vm-build-kernel.sh 7.3.9 ~/linux-debug  # about 5 GB while building
scripts/vm-run-tests.sh --kernel ~/linux-debug configfs session-lifecycle
```

Logs, including each guest's kernel log, go to `build/vm-tests/`.

CI distributes the tests from `scripts/vm-run-tests.sh --list` across four
runners. Each boots up to three guests at once with `--microvm --jobs 3`.
CI also passes `--fail-on-skip` so a missing dependency or a guest that
exits with status 77 fails the job. Local runs report skips by default.
The two timing tests run alone on their respective runners. The systemd
guests boot to `getty.target` so unrelated host services stay out of the test.
Locally, `--microvm` is optional because some distribution kernels hang
during boot on that QEMU machine.

CI does not build that kernel each time. It downloads it from the releases of
[vm-kernels](https://github.com/Open-Pantheon/vm-kernels), which are named
after the kernel version and a digest of `scripts/vm-debug.config` and
`scripts/vm-build-kernel.sh`. After a change to either, or to the version, CI
builds the kernel itself until one is published for it: run the workflow of
that repository with the branch that has the change. On Ubuntu 24.04, which
the published kernels are built on, this downloads the same one:

```bash
scripts/vm-prebuilt-kernel.sh fetch 7.3.9 ~/linux-debug
```

Its `igt` test runs the DRM core and generic KMS tests of
[IGT](https://gitlab.freedesktop.org/drm/igt-gpu-tools), the DRM subsystem's
conformance suite, and compares each subtest's result with
`tests/igt-expected.txt`. It is skipped when IGT is not installed; to run it
with the IGT release the results were recorded with:

```bash
scripts/vm-build-igt.sh v2.6 ~/igt
IGT_TESTS_DIR=~/igt/tests scripts/vm-run-tests.sh igt
```

Its `capture-bench` test measures what capturing costs on the driver's side,
with no GPU or compositor. `tests/capture-bench` is the compositor and the
capture client at once: it flips between one, two or three buffers, allocated
by the driver or imported from udmabuf as a GPU's would be, and gives
percentiles for each step: the commit until the frame is published, the
consumer's wakeup, `ACQUIRE_FRAME`, the fence and closing the descriptors. It
also checks that each buffer keeps its DMA-BUF from frame to frame, so that a
consumer imports it only once, and with `--read-us` how long a consumer can
read a frame before the compositor draws into its buffer again (see
[buffer lifetime](buffer-lifetime.md)). The results are in
`build/vm-tests/capture-bench.log`;
numbers from a sanitizer kernel measure the sanitizers. For longer runs, or to
keep results for comparison, run `scripts/vm-capture-bench.sh --seconds 10
--json FILE` in a guest: each configuration is appended to `FILE` as a JSON
object, with the kernel, CPU, mode and buffers it ran with.

Use `scripts/vm-run-tests.sh --list` for the available guest tests. The runner
starts each guest with its own module. Review the requirements in each script
before running a test manually.

- `scripts/vm-imported-scanout-test.sh` checks PRIME identity, implicit and
  explicit layouts and the switch back to a local buffer. See the
  [NVIDIA validation guide](nvidia.md) for hardware testing.

- `scripts/vm-access-unload-test.sh` — checks host/private render-node access,
  a DRM descriptor held after client exit, safe detach, rebind, and unload;
- `scripts/vm-session-lifecycle-test.sh` — checks token rotation, one-shot
  binding revocation, binding accounting, and that a blocked `WAIT_FRAME` on a
  revoked descriptor is woken with `EACCES` rather than left to time out;
- `scripts/vm-session-isolation-test.sh` — checks what a session cannot reach:
  other outputs and cards, the session that replaces it, forged tokens, and
  claims from a uid other than the controller. It also checks what a revoked
  consumer keeps and what it loses, and removes a card while it is being
  captured. The `holds` phase tests read-only frame and cursor replies, checks
  descriptor and hold counts after `EFAULT`, then retries the captures. An
  i386 build of the test also exercises the packed UAPI v10 frame. A stress
  phase runs every session operation from eight threads at once and checks
  the binding counters and descriptors afterwards.
- `scripts/vm-events-test.sh` — runs one epoll loop over two outputs through
  [`EVENTS`](events.md). It checks that each flip readies the right
  descriptor, and covers coalescing, masks, cursor, mode and colour changes.
  It puts one output to sleep with DPMS while the other keeps flipping,
  checks the idle vblank counter and verifies frame and cursor recovery.
  It also checks that revocation behind 120 unread frames, disconnection and
  public subscriptions are reported, that closing subscribed descriptors is
  safe, and that removing a configfs card with VRR active and a pending
  vblank request wakes the blocked loop.
- `scripts/vm-damage-test.sh` — commits frames with known damage and checks the
  regions [`GET_DAMAGE`](damage.md) returns, its limits, access and session
  isolation. It then keeps a copy of a randomly drawn screen that is updated
  only where the driver says something changed, and compares the two;
- `scripts/vm-flip-events-test.sh` checks [VRR](driver-design.md#variable-refresh-rate)
  at 60 and 144 Hz, stretched intervals, idle vblank waits, capture timing,
  held frames and the return to fixed refresh. It then submits flips at random points of a frame
  just before another refresh rate, another size, or the output going off and
  on. It checks that each flip gets exactly one event, also when a consumer
  holds the frame, and that the new mode's flips come at its rate;
- `scripts/vm-explicit-sync-test.sh` checks that the card and its render node offer
  timeline syncobjs, and that a frame committed with the fence of a timeline point
  reaches the consumer only after that point signals;
- `scripts/vm-frame-crop-test.sh` shows two parts of one framebuffer on two outputs
  and checks that each client learns which part is its own, also after panning;
- `scripts/vm-mode-limits-test.sh` offers modes that a compositor could make up,
  such as timings that overflow, and checks that only those within the card's
  limits are accepted;
- `scripts/vm-hotplug-races-test.sh` commits a frame as soon as the connector reads
  connected and checks that none is lost, and removes cards while their
  compositor closes them;
- `scripts/vm-fuzz-test.sh` uses the whole driver at random: compositors commit,
  clients capture, cards come and go and signals arrive, with some requests wrong.
  It passes when no thread hangs, the module unloads and the kernel has nothing
  to report, so it means most on the debug kernel. `HERMES_FUZZ_SECONDS` and
  `HERMES_FUZZ_SEED` set its length and its seed. A seed doesn't repeat a run
  exactly, because the threads race;
- `scripts/vm-libhermeskms-test.sh` — runs the capture cycle through
  [libhermeskms](libhermeskms.md) on the driver under test and on the last
  driver without `RELEASE_FRAME` (built by `vm-run-tests.sh` from git history),
  and checks that no descriptor outlives its frame on any path;
- `scripts/vm-configfs-test.sh` — creates and removes cards at runtime through
  configfs alongside a static card, and verifies role/seat metadata, unique
  output naming, rejected writes on a live card, refused unload, and clean
  teardown;
- `scripts/vm-color-pipeline-test.sh` — draws a known picture in seven SDR and
  HDR10 colour states, compares every captured pixel, encodes the captures as
  HEVC from what the driver reports, and checks the bitstream's
  [colour description](hdr-capture.md#from-frame-colour-to-bitstream) and
  the decoded colours. Requires FFmpeg with libx265 and zscale, and ffprobe;
- `scripts/vm-writeback-test.sh` — compares every pixel the optional
  [writeback connector](writeback.md) composes with its own arithmetic,
  checks what it refuses, and removes cards and the module under running jobs;
- `scripts/vm-obs-source-test.sh` — loads the [OBS Studio source](obs.md)
  into a real libobs and compares its output with what was drawn, in SDR and
  HDR10, through a revoked session and a removed card. Requires Weston,
  software GL with DMA-BUF import, and development files for libobs and Wayland;
- `scripts/vm-kunit-test.sh` — runs the module's KUnit tests on a kernel with
  `CONFIG_KUNIT`, such as the one `vm-build-kernel.sh` builds;
- `scripts/vm-tracepoints-test.sh` — records the driver's
  [trace events](driver-design.md#tracepoints) during a capture and
  compares them with its counters, and checks that no session token is traced;
- `scripts/vm-display-profiles-test.sh` — saves displays with
  `hermes-kms-display`, reloads the module with other defaults, and checks that
  the packaged unit restores the same EDIDs and settings, and that a damaged
  file costs only its own display;
- `scripts/vm-multi-device-test.sh` — creates two independent DRM cards, gives
  each one a simultaneous DRM master, and verifies distinct owner/frame/DMA-BUF
  channels, exact 854x480 visible geometry with an aligned pitch, and clean
  teardown;
- `scripts/vm-multi-compositor-test.sh` — starts two private seat brokers and
  two Weston DRM compositors concurrently, one on each card, then verifies
  independent scanout modes;
- `scripts/vm-multi-output-test.sh` — drives two outputs concurrently at
  different modes and verifies distinct owners, framebuffers, DMA-BUFs,
  independent disconnect, and clean unload;
- `scripts/vm-session-pool-test.sh` — validates one seat0 host card, private
  role/index identities, automatic seat assignments, and systemd broker wants
  for a two-card session pool;
- `scripts/vm-setup-helper-test.sh` checks `SET_OUTPUT` for two accounts with
  read access before and after a controller change. It also checks stale ACL
  removal, broker restarts and upgrades that require a reboot.
- `scripts/vm-systemd-broker-test.sh` — boots a systemd guest and validates the
  packaged unit's hardening plus configured-user socket ownership;
- `scripts/vm-uapi-v7-compat-test.sh` — verifies an unmodified v0.1.2 control
  client remains confined to the first output under the current UAPI;
- `scripts/vm-hdr-test.sh` — checks the default ten-bit HDR advertisement and
  explicit SDR and eight-bit HDR overrides. It verifies EDID length (128 vs
  256 bytes), the CTA extension's HDR Static Metadata and BT2020 Colorimetry
  blocks, and that `HDR_OUTPUT_METADATA` and `Colorspace` appear on the
  connector only when enabled, then verifies committed colour metadata through
  `ACQUIRE_FRAME2`. Needs no GPU or compositor;
- `scripts/vm-connector-status-test.sh` — holds and probes an output, lets go,
  and verifies the connector's sysfs status reads `disconnected` with no
  further probe, with `hotplug_events` off and on. Needs no GPU or compositor;
- `scripts/vm-sdr-only-test.sh` — uses the default HDR10 load and verifies that
  an output connected with `SET_OUTPUT_SDR_ONLY` (`hermes-kmsctl --sdr-only`)
  publishes the 128-byte base EDID, and the same output without the flag the
  256-byte one with the CTA extension. Needs no GPU or compositor;
- `scripts/vm-hdr-leftover-test.sh` turns HDR on, reconnects the output as SDR-only
  and checks that the compositor can still flip and turn it off, and that asking
  for HDR is refused;
- `scripts/vm-hdr-luminance-test.sh` reads the luminance in an output's EDID as a
  compositor does, while a client sets it, changes it and leaves, with the
  module's, a configfs card's and no default, on a card without HDR and with the
  shorter `SET_OUTPUT` structure of older clients;
- `scripts/vm-hdr-capture-test.sh` exercises ten-bit SDR/HDR capture,
  metadata-only and nonblocking commits, invalid state, old ABI access,
  producer fences, session revocation and read-only frame and cursor exports.
- `scripts/vm-wlroots-test.sh` — exercises labwc's wlroots DRM backend on a
  private card with the pixman renderer; this is not a GPU-rendering or
  Hyprland/Aquamarine compatibility test;
- `scripts/vm-cursor-gnome-test.sh` — starts a GNOME/Mutter session against a
  Hermes card, moves the pointer, and records whether Mutter uses the cursor
  plane and whether the independent cursor DMA-BUF stream reports coherent
  metadata and visible pixel content;
- `scripts/vm-pacing-test.sh` — verifies the preferred mode and pixel clock at
  1920×1080 (60/120/144 Hz) and 854×480 (60 Hz). It measures 240 vblanks per
  mode with a 5% timing tolerance and checks for missed vblanks and overruns.
  Pass extra modes such as `1920x1080@165 1920x1080@240` directly to the
  script inside the guest;
- `scripts/vm-export-stress.sh` — hammers `ACQUIRE_FRAME` from many threads
  while the scanout buffer churns, to catch dma-buf/fence lifetime bugs (run
  under `slub_debug=FZPU`);

## Host display recovery

- `scripts/host-vblank-isolated.sh` — isolated vblank-rate check on real
  hardware; `scripts/host-restore-display.sh` re-enables a caller-selected
  physical monitor and can stop caller-selected streaming processes gracefully.

For example, from SSH or a TTY:

```bash
scripts/host-restore-display.sh --physical HDMI-A-1 --virtual Virtual-1 \
  --stop my-stream-server
```

If you installed the [isolated testing rule](#isolated-modetest-driver-validation-no-compositor), remove it to return control to the compositor.

```bash
sudo make uninstall-dev-udev
```

The seat exclusion cannot live inside the kernel driver: `seat`,
`master-of-seat`, `ID_SEAT`, and `ID_AUTOSEAT` are udev/logind userspace
policy. The dev udev rule adjusts primary-node seat/permissions for isolated test
controllers. Render nodes retain the packaged read-only ACL policy; inspect
`udev/99-hermes-kms-ignore-seat.rules` before using it on a test host.
