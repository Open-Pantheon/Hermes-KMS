#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Run only in a disposable virtme-ng guest. See docs/compositor-vms.md.
set -euo pipefail
exec 2>&1
trap 'echo "Guest failure at line $LINENO" >&2' ERR

[[ $EUID == 0 ]] && grep -q 'virtme_' /proc/cmdline || {
	echo 'Requires a disposable virtme-ng guest' >&2
	exit 2
}
repo=$(cd "$(dirname "$0")/.." && pwd)
ctl="$repo/tools/hermes-kmsctl/hermes-kmsctl"
pattern="$repo/build/compositor-pattern"
comp=${1:?specify compositor}
mode=${2:-scanout}
prefix=${3:-/usr}
aq=${4:-}
# HERMES_VM_PRELOAD=card starts Hyprland through hermes-kms-hyprland on the
# Hermes card, and =session as its desktop session does, on cards it finds.
# HERMES_VM_STRICT=1 loads the driver with strict_modifiers=1. VirGL buffers
# name no layout, so the card then refuses them and Hyprland has to copy.
preload=${HERMES_VM_PRELOAD:-}
strict=${HERMES_VM_STRICT:-0}
user=$(stat -c %U "$repo")
uid=$(id -u "$user")
[[ $uid != 0 && -x $ctl && -x $pattern && -d $prefix/bin ]]
case "$mode" in
	scanout|wlr|kms) ;;
	*) echo 'Expected scanout, wlr or kms' >&2; exit 2 ;;
esac

# Keep the path short for Hyprland's AF_UNIX control socket.
work=$(mktemp -d /tmp/XXXXXX)
chmod 755 "$work"
home="$work/home"
runtime="$work/run"
install -d -m700 -o "$user" "$home" "$runtime"
cd "$home"
groups=()
cleanup() {
	local rc=$? unloaded=false
	trap - ERR
	set +e
	for group in "${groups[@]}"; do
		kill -TERM -- "-$group" 2>/dev/null
	done
	sleep 1
	for group in "${groups[@]}"; do
		kill -KILL -- "-$group" 2>/dev/null
	done
	if [[ -n ${seat:-} ]]; then kill "$seat" 2>/dev/null; fi
	if mountpoint -q "$work/bin"; then umount "$work/bin"; fi
	for i in {1..10}; do
		if timeout 5 rmmod hermes_kms 2>"$work/unload"; then
			unloaded=true
			break
		fi
		sleep .25
	done
	if [[ $unloaded != true ]]; then
		cat "$work/unload" >&2
		rc=1
	fi
	rm -rf -- "$work"
	if ((rc == 0)); then echo "PASS $comp $mode 1280x720"; fi
	exit "$rc"
}
modprobe virtio_gpu
modprobe drm_shmem_helper
modprobe uinput
udevadm settle
insmod "$repo/kernel/hermes-kms/hermes_kms.ko" initial_enabled=0 devices=1 outputs=1 hotplug_events=1 \
	strict_modifiers="$strict"
trap cleanup EXIT
udevadm settle
card=
gpu=
for node in /dev/dri/card*; do
	if "$ctl" --device "$node" identity >/dev/null 2>&1; then
		card=$node
	elif [[ -r /sys/class/drm/${node##*/}/device/virtio-gpu-features || -r /sys/kernel/debug/dri/${node##*card}/virtio-gpu-features ]]; then
		gpu=$node
	fi
done
[[ -n $card && -n $gpu ]] || { echo 'Expected both VirtIO and Hermes DRM cards' >&2; exit 1; }
chown "$user" "$card" "$gpu" /dev/dri/renderD* /dev/uinput
echo "$uid" >"/sys/class/drm/${card##*/}/device/hermes_kms_control_uid"
SEATD_VTBOUND=0 seatd -u "$user" >"$work/seatd" 2>&1 &
seat=$!
for i in {1..50}; do [[ -S /run/seatd.sock ]] && break; sleep .05; done

desktop=$comp
case "$comp" in
	sway) cmd=(sway -c /dev/null) ;;
	niri|umbriel) cmd=("$comp") ;;
	cosmic-comp) desktop=COSMIC; cmd=(cosmic-comp) ;;
	mango) desktop=mango:wlroots; touch config.conf; cmd=(mango -c "$home/config.conf") ;;
	Hyprland)
		touch hyprland.lua
		cmd=(Hyprland --config "$home/hyprland.lua")
		if [[ -n $aq ]]; then
			[[ -f $aq/libaquamarine.so.15 ]]
			cmd=(env LD_LIBRARY_PATH="$aq" "${cmd[@]}")
		fi
		helper="$repo/tools/hermes-kms-hyprland"
		launcher=("$helper/hermes-kms-hyprland" --preload "$helper/libhermes-kms-aquamarine.so")
		case "$preload" in
			card) cmd=("${launcher[@]}" --card "$card" --gpu "$gpu" -- "${cmd[@]}") ;;
			session) cmd=(env -u AQ_DRM_DEVICES "${launcher[@]}" -- start-hyprland -- "${cmd[@]:1}") ;;
			'') ;;
			*) echo 'Expected HERMES_VM_PRELOAD=card or session' >&2; exit 2 ;;
		esac ;;
	*) echo "Unknown compositor $comp" >&2; exit 2 ;;
