#!/usr/bin/env bash
# Run the disposable-guest tests, each in its own virtme-ng guest.
#
# Every test boots a fresh guest, so a test that leaves the module loaded
# or the kernel tainted cannot affect the next one. Inside the guest,
# scripts/vm-guest-run.sh fails a test that passed while the kernel printed
# a warning, a lockdep report or a sanitizer report.
#
#   scripts/vm-run-tests.sh                    # the running kernel, every test it can run
#   scripts/vm-run-tests.sh --kernel DIR       # a kernel tree built with vng --build
#   scripts/vm-run-tests.sh configfs hdr       # only these tests
#   scripts/vm-run-tests.sh --jobs 3           # three guests at a time, 2 GiB each
#   scripts/vm-run-tests.sh --microvm          # allow virtme-ng's faster x86 machine
#   scripts/vm-run-tests.sh --fail-on-skip     # require every selected test to run
#   scripts/vm-run-tests.sh --list
#
# The module and the test tools are built here, against the kernel the
# guests boot. Logs and each guest's kernel log go to build/vm-tests.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO"

# virtme-ng runs the test on the serial getty. Starting all of the host's
# services can delay that by minutes and fill the guest's writable overlays.
systemd_options="--systemd --append systemd.unit=getty.target"

# name | host commands the test needs | extra vng options
# A test that exits 77 was skipped (igt without igt-gpu-tools).
# Tests that need a GPU or a full desktop (test-driver-zero-copy.sh,
# vm-cursor-gnome-test.sh) are not here.
TESTS=(
	# CI assigns tests round-robin. Start the systemd guests early and
	# put each of the two benchmarks on a different runner.
	"systemd-broker|seatd|$systemd_options"
	"display-profiles|udevadm|$systemd_options"
	"pacing|cc|"
	"capture-bench||"
	"access-unload|python3 udevadm|"
	"configfs|modetest edid-decode udevadm|"
	"hotplug-races||"
	"connector-status||"
	"export-stress|cc|"
	"imported-scanout||"
	"hdr|modetest edid-decode|"
	"hdr-capture||"
	"hdr-leftover||"
	"hdr-luminance||"
	"setup-helper|python3 seatd|"
	"writeback|udevadm|"
	"multi-device|modetest|"
	"frame-crop||"
	"multi-output|modetest|"
	"sdr-only||"
	"session-lifecycle|cc pkg-config|"
	"session-isolation||"
	"libhermeskms|git|"
	"events||"
	"damage||"
	"flip-events||"
	"explicit-sync||"
	"mode-limits||"
	"fuzz||"
	"kunit||"
	"tracepoints||"
	"session-pool|seatd udevadm|"
	"uapi-v7-compat|cc|"
	"multi-compositor|weston seatd|"
	"wlroots|labwc seatd|"
	"obs-source|weston udevadm|"
	"igt||"
	"color-pipeline|ffmpeg ffprobe|"
)

usage()
{
	sed -n '/^#   /s/^#   //p' "$0"
	exit "${1:-0}"
}

kernel=
microvm=0
fail_on_skip=0
log_dir="$REPO/build/vm-tests"
selected=()
jobs=1
# These measure time, so nothing else may run beside them.
alone=' pacing capture-bench '
while [ "$#" -gt 0 ]; do
	case "$1" in
	--microvm) microvm=1 ;;
	--fail-on-skip) fail_on_skip=1 ;;
	--kernel) kernel=$(cd "$2" && pwd); shift ;;
	--logs) log_dir=$2; shift ;;
	--jobs)
		jobs=${2:-}
		[[ $jobs =~ ^[1-9][0-9]*$ ]] || usage 2 >&2
		shift
		;;
	--list)
		for entry in "${TESTS[@]}"; do printf '%s\n' "${entry%%|*}"; done
		exit 0
		;;
	-h | --help) usage ;;
	-*) usage 2 >&2 ;;
	*) selected+=("$1") ;;
	esac
	shift
done

for name in "${selected[@]}"; do
	found=0
	for entry in "${TESTS[@]}"; do
		[ "${entry%%|*}" = "$name" ] && found=1
	done
	[ "$found" -eq 1 ] || { printf 'unknown test: %s (see --list)\n' "$name" >&2; exit 2; }
done

# Whether the test named $1 is part of this run.
will_run()
{
	local want

	[ "${#selected[@]}" -eq 0 ] && return 0
	for want in "${selected[@]}"; do
		[ "$want" = "$1" ] && return 0
	done
	return 1
}

command -v vng >/dev/null || { printf 'virtme-ng (vng) is required\n' >&2; exit 1; }
[ -w /dev/kvm ] || printf 'warning: no access to /dev/kvm; guests will be slow\n' >&2

if [ -n "$kernel" ]; then
	kdir=$kernel
	run=(vng --run "$kernel")
else
	kdir="/lib/modules/$(uname -r)/build"
	run=(vng --run)
fi
[ -d "$kdir" ] || { printf 'no kernel build tree at %s\n' "$kdir" >&2; exit 1; }
kernel_release=$(make -s -C "$kdir" kernelrelease)

printf '==> building the module and tools for %s\n' "$kernel_release"
make -s KDIR="$kdir" clean >/dev/null
make -s -j"$(nproc)" KDIR="$kdir" KERNELRELEASE="$kernel_release" modules
make -s -j"$(nproc)" tools lib test-binaries

