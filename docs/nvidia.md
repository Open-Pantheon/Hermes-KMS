# NVIDIA scanout and capture

**Experimental.** The question for a KWin session is where its primary
framebuffer came from. A successful NVENC encode can still have a CPU upload
before it. Measure three steps separately.

1. KWin renders into an NVIDIA allocation and registers that same buffer on
   Hermes-KMS through PRIME. A GPU blit before registration is a different path.
2. Hermes-KMS exports that same DMA-BUF to an authorized reader and provides
   the producer fence. This is the part the kernel driver can guarantee.
3. The consumer imports it on the right GPU, converts and encodes it without
   going through system memory. A GL blit or colour conversion still does GPU
   work. The diagnostics here read pixels back **for validation**.

## What the other implementations tell us

| Implementation inspected | Consequence for Hermes-KMS |
| --- | --- |
| [Vibeshine DRM](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/vibeshine-drm/vkms_drv.c#L322-L341) and its [KWin integration](https://github.com/Nonary/libvirtualdisplay/blob/77d461d2fc842e62b294c29e5cbf22d755ddbd62/linux/kwin-gpu-bridge.md) | Separate the virtual modeset fd from the NVIDIA render fd. An imported plain ADDFB2 can carry tiled storage even though DRM reports zero. Preserve the unknown layout. |
| [NVIDIA DRM PRIME](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/f6913565e860631c94879f463d0f3e0a7e7da9e2/kernel-open/nvidia-drm/nvidia-drm-gem.c#L149-L175) | The importer distinguishes buffers owned by its own driver. Return the original DMA-BUF, retain its identity and report the exporter. A module name alone cannot distinguish two NVIDIA cards. |
| [Vibepollo](https://github.com/Nonary/Vibepollo/blob/227cd5ef792e80fdbaf23a281bd705a392ad67be/docs/linux/install.md) and [Sunshine CUDA](https://github.com/LizardByte/Sunshine/blob/2ad5224a79f5c89a9ca064d0c4a75efe81474338/src/platform/linux/cuda.cpp#L1107-L1177) | Treat direct import, a GPU copy and CPU upload as separate outcomes. Match CUDA to the active GL context and check the converted texture. Only consider a CPU pixel path for known linear storage. |
| [NVIDIA Capture SDK](https://developer.nvidia.com/capture-sdk) and [NvFBC CUDA sample](https://developer.download.nvidia.com/designworks/capture-sdk/docs/7.1/NVIDIA-Capture-SDK-SamplesDescription.pdf#page=8) | A capture API may copy into a CUDA buffer before NVENC. App or desktop capture is a different source from an authorized virtual KMS output. |

The [experimental branch at ba43692](https://github.com/Open-Pantheon/Hermes-KMS/blob/ba43692a761ca8b0a68c1cce19709e502ef25982/docs/kwin-nvidia-prime-scanout.md#confirmed-behavior-on-rtx-5060-ti)
records an RTX 5060 Ti passing an isolated GPU producer test while stock
KWin 6.8.2 still supplied a dumb buffer. The current tree already pairs a
PCI GPU with the card and keeps a bounded export cache. Use its existing
[launcher](compositors.md#hermes-kms-kwin) alone. Do not stack the older
experimental bridge with the pairing preload.

[KWin 6.8's allocator](https://github.com/KDE/kwin/blob/148a2a2e3f8a8b611928b2c79a185c54428e23f2/src/core/gbmgraphicsbufferallocator.cpp#L161-L214)
can request both rendering and physical scanout. When this fails on a paired
NVIDIA render node, the preload retries once without GBM_BO_USE_SCANOUT.
It retains every explicit layout constraint. Implicit lists, other GPUs,
physical outputs and successful allocations keep their original result.
KWin still tests the actual virtual scanout.

The launcher also defaults KWIN_DISABLE_UDMABUF_IMPORT to 1 for the NVIDIA
driver, respecting an explicit override. This preserves [KWin's SHM
guard](https://github.com/KDE/kwin/blob/148a2a2e3f8a8b611928b2c79a185c54428e23f2/src/opengl/egldisplay.cpp#L433-L440)
when the virtual card obscures the render GPU. It affects SHM clients across
the launched compositor, including on other displays. They may incur a CPU
upload. Ordinary DMA-BUF clients keep their GPU import path.

## Four checks for KWin 6.8

Run the [libkwin probe](kwin-gpu-pairing.md#probe-kwin-without-a-modeset)
with and without the pairing preload. Use `--sweep` to test layouts that
the virtual card does not currently advertise. On a paired, linear-only
card, `forced-dumb=yes` predicts a CPU path even when the renderer matches.

| Layer | Evidence to collect |
| --- | --- |
| Device discovery | Check the compositor's open primary nodes and the two-call `drmGetDevices2` result. A merged entry can hide a session card even when sysfs lists it. |
| GPU pairing | [KWin's matching rule](https://github.com/KDE/kwin/blob/148a2a2e3f8a8b611928b2c79a185c54428e23f2/src/core/gpumanager.cpp#L176-L199) excludes PCI renderers for platform devices. Check the paired PCI address and which eligible renderer KWin selected. |
| GBM allocation | [KWin's no-copy path](https://github.com/KDE/kwin/blob/148a2a2e3f8a8b611928b2c79a185c54428e23f2/src/backends/drm/drm_egl_layer_surface.cpp#L419-L486) uses the target allocator. Check the GBM routing log and the active frame's imported flag, exporter and layout. A GPU-rendered desktop can still end up in a local dumb BO. |
| DRM import | Check [PRIME and ADDFB2](https://github.com/KDE/kwin/blob/148a2a2e3f8a8b611928b2c79a185c54428e23f2/src/backends/drm/drm_gpu.cpp#L982-L1024), then the actual commit, returned DMA-BUF identity and pixels. |

On 2026-12-21, KWin 6.8.4 had the host Hermes card open with the pairing
library loaded. Its output was disabled. A separate RX 6700 XT probe compared
stock libdrm with the current preload scoped to that probe. Enumeration went
from one to five Hermes cards, `drmDevicesEqual` for the host card and AMD
changed from 0 to 1, and the underlying GBM fd changed from `card2` to
`renderD128`. The stock run also logged permission errors opening Hermes's
render node. Both runs registered and removed 1920×1080 linear framebuffers
for AR24, XR24, AR30, XR30, AB30 and XB30 without a modeset. This leaves
KWin's live swapchain and NVIDIA residency untested.

**RTX 5060 Ti exception.** The [earlier isolated test](https://github.com/Open-Pantheon/Hermes-KMS/blob/ba43692a761ca8b0a68c1cce19709e502ef25982/docs/kwin-nvidia-prime-scanout.md#confirmed-behavior-on-rtx-5060-ti)
passed with `0x0300000000e08014` (16 GOBs, compression field 1). The
conservative physical-scanout suggestion below excludes it. If the GPU
still advertises this layout for ARGB8888, include it as a separate virtual
control with `--modifiers 0x0300000000e08014` in both probes. Never clear
its compression bits. An exact test can succeed while `--modifiers plane`
cannot select it. Check the consumer before advertising it on a test card.

To check the same token in KWin's GBM allocator and EGL swapchain, use
the variables from the [probe instructions](kwin-gpu-pairing.md#probe-kwin-without-a-modeset).

```sh
LD_PRELOAD="$pair" "$probe" --card "$card" --gpu "$gpu" \
    --test-modifier 0x0300000000e08014 --verify-pixels
LD_PRELOAD="$pair" "$probe" --card "$card" --gpu "$gpu" \
    --profile 0x0300000000e08014 --verify-pixels
```

The first command requires that exact token. The second simulates a card
offering LINEAR alongside it. On the Radeon control, the exact test found
no renderable pair while the profile passed on LINEAR alone. Check
`non-linear=`, the selected modifier, plane count and `pixels=` for the
intended format. Repeat with the complete comma-separated candidate list
at the streaming resolution. If an auxiliary-plane allocation fails ADDFB2,
compare with `--retry-single-plane` on the profile and retest the reduced
list without the retry. A compression flag alone cannot tell you how
many memory planes GBM will return.

A paired `--sweep --verify-pixels` prints `configfs-candidate=` when it
finds between one and 15 verified non-linear layouts and no registered buffer
fails verification. Each suffix names only the formats that passed for that
modifier. The candidate can include compressed NVIDIA storage on a virtual
card. The [physical scanout filter](#lessons-from-nvdriver-and-nova) used by
`--list-modifiers` stays conservative.

```sh
report=$(LD_PRELOAD="$pair" "$probe" --card "$card" --gpu "$gpu" --sweep --verify-pixels) &&
    mods=$(printf '%s\n' "$report" | sed -n 's/^configfs-candidate=//p') &&
    test -n "$mods" &&
    LD_PRELOAD="$pair" "$probe" --card "$card" --gpu "$gpu" --profile "$mods" --verify-pixels
```

This retests the combined list without modifying a card. Check the selected
layout under the intended workload and remove pairs that fail the consumer
test before writing the [per-card profile](configfs.md#per-format-scanout-modifiers).
Repeat for each resolution in use. Existing per-format restrictions on the
test card still apply at ADDFB2, even when the probe simulates a wider list.

The private pixel check uses synchronous GL readback. It cannot establish
zero-copy capture or NVENC compatibility. Keep the separate cross-process
and capture tests below.

## Lessons from nvdriver and Nova

The two Rust projects cover different parts of the stack. In Linux 7.4,
[Nova DRM](https://github.com/torvalds/linux/blob/v7.4/drivers/gpu/drm/nova/driver.rs#L89-L105)
exposes render and GEM operations. Its [GEM object](https://github.com/torvalds/linux/blob/v7.4/drivers/gpu/drm/nova/gem.rs#L21-L51)
illustrates handle lookup and reference lifetime. That code provides no
KMS-to-NVENC example.

In nvdriver at `2cef8910`, the [Rust display code](https://github.com/nvdriver/nvdriver/blob/2cef8910ff05d82c671f9ec2a82ccf5faff56442/src/nvidia/src/gpu/nvdisp_pushbuf.rs#L969-L991)
tracks block height, pitch and memory aperture separately. The [DRM side in C](https://github.com/nvdriver/nvdriver/blob/2cef8910ff05d82c671f9ec2a82ccf5faff56442/kernel-open/nvidia-drm/nvidia_rs_drm.c#L621-L638)
builds a modifier list from device capabilities. Three details matter here.

1. **Probe each layout.** Both [nvdriver](https://github.com/nvdriver/nvdriver/blob/2cef8910ff05d82c671f9ec2a82ccf5faff56442/kernel-open/nvidia-drm/nvidia_rs_drm.c#L3452-L3472)
   and [NVIDIA DRM](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/f6913565e860631c94879f463d0f3e0a7e7da9e2/kernel-open/nvidia-drm/nvidia-drm-fb.c#L176-L193)
   reject explicit compressed block-linear surfaces for physical scanout.
   The [NVIDIA list](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/f6913565e860631c94879f463d0f3e0a7e7da9e2/kernel-open/nvidia-drm/nvidia-drm-drv.c#L946-L962)
   uses block heights from 32 GOBs down to 1. The probe now limits NVIDIA
   suggestions to uncompressed block-linear layouts in that range with
   reserved bits clear. The six RGB formats it checks have 32 bits per pixel, so the
   [GB20x sector layouts for 8 and 16 bpp](https://github.com/torvalds/linux/blob/v7.4/include/uapi/drm/drm_fourcc.h#L992-L1007)
   are excluded. It keeps the GPU's actual modifier bits. The kernel
   still accepts other layouts for virtual scanout. Test those individually.
2. **Keep implicit exchange implicit.** [nvdriver's modeset code](https://github.com/nvdriver/nvdriver/blob/2cef8910ff05d82c671f9ec2a82ccf5faff56442/kernel-open/nvidia-modeset/nvidia_rs_modeset.c#L7628-L7648)
   can consult its own allocation metadata when the modifier is missing.
   Hermes-KMS has no such knowledge of a foreign BO. Follow the
   [Linux DMA-BUF exchange rules](https://docs.kernel.org/userspace-api/dma-buf-alloc-exchange.html)
   and preserve explicit linear as zero. Allocate a separate BO for the
   implicit test. Dropping the modifier on an explicitly allocated BO
   invalidates the experiment.
3. **Separate registration from scanout.** [nvdriver can register an FB](https://github.com/nvdriver/nvdriver/blob/2cef8910ff05d82c671f9ec2a82ccf5faff56442/kernel-open/nvidia-drm/nvidia_rs_drm.c#L3501-L3517)
   even when its physical engine cannot scan out a scatterlist with multiple
   DMA segments. Hermes-KMS passes the original DMA-BUF back to the consumer.
   Imposing the same physical restriction here would lose viable imports.
   Record PRIME import, ADDFB2, the actual commit and consumer pixels separately.

Record the loaded kernel module and GPU PCI address with each result.
[nvdriver can also report `nvidia-drm`](https://github.com/nvdriver/nvdriver/blob/2cef8910ff05d82c671f9ec2a82ccf5faff56442/kernel-open/nvidia-drm/nvidia_rs_drm.c#L103-L106)
to DRM clients. A driver name alone is insufficient to identify the stack.

## Reader contract

Check `HERMES_KMS_CAP_FRAME_ORIGIN` in GET_CAPS. UAPI 20 uses capability bit
25, frame bit 9 and status bit 7. The earlier experimental UAPI 15 used
bits now assigned to SDR-only output and frame holds. **Rebuild consumers
against the current header** and update any private copies of those definitions.
The existing ioctl sizes and hold and millihertz fields are unchanged.

Use ACQUIRE_FRAME2's own `frame.flags & HERMES_KMS_FRAME_IMPORTED` and
`frame.exporter` for routing. The fields also exist on ACQUIRE_FRAME.
GET_STATUS is diagnostic and can observe a different commit. Exporter names
are bounded, may be truncated or empty, and are never authorization.

| Observation | Action |
| --- | --- |
| Capability absent | Origin unknown. Keep the existing fallback for layouts it supports. |
| Local buffer | A Hermes-KMS dumb BO is system memory. Do not infer GPU origin from a successful DMA-BUF export. |
| Imported, explicit modifier, exporter `nvidia_drm` | Candidate for same-GPU import. Verify the device, format, plane layout, fence and pixels. |
| Imported, modifier `DRM_FORMAT_MOD_INVALID` | The layout is implicit. Only a compatible implicit importer can interpret it. Never reinterpret it as linear. |

Wait on the producer sync_file for **every** frame, including cache hits.
Keep the DMA-BUF alive for as long as the import and key the cache by its
identity and complete layout, never by fd number. The fence orders earlier
writes. Follow the [bounded read contract](driver-design.md) for reuse.
When the GPU cannot import a tiled frame, renegotiate a supported layout
or reconnect with the original linear-only profile.

## Reproduce on a dedicated session

Choose the NVIDIA render node by PCI address. Replace the examples below.
The first two probes do not modeset or change system configuration.

```sh
make tools gpu-pair
gpu=/dev/dri/renderDN
card=/dev/dri/cardN
probe=tools/hermes-gpu-scanout-test/hermes-gpu-scanout-test
"$probe" --gpu "$gpu" --device "$card" --list-modifiers --width 2560 --height 1440
tools/hermes-import-cache-check/hermes-import-cache-check --gpu "$gpu"
```

For a controlled comparison, copy one value from **GBM single-plane ARGB8888**
into `mod`. The union printed at the end can include 10-bit-only layouts.
Keep the dimensions, GPU and format fixed. These cache checks leave the
desktop alone.

```sh
cache=tools/hermes-import-cache-check/hermes-import-cache-check
for layout in linear implicit "${mod:?set mod to an advertised ARGB8888 hex value}"; do
    "$cache" --gpu "$gpu" --modifiers "$layout"
done
```

On the dedicated test card in step 2, repeat with `--modifiers "$mod"`
and `--modifiers implicit`. Exact mode tests what the virtual driver accepts
even outside its advertised list. Compare with `--modifiers plane` to see
what the compositor could negotiate. If the exact cache test fails, isolate
GBM/EGL first. If both probes pass but KWin reports a local BO, investigate
the compositor's allocation and fallback decision before changing the encoder.

1. Compare GBM allocations with the primary plane for each required fourcc.
   A zero intersection rules out that explicit path. The proposed extras
   are a union across formats. Test the encoder before using any of them.
   Prefer the per-card [configfs](configfs.md) `scanout_modifiers` attribute
   while the test card is disabled. Leave other profiles alone.
2. On an idle, disconnected single-output card, run
   `"$probe" --gpu "$gpu" --device "$card" --modifiers plane`.
   Follow the [static pattern test](../tools/hermes-gpu-scanout-test/README.md#attach-the-glcuda-checker)
   with the [CUDA checker](../tools/hermes-egl-import-check/README.md).
   Require all rows, including bytes past 2 MiB, and real teardown.
3. Compare stock KWin with the [paired launcher](compositors.md#hermes-kms-kwin)
   using `--gpu "$gpu"` and `HERMES_KMS_PAIR_DEBUG=1`. Keep mode, client and
   motion identical. With the owner's session credential, run
   `tools/hermes-kmsctl/hermes-kmsctl --session-file "$session_file" frame --require-dmabuf --sync-file`.
   Record exporter, fourcc, modifier, GPU PCI address, KWin and driver versions.
4. Confirm the compositor's direct path separately from its GPU-copy path.
   Trace the consumer for CPU readback and upload, check moving decoded NVENC
   output, rotate buffers, change resolution, reconnect and log out. Compare
   VRAM use before and after. Keep the fallback until these tests pass.

The VM regression covers implicit import, explicit linear re-registration of
the same DMA-BUF, then a switch to local storage. On a Radeon RX 6700 XT
at 2560×1440, default EGL selection used two memory planes. The three
single-plane tiled modifiers, explicit linear and implicit allocation each
gave 117/117 current cached samples and 117/117 correct fresh imports across
three buffers. The control checks cross-process GL sampling. NVIDIA GPU
residency, compositor behavior and NVENC still require a separate hardware run.