esac
envs=(HOME="$home" PATH="$prefix/bin:/usr/bin:/bin" LANG=C.UTF-8
	XDG_RUNTIME_DIR="$runtime" XDG_SESSION_TYPE=wayland XDG_SEAT=seat0
	XDG_CURRENT_DESKTOP="$desktop" XDG_DATA_DIRS="$prefix/share:/usr/share"
	LIBSEAT_BACKEND=seatd SEATD_SOCK=/run/seatd.sock WLR_LIBINPUT_NO_DEVICES=1
	WLR_RENDERER_ALLOW_SOFTWARE=1 WLR_DRM_DEVICES="$gpu:$card"
	AQ_DRM_DEVICES="$gpu:$card" AQ_NO_MODIFIERS=1)
if [[ $prefix != /usr ]]; then envs+=(LD_LIBRARY_PATH="$prefix/lib"); fi
as_user() { runuser -u "$user" -- env -i "${envs[@]}" "$@"; }
control() { as_user "$ctl" --device "$card" --session-file "$runtime/owner" "$@"; }

start_user() {
	# Own one process group per service, including dbus and its compositor.
	setsid setpriv --reuid "$uid" --regid "$(id -g "$user")" --init-groups \
		env -i "${envs[@]}" "$@" &
	groups+=("$!")
}
start_user "$ctl" --device "$card" --session-file "$runtime/owner" hold 1280x720@60 >"$work/hold" 2>&1
for i in {1..80}; do [[ -s $runtime/owner ]] && break; sleep .05; done
[[ -s $runtime/owner ]]
start_user dbus-run-session -- "${cmd[@]}" >"$work/compositor" 2>&1
for i in {1..60}; do
	control status >"$work/status"
	grep -qx frame_valid=true "$work/status" && break
	sleep .25
done
if ! grep -qx active=1280x720@60 "$work/status" || ! grep -qx frame_valid=true "$work/status"; then
	grep -E '^(active|frame_valid|frame_sequence)=' "$work/status"
	tail -10 "$work/compositor" >&2
	exit 1
fi
display=$(as_user find "$runtime" -maxdepth 1 -name 'wayland-*' -type s -printf '%f\n' -quit)
envs+=(WAYLAND_DISPLAY="${display:?missing Wayland display}")
if [[ $comp == Hyprland ]]; then
	if [[ -n $aq ]]; then
		grep -Fq "$(realpath "$aq/libaquamarine.so.15")" /proc/"$(pgrep -xo Hyprland)"/maps ||
			{ echo 'Experimental Aquamarine was not loaded' >&2; exit 1; }
	fi
	socket=$(find "$runtime/hypr" -name .socket.sock -type s -printf '%h\n' -quit)
	envs+=(HYPRLAND_INSTANCE_SIGNATURE="${socket##*/}")
