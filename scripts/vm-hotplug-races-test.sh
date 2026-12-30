#!/usr/bin/env bash
# Compositors that are faster than the driver, in a disposable virtme-ng guest.
#
# Check that the first frame of a session is not lost, however soon after the
# connector reads connected it is committed, and that a card can be removed while
# its compositor closes it without a word from the kernel.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/hotplug-races"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/hotplug-races\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

mountpoint -q /sys/kernel/config || mount -t configfs configfs /sys/kernel/config
modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=0
"$TEST"
timeout -k 1s 10s rmmod hermes_kms
