#!/usr/bin/env bash
# Captured colour, through an encoder and back.
#
# Runs in a disposable virtme-ng guest. tests/color-pipeline commits a known
# picture in each colour state the driver accepts and captures it. ffmpeg then
# converts and encodes the capture as ten-bit HEVC with x265, using only what
# the driver reported about the frame. The bitstream must carry the committed
# colour description, and the decoded picture the colours that were drawn.
#
# The encoder runs on the CPU: this checks the signalling and the arithmetic a
# streaming host needs, not a GPU's converter or encoder.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
TEST="$REPO/tests/color-pipeline"
FAIL=0

[ "$(id -u)" -eq 0 ] || { printf 'run as root in a disposable guest\n' >&2; exit 1; }
grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n' >&2; exit 1; }
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$TEST" ] || { printf 'build it first: make tests/color-pipeline\n' >&2; exit 1; }
# zscale and not scale: with ten-bit RGB, swscale puts white at 943, not 940.
[[ $(ffmpeg -hide_banner -encoders 2>/dev/null) == *libx265* &&
   $(ffmpeg -hide_banner -filters 2>/dev/null) == *zscale* ]] || {
	printf 'ffmpeg lacks libx265 or zscale\n'
	exit 77
}

TMP=$(mktemp -d)

# shellcheck disable=SC2329 # run by the EXIT trap
cleanup()
{
	timeout -k 1s 10s rmmod hermes_kms 2>/dev/null || true
}
trap cleanup EXIT

fail()
{
	printf 'FAIL: %s\n' "$*"
	FAIL=1
}

run_ffmpeg()
{
	ffmpeg -hide_banner -loglevel error -nostdin -y "$@"
}

# encode NAME MATRIX [FILTER]: NAME.rgb to NAME.hevc, converted with MATRIX.
encode()
{
	local name=$1 used_matrix=$2 filter=${3:-}
	local pix_fmt primaries transfer matrix master_display='' max_cll='' params
	local planar=gbrp10le zmatrix=709

	# shellcheck disable=SC1090 # written by the test above
	. "$TMP/$name.env"
	[ "$pix_fmt" != bgr0 ] || planar=gbrp
	[ "$matrix" != bt2020nc ] || zmatrix=2020_ncl
	params="log-level=error:lossless=1:repeat-headers=1:range=limited"
	params+=":colorprim=$primaries:transfer=$transfer:colormatrix=$matrix"
	[ -z "$master_display" ] || params+=":master-display=$master_display"
	# Left alone, x265 writes a content light level of 0 where there is none.
	if [ -n "$max_cll" ]; then params+=":max-cll=$max_cll"; else params+=":cll=0"; fi
	run_ffmpeg -f rawvideo -pixel_format "$pix_fmt" -video_size 1280x720 -framerate 60 \
		-i "$TMP/$name.rgb" \
		-vf "${filter}format=$planar,zscale=rangein=full:matrixin=gbr:range=limited:matrix=${used_matrix:-$zmatrix}:dither=none,format=yuv420p10le" \
		-c:v libx265 -x265-params "$params" -f hevc "$TMP/$name.hevc"
}

decode()
{
	run_ffmpeg -i "$TMP/$1.hevc" -f rawvideo -pix_fmt p010le "$TMP/$1.p010"
}

# From the frame's own SPS and SEI: a raw stream has no container to ask.
signalled()
{
	ffprobe -hide_banner -loglevel error -f hevc -show_frames -of default=nw=1 "$TMP/$1.hevc" |
		grep -E '^(pix_fmt|color_(range|space|transfer|primaries)|(red|green|blue|white_point)_[xy]|(min|max)_luminance|max_(content|average))=' |
		sort -u
}

modprobe drm_shmem_helper 2>/dev/null || true
insmod "$KO" devices=1 outputs=1 initial_enabled=0 hotplug_events=0
card=
for node in /sys/class/drm/card[0-9]*; do
	case "$(readlink "$node/device/driver" 2>/dev/null)" in
	*/hermes-kms) card=/dev/dri/${node##*/}; break ;;
	esac
done
[ -n "$card" ] || { printf 'no Hermes card found\n' >&2; exit 1; }

printf -- '--- capture\n'
"$TEST" capture "$card" "$TMP"

printf '\n--- encode, decode, compare\n'
for name in $("$TEST" states); do
	encode "$name" ''
	decode "$name"
	"$TEST" check "$name" "$TMP/$name.p010" || fail "$name: wrong colours after the encoder"
	if ! diff <(LC_ALL=C sort "$TMP/$name.expect") <(LC_ALL=C signalled "$name"); then
		fail "$name: wrong colour description in the bitstream"
	fi
done

# The comparison has to notice what usually goes wrong.
printf '\n--- mistakes it must catch\n'
encode pq-10bit 709
decode pq-10bit
if "$TEST" check pq-10bit "$TMP/pq-10bit.p010"; then fail 'BT.709 matrix for BT.2020 passed'; fi
encode pq-10bit '' 'format=bgr24,'
decode pq-10bit
if "$TEST" check pq-10bit "$TMP/pq-10bit.p010"; then fail 'eight bits on the way passed'; fi

rmmod hermes_kms
if [ "$FAIL" -eq 0 ]; then
	printf '\nPASS: colour from framebuffer to bitstream\n'
else
	printf '\nFAIL: colour from framebuffer to bitstream\n'
fi
exit "$FAIL"
