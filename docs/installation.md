# Build and installation

Run the commands from the repository root. Use `make help` to list build
and cleanup targets. The [testing guide](testing.md) covers loading a module
in a guest and checking the capture path.

## Build

Install matching kernel headers first. The default target builds only the
kernel module and therefore does not require the optional diagnostic-tool
libraries:

```bash
make
```

To build the module and every diagnostic userspace tool, install the libdrm,
VAAPI, GBM, EGL and OpenGL development packages, then run:

```bash
make full
```

Remove the local build products with the following command. It keeps VM
logs, reports and custom kernel trees in `build/`.

```bash
make clean
```

The userspace regression checks run without loading the driver — no kernel
build, no root and no hardware — and are what CI runs on every push:

```bash
make check
make test-binaries
```

That covers `check-uapi` (public struct sizes, alignment-sensitive offsets and
encoded ioctl values, so a newly compiled 32-bit client sees the same ABI as a
64-bit one), `check-session` (the file-backed CLI credential transport),
`check-edid` (the generated EDID bytes, both block checksums and the published
EDID length) and `check-edid-conformity` (the same bytes through a real
parser). Each can also be run on its own. `check-uapi` and `check-session` need
libdrm's pkg-config metadata, and both SKIP their 32-bit half when no multilib
compiler is available; `check-edid-conformity` SKIPs cleanly when `edid-decode`
(v4l-utils) is not installed.

`test-binaries` compiles the DRM integration tests without running them.
`check-hdr-build` also builds the HDR metadata tool.
CI also builds the optional tools, checks staged installation and packaged
configuration, and compiles the module against Arch rolling, Ubuntu LTS and
Fedora headers. These build checks do not exercise a loaded driver, compositor
or hardware encoder. The [runtime tests](testing.md) belong in a disposable VM or
explicitly prepared test host.

## Install

The Arch/CachyOS build produces a DKMS package with the host access policy and
an optional `seatd` package for private session cards:

```bash
makepkg -s
sudo pacman -U ./hermes-kms-dkms-git-*.pkg.tar.zst
```

The default load creates one seat0 host card. Its render node remains owned by
root and gets a read-only logind `uaccess` ACL for the active local desktop
user. Hermes-KMS control and capture ioctls work through an `O_RDONLY` fd. The
restricted open mode is intentional: Chromium/Electron probe candidate GPUs
with `O_RDWR`, so they skip this capture-only render node instead of selecting
it as the system's renderer. Upgrade capture consumers with this policy (older
clients that still open Hermes-KMS with `O_RDWR` receive `EACCES`).

Once you configure a Hermes account, the udev helper writes its UID to
`hermes_kms_control_uid`. Only that account or a privileged opener can claim
an idle output. An existing owner keeps control when the configured account
changes. Capture through the owner's session token is unaffected. Without a
configured controller or a configfs `access_uid`, any opener can claim an
idle output.

For a private pool, install the optional broker package and configure the intended
consumer. The setup helper stores that UID and grants it only the private
read-only render-node ACLs, without udev's deprecated non-system `OWNER`
assignment:

```bash
sudo pacman -U ./hermes-kms-seatd-git-*.pkg.tar.zst
sudo /usr/lib/hermes-kms/hermes-kms-setup configure --user auto
```

The split packages are `hermes-kms-dkms-git` (module, core runtime policy and
public headers) and `hermes-kms-seatd-git` (private brokers and setup helper).
The `-git` PKGBUILD fetches the default branch; it does not pin a release tag.
Build optional diagnostic tools separately with `make tools`; the packages do
not install the `hermes-kmsctl` executable. If the helper is missing, check
`pacman -Q hermes-kms-seatd-git` and install the broker package above.

### Native Fedora and Ubuntu packages (0.4.1+)

The release also builds **native Fedora RPM** and **Ubuntu/Debian DEB**
packages. Each distribution has a DKMS core package
(`hermes-kms-dkms`) and an optional private-session broker
(`hermes-kms-seatd`), plus the optional, architecture-specific
`hermes-kms-compositor` (KWin GPU pairing, and Hyprland in the development tree,
see [compositors on Hermes-KMS cards](compositors.md)). Package versions and
UAPI match the Arch release;
neither host Hermes nor libvirtualhid is a dependency of the driver package.

On Ubuntu/Debian, install the attached `.deb` files using `apt`:

```bash
sudo apt install ./hermes-kms-dkms_0.5.0-1_all.deb
# Optional isolated session brokers:
sudo apt install ./hermes-kms-seatd_0.5.0-1_all.deb
```

On **mutable** Fedora Workstation, use the RPMs matching your Fedora release:

