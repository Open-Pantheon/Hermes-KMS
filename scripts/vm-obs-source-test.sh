#!/usr/bin/env bash
# The OBS Studio source, loaded by a real libobs.
#
# Runs in a disposable virtme-ng guest. Weston's headless backend gives libobs
# the Wayland display that it takes its GL context from, and Mesa's software
# renderer draws. tests/obs-source is the compositor on the Hermes-KMS card and
# compares OBS's output with the picture it drew there.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/obs-source"
PLUGIN="$REPO/tools/obs-hermes-kms/hermes-kms.so"
DATA="$REPO/tools/obs-hermes-kms/data"
CONFIG=/sys/kernel/config/hermes-kms

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
if [ ! -x "$TEST" ] || [ ! -f "$PLUGIN" ]; then
	pkg-config --exists libobs wayland-client || {
		printf 'SKIP: no libobs development files\n'
		exit 77
	}
	printf 'build it first: make obs-plugin tests/obs-source\n' >&2
	exit 1
fi

TMP=$(mktemp -d)
WESTON=

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	[ -z "$WESTON" ] || kill "$WESTON" 2>/dev/null || true
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

die()
{
	printf 'FAIL: %s\n' "$*"
	exit 1
}

export HOME="$TMP" XDG_RUNTIME_DIR="$TMP/runtime" LIBGL_ALWAYS_SOFTWARE=1
mkdir -m 0700 "$XDG_RUNTIME_DIR"
weston --backend=headless --renderer=pixman --socket=wayland-obs --idle-time=0 --no-config \
	--log="$TMP/weston.log" >/dev/null 2>&1 &
WESTON=$!
export WAYLAND_DISPLAY=wayland-obs
for _ in $(seq 100); do
	[ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] && break
	sleep 0.05
done
[ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] || { cat "$TMP/weston.log"; die 'weston did not start'; }

modprobe drm_shmem_helper 2>/dev/null || true
modprobe configfs 2>/dev/null || true
mountpoint -q /sys/kernel/config || mount -t configfs configfs /sys/kernel/config
insmod "$KO" devices=0

# add_card NAME: a card of its own for each test.
add_card()
{
	mkdir "$CONFIG/$1"
	printf '1\n' > "$CONFIG/$1/enabled"
	udevadm settle 2>/dev/null || sleep 0.2
	card=/dev/dri/$(cat "$CONFIG/$1/card")
	render=/dev/dri/$(cat "$CONFIG/$1/render_node")
}

run()
{
	timeout -k 5s 60s "$TEST" "$1" "$PLUGIN" "$DATA" "$card" "$render" "$TMP/session"
}

for test in connect hdr join; do
	printf '== %s\n' "$test"
	add_card "$test"
	run "$test" || die "$test"
done

printf '== removal\n'
add_card removal
run removal > "$TMP/removal.log" 2>&1 &
job=$!
for _ in $(seq 200); do
	grep -q '^ready' "$TMP/removal.log" && break
	kill -0 "$job" 2>/dev/null || break
	sleep 0.05
done
printf '0\n' > "$CONFIG/removal/enabled"
status=0
wait "$job" || status=$?
cat "$TMP/removal.log"
[ "$status" -eq 0 ] || die 'removal'

printf 'PASS: OBS source\n'
