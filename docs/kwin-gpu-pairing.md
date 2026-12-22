# KWin GPU pairing for Hermes-KMS

Reviewed 2026-12-22. Keep the [KWin launcher and preload](compositors.md#kwin)
for the tested 10-bit setup. The most promising upstream change is to let the
DRM backend try a **composited primary-plane buffer allocated on the rendering
GPU** for a display-only target. Multi-card discovery needs separate attention
in libdrm.

## What KWin decides

1. **Which GPU renders the desktop.** [KWIN_RENDER_NODES][nodes] restricts
   the render nodes KWin opens. [KWIN_DRM_DEVICES][primary] can influence
   primary GPU selection through list order. Neither sets a per-card pairing.
2. **Which renderer KWin associates with a card.** [GpuManager][manager]
   builds a map keyed by device number from `drmGetDevices2()`. For a platform
   card it admits platform DRM renderers and a software device without a DRM
   device. A PCI renderer is excluded even when it renders the desktop.
   The Hermes render node serves capture ioctls. It has no rendering engine.
   The matching code is identical in v6.8.3, v6.8.4, [Plasma/6.8][stable]
   and [master][manager] at the revisions checked.
3. **Where the compositor allocates its output.** With matching renderers,
   [6.8][egl] and [master][layer] normally allocate scanout buffers through
   the KMS device's allocator. Changing the match alone would leave that
   choice in place. The [preload][preload] also redirects GBM allocation to
   the selected GPU and restores entries lost during enumeration.

In 6.8 the EGL layer also tries the no-copy path for matching, nonempty EGL
render-node names. Otherwise it tries a GPU copy, then a CPU copy limited to
`AR24` and `XR24`. A missing or software renderer rules out that GPU copy.
After [!10281][port], master routes copies through [MultiGpuSwapchain][copy].
Its CPU path still requires 8 bits per colour. The [DRM layer][layer] can
reject a missing renderer before reaching that fallback, so an unmapped
card may fail surface creation altogether.

The open [!9668][pergpu] selects a renderer per output. At [30b89af][selection]
it falls back to the primary renderer for missing or software devices, but
the [layer][mrlayer] still selects a copy when the display and render devices
differ. This revision does not provide the proposed import path.

## Probe KWin without a modeset

The optional `hermes-kwin-probe` uses the installed KWin 6.8 library. It
creates a separate `GpuManager`, opens a Hermes primary node, asks KWin for
its compatible renderer and checks the fd behind the card's GBM allocator.
It then tries composited primary buffers using the selected GPU's EGL
context and KWin's `EglSwapchain`. It imports each successful slot through
PRIME and registers and removes a private framebuffer on a non-master fd.
The probe never enables an output, commits a frame or reads the desktop.

Build with matching libkwin development headers, a C++23 compiler, Qt 6
Gui and QML, Vulkan headers, libdrm, GBM and libepoxy. Set `KWIN_INCLUDE`
if the headers are outside `/usr/include/kwin`. This target is separate
from `make full`. Run as the session user and choose the GPU by PCI address.

```sh
make kwin-probe
probe=tools/hermes-kwin-probe/hermes-kwin-probe
pair="$PWD/tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so"
card=/dev/dri/cardN
gpu=/dev/dri/renderDN

env -u LD_PRELOAD "$probe" --card "$card" --gpu "$gpu"
LD_PRELOAD="$pair" HERMES_KMS_PAIR_DEBUG=1 "$probe" --card "$card" --gpu "$gpu"
LD_PRELOAD="$pair" "$probe" --card "$card" --gpu "$gpu" --sweep
```

The default size is 2560×1440. Pass `--width` and `--height` to match the
session. With no override, the probe tries each primary format using the
whole intersection of the plane and EGL lists in EGL order. It requests
zero required alpha bits and prefers colour accuracy. It deliberately
attempts the direct path even if the pairing check failed. That separates
allocation and import failures from KWin's decision to try the path.

- **Pairing.** Compare the compatible renderer, allocator backing node and
  EGL render node. A software renderer such as `/dev/udmabuf` cannot supply
  [KWin's GPU-copy fallback](https://github.com/KDE/kwin/blob/v6.8.4/src/backends/drm/drm_egl_layer_surface.cpp#L442-L469).
- **Linear-only plane.** On a renderer match, [KWin 6.8.4 can select a dumb
  target](https://github.com/KDE/kwin/blob/v6.8.4/src/backends/drm/drm_egl_layer_surface.cpp#L386-L420)
  if every eligible layout is linear and EGL offers no renderable linear
  format. The probe models that condition as `forced-dumb=yes`. Even with
  `MultiGpuImportMode::None`, the dumb target leads to
  [CPU readback](https://github.com/KDE/kwin/blob/v6.8.4/src/backends/drm/drm_egl_layer_surface.cpp#L524-L534).
  This happens before an explicit scanout allocation can trigger the preload's
  render-only retry. The check assumes explicit modifiers are enabled.
- **Allocation and import.** `gbm=ok` means the allocator returned a buffer.
  [An EGL slot](https://github.com/KDE/kwin/blob/v6.8.4/src/opengl/eglswapchain.cpp#L80-L99)
  also requires texture import and a complete GL framebuffer. PRIME imports
  the handles. ADDFB2 checks the layout and registers the framebuffer.
- **Unadvertised layouts.** `--sweep` tries each explicit, non-external-only
  EGL modifier separately. `--test-modifier 0x...` restricts the experiment
  to one token. Both bypass the advertised list for that process only.
  `advertised=0` means KWin cannot select this candidate through the current
  explicit plane intersection. Never drop an auxiliary plane to force a pass.

Exit 0 in the default run requires a matching renderer, the requested GBM
node, no forced dumb target and at least one registered format. With either
override it only requires one successful registration. Exit 3 means the
corresponding condition failed, 2 indicates bad arguments and 1 indicates
setup failure. None of these tests exercises an atomic commit, KWin's live
surface selection, captured pixels, CUDA or the encoder.

### RX 6700 XT control

With KWin 6.8.4 and a linear-only Hermes primary plane, the stock probe
selected the software renderer `/dev/udmabuf` and used the Hermes GBM fd.
The paired probe selected `renderD128` for both. Both could register
`AR24`, `XR24`, `AR30` and `AB30` in the isolated linear experiment.
The stock run also logged permission errors opening the Hermes render node.
Three paired sweeps produced the same counts below.

| Paired sweep at 2560×1440 | Combinations passing | Observation |
| --- | ---: | --- |
| GBM allocation | 42/42 | Six formats, seven layouts each |
| KWin EGL slot | 28/42 | All `XR30` and `XB30` attempts returned `GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT` |
| PRIME | 28/42 | All buffers with an EGL slot imported |
| ADDFB2 | 16/42 | Twelve two- or three-plane layouts returned `EINVAL` |

The [Linux framebuffer check](https://github.com/torvalds/linux/blob/v7.3/drivers/gpu/drm/drm_framebuffer.c#L230-L254)
rejects data for unused planes before the driver's framebuffer creation
callback. Hermes uses the standard single-plane description for packed
RGB. A successful multi-plane EGL cache test can therefore fail ADDFB2.
The Radeon result does not predict the plane count of a particular NVIDIA
allocation. Record the returned plane count and exact modifier together.

## Earlier standalone probes

RX 6700 XT, Mesa 26.3.1, Linux 7.3.5, libdrm 2.4.134, loaded Hermes-KMS
0.4.1. These standalone probes left the host output disconnected. The
[earlier KWin scanout results](compositors.md#kwin) were on different hardware.

* Sysfs exposed one host and four session cards, all with
  `MODALIAS=platform:hermes-kms`. A two-call `drmGetDevices2()` probe
  returned three devices total (AMD, EVDI, one Hermes). With the preload
  scoped to the probe it returned seven, including all five Hermes cards.
  `drmGetDeviceFromDevId()` still returned `-ENODEV` for the four session
  cards in both runs. KWin uses that lookup on [device resume][resume].
* [libdrm][bus] uses the modalias suffix when `OF_FULLNAME` is absent.
  [Duplicate folding][fold] then merges cards sharing that identity. The
  related [libdrm issue 129][issue] concerns ACPI. Hermes has a nonempty
  name shared by several instances. A fix should group primary and render
  nodes by their actual parent device when this fallback is ambiguous.
* Without the preload, GBM on the AMD render node allocated 1920×1080
  `LINEAR` buffers with rendering and scanout flags. The probe imported each
  DMA-BUF as an EGLImage, attached it to a GL framebuffer, cleared complete
  framebuffers and called `glFinish()`. It separately tested
  `drmPrimeFDToHandle` and `drmModeAddFB2WithModifiers` on the Hermes host
  card as a non-master, then removed each framebuffer.

| Format | Desktop GL RGB bits | GLES 3 RGB bits | Hermes PRIME + AddFB2 |
| --- | --- | --- | --- |
| AR24 | 8/8/8 | 8/8/8 | Passed |
| AR30, AB30 | 10/10/10 | 10/10/10 | Passed |
| XR30 | 10/10/10 | Incomplete attachment | Passed |

Using GBM on the Hermes card also passed the desktop GL and AddFB2 checks
for these linear formats. This leaves the cost and necessity of redirecting
GBM on this machine unresolved. No atomic commit, pixel comparison, fence
timing, frame copy measurement or HDR presentation was tested here.

## Proposed upstream scope

KWin [removed general DMA-BUF import modes in !9158][removed] after some
drivers accepted AddFB but failed the later atomic test, breaking cursor
fallback. That change explicitly leaves room for a hardware-specific path
with evidence of benefit.

* Start with a known display-only target on an atomic primary plane and a
  hardware renderer. Keep cursor handling and [client direct scanout][client]
  unchanged. Avoid a global platform-to-PCI match, which would also affect
  client buffer eligibility. A missing renderer alone cannot identify a
  display-only card.
* In `DrmPipelineLayer::createSurface`, try the rendering GPU's allocator
  with the intersection of renderable and plane-advertised formats and
  explicit modifiers. Preserve the render fence and reuse
  [DrmGpu::importBuffer][import]. Try another format on render or import
  failure. Retain the existing copy path.
* If the [full atomic test][atomic] rejects the candidate, invalidate it
  and retry with the old path before failing configuration. Bound the retry
  and reset the decision on device or mode changes.
* Before proposing removal of the preload, compare stock, preload and
  patched KWin on the host and a private card. Verify actual plane format,
  HDR metadata, captured pixels, synchronization and CPU time. Include
  failed atomic tests, cursor movement, hotplug, suspend/resume and a
  physical multi-GPU control.

[nodes]: https://invent.kde.org/plasma/kwin/-/merge_requests/9551
[primary]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/compositor.cpp#L200-218
[manager]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/core/gpumanager.cpp#L131-250
[stable]: https://invent.kde.org/plasma/kwin/-/blob/278bfac9cb7366d9f7aad516dfee00348aaf753a/src/core/gpumanager.cpp#L171
[egl]: https://invent.kde.org/plasma/kwin/-/blob/v6.8.4/src/backends/drm/drm_egl_layer_surface.cpp#L419-486
[layer]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/backends/drm/drm_layer.cpp#L352-494
[preload]: ../tools/hermes-kms-gpu-pair/hermes_kms_gpu_pair.c
[port]: https://invent.kde.org/plasma/kwin/-/merge_requests/10281
[copy]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/multigpuswapchain.cpp#L367-423
[pergpu]: https://invent.kde.org/plasma/kwin/-/merge_requests/9668
[selection]: https://invent.kde.org/plasma/kwin/-/blob/30b89afae4d8935c4d56ba0669ce70b2fd309732/src/core/renderbackend.cpp#L254-264
[mrlayer]: https://invent.kde.org/plasma/kwin/-/blob/30b89afae4d8935c4d56ba0669ce70b2fd309732/src/backends/drm/drm_layer.cpp#L390-437
[resume]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/backends/drm/drm_backend.cpp#L138-157
[bus]: https://gitlab.freedesktop.org/mesa/libdrm/-/blob/92e145ce8f6aa0d22ed52e29e81845008d53c3d3/xf86drm.c#L4274-4300
[fold]: https://gitlab.freedesktop.org/mesa/libdrm/-/blob/92e145ce8f6aa0d22ed52e29e81845008d53c3d3/xf86drm.c#L4570-4585
[issue]: https://gitlab.freedesktop.org/mesa/libdrm/-/work_items/129
[removed]: https://invent.kde.org/plasma/kwin/-/merge_requests/9158
[client]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/compositor.cpp#L431-443
[import]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/backends/drm/drm_gpu.cpp#L951-1033
[atomic]: https://invent.kde.org/plasma/kwin/-/blob/cdc78f41e28fb3e2d9867499d89c27889e26af92/src/backends/drm/drm_gpu.cpp#L511-544
