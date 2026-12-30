#!/usr/bin/env bash
# Upgrade, reinstall, downgrade and erase the driver RPM, starting from the
# released ones, and check which module DKMS leaves on disk each time.
#
#   tests/rpm-upgrade.sh <hermes-kms-dkms RPM to test> [directory with old RPMs]
#
# Needs root, dkms, kernel-devel and the RPM's other dependencies in a
# container nobody else uses: it installs packages and replaces uname. No
# module is loaded. Old RPMs that are not in the directory are downloaded.
set -euo pipefail

if [ "$(id -u)" -ne 0 ] || { [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; }; then
    echo 'run this as root in a disposable Fedora container' >&2
    exit 2
fi

new_rpm=$(realpath "$1")
old_dir=$(realpath "${2:-$(mktemp -d)}")
new=$(rpm -qp --qf '%{VERSION}' "$new_rpm")
log=$(mktemp)
failures=0

old_rpm() {
    local name="hermes-kms-dkms-$1-1.fc44.noarch.rpm" sum
    case "$1" in
        0.4.1) sum=bd029fe6eefee23c0937f62697aacc485c5415ce0b78a078e84181b8f1d43e45 ;;
        0.5.0) sum=079e3039172e3ffcc8e79070d58bf80cf58bdf3555459abadf6fc64b251aecf5 ;;
    esac
    [ -e "$old_dir/$name" ] ||
        curl -fsSL --retry 3 -o "$old_dir/$name" \
            "https://github.com/Open-Pantheon/Hermes-KMS/releases/download/v$1/$name"
    echo "$sum  $old_dir/$name" | sha256sum --check --quiet >&2
    echo "$old_dir/$name"
}
rpm_041=$(old_rpm 0.4.1)
rpm_050=$(old_rpm 0.5.0)

# A container sees the host's kernel. Name one whose headers are here, and
# add a second one: Fedora keeps three installed.
headers=$(find /usr/src/kernels -mindepth 1 -maxdepth 1 -type d | sort -V | tail -1)
running=${headers##*/}
other=$(sed -E 's/^([0-9]+\.[0-9]+)\.[0-9]+/\1.0/' <<<"$running")
arch=$(uname -m)
real_uname=$(mktemp -p /usr/bin uname.XXXXXX)
cp /usr/bin/uname "$real_uname"
chmod 0755 "$real_uname"
rm /usr/bin/uname
cat > /usr/bin/uname <<EOF
#!/bin/sh
[ "\$*" = -r ] && { echo '$running'; exit; }
exec $real_uname "\$@"
EOF
chmod 0755 /usr/bin/uname
cp -a "$headers" "/usr/src/kernels/$other"
grep -rlF "$running" "/usr/src/kernels/$other/include/generated/utsrelease.h" \
    "/usr/src/kernels/$other/include/config/kernel.release" |
    xargs sed -i "s/$running/$other/"
for kernel in "$running" "$other"; do
    mkdir -p "/lib/modules/$kernel"
    ln -sfn "/usr/src/kernels/$kernel" "/lib/modules/$kernel/build"
    touch "/lib/modules/$kernel/modules.order" "/lib/modules/$kernel/modules.builtin"
done

fail() { echo "  FAIL: $*"; failures=$((failures + 1)); }
ok() { echo "  ok: $*"; }
modules_of() { find "/lib/modules/$1/" -name 'hermes_kms.ko*'; }
status() { dkms status -m hermes-kms 2>/dev/null | grep '^hermes-kms' | sort; }
# The packages are not signed, which rpm refuses since Fedora 45.
install_rpm() {
    rpm -U --nosignature --oldpackage --replacepkgs --replacefiles "$@" > "$log" 2>&1 ||
        fail "rpm -U: $(tail -3 "$log")"
}

# only VERSION KERNEL...: DKMS knows this version alone, it is installed for
# exactly these kernels, and the files on disk are what it built.
only() {
    local version=$1 kernel expected='' file count
    shift
    for kernel in "$@"; do
        expected+="hermes-kms/$version, $kernel, $arch: installed"$'\n'
    done
    expected=$(sort <<<"${expected%$'\n'}")
    if [ "$(status)" = "$expected" ]; then
        ok "DKMS has only $version, installed for $# kernel(s)"
    else
        fail "expected $version for: $*; DKMS says:"$'\n'"$(status)"
    fi
    for kernel in "$running" "$other"; do
        count=$(modules_of "$kernel" | wc -l)
        case " $* " in
            *" $kernel "*)
                file=$(modules_of "$kernel" | head -1)
                if [ "$count" -ne 1 ]; then
                    fail "$count modules on disk for $kernel"
                elif ! cmp -s "$file" "/var/lib/dkms/hermes-kms/$version/$kernel/$arch/module/${file##*/}"; then
                    fail "the module on disk for $kernel is not the one built from $version"
                fi ;;
            *) [ "$count" -eq 0 ] || fail "a module stayed behind for $kernel" ;;
        esac
    done
    [ ! -e /var/lib/dkms/hermes-kms/original_module ] || fail 'an older module was archived as the original'
    [ "$(echo /usr/src/hermes-kms-*)" = "/usr/src/hermes-kms-$version" ] ||
        fail "sources: $(echo /usr/src/hermes-kms-*)"
}

