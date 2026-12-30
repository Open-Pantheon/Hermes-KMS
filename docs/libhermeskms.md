# libhermeskms

libhermeskms runs the capture cycle on a Hermes-KMS output from C. It
identifies the device, reads its capabilities, binds a capture descriptor to
an owner's session, waits for frames, acquires them and releases them. A frame
owns every descriptor the driver returned for it, and releasing the frame
closes them on every path. The release result says whether the read can be
used.

The library also wraps damage queries and event subscriptions. Output
control, token issuance and cursor capture still go through the
[UAPI](../include/uapi/drm/hermes_kms_drm.h) directly. The library is
MIT-licensed, like the session helper.

## Build and install

```bash
make lib                  # lib/libhermeskms.so.0
sudo make install-lib     # the library, its header, libhermeskms.pc and the UAPI headers
pkg-config --cflags --libs libhermeskms
```

`install-lib` honours `DESTDIR`, `PREFIX`, `LIBDIR`, `PKGCONFIG_DIR` and
`HERMES_INCLUDE_DIR`, and `uninstall-lib` removes what it installed. Building
needs only the Linux UAPI headers, not libdrm. The distribution packages do
not ship the library yet.

## Capture loop

```c
#include <hermes-kms/hermeskms.h>

struct hermeskms_device *dev;
struct hermeskms_frame *frame;
uint64_t sequence = 0;
int ret = hermeskms_open("/dev/dri/renderD129", &dev);

if (!ret)
	ret = hermeskms_bind(dev, &credentials); /* handed over by the owner */
while (!ret) {
	bool read;

	ret = hermeskms_wait_frame(dev, sequence, 1000, &sequence);
	if (ret == -ETIMEDOUT || ret == -EINTR) {
		ret = 0;
		continue;
	}
	if (!ret)
		ret = hermeskms_acquire(dev, HERMESKMS_ACQUIRE_DMABUF |
					     HERMESKMS_ACQUIRE_SYNC_FILE, &frame);
	if (ret)
		break; /* -EACCES once the owner revokes this consumer */
	read = !hermeskms_frame_wait(frame, 100) && read_frame(frame);
	ret = hermeskms_frame_release(frame); /* after the read, GPU work included */
	if (read && (ret == HERMESKMS_READ_INTACT || ret == HERMESKMS_READ_UNVERIFIED))
		use_frame();
	ret = ret < 0 ? ret : 0;
}
hermeskms_close(dev);
```

`hermeskms_frame_info()` returns the driver's `struct drm_hermes_kms_acquire_frame`:
geometry, format, modifier, planes, sequence, damage and the descriptors. The
descriptors are closed by `hermeskms_frame_release()`. `dup()` one to keep it,
for example to key an EGLImage or VA surface by the DMA-BUF's inode, as
[buffer-lifetime.md](buffer-lifetime.md) describes.

## Releasing a frame

| Result | Meaning | Use the read |
| --- | --- | --- |
| `HERMESKMS_READ_INTACT` | The driver held the buffer until release | Yes |
| `HERMESKMS_READ_UNVERIFIED` | The frame was not held | By the consumer's own rule (below) |
| `HERMESKMS_READ_EXPIRED` | The hold ran out, or the output cancelled it | No |
| `-EACCES` | The descriptor lost capture rights: unbound or revoked | No |
| `-ESTALE` | The descriptor bound again or selected another output, which gives up its hold | No |

