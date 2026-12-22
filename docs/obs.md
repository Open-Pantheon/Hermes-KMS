# OBS Studio source, and other hosts

`tools/obs-hermes-kms` is an OBS Studio plugin with one source, "Hermes-KMS
Display". It shows a virtual display, with its cursor, without copying a frame
through the CPU. It is tested with OBS 33 and compiles against OBS 30. It is
also a worked example for any other program that wants to host or capture a
Hermes-KMS display: see [Other hosts](#other-hosts).

## Installing

```sh
make obs-plugin                       # needs libobs's development files
sudo make install-obs-plugin
```

Pass `LIBDIR=/usr/lib/x86_64-linux-gnu` on Debian and Ubuntu, or whichever
directory holds `obs-plugins/` on your distribution, and restart OBS. The
packages do not include the plugin.

## Using it

The source has two modes.

**Connect a virtual display** makes OBS the owner of a display. It appears on
the desktop as another monitor, with the resolution and refresh rate from the
source's settings, for as long as the source exists. Drag windows onto it to
record them. This needs a card with a free output, and the right to connect it:
the account that the card's `control_uid` or `access_uid` names. See
[display-profiles.md](display-profiles.md) for a card that is there at every
boot:

```sh
sudo hermes-kms-display create recording --user "$USER" --save
```

**Join an existing session** captures a display that another program owns. Give
it the owner's session file, for example the one `hermes-kmsctl hold
--session-file` writes. The file has to belong to the account that runs OBS.
When the owner revokes the session the source goes dark, and it comes back once
the file holds valid credentials again.

"Card" picks the DRM node. "Automatic" takes the first that works, and skips
the cards of a private-session pool, which show on no ordinary desktop.

With "Offer HDR", the display advertises HDR10. When the desktop turns HDR on,
the source hands OBS the PQ picture, which OBS tone-maps for an SDR canvas and
keeps on an HDR one.

## Limits

- OBS has to run on the GPU that the compositor renders with, or one that can
  import its buffers. Otherwise the log says that a frame cannot be imported,
  with the format and modifier.
- Frames in half-float formats are not shown.
- One source owns or captures one display, so the source cannot be duplicated.
  Add it to other scenes as an existing source.
- The capture is not held against the compositor
  ([buffer-lifetime.md](buffer-lifetime.md)). The source copies each frame on
  the GPU as soon as it has it, which leaves the compositor's next use of that
  buffer little chance to overlap.

## Tests

`scripts/vm-obs-source-test.sh` loads the plugin into a real libobs in a guest,
draws on the display as a compositor would, and compares OBS's output with it:
eight and ten bits, the cursor, a changed mode, PQ on an HDR canvas, a revoked
session and a card that is removed. It also puts a joined display to sleep
and checks that the source stops acquiring the missing frame and resumes
on wake with the existing binding. OBS renders with Mesa's software driver
there. The import on a real GPU, and a desktop session with OBS's own window,
have not been tested.

## Other hosts

What the plugin does is what any host does, with
[libhermeskms](libhermeskms.md) and a few ioctls the library does not wrap:

1. **Find a card.** `hermeskms_open()` fails with `-ENODEV` on other drivers'
   nodes, so trying every `/dev/dri/renderD*` is safe. Skip cards whose
   `GET_IDENTITY` role is `HERMES_KMS_DEVICE_ROLE_SESSION` unless you run the
   compositor for that seat.
2. **Get a session.** To own the display, `SET_OUTPUT` on
   `hermeskms_fd()`; the output stays connected until that descriptor closes.
   To join one, `hermeskms_bind()` with the owner's credentials, received over
   a channel you trust.
3. **Follow it.** Poll with `hermeskms_wait_frame(…, 0, …)` from a render loop, or
   [subscribe to events](events.md) from an event loop.
4. **Import the frame** as a DMA-BUF with its modifier, once
   `hermeskms_frame_wait()` says that the compositor has finished drawing it.
   Copy or encode it at once, and release it.
5. **Lay the cursor over it.** `ACQUIRE_CURSOR` has the position, and the image
   when `image_sequence` moved. It is premultiplied and in the frame's own
   encoding, so blend it before any colour conversion.
6. **Convert the colour** from what `hermeskms_frame_color()` reports; see
   [hdr-capture.md](hdr-capture.md#from-frame-colour-to-bitstream).
7. **Expect it to end.** `-EACCES` is a revoked session and `-ENODEV` a removed
   card: close the device and start again from the first step.
