#!/usr/bin/env bash
# The tracepoints tell the same story as the driver's own counters.
#
# Runs in a disposable virtme-ng guest. It records every hermes_kms event while
# tests/libhermeskms and tests/session-isolation capture, hold, expire and
# revoke, then compares the events with GET_METRICS and checks that no session
# token got into the trace.
set -euo pipefail
export LC_ALL=C

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
CTL="$REPO/tools/hermes-kmsctl/hermes-kmsctl"
TRACEFS=/sys/kernel/tracing
EVENTS="buffer_export buffer_release frame_acquire frame_commit output_hotplug
session_create session_revoke vblank_overrun writeback"
FAIL=0
HOLD_PID=

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
for tool in "$CTL" "$REPO/tests/libhermeskms" "$REPO/tests/session-isolation"; do
	[ -x "$tool" ] || { printf 'not built: %s\n' "$tool" >&2; exit 1; }
done
[ -d "$TRACEFS/events" ] || mount -t tracefs none "$TRACEFS" 2>/dev/null || true
[ -d "$TRACEFS/events" ] || { printf 'this kernel has no event tracing\n'; exit 77; }

TMP=$(mktemp -d)

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	[ -z "$HOLD_PID" ] || kill "$HOLD_PID" 2>/dev/null || true
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

check()
{
	if [ "$3" = "$2" ]; then
		printf 'ok: %s = %s\n' "$1" "$2"
	else
		printf 'FAIL: %s: expected %s, got %s\n' "$1" "$2" "$3"
		FAIL=1
	fi
}

seen()
{
	if [ "$2" -gt 0 ]; then
		printf 'ok: %s: %s\n' "$1" "$2"
	else
		printf 'FAIL: %s: never\n' "$1"
		FAIL=1
	fi
}

# count EVENT [PATTERN]: the recorded events whose text matches.
count()
{
	grep " $1: " "$TMP/trace" | grep -cE -- "${2:-.}" || true
}

metric()
{
	sed -n "s/^$1=//p" "$TMP/metrics"
}

start_trace()
{
	echo 0 > "$TRACEFS/tracing_on"
	: > "$TRACEFS/trace"
	echo 16384 > "$TRACEFS/buffer_size_kb"
	echo 1 > "$TRACEFS/events/hermes_kms/enable"
	echo 1 > "$TRACEFS/tracing_on"
}

stop_trace()
{
	echo 0 > "$TRACEFS/tracing_on"
	cat "$TRACEFS/trace" > "$TMP/trace"
	check 'lost events' 0 "$(awk '/^(overrun|dropped events)/ { n += $NF } END { print n + 0 }' \
		"$TRACEFS"/per_cpu/cpu*/stats)"
}

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=1 initial_enabled=0 hotplug_events=0
# shellcheck disable=SC2086
check 'events' "$(echo $EVENTS)" \
	"$(find "$TRACEFS/events/hermes_kms" -mindepth 1 -type d -printf '%f\n' | sort | xargs)"

printf '\n--- capture, holds and expiry\n'
start_trace
uapi=$(awk '/^#define HERMES_KMS_UAPI_VERSION/ { print $3 }' "$REPO/include/uapi/drm/hermes_kms_drm.h")
"$REPO/tests/libhermeskms" --uapi "$uapi" > "$TMP/lib.log" || { tail -n 20 "$TMP/lib.log"; exit 1; }

# The metrics need a session; its token must not show up in the trace.
"$CTL" --session-file "$TMP/session" hold 1280x720@60 > "$TMP/hold.log" &
HOLD_PID=$!
for _ in $(seq 50); do
	[ -s "$TMP/session" ] && break
	sleep 0.1
done
"$CTL" --session-file "$TMP/session" metrics > "$TMP/metrics"
stop_trace

check 'frame_commit' "$(metric frame_update_count)" "$(count frame_commit)"
check 'frame_acquire' "$(($(metric acquire_count) - $(metric acquire_no_frame_count)))" \
	"$(count frame_acquire)"
check 'expired holds' "$(metric expired_hold_count)" "$(count buffer_release reason=expired)"
check 'missed vblanks' "$(metric vblank_overrun_count)" \
	"$(sed -n 's/.* vblank_overrun: .*missed=\([0-9]*\).*/\1/p' "$TMP/trace" |
		awk '{ n += $1 } END { print n + 0 }')"
check 'frames held' "$(count frame_acquire 'hold=[1-9]')" "$(count buffer_release)"
check 'connections' "$(metric output_enable_count)" "$(count output_hotplug connected=1)"
seen 'released holds' "$(count buffer_release reason=released)"
seen 'expired holds' "$(count buffer_release reason=expired)"
seen 'new DMA-BUFs' "$(count buffer_export cached=0)"
seen 'reused DMA-BUFs' "$(count buffer_export cached=1)"
seen 'outputs going dark' "$(count frame_commit ' fb=0 ')"
seen 'disconnections' "$(count output_hotplug connected=0)"
check 'uevents while they are off' 0 "$(count output_hotplug sent=1)"

# Every acquired sequence was committed first, on the same output.
check 'frames acquired before their commit' 0 "$(awk '
	{ for (i = 1; i <= NF; i++) if ($i ~ /^sequence=/) s = substr($i, 10) }
	/ frame_commit: / { last = s }
	/ frame_acquire: / && s + 0 > last + 0 { bad++ }
	END { print bad + 0 }' "$TMP/trace")"

# HERMES_KMS_SESSION_V1 OUTPUT SESSION TOKEN TOKEN, the halves in hex.
read -r _ _ _ high low < "$TMP/session"
check 'token read' '16 16' "${#high} ${#low}"
for half in "$high" "$low"; do
	if grep -qiE "$(printf '%s|\\b%u\\b' "$half" "0x$half")" "$TMP/trace"; then
		printf 'FAIL: the session token is in the trace\n'
		FAIL=1
	fi
done
kill "$HOLD_PID"
wait "$HOLD_PID" || true
HOLD_PID=
rmmod hermes_kms

printf '\n--- sessions and revocation\n'
insmod "$KO" devices=2 outputs=2 initial_enabled=0 hotplug_events=0
start_trace
"$REPO/tests/session-isolation" > "$TMP/session.log" || { tail -n 20 "$TMP/session.log"; exit 1; }
stop_trace
check 'sessions ended' "$(count session_create)" "$(count session_revoke scope=session)"
seen 'sessions' "$(count session_create)"
seen 'owners revoking every binding' "$(count session_revoke scope=bindings)"
seen 'owners revoking one token' "$(count session_revoke scope=token)"
seen 'holds cancelled' "$(count buffer_release reason=cancelled)"
seen 'second output' "$(count session_create ' output=1 ')"
rmmod hermes_kms

printf '\n--- examples\n'
for event in $EVENTS; do
	grep -m 1 " $event: " "$TMP/trace" | sed 's/^.*: \([a-z_]*: \)/\1/' || true
done
if [ "$FAIL" -eq 0 ]; then printf '\nPASS: tracepoints\n'; else printf '\nFAIL: tracepoints\n'; fi
exit "$FAIL"