The frame is freed and its descriptors are closed whatever the result. An
unheld read can be checked before use with `hermeskms_frame_superseded()`, which
counts the frames published since. [buffer-lifetime.md](buffer-lifetime.md#reading-without-retention)
explains how to choose the threshold. The call is a `WAIT_FRAME` with a zero
timeout and counts as a timed-out wait in `GET_METRICS`.

## Reading only what changed

`hermeskms_frame_damage(frame, last_read, &damage)` says which regions differ
from the frame the consumer read last, for a consumer that keeps a copy of the
screen or encodes part of it:

```c
struct drm_hermes_kms_get_damage damage;

if (!hermeskms_frame_damage(frame, last_read, &damage) &&
    (damage.flags & HERMES_KMS_DAMAGE_VALID))
	copy_regions(damage.rects, damage.rect_count);	/* 0: nothing changed */
else
	copy_everything();
last_read = hermeskms_frame_info(frame)->sequence;
```

Update `last_read` only when the read can be used (below). On a driver without
`HERMES_KMS_CAP_DAMAGE_REGIONS` the call answers from the frame's own rectangle
when `last_read` is the frame before, and with the whole frame otherwise.
[damage.md](damage.md) has the details.

## Event loops

On a driver with `HERMES_KMS_CAP_EVENTS` (UAPI 19), one thread can serve
several outputs. Bind one device per output, call `hermeskms_subscribe()` on
each, and add each `hermeskms_fd()` to an epoll set with `EPOLLPRI`. When one
is ready, `hermeskms_fetch_events()` says what changed since the last fetch:

```c
struct drm_hermes_kms_events ev;

hermeskms_subscribe(dev, HERMES_KMS_EVENT_FRAME_READY |
		    HERMES_KMS_EVENT_CURSOR_UPDATED, last_frame, last_cursor);
/* ... epoll_wait() reports EPOLLPRI on hermeskms_fd(dev) ... */
if (hermeskms_fetch_events(dev, &ev) == 0) {
	if (ev.events & (HERMES_KMS_EVENT_SESSION_REVOKED |
			 HERMES_KMS_EVENT_DEVICE_REMOVED))
		give_up(dev);		/* the subscription has ended */
	else if (ev.events & HERMES_KMS_EVENT_FRAME_READY)
		capture(dev);		/* hermeskms_acquire() */
}
```

A fetch that reports `SESSION_REVOKED` or `DEVICE_REMOVED` ends the
subscription. The library reports a removed card as `DEVICE_REMOVED` even once
the driver refuses every ioctl with `ENODEV`, so the loop needs no special
case. `hermeskms_bind()`, `hermeskms_unbind()` and selecting another output
end the subscription too. `hermeskms_watch_connection()` waits for an output to
connect without a session. On older drivers these calls fail with
`-EOPNOTSUPP`. [events.md](events.md) says what each event means.

## Holds and older drivers

Ordinary capture is the default. `HERMESKMS_ACQUIRE_HOLD` asks the driver to
keep the compositor off the buffer until release, at the cost of delaying the
replacing flip; read the [measured trade-offs](buffer-lifetime.md#measured-trade-offs)
before enabling it. The flag implies `HERMESKMS_ACQUIRE_DMABUF`.

On a driver with `HERMES_KMS_CAP_RELEASE_FRAME` (UAPI 18) the library requests
the hold and returns its receipt on release. On an older driver the same call
returns an ordinary frame: `hermeskms_frame_held()` is false and release
returns `HERMESKMS_READ_UNVERIFIED`. One code path therefore serves both
drivers. A descriptor holds one frame at a time (`-EBUSY`) and an output has
32 holds (`-ENOSPC`). A caller that prefers an unheld frame then acquires
again without the flag.

## Other behaviour

- `hermeskms_open()` and `hermeskms_adopt_fd()` refuse anything but a DRM node
  that `DRM_IOCTL_VERSION` names `hermes-kms` (`-ENODEV`). No Hermes-KMS ioctl
  reaches another driver. A refused descriptor stays with the caller.
- An acquire that races a flip (`ESTALE` from the driver) is retried up to eight
  times. The newest frame is what the caller wants anyway.
- If a signal interrupts `hermeskms_frame_wait()`, the retry uses the time
  left on the original timeout. Zero polls once and -1 waits indefinitely.
- `ACQUIRE_FRAME2` is used when the driver has `HERMES_KMS_CAP_FRAME_COLOR`, so
  `hermeskms_frame_color()` describes the same frame. It returns NULL otherwise.
- A request the driver cannot serve fails with `-EOPNOTSUPP`, without an
  ioctl: a DMA-BUF without `CAP_DMABUF_EXPORT`, a sync_file without
  `CAP_SYNC_FILE`, a bind without `CAP_SESSION_TOKEN`.
- Errors are negative errno values; the library does not set `errno`.
- A device is used by one thread at a time. A frame may be released from any
  thread, and after `hermeskms_close()`, which leaves the descriptor open until
  the last frame is released.
- The soname is `libhermeskms.so.0`. The capture cycle is in the
  `HERMESKMS_0` version node of [libhermeskms.map](../lib/libhermeskms.map),
  the event and damage calls in `HERMESKMS_1`. Once a release has shipped a
  node, new functions get a new one.

## Tests

- `make check-lib` builds the library with warnings as errors and checks what
  it refuses without a driver. A simulated clock tests interrupted fence
  waits. The target also checks that the exports match the
  header and the version script, that the header compiles as C++, and that a
  32-bit build passes when a multilib compiler is available.
- `scripts/vm-run-tests.sh libhermeskms` runs [tests/libhermeskms.c](../tests/libhermeskms.c)
  in a disposable guest, first against the driver under test, then against the
  last driver without `RELEASE_FRAME`. The runner builds that driver from the
  parent of the commit that added the capability, so it needs the full git
  history. The test covers ordinary and held frames, expiry, receipts that
  binding again makes stale, revocation, a device closed before its frames,
  400 acquires racing a producer that flips every vblank, event
  subscriptions, which the older driver must refuse, and damage, which it must
  answer from the frame's own rectangle. After each phase the
  process must have exactly the descriptors it started with.
