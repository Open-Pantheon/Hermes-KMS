# Captured buffer lifetime

What a capture consumer may assume about the buffers `ACQUIRE_FRAME` and
`ACQUIRE_FRAME2` hand out, where that contract stops, and a proposal for the
missing half: telling the compositor that a consumer still reads a buffer.
Nothing in the proposal is implemented, and the UAPI is unchanged.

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
screen completes. Hermes-KMS completes flips on its software vblank and holds
no buffer past that: the framebuffer reference it keeps for capture does not
stop the compositor from drawing the next frame into the buffer object. Nothing
the consumer does delays it either.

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

## What a consumer can do today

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

## Proposal: a release contract

Let a consumer say when it has finished with a frame, and let the driver keep
the buffer from the compositor until then, within a bound.

- **Release.** A `RELEASE_FRAME` ioctl naming the acquired sequence, or a
  release point the consumer's read job signals (a sync_file or a DRM syncobj
  timeline point, as in Wayland's `linux-drm-syncobj-v1`), so that a GPU
  consumer need not wait on the CPU for its own job.
- **Hold.** The driver completes the flip that takes a held buffer off screen,
  which is when the compositor gets it back, only once every bound consumer
  has released it or a deadline has passed. To the compositor this looks like
  a display engine that is still scanning the old buffer out.
- **Bound.** A slow or hostile consumer must not stall the desktop. Past the
  deadline (one refresh period, say) the flip completes anyway, and the
  release reports that the buffer may have been overwritten, so the consumer
  drops the frame instead of encoding a torn one.
- **Opt-in.** A capability bit and a per-consumer request. A consumer that
  never asks keeps today's behaviour, and old consumers see no change.

Costs and open questions:

- Holding couples the compositor's frame rate to the consumer's. A consumer
  that needs longer than a refresh period halves the compositor's rate, up to
  the deadline. Whether to hold at all when the swapchain already gives the
  consumer several periods is a policy question.
- Delaying a flip's completion must not block the commit machinery: the
  vblank handler cannot wait, a nonblocking commit queued behind a held flip
  gets `EBUSY`, and the hold has to end on output disable, session handover,
  revocation and module unload.
- Several consumers of one output each need a release; the deadline caps the
  slowest.
- The cursor stream has the same race with its own buffers.
- `tests/capture-bench` can measure both halves: `--read-us` already shows
  the window, and a release mode would show what holding costs the producer.
