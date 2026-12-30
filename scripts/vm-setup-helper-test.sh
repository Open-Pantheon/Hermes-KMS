#!/usr/bin/env bash
# Exercise the packaged one-click setup helper in a disposable virtme-ng guest.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
HELPER="$REPO/scripts/hermes-kms-setup"
CONFIG_FILES=(
	/etc/hermes-kms/session-user
	/etc/modprobe.d/hermes-kms.conf
	/etc/modules-load.d/hermes-kms.conf
	/etc/udev/rules.d/90-hermes-kms-user.rules
)
BACKUP_ROOT="$(mktemp -d)"
STUB_ROOT="$(mktemp -d)"
SYSTEMCTL_LOG="$STUB_ROOT/systemctl.log"
FAIL=0
LOADED_BY_TEST=0
CONFIG_DIR_EXISTED=0
RESTORE_CONFIGS=0

cleanup()
{
	if [ "$LOADED_BY_TEST" -eq 1 ]; then
		timeout -k 1s 5s rmmod hermes_kms 2>/dev/null || true
	fi
	if [ "$RESTORE_CONFIGS" -eq 1 ]; then
		for path in "${CONFIG_FILES[@]}"; do
			backup="$BACKUP_ROOT$path"
			rm -rf -- "$path"
			if [ -e "$backup" ] || [ -L "$backup" ]; then
				install -d "$(dirname "$path")"
				cp -a -- "$backup" "$path"
			fi
		done
		[ "$CONFIG_DIR_EXISTED" -eq 1 ] || rmdir /etc/hermes-kms 2>/dev/null || true
	fi
	rm -rf "$BACKUP_ROOT" "$STUB_ROOT"
}
trap cleanup EXIT

check_pool_access()
{
	local expected_uid=$1 expected_acl='' index control actual sysnode node acl
	shift
	[ -z "$expected_uid" ] || expected_acl="user:${expected_uid}:r--"
	for index in "$@"; do
		control=/sys/devices/platform/hermes-kms."$index"/hermes_kms_control_uid
		if ! actual="$(cat "$control")"; then
			printf 'FAIL: cannot read %s\n' "$control" >&2
			FAIL=1
		elif [ "$actual" != "$expected_uid" ]; then
			printf 'FAIL: %s is %s, expected %s\n' \
				"$control" "${actual:-unset}" "${expected_uid:-unset}" >&2
			FAIL=1
		fi

		# logind manages the host ACL. Private cards must have exactly the
		# expected named user, with no stale entries hidden by the ACL mask.
		[ "$index" != 0 ] || continue
		for sysnode in /sys/devices/platform/hermes-kms."$index"/drm/renderD*; do
			node="/dev/dri/${sysnode##*/}"
			acl="$(getfacl -cpn "$node" | sed -n '/^user:[0-9]/p')"
			[ "$acl" = "$expected_acl" ] || {
				printf 'FAIL: %s has named user ACLs %s, expected %s\n' \
					"$node" "${acl:-none}" "${expected_acl:-none}" >&2
				FAIL=1
			}
		done
	done
}

check_output_control()
{
	local controller=$1 reader=$2 sysnode node result
	local ctl="$STUB_ROOT/hermes-kmsctl"

	# Give the second account the same read access. The open must succeed
	# for both accounts so the denial comes from SET_OUTPUT itself.
	sysnode=(/sys/devices/platform/hermes-kms.1/drm/renderD*)
	node="/dev/dri/${sysnode[0]##*/}"
	setfacl -m "u:$reader:r" -- "$node"
	if result=$(runuser -u "$reader" -- env LC_ALL=C timeout -k 1s 2s \
		"$ctl" --device "$node" hold 1280x720@60 2>&1) ||
	   ! grep -qx 'SET_OUTPUT: Permission denied' <<<"$result"; then
		printf 'FAIL: expected SET_OUTPUT denial for %s on %s, got %s\n' "$reader" "$node" "$result" >&2
		FAIL=1
	fi
	setfacl -x "u:$reader" -- "$node"

	# hold disconnects the output and exits normally on SIGTERM.
	if ! result=$(runuser -u "$controller" -- timeout --preserve-status -k 1s 1s \
		"$ctl" --device "$node" hold 1280x720@60 2>&1) ||
	   ! grep -qx 'owner_assigned=true' <<<"$result"; then
		printf 'FAIL: expected %s to control %s, got %s\n' "$controller" "$node" "$result" >&2
		FAIL=1
	fi
}

