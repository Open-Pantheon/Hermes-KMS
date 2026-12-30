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
import_check="$repo/tools/hermes-egl-import-check/hermes-egl-import-check"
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

# HERMES_VM_OVERLAY=DIR lays unpacked packages (DIR/usr) over the guest's /usr,
# for compositors that are not installed and expect their files there.
overlay=${HERMES_VM_OVERLAY:-}
if [[ -n $overlay ]]; then
	mkdir -p /run/hermes-overlay
	mount -t tmpfs tmpfs /run/hermes-overlay
	mkdir /run/hermes-overlay/{upper,work}
	mount -t overlay overlay -o "lowerdir=$overlay/usr:/usr,upperdir=/run/hermes-overlay/upper,workdir=/run/hermes-overlay/work" /usr
	glib-compile-schemas /usr/share/glib-2.0/schemas 2>/dev/null
	# The guest may have no room for a new cache; /usr/lib is searched anyway.
	ldconfig 2>/dev/null || true
fi

# GNOME and Cinnamon take their devices from logind, so they need a login
# session: start the guest with vng --systemd. The session belongs to an account
# of its own, or it would start the repository owner's user services.
login=0
case "$comp" in gnome-shell|cinnamon) login=1 ;; esac
user=$(stat -c %U "$repo")
if ((login)); then
	[[ -d /run/systemd/system ]] || { echo "$comp needs vng --systemd" >&2; exit 2; }
	systemctl mask --runtime --now display-manager.service 2>/dev/null || true
	# The host's own virtual display, if it loads one at boot, and its /tmp.
	modprobe -r evdi 2>/dev/null || true
	chmod 1777 /tmp
	install -d -m1777 /tmp/.X11-unix
	user=hermes-vm
	# useradd wants locks and a shadow file that the shared /etc doesn't give it.
	echo "$user:*:1999:1999::/run/$user-home:/bin/bash" >>/etc/passwd
	echo "$user:*:1999:" >>/etc/group
	install -d -m700 -o "$user" -g "$user" "/run/$user-home"
fi
uid=$(id -u "$user")
[[ $uid != 0 && -x $ctl && -x $pattern && -x $import_check && -d $prefix/bin ]]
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
if ((login)); then
	# The repository may be in a home directory that only its owner can enter.
	install -Dm755 -t "$work/tools/bin" "$ctl" "$pattern" "$import_check"
	if [[ $prefix != /usr ]]; then cp -rL "$prefix/." "$work/tools"; prefix="$work/tools"; fi
	ctl="$work/tools/bin/${ctl##*/}"
	pattern="$work/tools/bin/${pattern##*/}"
	import_check="$work/tools/bin/${import_check##*/}"
fi
cd "$home"
groups=()
cleanup() {
	local rc=$? unloaded=false
	trap - ERR
	set +e
	# HERMES_VM_SAVE=PREFIX keeps the scanned out and the decoded picture.
	if [[ -n ${HERMES_VM_SAVE:-} ]]; then
		cp "$home/frame.ppm" "$HERMES_VM_SAVE-client.ppm" 2>/dev/null
		cp "$home/scanout.ppm" "$HERMES_VM_SAVE-scanout.ppm" 2>/dev/null
	fi
	if [[ -n ${HERMES_VM_SAVE:-} ]]; then
		cp "$work/compositor" "$HERMES_VM_SAVE-compositor.log" 2>/dev/null
		cp "$work/server" "$HERMES_VM_SAVE-server.log" 2>/dev/null
	fi
	if ((rc)) && [[ -s $work/compositor ]]; then
		echo "--- last lines of $comp's log" >&2
		tail -n 25 "$work/compositor" >&2
	fi
	if ((login)); then systemctl stop hermes-vm-compositor.service; fi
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

# Drawing with cairo, and no portals to wait for.
gtk=(GDK_BACKEND=wayland GSK_RENDERER=cairo GTK_A11Y=none GDK_DEBUG=no-portals)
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
	labwc) desktop=labwc:wlroots; cmd=(labwc) ;;
	wayfire)
		printf '[core]\nplugins = \n' >wayfire.ini
		desktop=wayfire:wlroots; cmd=(wayfire -c "$home/wayfire.ini") ;;
	river) cmd=(river -c true) ;;
	# A kiosk shows one program, here on the output that was connected last.
	cage) cmd=(cage -m last -- env "${gtk[@]}" "$pattern" hermes) ;;
	weston) cmd=(weston --backend=drm --drm-device="${gpu##*/}" --additional-devices="${card##*/}" --no-config) ;;
	kwin)
		# As in a Plasma session with the pairing on: KWin drives both cards.
		desktop=KDE
		for render in "/sys/class/drm/${gpu##*/}/device/drm"/renderD*; do break; done
		mkdir -p .config/hermes-kms
		echo enabled >.config/hermes-kms/kwin-session
		cmd=("$repo/tools/hermes-kms-kwin/hermes-kms-kwin" --session --gpu "/dev/dri/${render##*/}"
			--dir "$home/kwin" --preload "$repo/tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so"
			-- env XDG_SESSION_ID=none KWIN_DRM_DEVICES="$gpu:$card" kwin_wayland --drm --no-lockscreen) ;;
	gnome-shell) desktop=GNOME; cmd=(gnome-shell --wayland --display-server --mode=user) ;;
	cinnamon) desktop=X-Cinnamon; cmd=(cinnamon --wayland --display-server) ;;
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
[[ -s $runtime/owner ]] || { cat "$work/hold" >&2; exit 1; }
if ((login)); then
	# The environment comes from the login, plus what a display manager sets.
	touch "$work/compositor"
	settings=(-p User="$user" -p PAMName=login -p TTYPath=/dev/tty2 -p StandardInput=tty
		-p StandardOutput="append:$work/compositor" -p StandardError="append:$work/compositor"
		--setenv=XDG_SESSION_TYPE=wayland --setenv=XDG_SESSION_CLASS=user --setenv=XDG_SEAT=seat0
		--setenv=XDG_VTNR=2 --setenv=XDG_CURRENT_DESKTOP="$desktop" --setenv=LANG=C.UTF-8)
	# Why Mutter copies a frame, when it does.
	settings+=(--setenv=MUTTER_DEBUG="${HERMES_VM_MUTTER_DEBUG:-}")
	chvt 2
	systemd-run --quiet --unit=hermes-vm-compositor "${settings[@]}" -- "${cmd[@]}"
	session_runtime=/run/user/$uid
	envs+=(XDG_RUNTIME_DIR="$session_runtime" DBUS_SESSION_BUS_ADDRESS="unix:path=$session_runtime/bus")
