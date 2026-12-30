# Hermes-KMS native Fedora packages: DKMS source + optional private seatd.
# Built with a source tarball from the exact release commit.
Name:           hermes-kms-dkms
Version:        0.5.0
Release:        1%{?dist}
Summary:        Hermes-KMS virtual display driver (DKMS source)
License:        GPL-2.0-only AND MIT
URL:            https://github.com/Open-Pantheon/Hermes-KMS
Source0:        Hermes-KMS-%{version}.tar.gz
BuildArch:      noarch

BuildRequires:  make
Requires:       dkms
Requires:       acl
Requires:       kmod
Requires:       make
Requires:       gcc
Recommends:     kernel-devel

%description
Source for the Hermes-KMS virtual DRM/KMS capture driver, registered with
DKMS to rebuild for the installed Linux kernels. Includes public UAPI headers
and read-only capture render-node access rules.

%package -n hermes-kms-seatd
Summary:        Optional private seatd brokers for Hermes-KMS sessions
Requires:       %{name} = %{version}-%{release}
Requires:       seatd
Suggests:       polkit

%description -n hermes-kms-seatd
Private seat brokers and setup helper for multiple isolated virtual DRM/KMS
sessions. Not required for standard single-session capture.

%prep
%autosetup -n Hermes-KMS
bash scripts/check-release-version.sh v%{version}

%build
# DKMS builds from the packaged sources on the target computer.

%install
make DESTDIR=%{buildroot} install-core-configs install-uapi install-broker-configs
install -dm0755 %{buildroot}/usr/src/hermes-kms-%{version}
cp -a Makefile dkms.conf include kernel \
    %{buildroot}/usr/src/hermes-kms-%{version}/

%posttrans
# A packaging operation must never load or force-unload a graphics module.
# Build for the kernels whose exact headers are available.
if command -v dkms >/dev/null 2>&1; then
    # Drop every other registered version, as make dkms-install does. When a
    # package up to 0.5.0 is replaced, its files are gone by now, and DKMS
    # refuses to touch a version whose source is missing: it can neither be
    # removed nor give way to this one. DKMS only reads dkms.conf to learn
    # which module to delete, and every release names the same one, so lend it
    # ours for the removal.
    for version in $(dkms status -m hermes-kms 2>/dev/null |
                     awk -F '[/,:]' '$1 == "hermes-kms" && $2 != "" && !seen[$2]++ { print $2 }'); do
        [ "$version" = '%{version}' ] && continue
        source="/usr/src/hermes-kms-$version"
        lent=
        if [ ! -e "$source/dkms.conf" ]; then
            lent=1
            mkdir -p "$source" &&
                sed "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"$version\"/" \
                    /usr/src/hermes-kms-%{version}/dkms.conf > "$source/dkms.conf" || :
        fi
        dkms remove -m hermes-kms -v "$version" --all || :
        if [ -n "$lent" ]; then
            rm -f "$source/dkms.conf"
            rmdir "$source" 2>/dev/null || :
        fi
    done
    if ! dkms status -m hermes-kms -v %{version} 2>/dev/null | grep -q .; then
        dkms add -m hermes-kms -v %{version} || :
    fi

    # Every kernel with headers, not only the running one: the removal above
    # took the module from all of them, and this transaction may have brought
    # a new one. --force, because a package of the same version can carry
    # other sources and DKMS would keep what it built from the old ones.
    set --
    for headers in /lib/modules/*/build/Makefile; do
        [ -e "$headers" ] || continue
        kernel="${headers%%/build/Makefile}"
        kernel="${kernel##*/}"
        if dkms build -m hermes-kms -v %{version} -k "$kernel" --force; then
            set -- "$@" -k "$kernel"
        fi
    done
    # One call for all of them: DKMS regenerates every initramfs after each.
    if [ "$#" -gt 0 ]; then
        dkms install -m hermes-kms -v %{version} "$@" --force || :
    fi

    # Ask DKMS what is really in place. dnf reports success either way, and
    # an older module that stays behind keeps its security problems.
    installed=
    missing=
    for modules in /lib/modules/*/; do
        kernel="${modules%%/}"
        kernel="${kernel##*/}"
        if dkms status -m hermes-kms -v %{version} -k "$kernel" 2>/dev/null |
           grep -q ': installed'; then
            installed="$installed $kernel"
        elif [ -e "$modules/build/Makefile" ] || [ "$kernel" = "$(uname -r)" ]; then
            missing="$missing $kernel"
        fi
    done
    if [ -n "$installed" ]; then
        echo "Hermes-KMS %{version} is installed for:$installed"
    fi
    if [ -n "$missing" ] || [ -z "$installed" ]; then
        {
            echo '**********************************************************************'
            echo "ERROR: Hermes-KMS %{version} is NOT installed for:${missing:- any kernel}"
            echo 'Only the package files are in place, not the kernel module.'
            for kernel in $missing; do
                [ -e "/lib/modules/$kernel/build/Makefile" ] ||
                    echo "  sudo dnf install kernel-devel-$kernel"
                echo "  sudo dkms install -m hermes-kms -v %{version} -k $kernel --force"
            done
            echo 'To see what went wrong: dkms status -m hermes-kms'
            echo '  and /var/lib/dkms/hermes-kms/%{version}/build/make.log'
            echo '**********************************************************************'
        } >&2
    fi