[ "$(id -u)" -eq 0 ] || {
	printf 'run as root (virtme-ng --exec runs as root by default)\n' >&2
	exit 1
}
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ -x "$HELPER" ] || { printf 'setup helper not executable: %s\n' "$HELPER" >&2; exit 1; }
command -v seatd >/dev/null || { printf 'seatd is required in the VM\n' >&2; exit 1; }
[ ! -L /etc/hermes-kms ] || {
	printf 'refusing to test through symlink /etc/hermes-kms\n' >&2
	exit 1
}

[ -d /etc/hermes-kms ] && CONFIG_DIR_EXISTED=1
for path in "${CONFIG_FILES[@]}"; do
	if [ -e "$path" ] || [ -L "$path" ]; then
		install -d "$BACKUP_ROOT$(dirname "$path")"
		cp -a -- "$path" "$BACKUP_ROOT$path"
	fi
done
RESTORE_CONFIGS=1

# The test guest is disposable. Exercise the installed udev policy and ACL
# helper, not just the setup script's file output.
make -C "$REPO" install-core-configs DESTDIR=/ >/dev/null
udevadm control --reload-rules

cat >"$STUB_ROOT/systemctl" <<'STUB'
#!/bin/sh
printf '%s\n' "$*" >>"$HERMES_TEST_SYSTEMCTL_LOG"
STUB
chmod 0755 "$STUB_ROOT/systemctl"
cc -O2 -I"$REPO/include/uapi" -o "$STUB_ROOT/hermes-kmsctl" \
	"$REPO/tools/hermes-kmsctl/hermes_kmsctl.c"
chmod 0711 "$STUB_ROOT"
chmod 0755 "$STUB_ROOT/hermes-kmsctl"

target_uid="$(id -u nobody)"
printf '%s\n' \
	'# Managed by hermes-kms-setup. Grants one configured UID render-node access.' \
	"ACTION==\"add|change\", SUBSYSTEM==\"drm\", KERNEL==\"renderD[0-9]*\", OWNER=\"${target_uid}\"" \
	>/etc/udev/rules.d/90-hermes-kms-user.rules
DMESG_MARK="$(dmesg | wc -l)"
insmod "$KO" initial_enabled=0 hotplug_events=0 session_devices=2 outputs=1
LOADED_BY_TEST=1

env \
	HERMES_TEST_SYSTEMCTL_LOG="$SYSTEMCTL_LOG" \
	SUDO_UID="$target_uid" \
	PATH="$STUB_ROOT:$PATH" \
	"$HELPER" configure --user auto --session-devices 2

[ "$(cat /etc/hermes-kms/session-user)" = "$target_uid" ] || {
	printf 'FAIL: helper did not persist the target uid\n' >&2
	FAIL=1
}
grep -qx 'options hermes_kms initial_enabled=0 outputs=1 session_devices=2' \
	/etc/modprobe.d/hermes-kms.conf || {
	printf 'FAIL: helper did not persist the requested module topology\n' >&2
	FAIL=1
}
[ ! -e /etc/udev/rules.d/90-hermes-kms-user.rules ] || {
	printf 'FAIL: helper left the deprecated numeric OWNER rule installed\n' >&2
	FAIL=1
}
check_pool_access "$target_uid" 0 1 2
for index in 1 2; do
	for sysnode in /sys/devices/platform/hermes-kms."$index"/drm/renderD*; do
		[ -e "$sysnode" ] || continue
		node="/dev/dri/${sysnode##*/}"
		runuser -u nobody -- python3 -c \
			'import os,sys; fd=os.open(sys.argv[1], os.O_RDONLY); os.close(fd)' \
			"$node" || {
			printf 'FAIL: configured user cannot open %s read-only\n' "$node" >&2
			FAIL=1
		}
		if runuser -u nobody -- python3 -c \
			'import os,sys; fd=os.open(sys.argv[1], os.O_RDWR); os.close(fd)' \
			"$node" 2>/dev/null; then
			printf 'FAIL: configured user can open %s read/write\n' "$node" >&2
			FAIL=1
		fi
	done
done

check_output_control nobody bin
alternate_uid="$(id -u bin)"
env HERMES_TEST_SYSTEMCTL_LOG="$SYSTEMCTL_LOG" PATH="$STUB_ROOT:$PATH" \
	"$HELPER" configure --user "$alternate_uid" --session-devices 2 >/dev/null
check_pool_access "$alternate_uid" 0 1 2
check_output_control bin nobody

# A malformed session user must clear both private controllers and ACLs.
printf 'invalid-uid\n' >/etc/hermes-kms/session-user
udevadm trigger --subsystem-match=drm --action=change
udevadm settle
check_pool_access "" 0 1 2

