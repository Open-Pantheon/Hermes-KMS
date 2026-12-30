#!/usr/bin/env bash
# The optional writeback connector: composition, refusals, removal and cost.
#
# Runs in a disposable virtme-ng guest. tests/writeback compares every composed
# pixel with its own arithmetic; this loads the module with and without
# writeback=1, takes cards and the module away under running jobs, and reads
# what a 4K job costs from the writeback tracepoint.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/writeback"
CONFIG=/sys/kernel/config/hermes-kms

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/writeback\n' >&2; exit 1; }

TMP=$(mktemp -d)

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

die()
{
	printf 'FAIL: %s\n' "$*"
	exit 1
}

# load [PARAMETER...]: the module, and its cards in cards[].
load()
{
	local node

	insmod "$KO" outputs=1 initial_enabled=0 hotplug_events=0 "$@"
	cards=()
	for node in /sys/class/drm/card[0-9]*; do
		case "$(readlink "$node/device/driver" 2>/dev/null)" in
		*/hermes-kms) [[ $node == *-* ]] || cards+=("/dev/dri/${node##*/}") ;;
		esac
	done
	udevadm settle 2>/dev/null || sleep 0.2
}

modprobe drm_shmem_helper 2>/dev/null || true
modprobe configfs 2>/dev/null || true
mountpoint -q /sys/kernel/config || mount -t configfs configfs /sys/kernel/config
mountpoint -q /sys/kernel/tracing || mount -t tracefs tracefs /sys/kernel/tracing 2>/dev/null || true

printf '== off by default\n'
load devices=1
"$TEST" absent "${cards[0]}"
rmmod hermes_kms

printf '== composition\n'
load devices=2 writeback=1
"$TEST" compose "${cards[@]}"

printf '== refusals\n'
"$TEST" refuse "${cards[@]}"

printf '== cost\n'
events=/sys/kernel/tracing/events/hermes_kms/writeback
if [ -d "$events" ]; then
	printf '1\n' > "$events/enable"
	for format in XR24 XR30; do
		: > /sys/kernel/tracing/trace
		"$TEST" jobs "${cards[0]}" 3840 2160 "$format" 20
		grep -o ' writeback: .*' /sys/kernel/tracing/trace > "$TMP/$format" || true
		[ "$(grep -c 'size=3840x2160 .*error=0$' "$TMP/$format")" -eq 20 ] ||
			die "expected 20 successful jobs into $format in the trace"
		sed 's/.*duration_ns=\([0-9]*\).*/\1/' "$TMP/$format" | sort -n | awk -v f="$format" '
			{ t[NR] = $1 / 1e6 }
			END { printf "3840x2160 XR24 -> %s: median %.1f ms, longest %.1f ms\n", f, t[int((NR + 1) / 2)], t[NR] }'
	done
	printf '0\n' > "$events/enable"
else
	printf 'no event tracing in this kernel; not measured\n'
fi

printf '== the output goes off right after a job\n'
"$TEST" off "${cards[0]}"
rmmod hermes_kms

printf '== the module goes right after a job\n'
for _ in 1 2 3 4 5 6 7 8; do
	load devices=1 writeback=1
	"$TEST" leave "${cards[0]}" >/dev/null
	rmmod hermes_kms
done

printf '== a card goes under running jobs\n'
load devices=0
for i in 1 2 3 4; do
	mkdir "$CONFIG/wb$i"
	[ "$(cat "$CONFIG/wb$i/writeback")" = 0 ] || die 'writeback is on by default in configfs'
	printf '1\n' > "$CONFIG/wb$i/writeback"
	printf '1\n' > "$CONFIG/wb$i/enabled"
	! printf '0\n' 2>/dev/null > "$CONFIG/wb$i/writeback" || die 'writeback changed on a live card'
	udevadm settle 2>/dev/null || sleep 0.2
	"$TEST" loop "/dev/dri/$(cat "$CONFIG/wb$i/card")" > "$TMP/loop" 2>&1 &
	job=$!
	for _ in $(seq 100); do
		grep -q started "$TMP/loop" && break
		sleep 0.05
	done
	grep -q started "$TMP/loop" || die "no job started: $(cat "$TMP/loop")"
	sleep "0.$i"
	rmdir "$CONFIG/wb$i"
	wait "$job" || die "the producer failed: $(cat "$TMP/loop")"
done
rmmod hermes_kms

printf 'PASS: writeback connector\n'
