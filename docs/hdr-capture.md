# HDR capture contract (UAPI v14)

This contract was introduced in UAPI v14 and is implemented in driver 0.5.0
(UAPI v15); it is not a proposal. Driver contract coverage and full HDR streaming validation are separate.
See [the README](../README.md#current-state) for current status and
[upstream references](references.md) for the external APIs.

## Scope and representation

Hermes-KMS is a pixel-preserving virtual RGB sink. The HDR path supports static
HDR10 signalling: BT.2020 RGB, ST2084/PQ, and CTA type-1 static metadata. It does
not implement HLG, Dolby Vision, HDR10+, YUV scanout, tone mapping or encoding.
Those are separate features, not synonyms for ten-bit framebuffer support.

Cards advertise HDR10 by default on mode ranges that include 640×480 at 60 Hz.
With automatic depth, the EDID advertises ten bits per primary with HDR and
eight with SDR. Use the load-time `hdr_enable=0` option for an SDR card or set
the attribute before creating a [configfs card](configfs.md).
The existing CTA blocks advertise PQ and BT.2020, and the connector exposes
`Colorspace` and `HDR_OUTPUT_METADATA`. The compositor chooses its output state.
Eight-bit PQ is permitted (for compositor dithering); format and transfer function
are independent. For a ten-bit streaming path verify the acquired fourcc.

### Luminance of the monitor

The EDID can state the luminance of the screen that the picture ends up on, so
that a compositor fits HDR to it. Three places set it, in the units of DRM's
`hdr_output_metadata`:

| Value | Unit | Range |
| --- | --- | --- |
| Peak | 1 cd/m² | 100–10000 |
| Frame average | 1 cd/m² | 52 up to the peak |
| Minimum | 0.0001 cd/m² | up to a hundredth of the peak |

Zero leaves a value out, and without a peak there are no others. An EDID states
the first two in steps of about 2 %, rounded down, and the minimum rounded up.

- **Per session:** with `HERMES_KMS_CAP_HDR_LUMINANCE`, set
  `HERMES_KMS_SET_OUTPUT_HDR_LUMINANCE` and the three `hdr_*_luminance` fields of
  `SET_OUTPUT`. A client that knows its screen sends what it reports: Android's
  `Display.HdrCapabilities`, for example, has the same three values. Call
  `SET_OUTPUT` again to change them while connected; the session stays and the
  connector sends a hotplug. An enabling `SET_OUTPUT` without the flag goes back
  to the card's values, so nothing is left for the next client.
  `RESULT_HDR_LUMINANCE` is clear on a card without HDR, which has no place for
  them. `hermes-kmsctl --hdr-luminance 1000,500,0.0005 hold` does the same, and its
  `--control` FIFO takes `hdr-luminance 400` to change it.
- **Per card:** the [configfs attributes](configfs.md#attribute-reference)
  `hdr_max_luminance`, `hdr_max_frame_average_luminance` and `hdr_min_luminance`.
- **All cards:** the load-time option `hdr_reference_peak_nits`, which sets the
  peak and the frame average. The default `0` states nothing.

This describes the monitor and leaves the captured pixel values to the
compositor. What KWin 6.8.4 makes of it, seen in a VM:

- For a monitor it does not know yet, the frame average becomes the brightness of
  SDR content on the HDR desktop: 496 cd/m² for an average of 500, where it takes
  200 without one. After that it keeps the brightness it saved for the monitor,
  whatever a later session states. To change that one, use
  `kscreen-doctor output.NAME.sdr-brightness.500`.
- It reads the peak when the output connects. If the values change on a connected
  output, its HDR metadata follows but its peak stays, so state them when
  connecting where possible.
- It recognises the monitor whatever the luminance: the brightness saved for it
  came back, and so did HDR.

### Reading the colour of a frame

After driver identification, capability discovery and session authorization,
require `HERMES_KMS_CAP_FRAME_COLOR`. Zero a `drm_hermes_kms_acquire_frame2`, set
`frame.flags` to the desired buffer/fence requests, and call `ACQUIRE_FRAME2`.
Never supplement an old acquire with a separate query of current KMS properties:
that races output transitions and cannot identify the captured samples.

The response includes:

- The unchanged frame descriptor, including sequence, format/modifier, damage,
  DMA-BUFs and explicit producer fence.
- `COLOR_VALID` and `COLOR_RGB_FULL_RANGE`: RGB sample interpretation. An encoder
  may convert these to limited-range YUV; that does not change the source range.
- `colorspace`: Default (0, the virtual sink's sRGB primaries) or BT.2020 RGB (9).
- `COLOR_HDR_VALID`: a committed HDR blob is present. Inspect `hdr` only with this
  flag. The flag alone does not mean PQ: EOTF 0 denotes SDR; EOTF 2 denotes PQ.
- The DRM `hdr_output_metadata` fields, using the exact units from `drm_mode.h`:
  chromaticities in 1/50000, maximum mastering luminance/CLL/FALL in cd/m²,
  minimum mastering luminance in 1/10000 cd/m². Zero values are unspecified.
  Mastering primaries describe the content's mastering display, not the RGB
  encoding primaries. Do not replace BT.2020 interpretation with those primaries.

The structure is 224 bytes on LP64 and ILP32. Existing ioctl numbers, sizes and
reserved fields are untouched. The new colour section must be zero on input;
unknown request flags and nonzero reserved input fail with EINVAL. No kernel
pointers, property blob IDs, or application-specific information cross this ABI.

## Atomicity and lifecycle

The atomic transaction holds its connector state until flush completes. Flush
copies validated metadata into the same state-lock snapshot as framebuffer,
sequence and damage. Blob memory and padding are not exported. This avoids both
query/acquire races and a later nonblocking commit replacing live connector state
before an earlier flush reads it.

Changing only colour properties joins the primary plane to the transaction,
advances `frame_sequence`, wakes `WAIT_FRAME`/`WAIT_UPDATE` and invalidates damage.
An encoder must reprocess the full frame on that transition. Identical metadata
on a cursor-only commit does not advance the primary stream. Clearing the blob,
disabling scanout or ending a session clears stored HDR data. TEST_ONLY and failed
commits do not publish state. The existing export sequence checks return ESTALE
if frame replacement races fd export; retry with a small bounded loop.

Authorization, token revocation and fence requirements are shared with the old
acquire implementation. Revocation prevents new exports but cannot recall fds
already returned. Wait for the producer fence before sampling, and close every
returned fd even when conversion or encoding fails.

## From frame colour to bitstream

An encoder takes the colour description as ITU-T H.273 code points, and the
static metadata as HEVC SEI messages or AV1 metadata OBUs. Everything it needs
is in the acquired frame:

| Frame colour | Primaries | Transfer | Matrix for YCbCr |
| --- | --- | --- | --- |
| `colorspace` Default, no HDR metadata or EOTF 0 | 1 (BT.709) | 13 (sRGB) | 1 (BT.709) |
| `colorspace` BT.2020 RGB, EOTF 2 | 9 (BT.2020) | 16 (PQ) | 9 (BT.2020 non-constant luminance) |

The RGB samples are full range. The encoded range is the encoder's choice, and
usually the narrow one; signal whichever was used.

The units and order of the static metadata differ between the two sides:

| Field | `hdr_output_metadata` | HEVC SEI |
| --- | --- | --- |
| Chromaticities | 1/50000 | 1/50000 |
| Order of the primaries | Any; red has the largest x, green the largest y | Green, blue, red |
| Maximum mastering luminance | 1 cd/m² | 1/10000 cd/m² |
| Minimum mastering luminance | 1/10000 cd/m² | 1/10000 cd/m² |
| MaxCLL and MaxFALL | 1 cd/m² | 1 cd/m² |

Zero means unspecified. Leave out a message whose values are all zero: some
encoders write one by themselves, as x265 does with the content light level
unless it is given `cll=0`.

Check the converter as well as the description. With ten-bit RGB input,
FFmpeg 9.1's `scale` filter puts white at luma code 943 instead of 940, while
its `zscale` filter is exact to rounding.

## Consumer integration and production release gates

[Hermes's integration](https://github.com/Open-Pantheon/Hermes/blob/main/docs/hermes_kms_hdr.md)
consumes `ACQUIRE_FRAME2`, preserves ten-bit RGB, and reinitializes encoding when
frame colour state changes. Updating the driver
alone cannot enable correct HDR streaming in an older consumer. A consumer must:

1. Discover the new capability and acquire colour metadata with every frame.
   Treat absent capability as unknown colour support, not proof that an output
   is SDR. Keep HDR disabled on that integration until the contract is supported.
2. Import all negotiated ten-bit RGB formats/modifiers, preserving precision.
   Convert RGB to P010 on the real GPU with the correct BT.2020 non-constant-
   luminance matrix, range and PQ interpretation. Do not apply PQ twice.
3. Select a ten-bit encoder profile (for example HEVC Main10), set transfer,
   primaries, matrix and range correctly in the bitstream, and propagate the
   static metadata without manufacturing unspecified luminance values.
4. Handle SDR/HDR and metadata-only changes before submitting the affected
   frame; drain/reconfigure the encoder and signal the client as appropriate.
   Explicitly negotiate SDR fallback/tone mapping for clients without HDR.
5. Validate cursor composition separately. The legacy cursor stream contains no
   independently associated colour metadata. During HDR, use compositor-baked
   cursors until the consumer and compositor agree on cursor colour semantics.
   Blending an sRGB cursor directly into PQ samples is incorrect; conversion and
   linear-light blending are consumer responsibilities.

The initial release target is KDE/KWin, AMD VAAPI and NVIDIA NVENC. NVIDIA
retains the existing CPU scanout copy; colour conversion and encoding remain
hardware accelerated. NVIDIA/KWin zero-copy work is explicitly deferred.
Release validation requires each compositor and GPU backend claimed by the
product, an HDR-capable client/display, and an encoder with a supported ten-bit
profile. Test ramps (no eight-bit truncation), reference white,
near-black, saturated BT.2020 colours, clipping, metadata changes, SDR fallback,
reconnects, multi-output isolation, dropped frames and cursor visibility. Inspect
encoded bitstream metadata as well as visual output. A headless VM can validate
DRM and UAPI behaviour, but cannot establish these GPU/display properties.

## Reproducible checks

`make check` pins the public ABI, session helper and generated EDID. Parser
conformity requires PASS with no failures for all eight variants;
the recorded baseline has warnings only. Exact warning comparison is
parser-version-dependent; see [EDID conformity](driver-design.md#edid-conformity).
`make check-hdr-build` compiles the integration test.
`tests/hdr-capture.c` is run by `scripts/vm-hdr-capture-test.sh` only in a disposable
VM. It covers ten-bit SDR, metadata-only HDR commits, TEST_ONLY, rejection of
malformed/unsupported state, nonblocking transitions, old ABI access and token
revocation. No compositor or hardware encoder is required for this test.

`scripts/vm-color-pipeline-test.sh` follows the samples through an encoder. In
one session it commits a known picture in seven colour states: SDR in eight
and ten bits, PQ in eight and ten bits and in both channel orders, new metadata
on the same framebuffer, and SDR again. For each one it checks that

- every captured pixel is the one that was drawn;
- HEVC encoded from the capture, using only what the driver reported, carries
  the committed primaries, transfer, matrix, range and static metadata;
- the decoded flat colours and the grey ramp are what the BT.709 or BT.2020
  equations give, within one ten-bit code, with all 877 narrow-range greys
  present in the ten-bit states.

It also converts with the wrong matrix, and through eight bits, and requires
both to be caught. The encoder is x265 on the CPU, so a GPU's converter and
encoder, and a compositor's own output, still need the validation above.

References: [Linux DRM/KMS connector properties and atomic state](https://docs.kernel.org/gpu/drm-kms.html),
[the public HDR metadata definitions in `drm_mode.h`](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_mode.h),
and [DMA-BUF synchronization](https://docs.kernel.org/driver-api/dma-buf.html).
See [references.md](references.md) for consumer APIs and hardware capability references.
