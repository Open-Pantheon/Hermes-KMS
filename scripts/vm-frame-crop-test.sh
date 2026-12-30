#!/usr/bin/env bash
# Outputs that show a part of a larger framebuffer, in a disposable virtme-ng
# guest.
#
# Check that ACQUIRE_FRAME2 says which part each of two outputs shows of the one
# framebuffer they share, also after panning.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/frame-crop"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/frame-crop\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=2 initial_enabled=0
"$TEST"
timeout -k 1s 10s rmmod hermes_kms
