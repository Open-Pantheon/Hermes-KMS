# Runtime virtual displays through configfs

Hermes-KMS can create DRM cards at runtime without reloading the module. This
interface is implemented on `main` and advertised by
`HERMES_KMS_CAP_DYNAMIC_DEVICES` (introduced in UAPI v12). It does not require
the Hermes application. Configfs writes require root; render-node access and
capture authorization remain separate steps.

## Create a generic display

For a runtime-only topology, load with `devices=0 session_devices=0`. These are
load-time options: if the module is already in use, configure them for the next
boot rather than unloading a live desktop card.

```bash
sudo modprobe hermes_kms devices=0 session_devices=0
mountpoint -q /sys/kernel/config || sudo mount -t configfs none /sys/kernel/config
```

The following creates a generic 1080p profile and assigns read-only render-node
access to the invoking user. Run it as that intended non-root user:

```bash
capture_uid="$(id -u)"
sudo sh -eu -s -- "$capture_uid" <<'CONFIG'
card=/sys/kernel/config/hermes-kms/recorder-1
mkdir "$card"
echo "$1" > "$card/access_uid"
echo 1920 > "$card/initial_width"
echo 1080 > "$card/initial_height"
echo 60 > "$card/initial_refresh_hz"
echo 0 > "$card/initial_enabled"
echo 1 > "$card/enabled"
cat "$card/card"
cat "$card/render_node"
CONFIG
```

`enabled=1` creates the DRM card; it does not connect the output when
`initial_enabled=0`. An owner calls `SET_OUTPUT` (or `hermes-kmsctl hold`) to
connect it and keeps that fd open. A standalone display project that does not
need the capture UAPI can instead set `initial_enabled=1` before enabling the
card, then let its compositor drive the output.

Configfs values exist in memory and disappear on reboot or group removal.
`hermes-kms-display` creates the same display in one command, saves it and
restores it at boot; see [display-profiles.md](display-profiles.md). Card and
render-node numbers are discovered after creation, not persisted identifiers.

## Attribute reference

Set configuration attributes before writing `enabled=1`. Writes while the card
is live return `EBUSY`; disable/recreate it to change its profile. Display
settings initially inherit module parameters, except for the generic identity.