fi
if command -v udevadm >/dev/null 2>&1; then
    udevadm control --reload-rules || :
    udevadm trigger --subsystem-match=drm --action=change || :
fi
echo 'If Hermes-KMS was already loaded, reboot before testing the updated module.'

%preun
# On erase, and when another version takes over, which is the case if its
# source is already here: this is the last moment DKMS can still read ours. A
# downgrade to 0.5.0 or older depends on it, those packages cannot remove a
# version without its source. Not when a package of the same version replaces
# this one (a rebuild from a newer commit): that would delete the module
# before the incoming package has built its own.
takeover=
for source in /usr/src/hermes-kms-*/dkms.conf; do
    [ -e "$source" ] || continue
    [ "$source" = '/usr/src/hermes-kms-%{version}/dkms.conf' ] || takeover=1
done
if { [ "$1" -eq 0 ] || [ -n "$takeover" ]; } && command -v dkms >/dev/null 2>&1; then
    dkms remove -m hermes-kms -v %{version} --all || :
fi

%posttrans -n hermes-kms-seatd
if command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload || :
fi
if command -v udevadm >/dev/null 2>&1; then
    udevadm control --reload-rules || :
fi
printf '%s\n' 'Optional private seats can be configured with:' \
    '  sudo /usr/lib/hermes-kms/hermes-kms-setup configure --user auto'

%files
%license LICENSE
%doc README.md docs
/usr/src/hermes-kms-%{version}/
/usr/lib/modules-load.d/hermes-kms.conf
/usr/lib/modprobe.d/hermes-kms.conf
/usr/lib/udev/rules.d/72-hermes-kms-render-access.rules
/usr/lib/udev/rules.d/92-hermes-kms-access.rules
/usr/lib/udev/rules.d/95-hermes-kms-host-access.rules
/usr/lib/hermes-kms/hermes-kms-render-acl
/usr/bin/hermes-kms-unload
/usr/bin/hermes-kms-rebind
/usr/bin/hermes-kms-display
/usr/lib/systemd/system/hermes-kms-displays.service
/usr/include/drm/hermes_kms_drm.h
/usr/include/hermes-kms/hermes_session.h
/usr/share/licenses/hermes-kms/MIT.txt

%files -n hermes-kms-seatd
/usr/lib/udev/rules.d/72-hermes-kms-session-seats.rules
/usr/lib/hermes-kms/hermes-kms-seatd-instance
/usr/lib/hermes-kms/hermes-kms-setup
/usr/lib/systemd/system/hermes-kms-seatd@.service
/usr/share/polkit-1/actions/io.github.mroz59.hermes-kms.policy

%changelog
* Wed Dec 09 2026 MrOz59 <74338254+MrOz59@users.noreply.github.com> - 0.5.0-1
- Hermes-KMS 0.5.0 (UAPI 15).
- Remove the previous version from DKMS on upgrade.
- Security (GHSA-x7w7-h6g7-44p6): only the configured account may connect
  or disconnect outputs; capture DMA-BUFs are exported read-only.
* Mon Nov 02 2026 MrOz59 <74338254+MrOz59@users.noreply.github.com> - 0.4.1-1
- Initial native RPM packaging with DKMS driver and optional private seats.
