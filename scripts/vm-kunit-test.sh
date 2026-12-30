#!/usr/bin/env bash
# Run the module's KUnit tests (kernel/hermes-kms/hermes_kms_kunit.c).
#
# Runs in a disposable virtme-ng guest whose kernel has CONFIG_KUNIT, such as
# the one scripts/vm-build-kernel.sh builds. The tests run when the module is
# loaded. That module is a build of its own, which scripts/vm-run-tests.sh
# makes in build/kunit with HERMES_KMS_KUNIT=1.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/build/kunit/kernel/hermes-kms/hermes_kms.ko"
SUITES="hermes_kms_mode hermes_kms_damage hermes_kms_session hermes_kms_export hermes_kms_layout"

[ "$(id -u)" -eq 0 ] || { printf 'run as root inside the guest\n' >&2; exit 1; }
modprobe kunit 2>/dev/null || true
grep -q ' __kunit_test_suites_init' /proc/kallsyms || {
	printf 'this kernel has no KUnit (CONFIG_KUNIT)\n'
	exit 77
}
[ -f "$KO" ] || { printf 'module with the unit tests not built: %s\n' "$KO" >&2; exit 1; }

printf 'hermes-kunit: start\n' > /dev/kmsg
insmod "$KO" devices=0
results=$(dmesg -t | sed -n '/^hermes-kunit: start$/,$p' |
	grep -E '^ *(not )?ok |^ *# [a-z_]+: (EXPECTATION|ASSERTION)|^ *# (hermes_kms_[a-z]+|Totals): pass|^ *(Expected|[a-z].* == )' || true)
udevadm settle 2>/dev/null || true
rmmod hermes_kms

printf '%s\n' "$results"
fail=0
if grep -q 'not ok ' <<<"$results"; then
	printf 'FAIL: unit tests failed\n'
	fail=1
fi
# A suite that never ran must not pass for one that did.
for suite in $SUITES; do
	grep -qE "^ok [0-9]+ $suite\$" <<<"$results" || {
		printf 'FAIL: suite %s did not pass\n' "$suite"
		fail=1
	}
done
[ "$fail" -ne 0 ] || printf 'PASS: %s unit tests\n' "$(grep -cE '^ {4}ok ' <<<"$results")"
exit "$fail"