says() { if grep -qF -- "$1" "$log"; then ok "says: $1"; else fail "does not say: $1"; fi; }
quiet() { if grep -qF 'ERROR: Hermes-KMS' "$log"; then fail 'reports an error'; else ok 'reports no error'; fi; }

erase() {
    rpm -e hermes-kms-dkms > "$log" 2>&1 || fail "rpm -e: $(tail -3 "$log")"
    if [ -n "$(status)$(modules_of "$running")$(modules_of "$other")" ] ||
       compgen -G '/usr/src/hermes-kms-*' >/dev/null || [ -e /var/lib/dkms/hermes-kms ]; then
        fail "left behind after erase: $(status) $(ls -d /usr/src/hermes-kms-* /var/lib/dkms/hermes-kms/* 2>/dev/null)"
    else
        ok 'erase leaves nothing behind'
    fi
}

echo "testing $new on $(. /etc/os-release && echo "$PRETTY_NAME"), $(rpm -q dkms), kernels $running $other"

echo '== 0.4.1, installed for both kernels, to the new package'
install_rpm "$rpm_041"
dkms install -m hermes-kms -v 0.4.1 -k "$other" >/dev/null 2>&1 || :
only 0.4.1 "$running" "$other"
install_rpm "$new_rpm"
only "$new" "$running" "$other"
quiet
erase

echo '== a system the 0.5.0 package left on 0.4.1 (issue #44)'
install_rpm "$rpm_041"
install_rpm "$rpm_050"
if status | grep -q '^hermes-kms/0.4.1: broken'; then ok 'reproduced'; else echo "  not reproduced with this DKMS: $(status)"; fi
install_rpm "$new_rpm"
only "$new" "$running" "$other"
quiet

echo '== the same version again, with other sources'
driver="/usr/src/hermes-kms-$new/kernel/hermes-kms/hermes_kms_drv.c"
[ -f "$driver" ] || { echo "missing packaged source: $driver" >&2; exit 1; }
echo 'MODULE_INFO(rpm_upgrade_test, "older sources");' >> "$driver"
dkms build -m hermes-kms -v "$new" -k "$running" --force >/dev/null 2>&1 || :
dkms install -m hermes-kms -v "$new" -k "$running" --force >/dev/null 2>&1 || :
marker() { modinfo -F rpm_upgrade_test "$(modules_of "$running" | head -1)"; }
[ "$(marker)" = 'older sources' ] || fail 'the test could not install its marked module'
install_rpm "$new_rpm"
if [ -z "$(marker)" ]; then ok 'the module was built again'; else fail 'the module is still the one from the older sources'; fi
only "$new" "$running" "$other"

echo '== back to 0.4.1'
install_rpm "$rpm_041"
only 0.4.1 "$running"
erase

echo '== no headers for the running kernel'
install_rpm "$rpm_041"
mv "/lib/modules/$running/build" "/lib/modules/$running/build.off"
install_rpm "$new_rpm"
only "$new" "$other"
says "ERROR: Hermes-KMS $new is NOT installed for: $running"
says "sudo dnf install kernel-devel-$running"
mv "/lib/modules/$running/build.off" "/lib/modules/$running/build"
command=$(grep -o "dkms install -m hermes-kms .*" "$log" | grep -F "$running" | head -1) || :
bash -c "$command" >/dev/null 2>&1 || fail "the suggested command failed: $command"
only "$new" "$running" "$other"
erase

echo '== a kernel the module does not build for'
install_rpm "$rpm_041"
rm "/lib/modules/$other/build"
mkdir "/lib/modules/$other/build"
printf '%%:\n\tfalse\n' > "/lib/modules/$other/build/Makefile"
install_rpm "$new_rpm"
only "$new" "$running"
says "ERROR: Hermes-KMS $new is NOT installed for: $other"
erase

echo
if [ "$failures" -ne 0 ]; then
    echo "rpm-upgrade: FAIL ($failures)"
    exit 1
fi
echo 'rpm-upgrade: PASS'
