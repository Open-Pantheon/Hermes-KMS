#!/usr/bin/env bash
# Measure what damage regions save over one rectangle, with a real compositor.
#
# Weston runs on a Hermes-KMS output and shows ordinary clients. tests/damage
# owns the output and adds up, for every frame, the pixels inside the one
# rectangle ACQUIRE_FRAME reports and inside the regions GET_DAMAGE reports,
# for a reader that takes every frame and for one that takes every fourth.
# Weston's own panel, with a clock that ticks every second, is on screen in
# every workload.
#
#   typing     one line of text appearing in a terminal, character by character
#   scroll     a terminal scrolling
#   animation  one small window animating
#   two        a small window animating while a terminal fills line by line
#
# Run inside a disposable virtme-ng guest, as root. Prints one JSON object per
# workload and reader; acquire_pct and regions_pct are shares of the screen.
#
#   vm-damage-bench.sh [--seconds N] [--mode WxH@HZ]
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/damage"
TEST_USER="${HERMES_TEST_USER:-$(stat -c %U "$REPO")}"
seconds=5
mode=1920x1080@60
work=
seatd_pid=
pids=()

usage() { sed -n '/^#   vm-/s/^#   //p' "$0" >&2; exit 2; }
while [ "$#" -gt 0 ]; do
	case "$1" in
	--seconds) [ "$#" -ge 2 ] || usage; seconds=$2; shift 2 ;;
	--mode) [ "$#" -ge 2 ] || usage; mode=$2; shift 2 ;;
	*) usage ;;
	esac
done

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/damage\n' >&2; exit 1; }
for cmd in weston weston-terminal weston-simple-shm seatd runuser; do
	command -v "$cmd" >/dev/null || { printf 'needs %s\n' "$cmd" >&2; exit 77; }
done

stop_all()
{
	local pid

	for pid in "${pids[@]}"; do kill -TERM "$pid" 2>/dev/null || true; done
	for pid in "${pids[@]}"; do wait "$pid" 2>/dev/null || true; done
	pids=()
}
# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	stop_all
	[ -z "$seatd_pid" ] || kill -TERM "$seatd_pid" 2>/dev/null || true
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

# The guest's /tmp is its own and goes away with it.
work=$(mktemp -d /tmp/hermes-damage-bench.XXXXXX)
chmod 0755 "$work"
cat > "$work/typing" <<'EOF'
#!/bin/sh
while :; do printf 'x'; sleep 0.05; done
EOF
cat > "$work/scroll" <<'EOF'
#!/bin/sh
i=0
while :; do i=$((i + 1)); printf 'line %d of a build log that keeps scrolling by\n' "$i"; sleep 0.02; done
EOF
cat > "$work/lines" <<'EOF'
#!/bin/sh
i=0
while :; do i=$((i + 1)); printf 'line %d\n' "$i"; sleep 0.2; done
EOF
chmod 0755 "$work"/typing "$work"/scroll "$work"/lines
printf '[shell]\nclock-format=seconds\n' > "$work/weston.ini"

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=1 initial_enabled=0 hotplug_events=1
card=
for dir in /sys/devices/platform/hermes-kms*/drm/card*; do
	[ -d "$dir" ] && card=$(basename "$dir")
done
[ -n "$card" ] || { printf 'no Hermes-KMS card\n' >&2; exit 1; }

# The guest has a /run of its own.
seat_socket=/run/seatd.sock
SEATD_VTBOUND=0 seatd -u "$TEST_USER" > "$work/seatd.log" 2>&1 &
seatd_pid=$!
for _ in $(seq 1 100); do
	[ -S "$seat_socket" ] && break
	sleep 0.02
done

status=0
for workload in typing scroll animation two; do
	runtime="$work/$workload.run"
	install -d -m 0700 -o "$TEST_USER" "$runtime"
	as_user=(runuser -u "$TEST_USER" -- env "XDG_RUNTIME_DIR=$runtime"
		"WAYLAND_DISPLAY=wayland-bench" LIBSEAT_BACKEND=seatd
		"SEATD_SOCK=$seat_socket")

	"$TEST" --watch "$seconds" --name "$workload" --mode "$mode" \
		> "$work/$workload.json" 2> "$work/$workload.err" &
	watcher=$!
	sleep 0.5
	"${as_user[@]}" weston --backend=drm --renderer=pixman --drm-device="$card" \
		--continue-without-input --socket=wayland-bench --shell=desktop \
		--idle-time=0 --config="$work/weston.ini" --log="$runtime/weston.log" \
		> "$runtime/launcher.log" 2>&1 &
	pids+=("$!")
	for _ in $(seq 1 100); do
		[ -S "$runtime/wayland-bench" ] && break
		sleep 0.05
	done

	clients=()
	case "$workload" in
	typing) clients=("weston-terminal --shell=$work/typing") ;;
	scroll) clients=("weston-terminal --shell=$work/scroll") ;;
	animation) clients=(weston-simple-shm) ;;
	# The last window opened is on top; a covered one would stop animating.
	two) clients=("weston-terminal --shell=$work/lines" weston-simple-shm) ;;
	esac
	for client in "${clients[@]}"; do
		# shellcheck disable=SC2086 # a command line, split on purpose
		"${as_user[@]}" $client > "$runtime/client.log" 2>&1 &
		pids+=("$!")
		sleep 0.5
	done

	if wait "$watcher"; then
		cat "$work/$workload.json"
	else
		status=1
		cat "$work/$workload.err" >&2
		tail -n 20 "$runtime/weston.log" "$runtime/launcher.log" >&2 || true
	fi
	stop_all
done
exit "$status"