| Attribute | Meaning and accepted values |
| --- | --- |
| `outputs` | 1–8 independent output pipelines on this card; default 1. |
| `role` | `general` (default), `host`, or `session`; controls published role and packaged seat policy. |
| `session_index` | 0–8; session-role cards require an unused 1–8 index. A live static pool or dynamic session card can already reserve it. |
| `access_uid` | Local UID for the packaged read-only render-node ACL and the default controller for this card. Zero means no explicit assignment. An unknown account receives no ACL. |
| `min_width`, `min_height` | Mode-envelope minima, each 64–16384; enable-time checks additionally require an EDID-encodable fallback and minima no greater than 4095. |
| `max_width`, `max_height` | Mode-envelope maxima, each 64–16384; must cover the corresponding minima and initial mode. |
| `max_refresh_hz` | 1–1000 Hz, also bounding the initial refresh. |
| `initial_width`, `initial_height` | Preferred/initial visible geometry, each 64–16384, validated against the envelope. Exact streaming modes may later be requested with `SET_OUTPUT`. |
| `initial_refresh_hz` | Initial refresh, 1–1000 Hz, within the envelope. |
| `physical_width_mm`, `physical_height_mm` | 0–2550 mm; set both or leave both 0 (undefined size). |
| `color_depth` | 8 or 10 bits per RGB primary. Automatic (0) uses ten when the card advertises HDR and eight otherwise. |
| `hdr_enable` | Boolean; adds PQ/BT.2020 HDR advertisement and connector properties. An explicit 1 requires 640×480 at 60 Hz in the mode range. An inherited 1 reads as 0 when the range excludes that mode, because the card will not advertise HDR. |
| `hdr_max_luminance`, `hdr_max_frame_average_luminance` | Peak (100–10000) and frame-average luminance (52 up to the peak) in cd/m² that the EDID of an HDR card states, or 0 for none. The default comes from `hdr_reference_peak_nits`. A session can [state its own](hdr-capture.md#luminance-of-the-monitor). |
| `hdr_min_luminance` | Minimum luminance in 0.0001 cd/m², up to a hundredth of the peak, or 0 for none. |
| `writeback` | Boolean; adds a [writeback connector](writeback.md) to each output. |
| `initial_enabled` | Boolean; initial connector connection, default inherited from the module (normally false). Distinct from card creation. |
| `non_desktop` | Boolean; mark the connector non-desktop, subject to compositor policy. |
| `manufacturer` | Three uppercase ASCII letters; generic default `VRT`. This changes EDID identity, not the DRM protocol name. |
| `monitor_name` | 1–12 printable ASCII characters; generic default `Virtual KMS`. |
| `output_prefix` | 1–20 ASCII letters, digits, hyphens or underscores; generic default `VIRTUAL-`. |
| `serial_base` | 0 through `INT_MAX - 8`. Nonzero reserves consecutive output identities/EDID serials; 0 uses automatic allocation. The initial value is derived from the configfs group name. |
| `scanout_modifiers` | Up to 15 comma-separated extra layouts with optional [format restrictions](#per-format-scanout-modifiers). A blank line clears extras. |
| `strict_modifiers` | Boolean, default 0; refuse [every other layout](#strict-layouts). |
| `enabled` | Boolean; create/remove the DRM card. Invalid or inconsistent profiles fail on enable. |
| `card` | Read-only `cardN` name while enabled; empty while disabled. |
| `render_node` | Read-only `renderDN` name while enabled; empty while disabled. |
| `device_index` | Read-only current driver index; -1 before creation/after disable. Indices can be reused. |

`serial_base` supplies both the EDID serial and the numeric suffix in the friendly
output name. Group-name-derived defaults keep a recreated profile's identity
consistent, but are not a collision-free registry. An explicit or derived serial
range that overlaps a live output fails card creation. Static cards keep their
`HERMES-` prefix; dynamic cards can be rebranded without changing any kernel code.
Always identify the driver as `hermes-kms` through `DRM_IOCTL_VERSION` before
issuing private ioctls, regardless of the configured display name.

The inherited defaults advertise ten-bit HDR on profiles that include the CTA
baseline of 640×480 at 60 Hz. Inherited HDR is skipped for ranges that exclude
that mode. The compositor controls the output's active colour state and
`ACQUIRE_FRAME2` reports that state. See [hdr-capture.md](hdr-capture.md).

## Per-format scanout modifiers

Write `scanout_modifiers` while the card is disabled. A number (decimal or
`0x` hexadecimal) advertises the modifier for all primary formats. Append
a colon and one or more fourccs joined with `+` to limit that modifier to
particular formats. The eight names are `XR24`, `AR24`, `XR30`, `AR30`, `XB30`,
`AB30`, `XB4H` and `AB4H`. Readback uses hexadecimal and the driver's format order.

For example, `0x0300000000e08014:AR24` exposes that layout only for ARGB8888.
Treat this as a syntax example. Check the chosen GPU, resolution and consumer
before using a [measured candidate](nvidia.md#four-checks-for-kwin-68).
A second modifier can have a different list. The module parameter still
takes numbers only.

- LINEAR remains available for every primary format. Omit it from the list.
  Repeated modifiers, duplicate names within a suffix, empty suffixes,
  unknown formats and `DRM_FORMAT_MOD_INVALID` are rejected. An invalid
  write leaves the entire previous profile intact.
- Layouts that keep compression data in memory planes of their own are rejected
  too: AMD DCC before GFX12, and most Intel CCS. The card could only refuse the
  buffers a compositor allocates with them. The module parameter skips them
  with a warning.
- All primary planes on the card advertise the same pairs in `IN_FORMATS`.
  The driver rejects explicit ADDFB2 requests that contradict a suffix.
  An unlisted modifier remains eligible for explicit PRIME passthrough,
  unless the card is [strict](#strict-layouts).
  The profile controls negotiation and does not restrict access to buffers.
- Cursor planes stay linear. The setting is independent of other cards and
  survives disabling and re-enabling the same configfs group.

## Strict layouts

By default a card takes layouts it doesn't list. The driver never reads the
pixels, and a compositor that can't draw into a linear buffer may send its GPU's
own layout, which keeps the frame free of copies. The frame's modifier tells the
capture consumer what it got. A consumer that can't import that layout has no
picture, though.

With `strict_modifiers=1` ADDFB2 refuses, with `EINVAL`:

- explicit modifiers other than linear and those in `scanout_modifiers`;
- imported buffers without a modifier. Only their exporter knows the layout.
  The card's own dumb buffers are linear and still accepted.

The compositor then has to choose again. Aquamarine and KWin copy the frame into
a linear buffer, and others may fail to light the output. VirGL guests always
import without a modifier. Like the profile, the setting covers the whole card
and can change only while the card is disabled. The module parameter of the same
name sets it for static cards and gives configfs cards their default.

## Private compositor cards and access policy

For a private card, set `role=session` and an unused `session_index=1..8` before
creation. The optional broker package maps that index to `hermes-kms-N` and
starts `hermes-kms-seatd@N.service`. Its socket is
`/run/hermes-kms-seatd/N/seatd.sock`. The packaged service uses
`SEATD_VTBOUND=0` so a private session does not take over the host's virtual
terminal.

`access_uid` determines who can claim an idle output when the device's
`hermes_kms_control_uid` attribute is empty. A privileged opener with
`CAP_SYS_ADMIN` in the initial user namespace can also claim it. The packaged
udev helper clears any manual controller override on a card with an explicit
`access_uid` when it processes a render-node add or change event.

The packaged broker reads the seatd socket owner separately from
`/etc/hermes-kms/session-user`. The setup helper configures a static session
pool as well as this user, so it is not a runtime-only profile manager. A custom
controller must arrange its broker/socket policy deliberately.

The kernel enforces the controller check even without the core udev/ACL helper.
Install the helper to grant the named account read access to the render node.
Open the capture node `O_RDONLY | O_CLOEXEC`. Session-role
primary nodes stay root-only and are accessed through the broker. An unassigned
dynamic general card does not automatically gain the static host's seat0 ACL.

Device ACLs control who can open a card. Session tokens control who can inspect
or capture an active output. Neither mechanism recalls DMA-BUF fds already
exported, isolates a compositor's reused buffers, nor turns a shared-UID session
pool into a security boundary. See [driver-design.md](driver-design.md#generic-session-capability).

## Teardown and checks

Stop capture and the private compositor before normal cleanup, then remove the
profile:

```bash
sudo sh -eu <<'CONFIG'
card=/sys/kernel/config/hermes-kms/recorder-1
echo 0 > "$card/enabled"
rmdir "$card"
CONFIG
```

`rmdir` on an enabled group also hot-unplugs the card. Open DRM descriptors may
survive removal and return `ENODEV`; close them rather than reusing them for a
new card with a recycled node number. Existing configfs groups hold a module
reference, so remove all groups before unloading the module.

`scripts/vm-configfs-test.sh` exercises profiles, identity, role/index mapping,
access policy, runtime-only topology and teardown in a disposable VM. See
[the upstream configfs/VKMS references](references.md#kernel-and-buffer-contracts)
for the underlying mechanism; Hermes-KMS attributes are defined in
[`hermes_kms_configfs.c`](../kernel/hermes-kms/hermes_kms_configfs.c).
