# Userspace communication

## Using it in other projects

Capture clients can use [libhermeskms](libhermeskms.md) or issue DRM ioctls
on the render node. The following steps cover the ioctl path.

1. Open a candidate render node **read-only** (`O_RDONLY | O_CLOEXEC`) and
   identify it with the DRM core
   `DRM_IOCTL_VERSION` ioctl (or libdrm's `drmGetVersion()`); require the exact
   driver name `hermes-kms` before issuing any Hermes-KMS private ioctl. Private
   DRM command numbers are driver-local and are not safe device probes. Then use
   `GET_VERSION` / `GET_CAPS`. Check for
   `HERMES_KMS_CAP_SESSION_TOKEN` before using the protected capture path, and
   `HERMES_KMS_CAP_SESSION_LIFECYCLE` before relying on token rotation or
   binding revocation.
2. For UAPI v8 multi-output discovery/control, select an available output on
   the prospective owner fd with `SELECT_OUTPUT`; use one owner fd per
   simultaneous virtual display. An unselected fd is scoped to the first
   output, but still needs UAPI v11 authorization for protected operations.
3. For UAPI v9 independent sessions, discover every Hermes DRM card through
   `GET_IDENTITY.device_index/device_count` and give each compositor a
   different primary node. Each card is a separate DRM-master domain.
   With UAPI v10, prefer cards whose identity role is `SESSION`; their
   `session_index` maps directly to the packaged `hermes-kms-N` seat and
   broker. Session-role primary nodes are root-only and are opened through
   that broker; the `HOST` card remains available to the normal desktop.
4. On an owner fd, call `SET_OUTPUT` to claim and configure an available output
   (this does not take DRM master, so the compositor keeps it), then use
   `SESSION_ACCESS(GET_TOKEN)` to retrieve its opaque token and session ID.
5. Transfer the token through a trusted channel defined by your project. On
   each separate capture fd, call `SESSION_ACCESS(BIND)` with the output index,
   token and session ID. `BIND` selects the active output and authorizes the fd
   atomically; do not call `SELECT_OUTPUT` first on that capture fd.
6. A primary-frame-only consumer runs `WAIT_FRAME` → `ACQUIRE_FRAME2` when
   `HERMES_KMS_CAP_FRAME_COLOR` is present. The extended acquire associates
   colour state with the buffer, sequence and fence. Legacy `ACQUIRE_FRAME`
   remains available, but cannot safely identify HDR samples.
7. A consumer that needs the hardware cursor requires
   `HERMES_KMS_CAP_CURSOR_CAPTURE`, waits on both streams with `WAIT_UPDATE`,
   acquires the primary frame with `ACQUIRE_FRAME2` (legacy `ACQUIRE_FRAME`
   when needed) and the cursor with `ACQUIRE_CURSOR`, then waits on their
   producer fences and composites the cursor in the correct colour space.
   `GET_STATUS` and `GET_METRICS` use the same binding.
8. To cut off access without ending the stream, the owner calls
   `SESSION_ACCESS(ROTATE_TOKEN)` — which retires the token while every bound
   consumer keeps running — or `SESSION_ACCESS(REVOKE_BINDINGS)`, which also
   drops every binding at once; both need `HERMES_KMS_CAP_SESSION_LIFECYCLE`.
   To cut off one consumer and keep the rest, the owner gives each consumer a
   token of its own with `SESSION_ACCESS(ISSUE_TOKEN)` and later revokes just
   that one with `SESSION_ACCESS(REVOKE_TOKEN)`
   (`HERMES_KMS_CAP_CONSUMER_TOKENS`, UAPI v16).
   Disabling the output or closing the owner fd still revokes everything and
   ends the session.

The capability is deliberately generic: the driver neither knows nor accepts
an executable name, Steam application ID, UID, TGID, or Hermes-specific
credential. This also lets a broker hand capture access to a sandboxed worker
without baking that broker's policy into the kernel ABI. Treat the 128-bit
token as a secret and do not put it in logs or command lines.

[tools/hermes-kmsctl](../tools/hermes-kmsctl) and
[tools/hermes-kms-import-check](../tools/hermes-kms-import-check) are small,
self-contained reference consumers you can read or copy. The UAPI is documented
in [include/uapi/drm/hermes_kms_drm.h](../include/uapi/drm/hermes_kms_drm.h) and in
[the ioctl reference](#drm-ioctl-reference).

Runtime cards default to `VIRTUAL-` output names and a `VRT` / `Virtual KMS`
EDID identity. Configfs can change `output_prefix`, `manufacturer`,
`monitor_name` and `serial_base` without a fork. Static cards retain the
`HERMES-` prefix; the DRM driver name (`hermes-kms`) and public `HERMES_KMS_`
symbols remain the protocol identity regardless of display branding.

The established zero-copy validation is VAAPI with linear `XRGB8888`.
NVIDIA DMA-BUF import has known correctness issues on the tested configuration;
NVENC through Hermes's CPU-copy path is a different integration. AMF direct
import and NV12/P010 scanout are not validated. HDR advertisement and per-frame
colour metadata are implemented; a consumer must support the
[HDR capture contract](hdr-capture.md) and validate its conversion, encoder
and client. See the [roadmap](roadmap.md) for remaining work.

To drive a card with a compositor, see [compositors on Hermes-KMS cards](compositors.md):
Gamescope works as is; KWin needs the GPU pairing preload, and
`/usr/lib/hermes-kms/hermes-kms-kwin` starts stock KWin with it so frames reach
the card from the GPU, 10-bit and HDR included, without a CPU copy.

The kernel module is GPL-2.0, while the installed UAPI has the Linux syscall-note
exception and the optional userspace session helper is MIT-licensed. This keeps
an independently developed consumer separate from the Hermes application; see
[License](../README.md#license).

## DRM ioctl reference

Hermes-KMS exposes a small DRM ioctl UAPI in
[include/uapi/drm/hermes_kms_drm.h](../include/uapi/drm/hermes_kms_drm.h).
External projects can install the public UAPI and the application-neutral MIT
session helper without installing any Hermes application code:

```bash
sudo make install-uapi
```

```c
#include <drm/hermes_kms_drm.h>
#include <hermes-kms/hermes_session.h>  /* optional header-only helper */
```

Both paths honor `DESTDIR`, `PREFIX`, `UAPI_INCLUDE_DIR`, and
`HERMES_INCLUDE_DIR`; `sudo make uninstall-uapi` removes only those two managed
headers. Consumers using the helper also need the normal libdrm and Linux UAPI
headers available at compile time.

A capture consumer can instead link libhermeskms (`make lib`,
`sudo make install-lib`, `pkg-config libhermeskms`). It runs the wait, acquire
and release cycle described below, closes every descriptor a frame brought,
and uses `RELEASE_FRAME` holds where the driver has them, so the same code
works with UAPI v17 and v18 drivers. See [docs/libhermeskms.md](libhermeskms.md).
The [OBS Studio source](obs.md) (`make obs-plugin`) is built on it.

The kernel/module sources remain GPL-2.0, and the public UAPI carries the Linux
syscall-note exception. The standalone session helper and its userspace-only
tests are MIT-licensed under [LICENSES/MIT.txt](../LICENSES/MIT.txt), so another
project can reuse that helper without inheriting application-specific code.

Before calling any ioctl listed below, identify the fd with the DRM core
`DRM_IOCTL_VERSION` ioctl (or `drmGetVersion()`) and require the exact driver
name `hermes-kms`. Do not use a private ioctl as the initial probe: private DRM
command numbers have meaning only after the core driver identity is known and
can overlap with another driver's commands.

The development interface is UAPI v20. Its ioctls are:

- `DRM_IOCTL_HERMES_KMS_GET_VERSION`
- `DRM_IOCTL_HERMES_KMS_GET_IDENTITY`
- `DRM_IOCTL_HERMES_KMS_GET_CAPS`
- `DRM_IOCTL_HERMES_KMS_GET_STATUS`
- `DRM_IOCTL_HERMES_KMS_SET_OUTPUT`
- `DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME`
- `DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2` (UAPI v14, frame-associated colour)
- `DRM_IOCTL_HERMES_KMS_RELEASE_FRAME` (UAPI v18, optional bounded retention)
- `DRM_IOCTL_HERMES_KMS_WAIT_FRAME`
- `DRM_IOCTL_HERMES_KMS_GET_METRICS`
- `DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT` (UAPI v8)
- `DRM_IOCTL_HERMES_KMS_SESSION_ACCESS` (UAPI v11)
- `DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR` (UAPI v11)
- `DRM_IOCTL_HERMES_KMS_WAIT_UPDATE` (UAPI v11)
- `DRM_IOCTL_HERMES_KMS_EVENTS` (UAPI v19, readiness for event loops)
- `DRM_IOCTL_HERMES_KMS_GET_DAMAGE` ([damage regions](damage.md))

With `HERMES_KMS_CAP_RELEASE_FRAME`, capture clients can request
`HERMES_KMS_FRAME_REQUEST_HOLD` with their DMA-BUF acquire. Return
`sequence` and `hold_id` on the same DRM file after reading. Discard
expired frames. Retention can add a vblank to the replacing flip and
affects presentation for the entire output. See the [release contract and
benchmark](buffer-lifetime.md#bounded-release-in-uapi-v18) before enabling it.
The `hermes-kmsctl hold` command controls output ownership independently.

### Device and output capabilities

`GET_CAPS.output_count` reports the number of independent outputs.
`SELECT_OUTPUT` binds all output-scoped ioctls on that fd to a 0-based output;
new fds default to output 0 for compatibility. `GET_IDENTITY` then exposes the
selected driver-facing name (`HERMES-*` on static cards, configurable on runtime
cards), while the DRM core may expose connector objects as `Virtual-*`.
UAPI v9 also exposes `GET_IDENTITY.device_index` and `device_count`. UAPI v10
adds `device_role`, `session_index`, and `session_device_count` in words that
were previously reserved. Consumers must check
`HERMES_KMS_CAP_SESSION_DEVICE_POOL` before interpreting them.
`GET_IDENTITY.cursor_plane_id` identifies the cursor plane when
`HERMES_KMS_CAP_CURSOR_CAPTURE` is advertised.
`HERMES_KMS_CAP_MULTI_DEVICE` means the module can create multiple independent
DRM devices with `devices=N`; every device has its own DRM-master ownership
domain and contains `output_count` selectable outputs.
`HERMES_KMS_CAP_DYNAMIC_DEVICES` (UAPI v12) means cards can also be created and
removed at runtime through configfs, so a consumer should enumerate cards rather
than assume the set fixed at module load.
`HERMES_KMS_CAP_SESSION_LIFECYCLE` (UAPI v13) means the owner can rotate the
session token and revoke bindings without ending the session.
`HERMES_KMS_CAP_FRAME_COLOR` (UAPI v14) advertises `ACQUIRE_FRAME2`. Zero the
whole `drm_hermes_kms_acquire_frame2` and set only `frame.flags` on input;
`frame` and `color` describe one captured state. Check colour validity flags
before interpreting the HDR blob. See [the HDR contract](hdr-capture.md).

### Session authorization

UAPI v11 advertises `HERMES_KMS_CAP_SESSION_TOKEN` and protects active output
state, frame capture, waits and metrics with a generic session capability.
`GET_STATUS` remains public while an output is completely idle so a controller
can discover and claim it. The fd that successfully calls `SET_OUTPUT` is the
owner and can call
`SESSION_ACCESS(GET_TOKEN)` with only the operation field set and every other
request field zero; the response returns its output index, 128-bit token,
session ID and `RESULT_TOKEN_VALID`. A second fd calls
`SESSION_ACCESS(BIND)` with those three values. `BIND` selects the active output
and authorizes the fd in one operation, returning `RESULT_BOUND` with the token
fields cleared; a preceding `SELECT_OUTPUT` is neither needed nor valid for
another session's active output. `UNBIND` removes access from that fd. Disabling
the output or closing the owner fd invalidates every binding for the old
session.

UAPI v13 adds `HERMES_KMS_CAP_SESSION_LIFECYCLE` and two owner-only operations
that make that authorization manageable rather than all-or-nothing.
`SESSION_ACCESS(ROTATE_TOKEN)` replaces the token while the session and every
existing binding stay intact, so a token that may have leaked stops granting new
binds without interrupting the consumers already running.
`SESSION_ACCESS(REVOKE_BINDINGS)` additionally drops every binding at once:
bound descriptors fail their next protected ioctl with `EACCES`, blocked waits
are woken to the same error, and ownership, the session ID and the scanout all
survive. It rotates the token as part of the same operation, because leaving the
old token usable would let the same holder simply bind again. Both return the
new token, and an owner blocked in its own `WAIT_FRAME` on another thread sees
that wait fail with `EACCES` across a revocation and should reissue it. Without
these, the only way to cut off a consumer was to disable the output, which ends
the stream.

`GET_STATUS.bound_fd_count` reports how many descriptors are bound to the live
session, excluding the owner; `GET_METRICS` adds `bind_count`,
`bind_reject_count`, `unbind_count` and `binding_revoke_count`. A broker that
handed its capability to one worker and sees two is looking at a leak.

UAPI v16 adds `HERMES_KMS_CAP_CONSUMER_TOKENS`, so that one consumer can be cut
off without the others. `SESSION_ACCESS(ISSUE_TOKEN)` gives the owner a further
token, with a `token_id` (never 0, not reused within the session), to hand to a
single consumer; up to 16 can be live at once. `BIND` accepts it like the
session token and returns the `token_id` it bound with.
`SESSION_ACCESS(QUERY_TOKEN)` returns in `bound_count` how many descriptors are
bound with one token, which tells the owner which token leaked, and
`SESSION_ACCESS(REVOKE_TOKEN)` drops only that token's bindings: their waits end
with `EACCES` while every other consumer, the owner and the stream carry on.
`token_id` 0 is the session token, which `REVOKE_TOKEN` replaces.
`REVOKE_BINDINGS` retires every consumer token as well; `ROTATE_TOKEN` leaves
them alone. `tools/hermes_session.h` wraps all three, and
`hermes-kmsctl hold --control` accepts `issue PATH`, `query ID` and
`revoke-token ID`.

Token transport and policy belong to userspace. The kernel does not key access
to Hermes, Steam, an executable name, UID or process relationship; any project
can pass the opaque token through its own trusted IPC channel. Tokens are
credentials: keep them out of logs, arguments and world-readable files.

For short-lived migration of old diagnostic clients, root can load the module
with `insecure_legacy_unbound_access=1`. This restores unbound pre-v11 access
and therefore permits any process that can open the node to inspect/capture an
active session; it is intentionally off by default and is unsafe for normal use.

### Output control and frame acquisition

With `HERMES_KMS_CAP_FRAME_ORIGIN`, check `HERMES_KMS_STATUS_FRAMEBUFFER_IMPORTED`
in `GET_STATUS` or `HERMES_KMS_FRAME_IMPORTED` on the acquired frame to
identify an imported framebuffer. See [NVIDIA capture](nvidia.md) for
how to verify the path through the encoder.

`GET_STATUS` reports the following scanout and frame metadata.

- frame sequence counter;
- active session ID and owner pid when a control fd owns the output;
- last update/enable/disable timestamps;
- framebuffer ID;
- framebuffer width/height;
- DRM fourcc format;
- modifier;
- per-plane pitch/offset.

`SET_OUTPUT` is an `IOWR` ioctl. On enable or disable it returns the applied
mode, result flags, and the session ID owned by that fd. The controller should
keep the same fd open for the whole stream; if it closes, the driver revokes the
token, disconnects the output, clears the tracked frame, and emits hotplug.
Real state changes are rate-limited to a burst of ten per output per second;
`EAGAIN` means no mutation occurred and may be retried with bounded backoff.
Exact repeats and an already-idle disable are not charged.

With `HERMES_KMS_CAP_HDR_LUMINANCE`, `SET_OUTPUT` can also state the luminance of
the [HDR monitor](hdr-capture.md#luminance-of-the-monitor). Its structure grew by
the three fields and a reserved word that must be zero. The 32-byte structure
of older clients is still accepted.

Use the exact ioctl definitions in the UAPI header for `ACQUIRE_FRAME`,
`ACQUIRE_FRAME2` and `ACQUIRE_CURSOR`. The driver checks the command size
and direction and also accepts the legacy packed frame on 32-bit clients.
Only use the results after a successful return. On error discard the entire
reply, including any partially copied fd numbers. The driver installs no
descriptors and leaves no new hold for that request. If access is revoked
during delivery the acquire can fail with `EACCES`.

`ACQUIRE_FRAME` supports metadata-only acquisition by default. If userspace sets
`HERMES_KMS_FRAME_REQUEST_DMABUF`, the driver exports DMA-BUF fds for the
currently tracked scanout framebuffer and sets
`HERMES_KMS_FRAME_DMABUF_VALID` on success.

If userspace sets `HERMES_KMS_FRAME_REQUEST_SYNC_FILE`, `ACQUIRE_FRAME`
returns a sync_file fd carrying the framebuffer's implicit write fence (from the
buffer's `dma_resv`), or an already-signalled fence when the buffer is idle. The
consumer waits on it before sampling, so a frame the compositor flipped while its
GPU was still rendering is read only after that render completes.

When the compositor supplies damage (`FB_DAMAGE_CLIPS`), `ACQUIRE_FRAME` can
return the merged half-open dirty rectangle (`damage_x1..y2`, flagged by
`HERMES_KMS_FRAME_DAMAGE_VALID`). A consecutive new sequence can use that
rectangle; acquiring the same sequence again returns a valid empty rectangle,
meaning no additional primary-plane change. On the fd's first acquire, after a
skipped sequence, or when the compositor supplies no damage, the flag is clear
and the consumer must treat the whole frame as dirty. A cursor-only commit does
not advance the primary-frame sequence.

`WAIT_FRAME` lets a capture consumer block until `frame_sequence` advances past
a known sequence, with a caller-provided timeout. This is the intended
low-latency primary-only capture loop; cursor-only commits deliberately do not
wake it:

```text
WAIT_FRAME(after_sequence, timeout_ms)
ACQUIRE_FRAME2 with frame.flags = REQUEST_DMABUF | REQUEST_SYNC_FILE
  (legacy ACQUIRE_FRAME only when FRAME_COLOR is unavailable)
wait on the returned producer fence
import DMA-BUF into encoder
after_sequence = returned sequence
```

The timeout limits how long the call sleeps; a new frame ends the wait at once.
`timeout_ms = 0` never sleeps and returns `EAGAIN` when there is nothing new. Any
other timeout ends in `ETIMEDOUT`, never early but often late: the kernel rounds
it up to whole timer ticks (1 ms with `CONFIG_HZ=1000`, 4 ms with 250), and long
timeouts more coarsely, by up to about an eighth of their length. Do not use the
timeout to pace frames. `WAIT_UPDATE` works the same way.

### Separate cursor capture

When `HERMES_KMS_CAP_CURSOR_CAPTURE` is present, the hardware cursor is exposed
as a latest-state stream separate from the primary framebuffer. This matters
because a compositor can move its cursor plane without redrawing the primary
plane; such pixels are not present in the DMA-BUF returned by `ACQUIRE_FRAME`.
`WAIT_UPDATE` accepts the last consumed primary `frame_sequence` and cursor
`cursor_sequence`, then wakes when either advances. Its response sets
`HERMES_KMS_WAIT_UPDATE_FRAME_READY`,
`HERMES_KMS_WAIT_UPDATE_CURSOR_READY`, or both and samples the current
sequences, timestamps, and output status coherently under the same state lock.
With no pending update, a zero timeout returns `EAGAIN` and a nonzero timeout
expires with `ETIMEDOUT`; session revocation takes precedence as `EACCES`.

The two sequence spaces are independent. Coherent values in one `WAIT_UPDATE`
response do not mean that its frame and cursor sequence numbers identify one
atomic compositor transaction, and an acquire made afterward can observe an
even newer latest state. Consumers should treat each READY bit relative to the
corresponding sequence they supplied, retain the latest complete state of each
stream, and tolerate skipped values rather than treating the two counters as a
paired frame ID.

`ACQUIRE_CURSOR` returns cursor metadata by default and can export its DMA-BUF
and write-fence sync_file when the corresponding request flags are set. The
cursor plane uses `DRM_FORMAT_ARGB8888`; its RGB components follow the standard
DRM premultiplied-alpha convention and the plane opacity is full, so a software
consumer must not interpret the pixels as straight alpha or multiply RGB by
alpha a second time. Wait for the returned sync_file before reading or importing
the buffer.

`position_x/y` is the nominal, unclipped top-left of the full cursor image in
CRTC coordinates. When `HOTSPOT_VALID` is set, `hotspot_x/y` is relative to
that full image, so the logical pointer hotspot is
`(position_x + hotspot_x, position_y + hotspot_y)`. Hermes exposes a universal
cursor plane rather than requiring the para-virtualized DRM hotspot extension;
ordinary compositors therefore pre-adjust the plane position and the hotspot
validity bit remains clear.
`crtc_x/y/w/h` is the clipped integer destination rectangle, while
`src_x/y/w/h` is the matching clipped source rectangle in DRM 16.16 fixed-point
pixels. Use those clipped rectangles when the cursor crosses an output edge;
do not crop by changing the meaning of the hotspot. The validity flags say
which metadata groups may be consumed. `VISIBLE` is intentionally independent
of `BUFFER_VALID`, allowing an off-screen or hidden cursor to retain a reusable
image.

`cursor_sequence` advances for position, visibility, or image-state updates.
`image_sequence` advances conservatively whenever a committed cursor buffer may
need to be sampled again, including in-place pixel updates. Refresh cached pixels
when it changes. If a primary or cursor buffer is replaced while an fd export is
being prepared, `ACQUIRE_FRAME` or `ACQUIRE_CURSOR` can return `ESTALE`; discard
that attempt and retry the latest-state acquire with a small bounded loop. This
prevents a consumer from receiving an fd paired with stale metadata.

A combined loop therefore uses `WAIT_UPDATE`, refreshes whichever primary or
cursor state advanced, waits for requested fences, and composites the clipped
premultiplied cursor over the primary image. If the compositor uses a software
cursor instead of the KMS cursor plane, no separate visible cursor buffer is
reported because those pixels are already part of the primary framebuffer.

### Events and frame metadata

With `HERMES_KMS_CAP_EVENTS` (UAPI v19), one thread can serve every output
instead of one blocked in `WAIT_UPDATE` per output. Each descriptor subscribes
with `EVENTS(SUBSCRIBE)` and goes into an epoll set with `EPOLLPRI`. When it is
ready, `EVENTS(FETCH)` says what changed since the last fetch: frame, cursor,
connection, mode, colour, revocation or removal. Each kind is reported once
however often it happened, so nothing queues or overflows. Revocation and
removal are never lost. See [docs/events.md](events.md).

With `HERMES_KMS_CAP_DAMAGE_REGIONS`, `GET_DAMAGE` returns up to 16 rectangles
that cover what changed between any two of the last 16 frames, so a consumer
that skipped some does not have to process the whole screen. See
[docs/damage.md](damage.md).

`ACQUIRE_FRAME2` uses the same buffer, fence, damage, session and `ESTALE`
contracts, adding colour metadata for that exact primary state. Prefer it when
`HERMES_KMS_CAP_FRAME_COLOR` is present. An HDR consumer must also resolve
cursor colour semantics; see [the HDR contract](hdr-capture.md).

With `HERMES_KMS_CAP_FRAME_ORIGIN` (UAPI v20), check
`HERMES_KMS_FRAME_IMPORTED` and the acquired frame's `exporter` to tell an
import from a local allocation. An imported framebuffer without an explicit
layout reports `DRM_FORMAT_MOD_INVALID`. Never assume it is linear. See the
[reader contract](nvidia.md#reader-contract).

With `HERMES_KMS_CAP_FRAME_CROP`, `crop_x`, `crop_y`, `crop_width` and
`crop_height` say which part of the framebuffer is on screen, in whole pixels.
Usually that is all of it. A compositor may also draw several outputs into one
framebuffer, as X servers do. Then `width` and `height` are larger than the
display, and a consumer that reads the whole buffer gets the other outputs'
pictures too. Damage is in framebuffer coordinates. Cursor positions count from
the corner of this part. The part moves with a new `frame_sequence`, also when
the buffer stays the same. Without the capability the fields are zero, and
`GET_STATUS` only has the size of the active mode.

This hands userspace a shared buffer with no driver-side CPU readback. The
reference consumer validates end-to-end zero-copy on VAAPI (XRGB8888, linear).
NVIDIA currently uses a CPU-copy fallback; direct NVENC/AMF import needs its
own format/modifier/content validation. Successful import alone does not prove
correct full-frame sampling or encoding.

`GET_METRICS` reports counters and timestamps for frame updates, frame waits,
acquires, DMA-BUF exports, sync_file exports, hotplug events, output lifecycle,
and owner-fd cleanup. UAPI v11 also names the previously reserved
`vblank_count` and `vblank_overrun_count` words without changing the struct's
size. The overrun counter measures timer intervals missed when a vblank
callback runs late; it is not a count of rejected frame acquires.

Cards configured with `writeback=1` advertise `HERMES_KMS_CAP_WRITEBACK_CONNECTOR`.
The [DRM writeback](writeback.md) path copies the image using the CPU.

### Diagnostics

Use the session file created by the owner to inspect an active output.

```bash
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" frame
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" \
  frame --require-dmabuf --sync-file
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" wait 0 1000
tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" metrics
tools/hermes-kms-import-check/hermes-kms-import-check \
  --session-file "$session_file" --wait-ms 1000
```

`hermes-kms-import-check` acquires the latest Hermes-KMS DMA-BUF frame and tries
to import it into VAAPI through `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`. This
is an encoder-path preflight: success means the VA driver accepted the exported
buffer as a `VASurface`; failure means a consumer may need a different scanout
format, modifier, GPU placement, or a conversion path before true encoder
zero-copy is possible.

The zero-copy test script can run the same preflight while its `modetest`
producer is still active:

```bash
./scripts/test-driver-zero-copy.sh --keep-loaded --check-vaapi-import
./scripts/test-driver-zero-copy.sh --keep-loaded --check-vaapi-import --va-device /dev/dri/renderD128
```