```bash
sudo dnf install ./hermes-kms-dkms-0.5.0-1.fc44.noarch.rpm
# Optional isolated session brokers:
sudo dnf install ./hermes-kms-seatd-0.5.0-1.fc44.noarch.rpm
```

Install kernel headers/devel files **matching the target kernel** before the
DKMS build. Confirm `dkms status -m hermes-kms` reports the module installed
for that kernel and reboot after upgrading an already loaded driver. Missing
headers, module signing under Secure Boot and package installation are separate
checks. On Bazzite/bootc or other immutable images, use the image-based method
below rather than a normal RPM/DKMS install.

The package inventory, checksums, versioning, install gates and intended
integration contract for a Hermes ecosystem installer are documented in
[docs/installer-contract.md](installer-contract.md). `make tools` builds
optional diagnostics; the native DKMS packages do not bundle `hermes-kmsctl`.

For a source installation, `sudo make dkms-install` installs the core policy.
Use `sudo make INSTALL_BROKER=1 dkms-install` to install the optional private-seat
helper. If an older module topology is already loaded, the helper saves the new
configuration and asks for one reboot instead of forcibly unloading a card a
compositor may hold.
If you installed the temporary `99-hermes-kms-uaccess.rules` workaround from
issue #6, remove it; it matches private render nodes too and would override
their restricted access policy.

### Image-based systems (Bazzite and compatible bootc/ostree images)

The repository provides a build-time image integration instead of a runtime
DKMS workflow for a read-only `/usr`. Distribution-specific mechanisms such as
akmods are separate integrations; the Containerfile is a Bazzite/Fedora example,
not a universal Silverblue or SteamOS installer.

`packaging/bazzite/Containerfile` does that: it compiles `hermes_kms.ko` against
the image's kernel and installs it to `/usr/lib/modules/<kver>/extra`, which is
where akmods and the ublue-os kmod images put theirs.

```bash
podman build -t localhost/bazzite-hermes:latest -f packaging/bazzite/Containerfile .
sudo bootc switch --transport containers-storage localhost/bazzite-hermes:latest
```

Build from the image the machine already runs: `rpm-ostree status` names it, for
example `ghcr.io/ublue-os/bazzite:stable`. The Containerfile defaults to
`ghcr.io/ublue-os/bazzite:latest`; pass `--build-arg BASE_TAG=…`, and
`--build-arg BASE_IMAGE=…` for another variant such as
`ghcr.io/ublue-os/bazzite-gnome`, to match it.

Run the build and switch with access to the same Podman image store (for example,
use `sudo podman build` if `sudo bootc` cannot see a rootless build). Reboot into
the new image and the module autoloads. Rebuild and redeploy the derived image
for kernel updates; publishing it once does not automatically track base-image
changes. See the [bootc references](references.md#installation).

**Packages layered with `rpm-ostree install` do not carry over.** `bootc switch`
deploys the image exactly as built, so a Hermes installed that way is gone after
the reboot, without a warning. Layer it again on the new image and reboot once
more:

```bash
rpm-ostree install ./hermes-*.rpm
```

Hermes opens the driver's render node through the udev `uaccess` rule, which
grants it to the user logged in at the machine. Until someone logs in to the
desktop, Hermes reports Hermes-KMS as unavailable; a machine meant to stream
from boot needs automatic login.

The Containerfile defaults to `WITH_SEAT_BROKER=1`; pass
`--build-arg WITH_SEAT_BROKER=0` for core-only installation. After a broker-enabled
installation, run the same setup helper to configure the private pool.

**Secure Boot.** If the target enforces trusted module signatures, an unsigned
module will not load. Enroll a signing certificate through the distribution's
supported workflow, then pass its matching key and certificate to the build:

```bash
podman build \
  --no-cache \
  --secret id=module_sign_key,src=/path/to/MOK.priv \
  --secret id=module_sign_cert,src=/path/to/MOK.der \
  -t localhost/bazzite-hermes:latest -f packaging/bazzite/Containerfile .
```

Both secrets are required together. They are mounted only in the discarded
build stage and are never copied into the build context or final image.

Alternatively, disable Secure Boot in firmware. Signing alone does not enroll
the certificate; see the [kernel module-signing reference](references.md#installation).

The two Makefile targets behind it work for any image build, not only Bazzite:

```bash
make modules KERNELRELEASE=<kver> KDIR=/usr/lib/modules/<kver>/build
make modules-install install-configs KERNELRELEASE=<kver> DESTDIR=/
```

`modules-install` places the module and runs `depmod`; `install-configs` adds the
module options, the autoload entry, the session-seat udev rule and the seatd
helper under `/usr`, so they survive on a read-only root. On a staging `DESTDIR`
with no full module tree `depmod` is skipped with a note rather than failing —
run `depmod -a <kver>` on the target in that case.
