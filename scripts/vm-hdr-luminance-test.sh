#!/usr/bin/env bash
# The luminance in an output's EDID, in a disposable virtme-ng guest.
#
# Check that SET_OUTPUT decides what the monitor says about its luminance, that
# the card's own values come from the module or configfs, and that a card without
# HDR takes the request and says that it shows none of it.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/hdr-luminance"
CTL="$REPO/tools/hermes-kmsctl/hermes-kmsctl"
CARD=/sys/kernel/config/hermes-kms/luminance
FAIL=0

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/hdr-luminance\n' >&2; exit 1; }
[ -x "$CTL" ] || { printf 'build it first: make tools\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	[ ! -d "$CARD" ] || { printf 0 > "$CARD/enabled"; rmdir "$CARD"; } 2>/dev/null || true
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

check()
{
	if [ "$2" = "$3" ]; then
		printf 'ok: %s = %s\n' "$1" "$3"
	else
		printf 'FAIL: %s expected %s, got %s\n' "$1" "$2" "${3:-<empty>}" >&2
		FAIL=1
	fi
}

refused()
{
	if printf '%s' "$2" 2>/dev/null > "$CARD/$1"; then
		printf 'FAIL: %s took %s\n' "$1" "$2" >&2
		FAIL=1
	else
		printf 'ok: %s refuses %s\n' "$1" "$2"
	fi
}

# run WHAT CODES [MODULE OPTION...]
run()
{
	local what="$1" codes="$2"
	shift 2

	printf '\n--- %s ---\n' "$what"
	insmod "$KO" devices=1 outputs=1 initial_enabled=0 "$@"
	"$TEST" "$codes" || FAIL=1
	timeout -k 1s 10s rmmod hermes_kms
}

modprobe drm_shmem_helper 2>/dev/null || true
run "the default card, which states none" none
run "a module default" "138 138" hdr_reference_peak_nits=1000
run "a card without HDR" sdr hdr_enable=0

printf '\n--- a configfs card ---\n'
insmod "$KO" devices=0
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config
mkdir "$CARD"
refused hdr_max_luminance 99
refused hdr_max_luminance 10001
refused hdr_max_frame_average_luminance 51
refused hdr_min_luminance 1000001
printf 500 > "$CARD/hdr_max_frame_average_luminance"
refused enabled 1
printf 1000 > "$CARD/hdr_max_luminance"
printf 5 > "$CARD/hdr_min_luminance"
printf 1 > "$CARD/enabled"
refused hdr_max_luminance 400
"$TEST" "138 106 2" || FAIL=1

printf '\n--- hermes-kmsctl ---\n'
DEVICE="/dev/dri/$(cat "$CARD/card")"
held()
{
	timeout -k 1s 1s "$CTL" --device "$DEVICE" "$@" hold 1280x720@60 2>&1 || true
}
check "capability" "hdr_luminance=true" "$("$CTL" --device "$DEVICE" caps | grep '^hdr_luminance=')"
check "peak alone" "hdr_luminance=stated" "$(held --hdr-luminance 400 | grep '^hdr_luminance=')"
check "all three" "hdr_luminance=stated" \
	"$(held --hdr-luminance 1000,500,0.0005 | grep '^hdr_luminance=')"
CONTROL=/tmp/hdr-luminance.control
"$CTL" --device "$DEVICE" --control "$CONTROL" --hdr-luminance 1000 hold 1280x720@60 \
	>/tmp/hdr-luminance.log 2>&1 &
HOLDER=$!
for _ in {1..50}; do [ ! -p "$CONTROL" ] || break; sleep 0.1; done
printf 'hdr-luminance 400,200\nhdr-luminance 40\nhdr-luminance x\n' > "$CONTROL"
sleep 0.5
EDID="$(echo "/sys/class/drm/$(cat "$CARD/card")"-*/edid)"
echo detect > "${EDID%/edid}/status"
check "changed while held" "96 64" \
	"$(od -An -tu1 -j142 -N2 "$EDID" | sed 's/^ *//; s/  */ /g')"
check "changed once, refused twice" "2 1 1" \
	"$(grep -c '^hdr_luminance=stated' /tmp/hdr-luminance.log) $(grep -c 'SET_OUTPUT: ' \
	/tmp/hdr-luminance.log) $(grep -c "Invalid luminance 'x'" /tmp/hdr-luminance.log)"
kill "$HOLDER"
wait "$HOLDER" 2>/dev/null || true
for bad in '' 1000,500,0.0005,1 1000,,5 1000,500,0.00005 -5 1000,500,x; do
	check "refuses '$bad'" 2 "$("$CTL" --hdr-luminance "$bad" caps >/dev/null 2>&1; echo $?)"
done

printf 0 > "$CARD/enabled"
rmdir "$CARD"
timeout -k 1s 10s rmmod hermes_kms

[ "$FAIL" -eq 0 ] || { printf '\nRESULT: FAIL\n'; exit 1; }
printf '\nRESULT: PASS\n'
