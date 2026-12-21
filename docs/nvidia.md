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
the same DMA-BUF, then a switch to local storage. A Radeon RX 6700 XT control
run at 2560×1440 found 117/117 current cached samples and 117/117 correct
fresh imports across three buffers. Neither test validates live NVIDIA capture.
