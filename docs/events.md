# Event notifications (UAPI v19)

`WAIT_FRAME` and `WAIT_UPDATE` block the calling thread until one output
changes. A consumer capturing four monitors that way needs four threads, and
still learns of a revocation only when one of them wakes with `EACCES`. With
`HERMES_KMS_CAP_EVENTS`, one thread watches every output through epoll and asks
each descriptor what changed.

The authoritative contract is the comment above `struct drm_hermes_kms_events`
in [`hermes_kms_drm.h`](../include/uapi/drm/hermes_kms_drm.h). This page
explains how to use it and why it works the way it does.

## An event loop over several outputs

1. Open one descriptor per output, and bind each to its output with
   `SESSION_ACCESS(BIND)`, as for any capture.
2. On each descriptor, call `DRM_IOCTL_HERMES_KMS_EVENTS` with
   `HERMES_KMS_EVENTS_SUBSCRIBE`, the events you want in `mask`, and the last
   frame and cursor sequences you consumed. Pass `~0` for both to count from
   the call.
3. Add every descriptor to one epoll set with `EPOLLPRI`.
4. When epoll reports `EPOLLPRI`, call `EVENTS` with `HERMES_KMS_EVENTS_FETCH`
   on that descriptor and act on the bits in `events`.

```c
struct epoll_event ready[8];
int n = epoll_wait(ep, ready, 8, -1);

for (int i = 0; i < n; i++) {
	struct output *out = ready[i].data.ptr;
	struct drm_hermes_kms_events ev = {
		.operation = HERMES_KMS_EVENTS_FETCH,
	};

	if (ioctl(out->fd, DRM_IOCTL_HERMES_KMS_EVENTS, &ev)) {
		if (errno == ENODEV)
			output_removed(out);		/* the card is gone */
		continue;
	}
	if (ev.events & (HERMES_KMS_EVENT_SESSION_REVOKED |
			 HERMES_KMS_EVENT_DEVICE_REMOVED)) {
		output_lost(out, ev.events);		/* the subscription ended */
		continue;
	}
	if (ev.events & HERMES_KMS_EVENT_FRAME_READY)
		acquire_frame(out);			/* ACQUIRE_FRAME2 */
	if (ev.events & HERMES_KMS_EVENT_CURSOR_UPDATED)
		acquire_cursor(out);			/* ACQUIRE_CURSOR */
	if (ev.events & HERMES_KMS_EVENT_MODE_CHANGED)
		refresh_status(out);			/* GET_STATUS */
}
```

Readiness is level-triggered: `EPOLLPRI` stays set until a `FETCH` takes what
is pending, so `EPOLLET` works too as long as every wakeup is followed by a
`FETCH`. `EPOLLIN` keeps its usual meaning, DRM events such as page-flip
completions, and a consumer descriptor normally has none. The same descriptor can
be passed to `poll()` with `POLLPRI` instead.

## What an event means

| Event | Set when |
| --- | --- |
| `FRAME_READY` | `frame_sequence` moved: a new frame, or the frame went away when the CRTC turned off |
| `CURSOR_UPDATED` | `cursor_sequence` moved. A cursor-only commit is not a frame |
| `OUTPUT_CONNECTED`, `OUTPUT_DISCONNECTED` | `SET_OUTPUT` connected or disconnected the virtual monitor, its owner closed, or the card went away |
| `MODE_CHANGED` | the CRTC was enabled, disabled or modeset. `GET_STATUS` has the active mode |
| `COLOR_CHANGED` | a frame came with colour state other than the one before it. `ACQUIRE_FRAME2` has it |
| `SESSION_REVOKED` | the access the subscription was made under is gone |
| `DEVICE_REMOVED` | the card is being removed |

When a compositor puts a display to sleep with DPMS, the connector stays
connected. `SCANOUT_ACTIVE` and `FRAME_VALID` are cleared in the status flags that
`EVENTS`, `WAIT_FRAME`, `WAIT_UPDATE` and `GET_STATUS` return.
`ACQUIRE_FRAME` and `ACQUIRE_FRAME2` return `ENODATA` and the cursor has no
visible image. Save the sequence from the notification and wait for the
next update on the same binding. On wake refresh the entire frame and cursor.

`SESSION_REVOKED` and `DEVICE_REMOVED` are delivered whatever the mask says,
even to a subscription with mask 0.

`SESSION_REVOKED` means that the access the subscription was made under is
gone. The cause can be `REVOKE_BINDINGS`, `REVOKE_TOKEN` of the token the
descriptor bound with, or the end of the session, which also happens when the
owner disconnects the output or closes it. The owner's own subscription lasts
as long as its session. The `FETCH` that reports a revocation ends the
subscription. It returns zero sequences, session and status. Besides the
revocation it reports only `OUTPUT_CONNECTED`, `OUTPUT_DISCONNECTED` and
`DEVICE_REMOVED`, so a consumer can tell "the owner disconnected" from "the
owner revoked me". Connection is public anyway: any client of the card can
read the connector's status.

## Coalescing, sequences and overflow

A subscription queues nothing. It remembers the counters its last `FETCH`
reported: frame and cursor sequences, connection, disconnection, modeset and
colour-change counts. A `FETCH` compares them with the output's current ones
and reports each difference once. Sixty frames between two fetches are one
`FRAME_READY`. The returned `frame_sequence` tells how far the stream moved.

Nothing can overflow, because nothing accumulates. The cost is that a
consumer learns that frames were skipped, not which frames they were. For a
latest-state capture interface that is the right trade: `ACQUIRE_FRAME` only
ever returns the newest frame anyway.

