#!/usr/bin/env bash
# Measure what capturing a Hermes-KMS output costs (tests/capture-bench), for
# the buffers a compositor scans out:
#
#   dumb, 1 buffer      the same framebuffer every frame
#   dumb, 2 and 3       double and triple buffering, driver-allocated buffers,
#                       as a compositor rendering on the CPU uses
#   udmabuf, 2 and 3    the same with buffers imported from another device,
#                       as a compositor rendering on a GPU uses
#
# Run inside a disposable virtme-ng guest, as root; scripts/vm-run-tests.sh
# runs it as the capture-bench test, briefly. Numbers from a kernel built with
# sanitizers measure the sanitizers; compare runs on the same kernel only.
#
#   vm-capture-bench.sh [--seconds N] [--mode WxH@HZ] [--json FILE] [--release-matrix]
#
# --release-matrix compares ordinary and held reads of 20 ms at 59.940
# and 119.880 Hz, then forces expiry with a 60 ms read.
# --json appends one JSON object per configuration to FILE. The script fails
# when the benchmark cannot run, or when a framebuffer comes back as a
# different DMA-BUF than before: the consumer would have to import it again.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
BENCH="$REPO/tests/capture-bench"
seconds=3
mode=1920x1080@60
json=()
release_matrix=0

usage() { sed -n '/^#   /s/^#   //p' "$0" >&2; exit 2; }
while [ "$#" -gt 0 ]; do
	case "$1" in
	--release-matrix) release_matrix=1; shift ;;
	--seconds) [ "$#" -ge 2 ] || usage; seconds=$2; shift 2 ;;
	--mode) [ "$#" -ge 2 ] || usage; mode=$2; shift 2 ;;
	--json) [ "$#" -ge 2 ] || usage; json=(--json "$2"); shift 2 ;;
	*) usage ;;
	esac
done

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || { printf 'hermes_kms is already loaded\n' >&2; exit 1; }
[ -x "$BENCH" ] || { printf 'build it first: make tests/capture-bench\n' >&2; exit 1; }

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT
modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" outputs=1 hotplug_events=0

configs=("dumb 1" "dumb 2" "dumb 3")
[ -c /dev/udmabuf ] || modprobe udmabuf 2>/dev/null || true
if [ -c /dev/udmabuf ]; then
	configs+=("udmabuf 2" "udmabuf 3")
else
	printf 'no /dev/udmabuf (CONFIG_UDMABUF): imported buffers are not measured\n\n'
fi

status=0
if [ "$release_matrix" -eq 1 ]; then
	for rate in 59.940 119.880; do
		for buffers in 2 3; do
			args=(--mode "1920x1080@$rate" --buffers "$buffers" --seconds "$seconds"
			      --read-us 20000 --require-reuse "${json[@]}")
			"$BENCH" "${args[@]}" || status=1
			"$BENCH" "${args[@]}" --hold || status=1
		done
	done
	"$BENCH" --mode 1920x1080@59.940 --buffers 2 --seconds "$seconds" \
		--read-us 60000 --hold "${json[@]}" || status=1
	exit "$status"
fi

for config in "${configs[@]}"; do
	read -r source buffers <<<"$config"
	"$BENCH" --source "$source" --buffers "$buffers" --seconds "$seconds" \
		--mode "$mode" --require-reuse "${json[@]}" || status=1
	printf '\n'
done

# Keep a bounded-release regression in the default guest suite too.
for source in dumb udmabuf; do
	[ "$source" = dumb ] || [ -c /dev/udmabuf ] || continue
	"$BENCH" --source "$source" --buffers 2 --seconds "$seconds" --hold \
		--mode "$mode" --read-us 20000 --require-reuse "${json[@]}" || status=1
done
exit "$status"
