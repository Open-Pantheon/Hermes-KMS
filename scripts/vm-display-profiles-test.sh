#!/usr/bin/env bash
# Saved displays: what comes back after the module is gone is the same monitor.
#
# Runs in a disposable virtme-ng guest with systemd as init. It saves displays
# with hermes-kms-display, unloads the module, loads it again with different
# defaults and another card in the way, and has the packaged unit restore them.
# That is what a reboot does to configfs.
set -euo pipefail
export LC_ALL=C

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
CTL="$REPO/tools/hermes-kmsctl/hermes-kmsctl"
TOOL=/usr/bin/hermes-kms-display
UNIT=hermes-kms-displays.service
CONFIGFS=/sys/kernel/config/hermes-kms
SAVED=/etc/hermes-kms/displays.d
FAIL=0

fail()
{
	printf 'FAIL: %s\n' "$*"
	FAIL=1
}

ok()
{
	printf 'ok: %s\n' "$*"
}

check()
{
	if [ "$3" = "$2" ]; then
		ok "$1 = $2"
	else
		fail "$1: expected '$2', got '$3'"
	fi
}

# check_fails WHAT TEXT COMMAND...: COMMAND fails and its message has TEXT.
check_fails()
{
	local what=$1 text=$2 output

	shift 2
	if output=$("$@" 2>&1); then
		fail "$what succeeded: $output"
	elif [[ $output != *"$text"* ]]; then
		fail "$what gave another reason: $output"
	else
		ok "$what refused: ${output##*$'\n'}"
	fi
}

connector_of()
{
	find /sys/class/drm -maxdepth 1 -name "$(cat "$CONFIGFS/$1/card")-Virtual-*" | head -n 1
}

edid_of()
{
	local connector

	connector=$(connector_of "$1")
	echo detect > "$connector/status"
	sha256sum < "$connector/edid" | cut -d' ' -f1
}

settings_of()
{
	"$TOOL" show "$1" | grep -vE '^(enabled|card|render_node|device_index)='
}

groups()
{
	find "$CONFIGFS" -mindepth 1 -maxdepth 1 -type d -printf '%f\n' | sort | tr '\n' ' '
}