fi
# Some protocol dumps can block after wl_output. Accept only a named HRM head.
as_user timeout 8 stdbuf -oL wayland-info >"$work/outputs" || true
read -r output index < <(awk '
	/^interface: / { output = $2 ~ /wl_output/; if (output) { n++; name="" } }
	output && $1 == "name:" { name=$2 }
	output && $1 == "description:" && /Hermes KMS/ && name { print name,n-1; exit }
' "$work/outputs") || { echo 'No Hermes wl_output found' >&2; exit 1; }
start_user env GDK_BACKEND=wayland GSK_RENDERER=cairo GTK_A11Y=none "$pattern" "$output"
sleep 3
kill -0 "${groups[-1]}" || { echo 'Pattern process stopped' >&2; exit 1; }
before=$(sed -n 's/^frame_sequence=//p' "$work/status")
after=$(control status | sed -n 's/^frame_sequence=//p')
echo "$comp on $output, frame sequence $before -> $after"
(( after > before ))
control frame --require-dmabuf --sync-file >"$work/frame"
grep -E '^(size|format|modifier|imported|exporter|sync_file_valid|dmabuf_valid)=' "$work/frame"
grep -qx dmabuf_valid=true "$work/frame"
grep -qx sync_file_valid=true "$work/frame"
# Where the frame lives says whether Hyprland copied it.
if [[ $strict == 1 ]]; then
	grep -qx imported=false "$work/frame"
	grep -qx 'modifier=0x0000000000000000' "$work/frame"
elif [[ -n $preload ]]; then
	grep -qx imported=true "$work/frame"
fi
if [[ -n $preload ]]; then
	copied=$(grep -a 'frames are now copied' "$work/compositor" || true)
	if [[ $strict == 1 ]]; then
		grep -F 'no modifier, 1 plane: Invalid argument' <<<"$copied"
	else
		[[ -z $copied ]] || { echo "$copied" >&2; exit 1; }
	fi
fi
if [[ $mode == scanout ]]; then exit 0; fi

# Capture the existing display. Keep the owner alive and prevent a second
# virtual display request from either side of the GameStream connection.
server=hermes
if [[ $mode == kms ]]; then
	# The generic DRM path needs GETFB2 handles. Limit file capabilities to
	# this private, disposable guest mount. Never set them on the shared file.
	mkdir "$work/bin"
	mount -t tmpfs -o size=192m,mode=755 tmpfs "$work/bin"
	server="$work/bin/hermes"
	install -m 755 /usr/bin/hermes "$server"
	setcap cap_sys_admin+p "$server"
	# DRM plane enumeration and wl_output have different orders.
	index=${HERMES_VM_KMS_INDEX:-0}
fi
as_user mkdir "$home/client"
envs+=(HESTIA_DATA_DIR="$home/client")
echo '{"virtual_display":false}' >client/settings.json
echo '{"env":{},"apps":[{"name":"VM Desktop","virtual-display":false,"force-virtual-display":false,"allow-client-commands":false}]}' >vm.json
as_user "$server" --creds guest-user "$(cat /proc/sys/kernel/random/uuid)" >"$work/setup" 2>&1
start_user timeout -k 2 70 "$server" "file_apps=$home/vm.json" virtual_display_backend=none \
	"capture=$mode" "output_name=$index" encoder=software system_tray=disabled >"$work/server" 2>&1
api() {
	curl -kfsS --max-time 4 -H "Authorization: Bearer $(cat "$runtime/hermes/local-api.token")" \
		"https://127.0.0.1:47990/api/$1" "${@:2}"
}
for i in {1..100}; do
	if [[ -s $runtime/hermes/local-api.token ]] && api hermes-kms/status >/dev/null 2>&1; then break; fi
	sleep .25
done
pass=$(cat /proc/sys/kernel/random/uuid)
otp=$(api otp -H 'Content-Type: application/json' \
	-d "{\"passphrase\":\"$pass\",\"deviceName\":\"Guest\"}" | jq -er .otp)
client() { as_user timeout -k 1 35 hestia "$@"; }
client add 127.0.0.1 >"$work/add" 2>&1
client pair 127.0.0.1 --otp "$otp" --passphrase "$pass" >"$work/pair" 2>&1
if ! client stream 127.0.0.1 'VM Desktop' --width 1280 --height 720 --fps 60 --bitrate 4500 \
	--seconds 6 --snapshot "$home/frame.ppm" --quit < <(sleep 20) >"$work/stream" 2>&1; then
	grep -E 'Missing Wayland wire|Capture readiness|Unable to initialize capture|Failed to gain' "$work/server" >&2 || true
	tail -2 "$work/stream" >&2
	exit 1
fi
as_user "$pattern" --check "$home/frame.ppm"
