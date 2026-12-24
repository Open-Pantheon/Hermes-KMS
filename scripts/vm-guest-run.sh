#!/usr/bin/env bash
# Run one disposable-guest test and check the kernel log it leaves behind.
#
# scripts/vm-run-tests.sh boots a virtme-ng guest per test and runs this
# script inside it. A test that passes while the kernel printed a warning,
# a lockdep report or a sanitizer report has still found a bug, so the
# result is a failure. kmemleak, when the kernel has it, is scanned after
# the test, which has unloaded the module by then.
#
#   vm-guest-run.sh LOG_DIR TEST_SCRIPT [ARGS...]
#
# Exit status: the test's own on failure, 0 when it passed with a clean
# kernel log, 125 when it passed but the kernel complained.
set -uo pipefail

# virtme-ng relays the guest's stdout and stderr separately: stderr arrives
# out of order, and the first lines written can be lost. One stream keeps a
# test's FAIL lines where they happened.
exec 2>&1

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
log_dir=$1
shift
name=$(basename "$1" .sh)
name=${name#vm-}
name=${name%-test}

[ "$(id -u)" -eq 0 ] || { printf 'run inside the guest as root\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }

# Some tests reload the module through modprobe (hermes-kms-rebind), which
# would find a Hermes-KMS installed on the host. vm-run-tests.sh gives the
# guest a throwaway overlay over /lib/modules, so the module under test can
# take that one's place there. Without it a test could pass on the installed
# module, so a failure here, such as a full overlay, ends the test.
moddir=/lib/modules/$(uname -r)
if [ -d "$moddir" ]; then
	find "$moddir" -name 'hermes_kms.ko*' -delete || exit 1
fi
install -Dm0644 "$REPO/kernel/hermes-kms/hermes_kms.ko" "$moddir/extra/hermes_kms.ko" || exit 1
depmod -a || exit 1

# A systemd guest also starts the brokers a host with Hermes-KMS installed
# has enabled. They belong to that installation, not to the code under test.
if [ -d /run/systemd/system ]; then
	systemctl stop 'hermes-kms-seatd@*.service' 2>/dev/null || true
	rm -rf /run/hermes-kms-seatd
fi

kmemleak=/sys/kernel/debug/kmemleak
[ -w "$kmemleak" ] || kmemleak=

kmemleak_scan()
{
	# kmemleak reports an object only once it has stayed unreferenced
	# through two scans after reaching the minimum age of five seconds.
	echo scan > "$kmemleak"
	sleep 6
	echo scan > "$kmemleak"
}

# What the kernel printed or leaked while it booted is not the test's doing.
if [ -n "$kmemleak" ]; then
	kmemleak_scan
	echo clear > "$kmemleak"
fi
# Tests search the kernel log themselves too. Some machines warn while booting,
# about a CPU vulnerability for one, so start each test with an empty log.
dmesg > "$log_dir/$name.boot"
dmesg -C
printf 'hermes-vm-test: start %s\n' "$name" > /dev/kmsg
taint_before=$(cat /proc/sys/kernel/tainted)

timeout -k 10s "${HERMES_VM_TEST_TIMEOUT:-600}" bash "$@"
status=$?

[ -z "$kmemleak" ] || kmemleak_scan

dmesg > "$log_dir/$name.dmesg"
report=$(grep -E \
	-e 'WARNING:|BUG:|Oops|general protection fault|Kernel panic' \
	-e 'KASAN:|UBSAN:|KFENCE:|KCSAN:' \
	-e 'possible circular locking|possible recursive locking|inconsistent lock state' \
	-e 'suspicious RCU usage|lock held when returning|bad unlock balance' \
	-e 'refcount_t:|list_(add|del) corruption|use-after-free' \
	-e 'INFO: task .* blocked for more than|soft lockup|hard LOCKUP' "$log_dir/$name.dmesg" || true)
# What the log has dropped may have been a report too.
if ! grep -q "hermes-vm-test: start $name\$" "$log_dir/$name.dmesg"; then
	report+=$'\n'"the kernel log overflowed: boot with a larger log_buf_len"
fi

if [ -n "$kmemleak" ]; then
	# The module is unloaded by now, so a backtrace through it shows bare
	# addresses: every object leaked since the test began counts.
	cat "$kmemleak" > "$log_dir/$name.kmemleak"
	leaks=$(grep -c '^unreferenced object' "$log_dir/$name.kmemleak")
	if [ "$leaks" -gt 0 ]; then
		report+=$'\n'"kmemleak: $leaks objects leaked during the test (see $name.kmemleak)"
	fi
fi

# W: a warning, D: an oops, B: a bad page or KASAN report. Not L (soft
# lockup): sw_sync sets it on every fence it creates, IGT's fence subtests use
# it, and a real soft lockup prints a "BUG: soft lockup", caught above.
taint_after=$(cat /proc/sys/kernel/tainted)
new_taint=$((taint_after & ~taint_before & (512 | 128 | 32)))
if [ "$new_taint" -ne 0 ]; then
	report+=$'\n'"kernel taint gained $new_taint during the test"
fi

if [ -n "${report//[[:space:]]/}" ]; then
	printf '### the kernel reported problems during %s:\n%s\n' "$name" "$report" >&2
	[ "$status" -ne 0 ] || status=125
fi
exit "$status"
