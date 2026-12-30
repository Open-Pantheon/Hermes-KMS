# Damage regions

A consumer that keeps a copy of the screen, or encodes only what changed, needs
to know which pixels differ from the frame it read last. `ACQUIRE_FRAME`
answers with one rectangle, and only when the caller read the frame just before.
After a gap it says nothing, and the consumer must process the whole frame.

`DRM_IOCTL_HERMES_KMS_GET_DAMAGE` (`HERMES_KMS_CAP_DAMAGE_REGIONS`) answers for
any two frames up to 16 apart, with up to 16 rectangles:

```c
struct drm_hermes_kms_get_damage damage = {
	.after_sequence = last_read,		/* the frame the copy shows */
	.sequence = frame.sequence,		/* the one just acquired */
};

if (ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, &damage) == 0 &&
    (damage.flags & HERMES_KMS_DAMAGE_VALID))
	update(damage.rects, damage.rect_count);	/* 0: nothing changed */
else
	update_everything();
```

libhermeskms wraps it as `hermeskms_frame_damage()`. That call also works on a
driver without the capability, where it falls back to the frame's own rectangle
or to the whole frame.

## What the answer means

- Every pixel that changed after `after_sequence`, up to and including
  `sequence`, lies in one of the rectangles. They are half-open, in framebuffer
  pixels, in no particular order, and may overlap.
- They may contain pixels that did not change. The regions come from the
  compositor's `FB_DAMAGE_CLIPS`, which is only as precise as the compositor
  makes it, and they are merged to fit the limit.
- Without `DAMAGE_VALID` the whole frame must be treated as changed: a frame in
  between came without usable damage, its colour state differs, the caller is
  more than `HERMES_KMS_DAMAGE_FRAMES` behind, or `after_sequence` predates the
  output's current run of frames.
- The cursor plane is not part of it. `ACQUIRE_CURSOR` has the cursor's own
  geometry.

The answer for a pair of sequences does not change while the driver remembers
the frames, so a flip between `ACQUIRE_FRAME` and `GET_DAMAGE` does no harm.
The regions describe the frames, not the buffers. Two readers of one output can
be at different frames, and each asks from the frame it read.

The call needs the access `ACQUIRE_FRAME` needs. The history is dropped when
the output goes dark, which every session's end causes, so a consumer cannot
learn what changed on screen during the session before its own.

## How regions are merged

The driver keeps 16 rectangles for each of the last 16 frames of an output.
Adding a rectangle first looks for one it can join at no cost, which is when
their common bounding box is no larger than the two areas together. That covers
repeats, contained rectangles and neighbours. With 16 rectangles in the list,
the new one joins whichever costs the fewest additional pixels. Merging only
adds pixels, so no change is lost, and the result never leaves the bounding box
`ACQUIRE_FRAME` reports.

A commit with more than 256 clips is recorded as their bounding box. This bounds
the work a compositor can cause under the output's lock.

Choosing the cheapest pair in the whole list instead gives smaller regions once
far more than 16 rectangles compete, but costs about seven times as much. With
up to 16 scattered rectangles both keep every one of them.

## What it saves

`scripts/vm-damage-bench.sh` runs Weston 15 (pixman) on a 1920×1080 60 Hz output
in a virtme-ng guest and adds up the pixels a consumer has to process. Measured
on 2026-12-21, Linux 7.3.9, four vCPUs, five seconds per workload, with a panel
clock that ticks every second:

| Workload | Reader | `ACQUIRE_FRAME` | `GET_DAMAGE` |
| --- | --- | ---: | ---: |
| One line typed in a terminal | every frame | 23.3 % | 21.8 % |
| | every 4th | 100 % | 22.5 % |
| A terminal scrolling | every frame | 22.6 % | 21.9 % |
| | every 4th | 100 % | 22.1 % |
| One small window animating | every frame | 3.5 % | 2.3 % |
| | every 4th | 100 % | 2.4 % |
| That window and a terminal | every frame | 5.4 % | 4.0 % |
| | every 4th | 100 % | 9.2 % |

Percentages are the share of the screen per frame read. The call took 1.6 to
2.6 µs on average.

The history matters more than the separate rectangles. A consumer that falls
behind, or that deliberately encodes at a lower rate than the output, had to
process the whole screen each time and now processes what changed. For a reader
that takes every frame the gain is small in these workloads, because Weston's
terminal reports its whole window as damaged for each character. It grows with
the distance between simultaneous changes. A game that redraws the whole screen
gains nothing.

`scripts/vm-damage-test.sh` checks the contract. Its last phase draws at random
and keeps a copy that is only updated where `GET_DAMAGE` says something changed,
while skipping frames; the copy must stay identical to the screen.
`make check-damage` tests the merging and the history on the host.