# vm-obs-source-test.sh skips itself where libobs's development files are missing.
if will_run obs-source && pkg-config --exists libobs wayland-client 2>/dev/null; then
	make -s obs-plugin tests/obs-source
fi

# vm-libhermeskms-test.sh also runs the library against the last driver
# without RELEASE_FRAME: the parent of the commit that added it to the UAPI.
if will_run libhermeskms && command -v git >/dev/null; then
	compat=build/compat-release-frame
	first=$(git log --reverse --format=%H -S HERMES_KMS_CAP_RELEASE_FRAME \
		-- include/uapi/drm/hermes_kms_drm.h | awk 'NR == 1')
	[ -n "$first" ] || {
		printf 'no commit adds RELEASE_FRAME; libhermeskms needs the full git history\n' >&2
		exit 1
	}
	printf '==> building the driver before RELEASE_FRAME (%s)\n' "$(git rev-parse --short "$first^")"
	rm -rf -- "$compat"
	mkdir -p "$compat"
	git archive "$first^" | tar -x -C "$compat"
	make -s -C "$compat" -j"$(nproc)" KDIR="$kdir" KERNELRELEASE="$kernel_release" modules
fi

# vm-kunit-test.sh loads a module of its own, with the unit tests in it. It
# skips itself on a kernel without KUnit.
if will_run kunit && grep -q '^CONFIG_KUNIT=[ym]' "$kdir/.config"; then
	printf '==> building the module with its unit tests\n'
	rm -rf -- build/kunit
	mkdir -p build/kunit
	cp -a Makefile include kernel build/kunit/
	make -s -C build/kunit KDIR="$kdir" clean >/dev/null
	make -s -C build/kunit -j"$(nproc)" KDIR="$kdir" KERNELRELEASE="$kernel_release" \
		HERMES_KMS_KUNIT=1 modules
fi

rm -rf -- "$log_dir"
mkdir -p "$log_dir"

# The CI kernel boots on microvm. Keep it opt-in because some distribution
# kernels (including CachyOS) hang early in boot on that machine.
[ "$microvm" -eq 1 ] || run+=(--disable-microvm)

# A guest boots the host's root filesystem. The blacklist keeps a host
# installation from loading at boot. The guest's /lib/modules is a throwaway
# overlay where vm-guest-run.sh puts the module built here in its place.
run+=(--memory 2G --cpus 4 --rwdir "$log_dir"
	--overlay-rwdir /lib/modules --append modprobe.blacklist=hermes_kms
	--append log_buf_len=16M)

# The guest does not inherit this environment; pass on what tests read.
guest_env=
for variable in IGT_TESTS_DIR HERMES_FUZZ_SECONDS HERMES_FUZZ_SEED; do
	[ -z "${!variable:-}" ] || guest_env+="$variable='${!variable}' "
done

# Run one test and print its result in one piece. The status goes to a file,
# because with --jobs this runs in a subshell.
run_test()
{
	local name=$1 options=$2 script="scripts/vm-$1-test.sh" status=0 result start=$SECONDS
	[ -f "$script" ] || script="scripts/vm-$name.sh"
	# shellcheck disable=SC2086
	"${run[@]}" $options --exec "$guest_env bash scripts/vm-guest-run.sh '$log_dir' '$script'" \
		>"$log_dir/$name.log" 2>&1 || status=$?
	case "$status" in
	0) result='    pass' ;;
	77) result="    skipped: $(tail -n 1 "$log_dir/$name.log")" ;;
	*) result=$(printf '    FAIL (%s)\n' "$log_dir/$name.log"
		tail -n 25 "$log_dir/$name.log" | sed 's/^/    | /') ;;
	esac
	printf -- '--- %s (%ds)\n%s\n' "$name" "$((SECONDS - start))" "$result"
	printf '%s\n' "$status" >"$log_dir/$name.status"
}

skipped=() started=()
for turn in together alone; do
	for entry in "${TESTS[@]}"; do
		IFS='|' read -r name needs options <<<"$entry"
		will_run "$name" || continue
		if [[ $alone == *" $name "* ]]; then
			[ "$turn" = alone ] || continue
		else
			[ "$turn" = together ] || continue
		fi
		missing=()
		for cmd in $needs; do
			command -v "$cmd" >/dev/null || missing+=("$cmd")
		done
		if [ "${#missing[@]}" -gt 0 ]; then
			printf -- '--- %s: skipped, needs %s\n' "$name" "${missing[*]}"
			skipped+=("$name")
			continue
		fi
		started+=("$name")
		if [ "$jobs" -eq 1 ] || [ "$turn" = alone ]; then
			run_test "$name" "$options"
			continue
		fi
		while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do wait -n || true; done
		run_test "$name" "$options" &
	done
	wait
done

passed=() failed=()
for name in "${started[@]}"; do
	case "$(cat "$log_dir/$name.status" 2>/dev/null)" in
	0) passed+=("$name") ;;
	77) skipped+=("$name") ;;
	*) failed+=("$name") ;;
	esac
done

printf '\n%s on %s: %d passed, %d failed, %d skipped\n' \
	"$(basename "$0")" "$kernel_release" "${#passed[@]}" "${#failed[@]}" "${#skipped[@]}"
[ "${#failed[@]}" -eq 0 ] || { printf 'failed: %s\n' "${failed[*]}"; exit 1; }
if [ "$fail_on_skip" -eq 1 ] && [ "${#skipped[@]}" -gt 0 ]; then
	printf 'required tests skipped: %s\n' "${skipped[*]}" >&2
	exit 1
fi