printf '%s\n' "$alternate_uid" >/etc/hermes-kms/session-user
udevadm trigger --subsystem-match=drm --action=change
udevadm settle
check_pool_access "$alternate_uid" 0 1 2

grep -qx 'restart hermes-kms-seatd@1.service' "$SYSTEMCTL_LOG" || {
	printf 'FAIL: broker 1 was not restarted\n' >&2
	FAIL=1
}
grep -qx 'restart hermes-kms-seatd@2.service' "$SYSTEMCTL_LOG" || {
	printf 'FAIL: broker 2 was not restarted\n' >&2
	FAIL=1
}
if ! grep -qx 'disable hermes-kms-seatd@1.service' "$SYSTEMCTL_LOG" ||
   ! grep -qx 'disable hermes-kms-seatd@8.service' "$SYSTEMCTL_LOG"; then
	printf 'FAIL: legacy manually-enabled brokers were not migrated\n' >&2
	FAIL=1
fi
grep -qx 'stop hermes-kms-seatd@3.service' "$SYSTEMCTL_LOG" || {
	printf 'FAIL: stale brokers outside the configured pool were not stopped\n' >&2
	FAIL=1
}
if grep -q '^restart hermes-kms-seatd@3.service$' "$SYSTEMCTL_LOG"; then
	printf 'FAIL: helper restarted a broker outside the configured pool\n' >&2
	FAIL=1
fi

check_setup_failure()
{
	local requested=$1 message=$2 status=0
	env HERMES_TEST_SYSTEMCTL_LOG="$SYSTEMCTL_LOG" PATH="$STUB_ROOT:$PATH" \
		"$HELPER" configure --user "$requested" --session-devices 2 \
		>"$STUB_ROOT/stale.log" 2>&1 || status=$?
	if [ "$status" -ne 4 ] || ! grep -Fq "$message" "$STUB_ROOT/stale.log"; then
		printf 'FAIL: expected %s, got status %s\n' "$message" "$status" >&2
		cat "$STUB_ROOT/stale.log" >&2
		FAIL=1
	fi
}

# Model a udev installation that drains its queue without applying the
# change. Check an outdated controller and a missing private ACL separately.
printf '#!/bin/sh\nexit 0\n' >"$STUB_ROOT/udevadm"
chmod 0755 "$STUB_ROOT/udevadm"
check_setup_failure "$target_uid" 'failed to set controller'
for sysnode in /sys/devices/platform/hermes-kms.2/drm/renderD*; do
	setfacl -b -- "/dev/dri/${sysnode##*/}"
done
check_setup_failure "$alternate_uid" 'missing read-only ACL'
rm -f "$STUB_ROOT/udevadm"

set +e
mismatch_output="$(
	env \
		HERMES_TEST_SYSTEMCTL_LOG="$SYSTEMCTL_LOG" \
		SUDO_UID="$target_uid" \
		PATH="$STUB_ROOT:$PATH" \
		"$HELPER" configure --user auto --session-devices 3 2>&1
)"
mismatch_status=$?
set -e
[ "$mismatch_status" -eq 10 ] || {
	printf 'FAIL: a loaded-topology mismatch returned %s instead of 10\n' \
		"$mismatch_status" >&2
	FAIL=1
}
case "$mismatch_output" in
	*'configuration saved; reboot required'*) ;;
	*)
		printf 'FAIL: topology mismatch did not explain that a reboot is required\n' >&2
		FAIL=1
		;;
esac
grep -qx 'options hermes_kms initial_enabled=0 outputs=1 session_devices=3' \
	/etc/modprobe.d/hermes-kms.conf || {
	printf 'FAIL: reboot-required configuration was not saved for the next load\n' >&2
	FAIL=1
}

if ! timeout -k 1s 5s rmmod hermes_kms; then
	printf 'FAIL: module did not unload cleanly\n' >&2
	FAIL=1
else
	LOADED_BY_TEST=0
fi
SPLAT="$(dmesg | tail -n +"$((DMESG_MARK + 1))" | grep -E \
	'BUG:|KASAN|use-after-free|WARNING:|RIP:|slab corruption|Redzone|Poison|refcount|general protection|null pointer' \
	|| true)"
if [ -n "$SPLAT" ]; then
	printf '%s\n' "$SPLAT" >&2
	printf 'FAIL: kernel splat detected\n' >&2
	FAIL=1
fi

if [ "$FAIL" -ne 0 ]; then
	exit "$FAIL"
fi

printf 'PASS: setup verified SET_OUTPUT, controller and ACL changes, broker restarts and upgrade handling\n'
