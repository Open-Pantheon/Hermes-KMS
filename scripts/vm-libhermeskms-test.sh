#!/usr/bin/env bash
# libhermeskms against the driver, in a disposable virtme-ng guest.
#
# Runs tests/libhermeskms against the module under test, then against the
# last driver without RELEASE_FRAME, which vm-run-tests.sh builds from git
# history into build/compat-release-frame. The same library calls must give
# held frames on the first driver and ordinary frames on the second, and
# leave no descriptor behind on either.
#
#   vm-libhermeskms-test.sh [--churn N]
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
COMPAT="$REPO/build/compat-release-frame"
TEST="$REPO/tests/libhermeskms"

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -f "$COMPAT/kernel/hermes-kms/hermes_kms.ko" ] || {
	printf 'driver without RELEASE_FRAME not built in %s (vm-run-tests.sh builds it)\n' \
		"$COMPAT" >&2
	exit 1
}
[ -x "$TEST" ] || { printf 'build it first: make tests/libhermeskms\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

uapi_of()
{
	awk '/^#define HERMES_KMS_UAPI_VERSION/ { print $3 }' \
		"$1/include/uapi/drm/hermes_kms_drm.h"
}

# run MODULE SOURCE_TREE [test args...]
run()
{
	local ko=$1 tree=$2 uapi
	shift 2

	uapi=$(uapi_of "$tree")
	printf '==> libhermeskms on the UAPI %s driver\n' "$uapi"
	insmod "$ko" devices=1 outputs=1 initial_enabled=0 hotplug_events=0
	"$TEST" --uapi "$uapi" "$@"
	timeout -k 1s 10s rmmod hermes_kms
}

compat_uapi=$(uapi_of "$COMPAT")
[ "$compat_uapi" -lt 18 ] || {
	printf 'the compatibility driver has UAPI %s; it should predate RELEASE_FRAME\n' \
		"$compat_uapi" >&2
	exit 1
}

modprobe drm_shmem_helper 2>/dev/null || true
run "$KO" "$REPO" "$@"
run "$COMPAT/kernel/hermes-kms/hermes_kms.ko" "$COMPAT" "$@"
