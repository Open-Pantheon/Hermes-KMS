#!/usr/bin/env bash
# GET_DAMAGE: the regions a consumer reads instead of whole frames, in a
# disposable virtme-ng guest.
#
# Loads the module with HDR, so that the connector has a Colorspace property,
# then runs tests/damage: regions of one frame and of many, the limits, whole
# frames, access, session isolation, and a copy of the screen updated only
# where GET_DAMAGE says something changed.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/damage"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/damage\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=1 initial_enabled=0 hotplug_events=0 hdr_enable=1
"$TEST"
timeout -k 1s 10s rmmod hermes_kms
