# Upstream strategy

What of Hermes-KMS could go into Linux, in what order, and what has to be true
first. Checked against Linux 7.4 and the mailing lists in December 2026; check
again before acting on it.

## Position

Do not send the driver as it is. Do three things, in this order:

1. Contribute what upstream already wants, mostly to VKMS, IGT and KWin.
2. Get one established project to use the capture interface.
3. With that project's support, post an RFC for the interface, as small as
   possible, and let its review decide between a driver of its own and an
   extension of VKMS.

Each step is useful if the next one never happens.

## Where upstream stands

| Subject | State | Meaning for us |
| --- | --- | --- |
| VKMS configfs | In mainline: creating devices, planes, CRTCs, encoders and connectors, connector status, writeback | Runtime cards are an accepted idea. The schema is upstream's, not ours |
| VKMS configfs, more attributes | [v4 posted in April 2026][vkms-v4]: EDID, connector types, colour spaces, dynamic connectors. Not in 7.4 | Covers most of what our configfs does. Review and test it rather than compete with it |
| EVDI | [An RFC in Rust, July 2026][evdi-rfc], marked not for merge: it depends on Rust KMS bindings that are not merged. We found no review of it | The closest neighbour. It keeps EVDI's interface, where userspace pulls copies of the pixels |
| New DRM interfaces | [Need open userspace][uapi-rule] that is not a toy, is reviewed, and is ready to merge in its canonical project | The gate for `ACQUIRE_FRAME`. Our own tools do not count |

On why EVDI is not in the kernel after a decade, a DRM developer
[wrote in February 2026][nikula] that nobody is keeping it out: there is no open
userspace for it, and there has been no serious attempt. Hermes-KMS has open
userspace. What it lacks is one in a canonical project.

## What reviewers will ask

**Why not VKMS?** VKMS composes on the CPU, for tests. Hermes-KMS hands the
compositor's own buffer to an encoder without touching it, in any layout the GPU
produces. The honest follow-up is that this could be a mode of VKMS. We should
arrive with a patch that shows what that would take, not with an opinion.

**Why not a virtual output in the compositor, over PipeWire?** Where a compositor
has one, it is often the better answer. A kernel display works the same with
every compositor, with login screens and with programs that only know KMS, and it
is what gives an isolated session a card of its own.

**Why not `GETFB2`, which screen grabbers use now?** It needs DRM master or
`CAP_SYS_ADMIN`, does not say when there is a new frame or what changed in it,
and leaves the caller to guess whether the buffer is still the one on screen.
This is the strongest argument for a new interface.

**Why not a writeback connector?** It is there ([writeback.md](writeback.md)). It
copies, and only the DRM master can use it.

**Why a session token?** A render node has no owner to check, so the consumer has
to prove that the display's owner let it in. Expect this to be the hardest part
to agree on. Alternatives to have ready: a descriptor the owner creates for one
output and passes over a socket, which needs no token at all, or a DRM lease of a
capture-only kind.

**Who maintains it?** Name people, not an organization, with a record of review
in the subsystem. That record comes from step 1.

## Step 1: contributions that stand alone

| What | Where | Ready |
| --- | --- | --- |
| Review and test the VKMS configfs series, EDID and dynamic connectors above all | dri-devel | Now. Our guest tests cover the same ground |
| Cloned writeback outputs, listed as wanted in VKMS's own documentation, with an IGT test | VKMS, IGT | The driver side is written here; VKMS needs its own patch |
| Render into the display-only card's buffers with explicit modifiers | KWin | [Proposal and measurements](kwin-gpu-pairing.md); needs a patch |
| White at 943 instead of 940 when `scale` converts ten-bit RGB | FFmpeg | `scripts/vm-color-pipeline-test.sh` shows it; reduce it to one command first |
| A test pattern for a GPU import of system-memory buffers | Mesa, NVIDIA | The probe in `tools/hermes-sysmem-import-check` |

## Step 2: a real user

Candidates are Sunshine and its forks, whose KMS capture has the `GETFB2`
problems above, and the [OBS source](obs.md). One of them has to accept
libhermeskms in its canonical repository, while the driver is still outside the
kernel. That also tests whether the interface suits code we did not write.

Until then the UAPI can still change. After an RFC it cannot do so freely, so
settle these first:

- one acquire call instead of two (`acquire_frame` and `acquire_frame2`);
- no `GET_VERSION`: DRM has its own, and capability bits do the rest;
- no `insecure_legacy_unbound_access` and none of what it supports;
- release by a GPU fence, not only by an ioctl after the read has finished;
- a token or a descriptor, from the discussion above.

## Step 3: the RFC

A cover letter with the use case and the numbers, then the smallest series that
works: connector, planes, CRTC, frame acquire with fence and damage, its
documentation, and IGT tests. The cursor stream, sessions with several consumers,
holds, HDR and runtime creation follow later, each on its own merits.

Things to change on the way:

- **Licence of the UAPI header.** DRM's are MIT, so that everyone can use them.
  Ours is `GPL-2.0 WITH Linux-syscall-note`, and changing it needs every
  contributor's agreement. Ask early, while there are few.
- **Sign-offs.** None of the 70 commits that touch `kernel/` or `include/` has a
  `Signed-off-by`. A person has to review the code and certify its origin. The
  kernel's [rules for AI assistants][ai] forbid a tool to add that line, and want
  its help named in an `Assisted-by` tag; part of this history was written with
  one.
- **Compatibility code.** The ten build-time probes for older kernels stay in the
  out-of-tree version.
- **Module parameters.** There are 23. Upstream takes few; runtime configuration
  replaces most of them.
- **Names.** Nothing in the interface should name a product.
- **Tests.** Move what the guest scripts check through the UAPI into IGT. KUnit
  suites can go as they are.

## When to stop

- If VKMS can export its scanout without composing, port the capture interface to
  it and retire our KMS code.
- If compositors agree on creating virtual outputs with zero-copy capture, keep
  the driver for the cases that remain, and do not post the RFC.
- If no canonical project adopts the interface, there is no case for a kernel
  interface. The driver stays a DKMS module.

[vkms-v4]: https://lkml.iu.edu/2604.2/09349.html
[evdi-rfc]: https://lkml.iu.edu/2607.0/05376.html
[uapi-rule]: https://docs.kernel.org/gpu/drm-uapi.html#open-source-userspace-requirements
[nikula]: https://lkml.iu.edu/hypermail/linux/kernel/2602.0/04005.html
[ai]: https://docs.kernel.org/process/coding-assistants.html
