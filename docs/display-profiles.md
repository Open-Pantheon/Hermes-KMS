# Displays that survive a reboot

A card made through [configfs](configfs.md) exists only in memory. It is gone
after a reboot, and with it the EDID serial, mode range and name a compositor
had learnt to recognise. `hermes-kms-display` writes those settings to a file
and builds the same card from the file later. It needs nothing but the driver
and a shell, and the packages install it with the driver.

```bash
sudo hermes-kms-display create gaming --mode 2560x1440@144 --size 597x336 \
    --user "$USER" --connected --save
sudo systemctl enable hermes-kms-displays.service
```

The first command creates the display, prints its device nodes and saves it to
`/etc/hermes-kms/displays.d/gaming.conf`. The service builds every saved
display at boot, before the display manager starts.

## Lifetimes

| The display should | Do this |
| --- | --- |
| last as long as one streaming session | Let the capture client connect an output with `SET_OUTPUT` or `hermes-kmsctl hold`. It disconnects when the client's descriptor closes. |
| last until the next reboot | `hermes-kms-display create NAME` |
| come back after every reboot | `hermes-kms-display create NAME --save`, and enable the service |

`--connected` is about something else: whether the monitor looks plugged in
from the start. Use it for a display the desktop should extend onto. Leave it
out for one a streaming host connects when a client arrives; the card is then
there at boot with its output disconnected.

## Commands

| Command | Effect |
| --- | --- |
| `create NAME [OPTIONS] [ATTRIBUTE=VALUE...]` | Creates a live display. A display the driver refuses leaves nothing behind. |
| `save NAME` | Saves the settings a live display has now, however it was created. |
| `restore [NAME...]` | Builds the named saved displays, or all of them. |
| `remove NAME` | Unplugs the live display. A saved one comes back at the next restore. |
| `forget NAME` | Deletes the saved display. A live one stays until it is removed. |
| `list` | Shows live and saved displays, with their device nodes. |
| `show NAME` | Prints a display's settings and nodes as `key=value` lines. |

`create` takes `--mode WIDTHxHEIGHT[@HZ]`, `--size WIDTHxHEIGHT` in
millimetres, `--hdr` or `--sdr`, `--user USER`, `--connected` and `--save`.
Everything else is set by attribute name, as listed in the
[attribute reference](configfs.md#attribute-reference):

```bash
sudo hermes-kms-display create wide --mode 3440x1440@165 \
    max_refresh_hz=165 'monitor_name=Ultrawide' outputs=2
```

`--from` starts from a saved display or from any file in the same format. It
copies everything except `serial_base`, so the copy is a monitor of its own.
Options and attributes on the command line apply on top of it.

## What a compositor sees

A saved display keeps every setting, including those it took from the module's
parameters. Changing `/etc/modprobe.d` later does not change it. The restored
card has the same EDID, byte for byte, and the same Hermes-KMS output name.

`cardN`, `renderDN` and the DRM connector name (`Virtual-N`) are given out in
creation order and can differ from one boot to the next. A consumer finds its
card by asking for the display by name:

```bash
hermes-kms-display show gaming | sed -n 's/^render_node=//p'
```

Whether the desktop puts the monitor back in its place depends on the
compositor. One that recognises monitors by EDID can; one that goes by
connector name may not.

`serial_base=0` asks the driver for a fresh serial every time, so a display
saved that way is a new monitor after each restore. `save` says so.

## The file

One `attribute=value` per line, with `#` starting a comment line. A value is
the rest of its line, spaces included, and is never interpreted by the shell.
The display's name is the file's name without `.conf`.

```ini
# Saved by hermes-kms-display. Attributes: docs/configfs.md
access_uid=1000
initial_enabled=1
initial_height=1440
initial_refresh_hz=144
initial_width=2560
...
```

A file written by hand can leave attributes out. They then take the driver's
defaults, and `serial_base` one derived from the name.

## Restoring

`restore` never rebuilds a live display, because a compositor may be using it.
If the display already has the saved settings, it says so and moves on. If the
file was edited since, it lists the differences and fails; `remove NAME`
followed by `restore NAME` applies them.

A file with a bad line, an unknown attribute or settings the driver refuses
costs only its own display. The others are restored, and the command and the
service report the failure (`journalctl -u hermes-kms-displays`).

The service does not load the driver. The packages do that at boot through
`/usr/lib/modules-load.d/hermes-kms.conf`; without it, the service fails and
says that the driver is missing. Stopping the service leaves its displays
alone.

`hermes-kms-unload` refuses to unload the driver while configfs displays
exist. Remove them first.

## Tests

`scripts/vm-display-profiles-test.sh` saves four displays in a guest, unloads
the module, loads it with other defaults and another card in the way, and has
the packaged service restore them. It compares EDIDs, settings and output
names, and covers edited, damaged and hostile files, partial failures and
unprivileged use.
