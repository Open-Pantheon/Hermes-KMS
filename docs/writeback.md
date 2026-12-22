# Writeback connector

With `writeback=1`, each output gets a DRM writeback connector next to its
virtual one. In a commit that attaches a framebuffer to it, the driver copies
the composed picture, the primary plane with the cursor over it, into that
framebuffer. It is the standard KMS interface, so programs written for it, such
as IGT's tests or a compositor's own screenshot path, work unchanged.

It is off by default and does not replace capture:

| | Capture | Writeback connector |
| --- | --- | --- |
| Interface | `ACQUIRE_FRAME` on the render node | KMS atomic commit |
| Who can use it | A consumer with the session's token | The DRM master, normally the compositor |
| Pixels | The compositor's own buffer, not copied | Copied by the CPU into a buffer the client gives |
| Cursor | A separate stream | Blended in |
| Buffer layouts | Any | Linear only |

A streaming host should use capture. Writeback is for interoperability, for
tests, and for a compositor that wants the final picture without a consumer.

## Enabling it

`writeback=1` at module load covers the static cards and the default of new
configfs cards. For a single configfs card, write 1 to its `writeback`
attribute before enabling it; `hermes-kms-display create NAME writeback=1` does
that and `--save` keeps it. `HERMES_KMS_CAP_WRITEBACK_CONNECTOR` in `GET_CAPS`
says whether a card has the connectors.

The connector is only listed for clients that set
`DRM_CLIENT_CAP_WRITEBACK_CONNECTORS`, so an existing compositor sees no extra
monitor.

## Using it

1. Attach the connector to the output's CRTC (`CRTC_ID`), alone or together
   with the virtual connector. As on any driver this is a modeset, which
   interrupts capture; do it when the output is lit and leave it attached.
2. For each picture, set `WRITEBACK_FB_ID` in a commit, and
   `WRITEBACK_OUT_FENCE_PTR` to receive a sync file that signals once the copy
   is done, or carries an error if it failed. The commit may change planes or
   nothing else; a job alone does not count as a new frame for capture.

The target must have the size of the mode, a linear layout, and one of the
formats in `WRITEBACK_PIXEL_FORMATS`: `XRGB8888`, `XRGB2101010` or
`XBGR2101010`. The primary plane's 8-bit and 10-bit formats convert to each of
them, rounded to the nearest value. The pixels keep the colour state of the output's connector:
nothing converts between SDR and HDR, and `Colorspace` and
`HDR_OUTPUT_METADATA` describe the target as they do the primary plane.

The commit fails with `EINVAL` when the CPU cannot read what is on screen: a
primary framebuffer in half floats, one with a tiled or compressed modifier, or an imported one
without a modifier, whose layout is unknown. A compositor that renders on a GPU
usually picks such a modifier; it has to use linear buffers for writeback.

## Cost

The copy runs on the CPU inside the commit, and the next commit on that output
waits for it. In a guest on a desktop CPU, a 3840×2160 job took about 5 ms
between the same packing and 15 ms with a conversion. Reading a buffer in a
GPU's own memory is much slower. The `hermes_kms:writeback`
[tracepoint](driver-design.md#tracepoints) reports the time of every job.

## Tests

`scripts/vm-writeback-test.sh` compares every composed pixel with its own
arithmetic, for each pair of formats and with the cursor inside, across a corner
and outside the screen, and removes cards and the module under running jobs.
`scripts/vm-igt-test.sh` runs IGT's `kms_writeback`.
