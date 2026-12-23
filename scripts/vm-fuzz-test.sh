#!/usr/bin/env bash
# Random use of the whole driver at once, in a disposable virtme-ng guest.
#
# Compositors commit, clients capture, cards come and go and signals arrive, in
# no order and with some requests wrong (tests/fuzz.c). No thread may hang, the
# module must unload afterwards, and the kernel must have nothing to report,
# which vm-guest-run.sh checks. It means most on a kernel with KASAN, lockdep
# and kmemleak.
#
#   vm-fuzz-test.sh [SECONDS [SEED]]
#
# HERMES_FUZZ_SECONDS and HERMES_FUZZ_SEED do the same through
# scripts/vm-run-tests.sh.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/fuzz"
SECONDS_TO_RUN=${1:-${HERMES_FUZZ_SECONDS:-60}}
SEED=${2:-${HERMES_FUZZ_SEED:-1}}

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/fuzz\n' >&2; exit 1; }

modprobe drm_shmem_helper 2>/dev/null || true
modprobe udmabuf 2>/dev/null || true
# Its messages are for people, and thousands of sessions would fill the log.
insmod "$KO" devices=1 outputs=2 writeback=1 initial_enabled=0
dmesg -n 4
status=0
"$TEST" "$SECONDS_TO_RUN" "$SEED" || status=$?
if ! timeout -k 1s 20s rmmod hermes_kms; then
	printf 'FAIL: the module does not unload: something still holds it\n' >&2
	status=1
fi
exit "$status"
