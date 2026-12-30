#!/usr/bin/env bash
# EVENTS: one event loop over two outputs, in a disposable virtme-ng guest.
#
# Loads the module with two outputs, and with HDR so that the connectors have
# a Colorspace property, then runs tests/events: frames, the cursor, modesets
# and colour; coalescing, masks and revocation behind piled-up frames;
# disconnection and public subscriptions; close; and a configfs card removed
# under a blocked event loop.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/events"
GROUP=/sys/kernel/config/hermes-kms/events-removal

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/events\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	rmdir "$GROUP" 2>/dev/null || true
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=2 initial_enabled=0 hotplug_events=0 hdr_enable=1
"$TEST"
timeout -k 1s 10s rmmod hermes_kms
