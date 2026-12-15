#!/usr/bin/env bash
# Hermes-KMS session isolation and revocation test.
#
# Runs tests/session-isolation in a disposable virtme-ng guest, against two
# cards with two outputs each, plus a configfs card it creates and removes
# underneath a running capture. scripts/hermes-session-lifecycle.c covers
# rotation and revocation on one output; this covers what a session must not
# reach (other outputs, other cards, the next session, a forged token) and
# runs every session operation at once from several threads, which is what a
# kernel with KASAN and lockdep needs to see.
#
#   vm-session-isolation-test.sh [--stress-seconds N] [--phase NAME]...
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/session-isolation"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/session-isolation\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	rmdir /sys/kernel/config/hermes-kms/session-isolation 2>/dev/null || true
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config
modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=2 outputs=2 initial_enabled=0 hotplug_events=0

"$TEST" "$@"