remove_all()
{
	local group

	for group in "$CONFIGFS"/*; do
		[ -d "$group" ] || continue
		printf 0 > "$group/enabled"
		rmdir "$group"
	done
}

# udev may still have one of the cards open.
unload()
{
	local attempt

	udevadm settle
	for attempt in 1 2 3 4 5 6 7 8 9 10; do
		rmmod hermes_kms 2>/dev/null && return
		sleep 0.5
	done
	rmmod hermes_kms
}

grep -q virtme /proc/cmdline || { printf 'run inside a disposable virtme-ng guest\n'; exit 1; }
[ -d /run/systemd/system ] || { printf 'this test needs systemd as the guest init\n'; exit 1; }
[ -f "$KO" ] && [ -x "$CTL" ] || { printf 'build the module and the tools first\n'; exit 1; }
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config

# The guest boots the host's root filesystem, display manager included. Its
# greeter would take the displays below and keep the module in use.
systemctl mask --runtime --now display-manager.service 2>/dev/null || :

# Displays saved on the host stay out of this, and what is saved here stays here.
install -d /etc/hermes-kms
mount -t tmpfs tmpfs /etc/hermes-kms

install -Dm0755 "$REPO/scripts/hermes-kms-display" "$TOOL"
install -Dm0644 "$REPO/packaging/systemd/$UNIT" "/usr/lib/systemd/system/$UNIT"
systemctl daemon-reload
systemd-analyze verify "/usr/lib/systemd/system/$UNIT" 2>&1 | grep -F "$UNIT" &&
	fail "systemd-analyze verify complains about $UNIT"

check_fails 'create without the driver' 'load hermes_kms' "$TOOL" create early
insmod "$KO" devices=0

printf '\n--- create and save\n'
"$TOOL" create desk --mode 1920x1200@75 --size 520x320 --user bin --connected \
	--save writeback=1 'monitor_name=My Desk #1'
# The shell must never see a value as anything but text.
"$TOOL" create hostile --connected --save 'monitor_name=$(id)`id`' output_prefix=H-
# HDR is inherited here, and dropped because the range has no 640x480.
"$TOOL" create narrow --mode 1280x720 --connected --save min_width=1280 min_height=720
"$TOOL" create headless --mode 1280x720@50 --sdr outputs=2
"$TOOL" create passing --connected
check 'headless is saved only when asked' 'desk.conf hostile.conf narrow.conf ' \
	"$(find "$SAVED" -mindepth 1 -printf '%f\n' | sort | tr '\n' ' ')"
"$TOOL" save headless
check 'saved file mode' 644 "$(stat -c %a "$SAVED/desk.conf")"
check 'monitor name' 'My Desk #1' "$(cat "$CONFIGFS/desk/monitor_name")"
check 'hostile name is text' '$(id)`id`' "$(cat "$CONFIGFS/hostile/monitor_name")"
check 'desk names its user' "$(id -u bin)" "$(cat "$CONFIGFS/desk/access_uid")"
check 'dropped HDR is not reported' 0 "$(cat "$CONFIGFS/narrow/hdr_enable")"
check 'inherited HDR is reported' 1 "$(cat "$CONFIGFS/desk/hdr_enable")"
"$TOOL" list

printf '\n--- mistakes leave nothing behind\n'
before=$(groups)
check_fails 'a taken name' 'already exists' "$TOOL" create desk
check_fails 'a path as a name' 'invalid display name' "$TOOL" create ../desk
check_fails 'a huge mode' 'initial_width=99999 was refused (Invalid argument)' \
	"$TOOL" create huge --mode 99999x1080
check_fails 'a mode outside the range' 'the driver refused' \
	"$TOOL" create outside --mode 1920x1080 max_width=1280
check_fails 'an unknown attribute' "no setting 'colour'" "$TOOL" create typo colour=blue
check_fails 'the enable switch as a setting' "no setting 'enabled'" "$TOOL" create typo enabled=1
check_fails 'a session card without an index' 'the driver refused' "$TOOL" create seat role=session
check_fails 'a fractional rate' 'whole refresh rate' "$TOOL" create odd --mode 1920x1080@59.94
check_fails 'an unknown user' 'no such user' "$TOOL" create who --user nobody-by-this-name
check_fails 'a missing template' 'nothing saved' "$TOOL" create copy --from nothing
check_fails 'create as a user' 'as root' \
	setpriv --reuid=65534 --clear-groups "$TOOL" create mine
check 'displays after the mistakes' "$before" "$(groups)"
listed=$(setpriv --reuid=65534 --clear-groups "$TOOL" list 2>&1 | tr -s ' ' | grep '^desk ' || :)
check 'any user can list displays' "desk live yes 1920x1200@75 $(cat "$CONFIGFS/desk/card") $(
	cat "$CONFIGFS/desk/render_node")" "$listed"

printf '\n--- a copy is another monitor\n'
"$TOOL" create twin --from desk
check 'twin copies the settings' "$(settings_of desk | grep -v ^serial_base=)" \
	"$(settings_of twin | grep -v ^serial_base=)"
[ "$(edid_of twin)" != "$(edid_of desk)" ] || fail 'twin has the EDID of desk'
"$TOOL" remove twin

declare -A edid settings output
for name in desk hostile narrow; do
	edid[$name]=$(edid_of "$name")
done
for name in desk hostile narrow headless; do
	settings[$name]=$(settings_of "$name")
	output[$name]=$("$CTL" --device "/dev/dri/$(cat "$CONFIGFS/$name/render_node")" identity |
		awk -F= '$1 == "output" { print $2 }')
done

printf '\n--- the module goes away and returns with other defaults\n'
remove_all
unload
insmod "$KO" devices=2 hdr_enable=0 max_width=4096 max_height=2160 max_refresh_hz=120 \
	initial_width=1024 initial_height=768
"$TOOL" create passing
systemctl start "$UNIT"
systemctl --no-pager --lines=20 status "$UNIT" | sed -n '/: /p' | tail -n 8
check 'unit state' active "$(systemctl is-active "$UNIT")"
check 'displays after the restore' 'desk headless hostile narrow passing ' "$(groups)"
for name in desk hostile narrow; do
	check "$name EDID" "${edid[$name]}" "$(edid_of "$name")"
done
for name in desk hostile narrow headless; do
	check "$name settings" "${settings[$name]}" "$(settings_of "$name")"
	check "$name output name" "${output[$name]}" \
		"$("$CTL" --device "/dev/dri/$(cat "$CONFIGFS/$name/render_node")" identity |
			awk -F= '$1 == "output" { print $2 }')"
done

printf '\n--- a live display is never rebuilt\n'
index=$(cat "$CONFIGFS/desk/device_index")
systemctl restart "$UNIT"
check 'desk after a second restore' "$index" "$(cat "$CONFIGFS/desk/device_index")"
systemctl stop "$UNIT"
check 'desk after the unit stops' "$index" "$(cat "$CONFIGFS/desk/device_index")"
sed -i 's/^monitor_name=.*/monitor_name=Renamed/' "$SAVED/desk.conf"
check_fails 'a changed file' 'monitor_name=My Desk #1 (saved: Renamed)' "$TOOL" restore desk
check 'desk keeps its name' 'My Desk #1' "$(cat "$CONFIGFS/desk/monitor_name")"
"$TOOL" remove desk
"$TOOL" restore desk
check 'the new name applies once it is rebuilt' Renamed "$(cat "$CONFIGFS/desk/monitor_name")"

printf '\n--- a disabled group is filled in and enabled\n'
printf 0 > "$CONFIGFS/desk/enabled"
printf 'Changed' > "$CONFIGFS/desk/monitor_name"
"$TOOL" restore desk
check 'desk is live again' '1 Renamed' \
	"$(cat "$CONFIGFS/desk/enabled") $(cat "$CONFIGFS/desk/monitor_name")"

printf '\n--- a bad file costs only its own display\n'
remove_all
printf 'max_width=wide\n' > "$SAVED/bad-value.conf"
printf 'colour=blue\n' > "$SAVED/bad-key.conf"
printf 'initial_width 1920\n' > "$SAVED/bad-line.conf"
printf '../../desk/monitor_name=Pwned\n' > "$SAVED/bad-path.conf"
printf 'min_width=2000\nmax_width=1000\n' > "$SAVED/bad-range.conf"
printf 'monitor_name=Bare' > "$SAVED/no-newline.conf"
printf 'monitor_name=Half\n' > "$SAVED/.desk.ABC123"
if systemctl start "$UNIT"; then
	fail 'the unit hid the bad files'
else
	ok 'the unit reports the bad files'
fi
journalctl --no-pager -o cat -u "$UNIT" -n 12 | grep '^hermes-kms-display: ' || :
check 'the other displays are there' 'desk headless hostile narrow no-newline ' "$(groups)"
check 'desk is untouched' Renamed "$(cat "$CONFIGFS/desk/monitor_name")"
check 'a last line without a newline counts' Bare "$(cat "$CONFIGFS/no-newline/monitor_name")"

printf '\n--- remove and forget\n'
"$TOOL" remove narrow | grep -F "still saved" || fail 'remove does not say narrow is still saved'
"$TOOL" list | grep -E '^narrow +- +yes' || fail 'list does not show a saved display that is not live'
check 'show reads the file' "$(grep -v '^#' "$SAVED/narrow.conf")" \
	"$("$TOOL" show narrow 2>/dev/null | grep -v '^#')"
"$TOOL" forget narrow
check_fails 'restoring a forgotten display' 'nothing saved' "$TOOL" restore narrow

# /bin/sh is another shell on other distributions.
if command -v busybox >/dev/null; then
	"$TOOL" remove desk
	busybox sh "$TOOL" restore desk
	check 'restored by another shell' Renamed "$(cat "$CONFIGFS/desk/monitor_name")"
	"$TOOL" remove desk
	check_fails 'a bad value in another shell' 'max_width=wide was refused' \
		busybox sh "$TOOL" create desk max_width=wide
fi

remove_all
find "$SAVED" -name '*.conf' -delete
systemctl reset-failed "$UNIT" 2>/dev/null || :
systemctl start "$UNIT"
check 'nothing saved, nothing run' no "$(systemctl show -p ConditionResult --value "$UNIT")"
unload

if [ "$FAIL" -eq 0 ]; then
	printf '\nPASS: saved displays\n'
else
	printf '\nFAIL: saved displays\n'
fi
exit "$FAIL"