The `after_frame_sequence` and `after_cursor_sequence` passed to `SUBSCRIBE`
close the gap between the last capture and the subscription. A frame newer than
the last one consumed is pending at once, and epoll hears of it even if the
descriptor was added to the set before it subscribed.

## Revocation and removal are never lost

Revocation is the subscription's access going stale. Only a `FETCH` that
reports it can clear that, and the same `FETCH` ends the subscription. Removal
is a flag on the card that never clears. Neither can be coalesced away, and no
number of unread frames can push either out: a test piles up 120 frames
before a revocation and expects to read the revocation alone.

Once a card removal has gone through, the DRM core fails every ioctl on its
descriptors with `ENODEV`, `FETCH` included. `EPOLLPRI` stays set from then on,
so the event loop wakes, gets `ENODEV` and closes the descriptor. A `FETCH`
that runs while the removal is still in progress returns `DEVICE_REMOVED`
instead. The two mean the same thing.

## Watching an output without a token

A descriptor without a session can subscribe with `HERMES_KMS_EVENTS_PUBLIC`,
to `OUTPUT_CONNECTED` and `OUTPUT_DISCONNECTED` only. It learns when the output
in its scope comes up, and so when to ask the owner for a token. Such a
subscription survives sessions, is never revoked and reports no session state.

These subscriptions stay off the frame path on purpose. Anyone who can open
the device can make one, so they wait on a queue of their own that only
connection changes and removal wake. Frames never touch it. Subscriptions that
do see frames need a session token, which bounds them by trust.

## The descriptor's own changes

`BIND`, `UNBIND` and a `SELECT_OUTPUT` that moves the descriptor to another
output end its subscription quietly, along with anything pending. Closing the
descriptor does the same. The descriptor made the change itself, so it knows,
and after a rebind it subscribes again under its new access. `FETCH` without a
subscription fails with `ENOENT`, and `UNSUBSCRIBE` always succeeds.

## Why this design

The roadmap asked to compare DRM private events, an eventfd, a dedicated
descriptor and a combined wait-and-acquire operation.

- **DRM private events** (`drm_event` with a driver type, read with `read()`)
  go through the file's DRM event queue. That queue has room for 4 KiB of
  events, shared with page flips. When it fills, `drm_event_reserve_init()`
  fails and the event is lost, which is exactly what must not happen to a
  revocation. An event that is already queued cannot be updated either, so
  coalescing would need a second mechanism, and libdrm's `drmHandleEvent()`
  silently drops the types it does not know.
- **An eventfd** only counts. It cannot say what changed, so it would still
  need an ioctl to ask. It is also one more descriptor per output to create,
  pass around and close at the right time.
- **A dedicated descriptor** per subscription (an anonymous inode) would have
  to outlive card removal on its own, and gives nothing that `EPOLLPRI` on the
  DRM descriptor does not.
- **A combined wait-and-acquire** still blocks a thread per output, which is
  what this feature exists to avoid, and does not compose with epoll.

`EPOLLPRI` on the DRM descriptor needs no new descriptor, leaves `EPOLLIN` and
the DRM event queue alone, and `FETCH` can tell exactly what changed.

## Inside the driver

The code is in `hermes_kms_events.c`:

- **Waking.** Each descriptor has a wait queue of its own, `event_wait`, which
  is what `poll()` registers on. epoll registers once, when the descriptor is
  added, so the queue has to outlive every subscription the descriptor makes. A
  subscription hooks a wait entry onto its output's `frame_wait`, the queue that
  frames, cursor updates, modesets, revocation and disconnection already wake.
  A public subscription hooks onto `connection_wait` instead. The entry's wake
  function forwards each wakeup to `event_wait` with `EPOLLPRI`.
- **Readiness.** `poll()` takes the descriptor's lock and the output's state
  lock and asks the same question `FETCH` would. The two cannot disagree, and a
  spurious wakeup is filtered out before epoll reports it.
- **Revocation.** A consumer's subscription keeps the `hermes_kms_grant` that
  waits use: the authorization generation and the generation of the token it
  bound with. The owner's subscription keeps its session id instead, because
  `REVOKE_BINDINGS` moves the authorization generation without touching the
  owner's access.
- **Removal.** `hermes_kms_remove()` sets `removed` on the card before it wakes
  the outputs. The outputs live inside the DRM device, which an open
  descriptor keeps alive, so a subscription's output outlives the unplug.
- **Lifetime.** Taking a binding (`BIND`, `UNBIND`, `SELECT_OUTPUT`, close)
  removes the wait entry, so a frame never wakes a descriptor that is gone. The
  guest test closes two dozen subscribed descriptors and flips afterwards. With
  the removal left out, the debug kernel reports a use-after-free in
  `__wake_up_common`.

## Tests

`scripts/vm-events-test.sh` runs `tests/events` in a guest with two outputs and
HDR. One event loop over both outputs must name the right descriptor for each
flip, and a flip from another thread must wake it promptly. The test also
checks:

- coalescing and the `after_` sequences;
- masks, cursor-only commits, modesets and colour changes;
- revocation of one token behind 120 unread frames, and `REVOKE_BINDINGS`
  between frames;
- that the owner survives `REVOKE_BINDINGS`;
- disconnection, both by the owner and by closing it, as consumers, the owner
  and a public watcher see it;
- the descriptor's own rebinding, and close;
- a configfs card removed while the loop is blocked in `epoll_wait`.
