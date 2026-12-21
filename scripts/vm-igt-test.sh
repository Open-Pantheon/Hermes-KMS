#!/usr/bin/env bash
# Run IGT's generic KMS and DRM core tests against a Hermes-KMS card.
#
# IGT (igt-gpu-tools) is the DRM subsystem's conformance suite. Its KMS tests
# open any driver it does not know as DRIVER_ANY, so they run against
# Hermes-KMS as they would against VKMS. Every subtest's result is compared
# with tests/igt-expected.txt: a subtest that newly fails, or one that
# newly passes, shows up as a difference to review.
#
# Run inside a disposable virtme-ng guest (scripts/vm-run-tests.sh does).
# IGT_TESTS_DIR names the directory holding the IGT test binaries; the
# packaged location is used otherwise. Exits 77 (skip) without IGT.
#
#   vm-igt-test.sh [--update]
#   vm-igt-test.sh --list
#
# --update rewrites tests/igt-expected.txt from this run instead. Review the
# diff: a new FAIL is a regression to fix, not a baseline to accept.
# --list prints the IGT test programs it runs (scripts/vm-build-igt.sh builds
# those) and exits.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
BASELINE="$REPO/tests/igt-expected.txt"
UPDATE=0
LIST=0
case "${1:-}" in
--update) UPDATE=1 ;;
--list) LIST=1 ;;
"") ;;
*) printf 'usage: %s [--update | --list]\n' "$0" >&2; exit 2 ;;
esac

# Tests whose results do not depend on tight timing or on hardware Hermes-KMS
# does not have; TEST:PATTERN runs only the subtests IGT's --run-subtest
# PATTERN selects. kms_flip and kms_vblank's accuracy, query and wait subtests
# measure against the vblank clock, and a loaded CI runner makes them flaky.
# The suspend subtests would suspend the guest, which virtio-fs cannot resume.
# shellcheck disable=SC2054 # the commas belong to the subtest patterns
TESTS=(
	core_auth
	core_getversion
	core_setmaster
	kms_addfb_basic
	kms_atomic
	kms_getfb
	kms_prop_blob
	kms_properties
	kms_rmfb
	kms_setmode
	kms_vblank:invalid,crtc-id,ts-continuation-idle,ts-continuation-modeset
)
# These need the optional writeback connector, and run after the module is
# loaded again with it.
WRITEBACK_TESTS=(
	kms_writeback
)

if [ "$LIST" -eq 1 ]; then
	for entry in "${TESTS[@]}" "${WRITEBACK_TESTS[@]}"; do
		printf '%s\n' "${entry%%:*}"
	done
	exit 0
fi

igt=${IGT_TESTS_DIR:-}
if [ -z "$igt" ]; then
	for dir in /usr/libexec/igt-gpu-tools /usr/lib/igt-gpu-tools; do
		[ -x "$dir/kms_atomic" ] && igt=$dir && break
	done
fi
if [ -z "$igt" ] || [ ! -x "$igt/kms_atomic" ]; then
	printf 'IGT: SKIP (no igt-gpu-tools; set IGT_TESTS_DIR)\n'
	exit 77
fi

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }

TMP=$(mktemp -d)
cleanup()
{
	rmmod hermes_kms 2>/dev/null || true
	rm -rf -- "$TMP"
}
trap cleanup EXIT

modprobe drm_shmem_helper 2>/dev/null || true
modprobe configfs 2>/dev/null || true
# One output, connected at load: IGT's KMS tests need a connector with modes.
load()
{
	local node

	insmod "$KO" initial_enabled=1 hotplug_events=0 outputs=1 "$@"
	sleep 0.5
	card=
	for node in /sys/class/drm/card[0-9]*; do
		[ "$(basename "$(readlink "$node/device/driver" 2>/dev/null)")" = hermes-kms ] || continue
		card=/dev/dri/$(basename "$node")
		break
	done
	[ -n "$card" ] || { printf 'no Hermes-KMS card appeared\n' >&2; exit 1; }
}

# IGT makes the fences of its fence subtests with sw_sync, which a kernel
# built without CONFIG_SW_SYNC lacks; it skips them there, so they are left
# out of the comparison instead of failing it.
modprobe sw_sync 2>/dev/null || true
mountpoint -q /sys/kernel/debug || mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true
compared() { cat; }
if [ ! -e /dev/sw_sync ] && [ ! -e /sys/kernel/debug/sync/sw_sync ]; then
	[ "$UPDATE" -eq 0 ] || { printf 'record the baseline on a kernel with CONFIG_SW_SYNC\n' >&2; exit 1; }
	printf 'IGT: no sw_sync in this kernel; the fence subtests are not compared\n'
	compared() { grep -vE '^[^ ]+ [^ ]*fence[^ ]* '; }
fi

run_tests()
{
	local entry test args

	for entry in "$@"; do
		test=${entry%%:*}
		args=(--device "drm:$card")
		[ "$entry" = "$test" ] || args+=(--run-subtest "${entry#*:}")
		timeout -k 10s 300s "$igt/$test" "${args[@]}" >"$TMP/$test.log" 2>&1 || true
		# "Subtest NAME: RESULT (time)" and "Dynamic subtest NAME: RESULT (time)";
		# a dynamic subtest is named after the subtest that started it.
		awk -v test="$test" '
			/^Starting subtest: / { parent = substr($0, 19); next }
			/^(Dynamic s|S)ubtest [^:]+: [A-Z]+/ {
				dynamic = /^Dynamic/
				line = $0
				sub(/^(Dynamic s|S)ubtest /, "", line)
				name = substr(line, 1, index(line, ":") - 1)
				result = substr(line, index(line, ":") + 2)
				sub(/ .*/, "", result)
				print test, (dynamic ? parent "/" : "") name, result
			}' "$TMP/$test.log"
	done
}

load
run_tests "${TESTS[@]}" >"$TMP/unsorted.txt"
rmmod hermes_kms
load writeback=1
run_tests "${WRITEBACK_TESTS[@]}" >>"$TMP/unsorted.txt"
sort "$TMP/unsorted.txt" >"$TMP/results.txt"

if [ "$UPDATE" -eq 1 ]; then
	{
		printf '# Results of scripts/vm-igt-test.sh: test, subtest, result.\n'
		printf '# Regenerate with vm-igt-test.sh --update inside a guest; every FAIL\n'
		printf '# here is explained in docs/driver-design.md.\n'
		cat "$TMP/results.txt"
	} >"$BASELINE"
	printf 'IGT: wrote %s (%s subtests)\n' "$BASELINE" "$(wc -l <"$TMP/results.txt")"
	exit 0
fi

if ! diff -u <(grep -v '^#' "$BASELINE" | compared) <(compared <"$TMP/results.txt") \
	>"$TMP/diff.txt"; then
	printf 'IGT: results differ from %s:\n' "${BASELINE#"$REPO"/}" >&2
	cat "$TMP/diff.txt" >&2
	for entry in "${TESTS[@]}" "${WRITEBACK_TESTS[@]}"; do
		test=${entry%%:*}
		grep -qE "^[+-]$test " "$TMP/diff.txt" || continue
		printf '\n--- %s ---\n' "$test" >&2
		grep -E -A12 'CRITICAL|Subtest .*: (FAIL|CRASH|TIMEOUT)' "$TMP/$test.log" | head -60 >&2 || true
	done
	exit 1
fi
printf 'IGT: PASS (%s subtests match the recorded results)\n' "$(compared <"$TMP/results.txt" | wc -l)"