else
	session_runtime=$runtime
	start_user dbus-run-session -- "${cmd[@]}" >"$work/compositor" 2>&1
fi
for i in {1..160}; do
	control status >"$work/status"
	grep -qx frame_valid=true "$work/status" && break
	sleep .25
done
if ! grep -qx active=1280x720@60 "$work/status" || ! grep -qx frame_valid=true "$work/status"; then
	grep -E '^(active|frame_valid|frame_sequence)=' "$work/status"
	exit 1
fi
display=$(as_user find "$session_runtime" -maxdepth 1 -name 'wayland-*' -type s -printf '%f\n' -quit)
envs+=(WAYLAND_DISPLAY="${display:?missing Wayland display}")
if [[ $comp == Hyprland ]]; then
	if [[ -n $aq ]]; then
		grep -Fq "$(realpath "$aq/libaquamarine.so.15")" /proc/"$(pgrep -xo Hyprland)"/maps ||
			{ echo 'Experimental Aquamarine was not loaded' >&2; exit 1; }
	fi
	socket=$(find "$runtime/hypr" -name .socket.sock -type s -printf '%h\n' -quit)
	envs+=(HYPRLAND_INSTANCE_SIGNATURE="${socket##*/}")
fi
if [[ $comp == gnome-shell ]]; then
	# It starts in the overview, where windows are thumbnails.
	for i in {1..40}; do
		as_user gdbus call --session --dest org.gnome.Shell --object-path /org/gnome/Shell \
			--method org.freedesktop.DBus.Properties.Set org.gnome.Shell OverviewActive \
			'<false>' >/dev/null 2>&1 && break
		sleep .5
	done
fi
# Some protocol dumps can block after wl_output, and a desktop that is still
# loading answers late. Accept only a named HRM head. wlroots has the name in
# the description, Mutter and Muffin in the model.
find_output() {
	as_user timeout 8 stdbuf -oL wayland-info >"$work/outputs" || true
	awk '
		/^interface: / { output = $2 ~ /wl_output/; if (output) { n++; name="" } }
		output && $1 == "name:" { name=$2 }
		output && (/model: .Hermes KMS/ || /description:.*Hermes KMS/) && name { print name,n-1; exit }
	' "$work/outputs"
}
for i in {1..5}; do
	read -r output index < <(find_output) && break
	sleep 1
done
[[ -n ${output:-} ]] || {
	echo 'No Hermes wl_output found' >&2
	grep -A12 'wl_output' "$work/outputs" >&2
	exit 1
}
# wlroots offers its clients explicit sync only if every card it drives has
# timelines, so a driver without them would take it from the other monitors too.
grep -q wp_linux_drm_syncobj_manager_v1 "$work/outputs" && sync=yes || sync=no
echo "$comp offers clients explicit sync: $sync"
if [[ $comp != cage ]]; then
	start_user env "${gtk[@]}" "$pattern" "$output"
fi
sleep 3
kill -0 "${groups[-1]}" || { echo 'Pattern process stopped' >&2; exit 1; }
before=$(sed -n 's/^frame_sequence=//p' "$work/status")
after=$(control status | sed -n 's/^frame_sequence=//p')
echo "$comp on $output, frame sequence $before -> $after"
(( after > before ))
# Mutter and Muffin copy frames until their first import succeeds.
for i in {1..40}; do
	control frame --require-dmabuf --sync-file >"$work/frame"
	if [[ $strict == 1 ]] || grep -qx imported=true "$work/frame"; then break; fi
	sleep .25
done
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
# The picture itself, from the buffer the driver hands out: read by the GPU, or
# by the CPU if it is the card's own, which VirGL can't import. So a failing
# check matters only if it leaves no picture.
for render in "/sys/class/drm/${gpu##*/}/device/drm"/renderD*; do break; done
as_user "$import_check" --session-file "$runtime/owner" --gpu "/dev/dri/${render##*/}" \
	--no-cpu-ref --no-cuda --save "$home/scanout.ppm" >"$work/import" 2>&1 || true
[[ -s $home/scanout.ppm ]] || { tail -n 15 "$work/import" >&2; exit 1; }
as_user "$pattern" --check "$home/scanout.ppm" ||
	{ echo "The scanned out frame does not show the pattern" >&2; exit 1; }
echo "The scanned out frame shows the pattern"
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
	curl -kfsS --max-time 4 -H "Authorization: Bearer $(cat "$session_runtime/hermes/local-api.token")" \
		"https://127.0.0.1:47990/api/$1" "${@:2}"
}
for i in {1..100}; do
	if [[ -s $session_runtime/hermes/local-api.token ]] && api hermes-kms/status >/dev/null 2>&1; then break; fi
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
