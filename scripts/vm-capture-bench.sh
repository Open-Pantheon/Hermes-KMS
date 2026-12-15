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
#   vm-capture-bench.sh [--seconds N] [--mode WxH@HZ] [--json FILE]
#
# --json appends one JSON object per configuration to FILE. The script fails
# when the benchmark cannot run, or when a framebuffer comes back as a
# different DMA-BUF than before: the consumer would have to import it again.
# Driver-allocated buffers scanned out in turn still do, because the export
# cache keeps one buffer per plane, so those configurations only measure.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
BENCH="$REPO/tests/capture-bench"
seconds=3
mode=1920x1080@60
json=()

usage() { sed -n '/^#   /s/^#   //p' "$0" >&2; exit 2; }
while [ "$#" -gt 0 ]; do
	case "$1" in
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

# source, buffers, whether every framebuffer must keep its DMA-BUF.
configs=("dumb 1 reuse" "dumb 2 -" "dumb 3 -")
[ -c /dev/udmabuf ] || modprobe udmabuf 2>/dev/null || true
if [ -c /dev/udmabuf ]; then
	configs+=("udmabuf 2 reuse" "udmabuf 3 reuse")
else
	printf 'no /dev/udmabuf (CONFIG_UDMABUF): imported buffers are not measured\n\n'
fi

status=0
for config in "${configs[@]}"; do
	read -r source buffers reuse <<<"$config"
	args=(--source "$source" --buffers "$buffers" --seconds "$seconds" --mode "$mode" "${json[@]}")
	[ "$reuse" = - ] || args+=(--require-reuse)
	"$BENCH" "${args[@]}" || status=1
	printf '\n'
done
exit "$status"
