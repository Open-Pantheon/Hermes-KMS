#!/usr/bin/env bash
# Flip and vblank events across mode changes, in a disposable virtme-ng guest.
#
# First check variable refresh, idle waits, capture timing and fixed restoration.
# Then run tests/flip-events with flips submitted at random points
# of a frame just before another refresh rate, another size, or the output going
# off and on, alone, with an event queued far ahead, and with a consumer holding
# the frame. Each must get one event, and the new mode must run at its rate.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/flip-events"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/flip-events\n' >&2; exit 1; }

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
