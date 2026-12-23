#!/usr/bin/env bash
# Modes the driver must refuse, in a disposable virtme-ng guest.
#
# The vblank timer runs at the mode's rate, and a DRM master can make up any
# timings. Check that those whose frame overflows DRM's arithmetic are refused,
# with the ones that are out of range or that nothing uses, and that ordinary
# modes up to both ends of the range are not.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/mode-limits"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/mode-limits\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=1 initial_enabled=0 hotplug_events=0
"$TEST"
timeout -k 1s 10s rmmod hermes_kms
