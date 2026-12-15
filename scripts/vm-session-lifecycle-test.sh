#!/usr/bin/env bash
# Hermes-KMS session capability lifecycle test.
#
# Runs in a disposable virtme-ng guest. It drives hermes-session-lifecycle,
# which holds an output as owner plus several capture descriptors in one
# process and checks that token rotation, binding revocation, binding
# accounting and blocked-wait wakeup behave as the UAPI promises.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/kernel/hermes-kms/hermes_kms.ko"
SRC="$REPO/scripts/hermes-session-lifecycle.c"
TEST_TMP="$(mktemp -d /tmp/hermes-session-lifecycle.XXXXXX)"
CTL="$REPO/tools/hermes-kmsctl/hermes-kmsctl"
BIN="$TEST_TMP/hermes-session-lifecycle"
SESSION_FILE="$TEST_TMP/session.auth"
CONTROL_FIFO="$TEST_TMP/control.fifo"
HOLD_PID=
WAIT_A=
WAIT_B=
FAIL=0
LOADED_BY_TEST=0

cleanup()
{
	local pid
	for pid in $WAIT_A $WAIT_B; do
		kill -TERM "$pid" 2>/dev/null || true
	done
	if [ -n "$HOLD_PID" ]; then
		kill -TERM "$HOLD_PID" 2>/dev/null || true
		wait "$HOLD_PID" 2>/dev/null || true
	fi
	if [ "$LOADED_BY_TEST" -eq 1 ]; then
		timeout -k 1s 5s rmmod hermes_kms 2>/dev/null || true
	fi
	rm -rf -- "$TEST_TMP"
}
trap cleanup EXIT

[ "$(id -u)" -eq 0 ] || {
	printf 'run as root (virtme-ng --exec runs as root by default)\n' >&2
	exit 1
}
[ -f "$KO" ] || { printf 'module not built: %s\n' "$KO" >&2; exit 1; }
[ ! -d /sys/module/hermes_kms ] || {
	printf 'hermes_kms is already loaded; use a disposable VM or unload it first\n' >&2
	exit 1
}

if ! cc -O2 -pthread -I"$REPO/include/uapi" \
	$(pkg-config --cflags libdrm) -o "$BIN" "$SRC" -ldrm \
	>"$TEST_TMP/build.log" 2>&1; then
	printf '### could not build hermes-session-lifecycle:\n' >&2
	cat "$TEST_TMP/build.log" >&2
	exit 1
fi

DMESG_MARK="$(dmesg | wc -l)"
insmod "$KO" initial_enabled=0 hotplug_events=0
LOADED_BY_TEST=1
sleep 0.5

"$BIN" || FAIL=1

# The same operations through the command-line holder. The owner's
# authorization lives in the descriptor that claimed the output, so a second
# hermes-kmsctl invocation can never rotate or revoke on its behalf; the holder
# reads the commands from its own control FIFO instead.
if [ ! -x "$CTL" ]; then
	printf 'control tool not built, skipping the CLI path: %s\n' "$CTL" >&2
