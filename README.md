# Hermes-KMS

Hermes-KMS is a Linux DRM/KMS virtual display driver. A compositor drives
each virtual monitor like a physical display. An authorized client receives
the current framebuffer as a DMA-BUF and can import it on a GPU for capture
or encoding. The kernel exports the buffer without reading back pixels.

[Hermes](https://github.com/Open-Pantheon/Hermes) uses it as an alternative
to EVDI. Other streaming hosts, recorders and OBS Studio can use the same
[userspace interface](docs/uapi.md).

[Documentation](docs/README.md) · [Installation](docs/installation.md) ·
[Testing](docs/testing.md) · [Changelog](CHANGELOG.md)

## Build

Run these commands from the repository root with matching kernel headers.
Building the module leaves the running driver untouched.

```sh
make                # kernel module
make help           # build, test and cleanup targets
```

For the diagnostic tools and capture library, install the development
packages for libdrm, VAAPI, GBM, EGL and OpenGL, then run `make full`.
`make clean` removes local build products and keeps the reports and kernel
trees under `build/`.

### Install

See the [installation guide](docs/installation.md#install) for Arch and
CachyOS, [Fedora and Ubuntu](docs/installation.md#native-fedora-and-ubuntu-packages-041)
and [Bazzite or bootc](docs/installation.md#image-based-systems-bazzite-and-compatible-bootcostree-images).
Use [display profiles](docs/display-profiles.md) to save and restore virtual
monitors, or [configfs](docs/configfs.md) to manage cards at runtime.

## Current state

The development tree implements **UAPI v20**. The **v0.5.0** release
(2026-12-16) ships **UAPI v15**. See [the changelog](CHANGELOG.md) and the
[0.5.0 release notes](docs/releases/v0.5.0.md) for changes, package installation,
and validation limits. CI builds passed, but not all GPU/HDR, reboot and
multi-session runtime tests have been completed against the release artifacts.

| Area | Implemented behavior and validation limits |
| --- | --- |
| Capture | Session-authorized DMA-BUF and producer-fence export; end-to-end VAAPI zero-copy validated for linear XRGB8888. Other format/modifier/backend combinations need their own validation. |
| HDR | `ACQUIRE_FRAME2` carries frame-associated colour and static HDR10 metadata. Driver/VM tests cover the contract; GPU, encoder and client/display validation remains a separate integration requirement. |
| Runtime displays | Configfs creates cards with per-card modes, identity, HDR and access policy, including a `devices=0` runtime-only setup. |
| Concurrent sessions | Multi-output, independent cards and host-compatible session pools are implemented with VM regressions. Real concurrent streaming and input isolation still need product-level validation. |
| Access and brokers | Capture opens use `O_RDONLY`; private seatd services run with `SEATD_VTBOUND=0` so they do not take over the host VT. |
| NVIDIA | Current Hermes uses a CPU scanout copy with hardware conversion/encoding. See [NVIDIA scanout and capture](docs/nvidia.md) for the experimental KWin path, layout probes and NVENC validation steps. |

## Features

Each card supports up to eight independent outputs. Separate cards can serve
different compositor sessions. The driver supports fractional refresh rates,
HDR10 metadata, independent cursor capture, damage regions and optional DRM
writeback. See the [full feature list](docs/README.md#features) and
[driver design](docs/driver-design.md).

## How it works

The compositor owns the card and the capture consumer only reads frames:

1. The driver exposes a primary KMS node for the compositor and a **render node**
   (`DRIVER_RENDER`) for control/capture without taking DRM master. It provides
   no hardware rendering engine; compositor adoption depends on its backend.
2. A userspace owner opens the **render node** (never the primary node, which
   would steal DRM master and EBUSY-block the compositor), claims an output,
   and obtains an opaque session capability.
3. The compositor (KWin/GNOME) takes DRM master on the primary node, enables
   the now-connected `HERMES-1` output, and scans out the desktop into its
   framebuffer.
4. The owner hands the capability to a capture fd over an application-defined
   trusted channel. The bound fd pulls the current scanout as DMA-BUFs via
   `ACQUIRE_FRAME2` (or legacy `ACQUIRE_FRAME`); the kernel never checks an
   application or process name.
5. The consumer imports those DMA-BUFs into a real GPU for conversion/encoding
   when supported. A fallback may copy the pixels; the kernel export alone
   does not prove that the complete pipeline is zero-copy.

An earlier KWin/720p measurement was ~8 us/frame for `ACQUIRE_FRAME` versus
~180 us/frame for EVDI's CPU copy. This measures acquisition overhead, not
end-to-end streaming latency or every GPU/resolution combination.
`tests/capture-bench` measures the driver's side of capture reproducibly; see
[Local test commands](#local-test-commands).

## Using it in other projects

- [Set up Gamescope or KWin](docs/compositors.md) and choose the rendering GPU.
- [Use a virtual display in OBS Studio](docs/obs.md).
- [Write a capture client](docs/uapi.md#using-it-in-other-projects) with
  [libhermeskms](docs/libhermeskms.md) or the raw DRM interface.

## Userspace communication

The [public UAPI header](include/uapi/drm/hermes_kms_drm.h) defines the
binary interface. The [ioctl reference](docs/uapi.md#drm-ioctl-reference)
covers session authorization, frame acquisition, cursor capture and fences.
Check capabilities before enabling optional features.

## Local test commands

```sh
make check                       # userspace regression tests
make test-binaries               # compile DRM integration tests
scripts/vm-run-tests.sh --list   # list disposable guest tests
```

Read the [testing guide](docs/testing.md) before loading an experimental
module or running tests on a desktop. For a hardware check, see
[NVIDIA scanout and capture](docs/nvidia.md) and the
[HDR capture contract](docs/hdr-capture.md).

## Repository layout

| Directory | Contents |
| --- | --- |
| [kernel/hermes-kms](kernel/hermes-kms) | Kernel module and KUnit tests |
| [include/uapi](include/uapi) and [lib](lib) | Public DRM header and C capture library |
| [tools](tools) | Control CLI, GPU probes, KWin support and OBS source |
| [scripts](scripts) and [tests](tests) | Runtime helpers, VM runners and test programs |
| [packaging](packaging), [debian](debian) and [udev](udev) | Distribution packages, services and device rules |
| [docs](docs/README.md) | Guides, design notes and research |

## Roadmap

See [docs/roadmap.md](docs/roadmap.md) and [docs/driver-design.md](docs/driver-design.md).

## License

The kernel module and kernel-side sources are licensed under the **GNU General
Public License, version 2** (GPL-2.0), the license required for this out-of-tree
DRM/KMS module. See [LICENSE](LICENSE); those sources carry
`SPDX-License-Identifier: GPL-2.0`. GPL-2.0 terms apply when distributing a fork
or derivative of that kernel/module code, including the corresponding-source
obligations.

The installed public UAPI header instead carries
`GPL-2.0 WITH Linux-syscall-note`, matching the normal Linux userspace boundary.
The optional header-only session helper, libhermeskms and their userspace-only
tests carry the MIT license in [LICENSES/MIT.txt](LICENSES/MIT.txt). An independently developed
userspace project therefore does not have to become the Hermes application or
adopt its application license merely because it issues the documented ioctls,
includes the syscall-note UAPI, or reuses the MIT helper.
