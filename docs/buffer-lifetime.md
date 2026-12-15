# Captured buffer lifetime

UAPI v18 adds optional bounded retention for the primary plane. The default
capture path still lets the compositor reuse a buffer at its normal flip.
Use retention only when the cost of dropping a frame justifies delaying
presentation. The [measurements below](#measured-trade-offs) include cases
where enabling it makes capture worse.

## What an acquire returns

- One DMA-BUF per buffer object of the latched framebuffer (planes in one
  object share it), and on request a sync_file for the write fence in the
  buffer's `dma_resv` at the time of the acquire. Waiting for that fence orders
  the consumer's read after the write that produced the frame.
- The same DMA-BUF every time the same buffer object is scanned out, for the
  eight objects scanned out most recently. A consumer can key its imports
  (EGLImage, VA surface, CUDA resource) by the DMA-BUF's inode and import each
  swapchain buffer once. Turning the output off or handing the session over
  drops these exports, and so does the compositor freeing a buffer.
- Driver-owned buffers are exported as read-only files. A buffer the
  compositor imported from its GPU is handed out as that GPU's DMA-BUF, with
  the mode its exporter chose.
- Revocation stops new exports. A descriptor already returned keeps its buffer
  readable until it is closed; see [driver-design.md](driver-design.md).

A DMA-BUF descriptor keeps the memory alive, not its contents. That is the
part this document is about.

## When the compositor draws into the buffer again

KMS gives a buffer back to the compositor when the flip that replaces it on
screen completes. By default Hermes-KMS completes flips on its software
vblank. The capture reference alone cannot prevent the compositor from
drawing the next frame into the buffer object.

With a compositor that draws into a buffer as soon as it gets it back, which is
the earliest it can, frame *k* published in buffer *X* of an *N*-buffer
swapchain is safe for about *N* refresh periods, counted from when the frame
is published:

| Swapchain | Frame *k*'s buffer is drawn again | Window at 60 Hz |
| --- | --- | --- |
| 1 buffer, redrawn once per flip | when flip *k* completes | ~16.7 ms |
| 2 buffers | when flip *k + 1* completes | ~33 ms |
| 3 buffers | when flip *k + 2* completes | ~50 ms |

Measured with `tests/capture-bench --read-us`, which draws the flip's number
into each buffer as soon as it gets the buffer back and checks it again after
the consumer's read: the share of frames overwritten while they were read, at
1920x1080@60 with driver-allocated buffers, three seconds per point, in a
four-CPU guest on Linux 7.3.5.

| Read time | 1 buffer | 2 buffers | 3 buffers |
| --- | ---: | ---: | ---: |
| 0 to 12 ms | 0% | 0% | 0% |
| 20 ms | 99% | 20% | 0% |
| 25 ms | 100% | 50% | 0% |
| 30 ms | 99% | 79% | 0% |
| 37 ms | 99% | 99% | 22% |
| 45 ms | 100% | 100% | 69% |
| 55 ms | 100% | 100% | 98% |

The windows are those of the first table, but a consumer that reads for
longer than a period also acquires late: it gets the newest frame only when its previous
read ends, so part of that frame's window is already gone. That is why the
share climbs gradually instead of jumping at 33 and 50 ms.

A compositor that draws late in the refresh period leaves more time, and one
that keeps more buffers leaves more. One that draws into the buffer on screen
(front-buffer or in-place drawing) leaves none: it can overwrite the frame at
any moment. A consumer cannot know which it has, and the window can change at
any frame, with the mode or the compositor's swapchain.

## Reading without retention

1. **Read promptly.** Acquiring costs microseconds (see the capture benchmark
   in the README), so the window is spent almost entirely on the consumer's
   own import and copy or conversion. Start that work at once, not at the next
   encoder tick.
2. **Queue the read on the GPU with implicit synchronisation.** A GPU job that
   reads the imported buffer adds a read fence to its `dma_resv`. Drivers that
   synchronise implicitly make the compositor's next draw into that buffer wait
   for it. This protects from the moment the job is queued, not from the
   acquire, and only where the compositor's driver honours read fences on its
   swapchain buffers; explicitly synchronised drivers do not.
3. **Check afterwards.** Before using what it read, a consumer can compare the
   current frame sequence (`WAIT_FRAME` with a zero timeout, or `GET_STATUS`)
   with the one it acquired. Once the sequence has moved *N − 1* frames past
   it, where *N* is the number of distinct DMA-BUFs the consumer has seen, the
   compositor may already be drawing into that buffer, and a careful consumer
   drops or repeats the frame. A CPU consumer reading a driver-owned buffer
   has only this: `DMA_BUF_IOCTL_SYNC` brackets wait for earlier writers but
   do not hold off later ones.

## Bounded release in UAPI v18

1. Check `HERMES_KMS_CAP_RELEASE_FRAME` and use the owner or a bound DRM
   file. Set `HERMES_KMS_FRAME_REQUEST_HOLD` together with
   `HERMES_KMS_FRAME_REQUEST_DMABUF` on `ACQUIRE_FRAME` or `ACQUIRE_FRAME2`.
   Request and wait for the producer sync_file as usual.
2. Check `HERMES_KMS_FRAME_HELD` and save `sequence` and `hold_id`. A new
   acquire gets a distinct ID even for the same sequence. The driver installs
   the hold only after successful exports and a final check of the session
   and sequence. Retry a stale acquire. One hold is allowed per DRM file
   (`EBUSY`) and 32 per output (`ENOSPC`). Duplicated fds share the file.
3. After all reads finish, including asynchronous GPU work, call
   `DRM_IOCTL_HERMES_KMS_RELEASE_FRAME` on the same DRM file with a zeroed
   `struct drm_hermes_kms_release_frame` containing those two values. Release
   even when abandoning a frame. Close the DMA-BUF and sync_file descriptors
   independently. Closing an exported fd alone leaves the hold in place.
4. Discard the result on any release error or
   `HERMES_KMS_RELEASE_FRAME_EXPIRED`. Expiration means reuse was possible.
   The driver cannot inspect whether the pixels changed. A wrong, replayed
   or superseded receipt returns `ESTALE`. An expired receipt remains
   reportable until released or replaced by another successful held acquire.

The deadline starts when a new primary replaces the held buffer. If any
outgoing readers remain at the usual flip vblank, Hermes postpones completion
to the following vblank. That tick always completes the flip, expiring any
remaining readers. The allowance is one extra refresh interval shared by
all readers. A static output can keep its current read until replacement.
The limit is expressed in display ticks, so scheduling delays can extend
wall-clock times.

The driver cancels holds on unbind, rebind, final close, revocation,
disconnect and CRTC disable. Revoking a token affects only its readers.
A canceled read must be discarded. The driver cannot recall DMA-BUFs.
`hermes-kmsctl metrics` reports `active_frame_holds`, `deferred_flip_count`
and `expired_hold_count`. Cancellation clears the active count separately
from deadline expiry.

This mechanism relies on a producer that waits for the replacing flip before
recycling a buffer. It cannot protect in-place drawing, writes through aliases,
a shared buffer on another output or the cursor. A repeated primary commit
using the same GEM object expires the old read conservatively. There is no
GPU release-fence import. A slow reader can reduce flip throughput even when
other consumers use ordinary acquires.

## Measured trade-offs

In a disposable virtme-ng guest with Linux 7.3.5 and four vCPUs, run
`scripts/vm-capture-bench.sh --release-matrix --seconds 3 --json /tmp/holds.jsonl`.
The producer draws a sequence marker into each 1920×1080 dumb buffer before
submitting it. The reader checks the marker before and after a simulated
20 ms read. Each row below covers 150 reads per configuration. Flip latency
runs from submission until the producer handles the event.

| Hz | Buffers | Overwrites, default → held | Expired reads | Deferred flips | Flip p99, default → held (ms) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 59.940 | 2 | 30 → 0 | 0 | 30 | 16.71 → 33.40 |
| 59.940 | 3 | 0 → 0 | 0 | 30 | 16.71 → 33.39 |
| 119.880 | 2 | 150 → 60 | 63 | 150 | 8.37 → 16.71 |
| 119.880 | 3 | 60 → 0 | 62 | 150 | 8.36 → 16.71 |

All observed overwrites with retention were flagged expired. At 119.880 Hz
with three buffers the marker stayed intact, yet a compliant reader had to
discard 62 frames. A separate 60 ms read at 59.940 Hz with two buffers
expired 50 of 51 reads and the producer completed 131 flips in three seconds.

Prefer ordinary capture with three buffers for this 59.940 Hz workload.
For longer GPU reads, measure copying into a consumer-owned surface and
releasing as soon as the copy finishes. The benchmark simulates reads and
does not measure real compositor or encoder behaviour.