else
	check()
	{
		if [ "$3" != "$2" ]; then
			printf 'FAIL: %s expected %s, got %s\n' \
				"$1" "$2" "${3:-<empty>}" >&2
			FAIL=1
		else
			printf 'ok: %s\n' "$1"
		fi
	}

	"$CTL" --session-file "$SESSION_FILE" --control "$CONTROL_FIFO" \
		hold 1280x720@60 >"$TEST_TMP/hold.log" 2>&1 &
	HOLD_PID=$!
	for _ in $(seq 1 50); do
		[ -s "$SESSION_FILE" ] && [ -p "$CONTROL_FIFO" ] && break
		sleep 0.1
	done
	if [ ! -s "$SESSION_FILE" ] || [ ! -p "$CONTROL_FIFO" ]; then
		printf 'FAIL: holder did not publish its session file and control FIFO\n'
		printf '### holder log:\n'
		cat "$TEST_TMP/hold.log" || true
		printf '### session file: %s control fifo: %s\n' \
			"$(ls -la "$SESSION_FILE" 2>&1)" \
			"$(ls -la "$CONTROL_FIFO" 2>&1)"
		FAIL=1
	else
		printf 'ok: holder published a session file and a control FIFO\n'
		check "control FIFO mode" 600 "$(stat -c %a "$CONTROL_FIFO")"

		cp -- "$SESSION_FILE" "$TEST_TMP/first.auth"
		chmod 0600 "$TEST_TMP/first.auth"
		if "$CTL" --session-file "$SESSION_FILE" status >/dev/null 2>&1; then
			printf 'ok: the published credential binds\n'
		else
			printf 'FAIL: the published credential did not bind\n' >&2
			FAIL=1
		fi

		printf 'rotate\n' > "$CONTROL_FIFO"
		for _ in $(seq 1 50); do
			cmp -s "$TEST_TMP/first.auth" "$SESSION_FILE" || break
			sleep 0.1
		done
		if cmp -s "$TEST_TMP/first.auth" "$SESSION_FILE"; then
			printf 'FAIL: rotate did not republish the session file\n' >&2
			FAIL=1
		else
			printf 'ok: rotate republished the session file\n'
		fi
		cp -- "$SESSION_FILE" "$TEST_TMP/second.auth"
		chmod 0600 "$TEST_TMP/second.auth"
		if "$CTL" --session-file "$TEST_TMP/first.auth" status \
			>/dev/null 2>&1; then
			printf 'FAIL: the retired credential still binds\n' >&2
			FAIL=1
		else
			printf 'ok: the retired credential no longer binds\n'
		fi
		if "$CTL" --session-file "$SESSION_FILE" status >/dev/null 2>&1; then
			printf 'ok: the rotated credential binds\n'
		else
			printf 'FAIL: the rotated credential did not bind\n' >&2
			FAIL=1
		fi

		# A token per consumer (uapi 16): revoke one consumer, keep the
		# other. Each consumer stays bound in a wait for a frame that never
		# comes, so only a revocation ends it before its 10 s timeout.
		hold_line()
		{
			local line=
			for _ in $(seq 1 50); do
				line="$(grep -m1 -- "$1" "$TEST_TMP/hold.log" || true)"
				[ -n "$line" ] && break
				sleep 0.1
			done
			printf '%s' "$line"
		}
		TOKEN_A="$TEST_TMP/consumer-a.auth"
		TOKEN_B="$TEST_TMP/consumer-b.auth"
		printf 'issue %s\n' "$TOKEN_A" > "$CONTROL_FIFO"
		check "first issued token" "issued token_id=1" \
			"$(hold_line '^issued token_id=1 ' | cut -d' ' -f1-2)"
		printf 'issue %s\n' "$TOKEN_B" > "$CONTROL_FIFO"
		check "second issued token" "issued token_id=2" \
			"$(hold_line '^issued token_id=2 ' | cut -d' ' -f1-2)"
		check "token file mode" 600 "$(stat -c %a "$TOKEN_A" 2>/dev/null)"
		cp -- "$TOKEN_A" "$TEST_TMP/consumer-a-copy.auth"
		chmod 0600 "$TEST_TMP/consumer-a-copy.auth"

		"$CTL" --session-file "$TOKEN_A" wait 999999999 10000 \
			>"$TEST_TMP/wait-a.log" 2>&1 &
		WAIT_A=$!
		"$CTL" --session-file "$TOKEN_B" wait 999999999 10000 \
			>"$TEST_TMP/wait-b.log" 2>&1 &
		WAIT_B=$!
		sleep 0.5
		printf 'query 1\n' > "$CONTROL_FIFO"
		check "token 1 bindings" "token_id=1 bound_count=1" \
			"$(hold_line '^token_id=1 bound_count=')"

		printf 'revoke-token 1\n' > "$CONTROL_FIFO"
		check "revoke-token 1" "revoked token_id=1 dropped=1" \
			"$(hold_line '^revoked token_id=1 ')"
		REVOKED_AT="$(date +%s)"
		wait "$WAIT_A" 2>/dev/null || true
		if grep -q 'Permission denied' "$TEST_TMP/wait-a.log" &&
		   [ "$(( $(date +%s) - REVOKED_AT ))" -lt 3 ]; then
			printf 'ok: token 1'"'"'s blocked wait ended with EACCES\n'
		else
			printf 'FAIL: token 1'"'"'s wait did not end with EACCES at once\n' >&2
			cat "$TEST_TMP/wait-a.log" >&2
			FAIL=1
		fi
		check "token 1's file removed" absent \
			"$([ -e "$TOKEN_A" ] && echo present || echo absent)"
		if kill -0 "$WAIT_B" 2>/dev/null; then
			printf 'ok: token 2'"'"'s consumer is still waiting\n'
		else
			printf 'FAIL: revoking token 1 ended token 2'"'"'s wait\n' >&2
			cat "$TEST_TMP/wait-b.log" >&2
			FAIL=1
		fi
		if "$CTL" --session-file "$TEST_TMP/consumer-a-copy.auth" status \
			>/dev/null 2>&1; then
			printf 'FAIL: the revoked consumer token still binds\n' >&2
			FAIL=1
		else
			printf 'ok: the revoked consumer token no longer binds\n'
		fi
		if "$CTL" --session-file "$TOKEN_B" status >/dev/null 2>&1 &&
		   "$CTL" --session-file "$SESSION_FILE" status >/dev/null 2>&1; then
			printf 'ok: token 2 and the session token still bind\n'
		else
			printf 'FAIL: revoking token 1 broke another token\n' >&2
			FAIL=1
		fi

		printf 'revoke\n' > "$CONTROL_FIFO"
		REVOKED_AT="$(date +%s)"
		wait "$WAIT_B" 2>/dev/null || true
		if grep -q 'Permission denied' "$TEST_TMP/wait-b.log" &&
		   [ "$(( $(date +%s) - REVOKED_AT ))" -lt 3 ]; then
			printf 'ok: revoke ended token 2'"'"'s wait as well\n'
		else
			printf 'FAIL: revoke did not end token 2'"'"'s wait at once\n' >&2
			cat "$TEST_TMP/wait-b.log" >&2
			FAIL=1
		fi
		for _ in $(seq 1 50); do
			[ -e "$TOKEN_B" ] || break
			sleep 0.1
		done
		check "token 2's file removed by revoke" absent \
			"$([ -e "$TOKEN_B" ] && echo present || echo absent)"
		for _ in $(seq 1 50); do
			[ -e "$SESSION_FILE" ] || break
			sleep 0.1
		done
		if [ -e "$SESSION_FILE" ]; then
			printf 'FAIL: revoke left a working credential published\n' >&2
			FAIL=1
		else
			printf 'ok: revoke removed the published credential\n'
		fi
		if "$CTL" --session-file "$TEST_TMP/second.auth" status \
			>/dev/null 2>&1; then
			printf 'FAIL: the pre-revocation credential still binds\n' >&2
			FAIL=1
		else
			printf 'ok: the pre-revocation credential no longer binds\n'
		fi

		# A misplaced option must be reported, not dropped.
		if "$CTL" hold 1280x720@60 --session-file "$TEST_TMP/x.auth" \
			>/dev/null 2>&1; then
			printf 'FAIL: an option after the command was accepted\n' >&2
			FAIL=1
		else
			printf 'ok: an option after the command is rejected\n'
		fi

		# An unknown command must be reported, not acted on.
		printf 'wat\n' > "$CONTROL_FIFO"
		sleep 0.3
		if kill -0 "$HOLD_PID" 2>/dev/null; then
			printf 'ok: the holder survived an unknown command\n'
		else
			printf 'FAIL: the holder exited on an unknown command\n' >&2
			FAIL=1
		fi
	fi

	kill -TERM "$HOLD_PID" 2>/dev/null || true
	wait "$HOLD_PID" 2>/dev/null || true
	HOLD_PID=
	[ -e "$CONTROL_FIFO" ] && {
		printf 'FAIL: the holder left its control FIFO behind\n' >&2
		FAIL=1
	}
	[ -e "$CONTROL_FIFO" ] || printf 'ok: the holder removed its control FIFO\n'
fi

SPLAT="$(dmesg | tail -n +"$((DMESG_MARK + 1))" |
	grep -E 'BUG:|WARNING:|use-after-free|general protection' || true)"
if [ -n "$SPLAT" ]; then
	printf '### kernel splat during the run:\n%s\n' "$SPLAT" >&2
	FAIL=1
fi

rmmod hermes_kms
LOADED_BY_TEST=0

if [ "$FAIL" -eq 0 ]; then
	printf '\nPASS: session capability lifecycle\n'
else
	printf '\nFAIL: session capability lifecycle\n' >&2
fi
exit "$FAIL"
