#!/bin/sh
# SPDX-License-Identifier: MIT
# Tests for hermes-kms-hyprland with stand-in devices, sysfs and Hyprland:
#   sh tools/hermes-kms-hyprland/test-hermes-kms-hyprland.sh
# card0 is a Hermes-KMS host card, card1 a GPU, card2 a second GPU, card3 a
# Hermes-KMS session card and card4 a display-only card of another driver.
set -u
unset LD_PRELOAD AQ_DRM_DEVICES

here=$(cd "$(dirname "$0")" && pwd)
helper=$here/hermes-kms-hyprland
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
failures=0
ok() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n' "$1"; failures=$((failures + 1)); }
expect() { # name, command status, expected status
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (status $2, expected $3)"; fi
}
has() { # name, file, fixed string
	if grep -qF -- "$3" "$2"; then ok "$1"; else bad "$1: no '$3' in:"; sed 's/^/     /' "$2"; fi
}

device() { # real node, returns its stand-in sysfs directory
	set -- $(stat -L -c '%t %T' "$1")
	printf '%s/sys/dev/char/%d:%d/device' "$t" "0x$1" "0x$2"
}
mkdir -p "$t/dri" "$t/bin"
i=0
for node in null zero full random urandom; do
	ln -s "/dev/$node" "$t/dri/card$i"
	mkdir -p "$(device "/dev/$node")"
	i=$((i + 1))
done
echo host > "$(device /dev/null)/hermes_kms_role"
echo session > "$(device /dev/random)/hermes_kms_role"
# Hermes-KMS cards have a render node too; the role is what tells them apart.
mkdir -p "$(device /dev/null)/drm/renderD128" "$(device /dev/zero)/drm/renderD129" \
	"$(device /dev/full)/drm/renderD130"
echo 0 > "$(device /dev/zero)/boot_vga"
echo 1 > "$(device /dev/full)/boot_vga"

# A real shared object to preload: the built library from make, else an empty one.
lib=${HERMES_KMS_HYPRLAND_TEST_PRELOAD:-}
if [ -n "$lib" ]; then
	cp "$lib" "$t/libhermes-kms-aquamarine.so"
elif ! ${CC:-cc} -shared -o "$t/libhermes-kms-aquamarine.so" -x c /dev/null 2> /dev/null; then
	echo "cannot build a stand-in preload (set HERMES_KMS_HYPRLAND_TEST_PRELOAD or CC)"; exit 1
fi
cat > "$t/bin/Hyprland" <<'EOF'
#!/bin/sh
echo "args=$*"
# This process does not use Aquamarine, so the preload must stay for its children.
echo "LD_PRELOAD=${LD_PRELOAD-unset}"
echo "AQ_DRM_DEVICES=${AQ_DRM_DEVICES-unset}"
exit 7
EOF
printf '#!/bin/sh\nexec Hyprland "$@"\n' > "$t/bin/start-hyprland"
chmod 0755 "$t/bin/Hyprland" "$t/bin/start-hyprland"

export HERMES_KMS_HYPRLAND_SYSFS="$t/sys" HERMES_KMS_HYPRLAND_DEVDIR="$t/dri"
run() { PATH="$t/bin:/usr/bin:/bin" sh "$helper" "$@" > "$t/out" 2> "$t/err"; }
pre=$t/libhermes-kms-aquamarine.so
d=$t/dri

run --version; has "version" "$t/out" "hermes-kms-hyprland 1"
run; expect "no command" $? 2
run --nonsense -- start-hyprland; expect "unknown option" $? 2

# A boot display among the GPUs: Aquamarine's own choice stands.
run --preload "$pre" -- start-hyprland -- --config x; expect "the command's status" $? 7
has "arguments" "$t/out" "args=-- --config x"
has "the preload reaches Hyprland" "$t/out" "LD_PRELOAD=$pre"
has "default cards" "$t/out" "AQ_DRM_DEVICES=unset"
LD_PRELOAD='' AQ_DRM_DEVICES=/x run --preload "$pre" -- start-hyprland
has "the user's cards" "$t/out" "AQ_DRM_DEVICES=/x"

# No boot display: a GPU goes first, not the Hermes-KMS card that is card0.
echo 0 > "$(device /dev/full)/boot_vga"
run --preload "$pre" -- start-hyprland
has "GPU first" "$t/out" "AQ_DRM_DEVICES=$d/card1:$d/card2:$d/card4:$d/card0"
AQ_DRM_DEVICES=/x run --preload "$pre" -- start-hyprland
has "the user's cards again" "$t/out" "AQ_DRM_DEVICES=/x"
run --preload "$pre" --gpu "$d/card2" -- start-hyprland
has "chosen GPU" "$t/out" "AQ_DRM_DEVICES=$d/card2:$d/card1:$d/card4:$d/card0"

# One card.
AQ_DRM_DEVICES=/x run --preload "$pre" --card "$d/card3" -- start-hyprland
has "a session card" "$t/out" "AQ_DRM_DEVICES=$d/card1:$d/card3"
run --preload "$pre" --card "$d/card1" -- start-hyprland; expect "a GPU as the card" $? 3
run --preload "$pre" --gpu "$d/card0" -- start-hyprland; expect "a Hermes-KMS card as the GPU" $? 3
run --check --preload "$pre" --card "$d/card3"; expect "check" $? 0
has "check says what" "$t/out" "ok gpu=$d/card1 devices=$d/card1:$d/card3 preload=$pre hermes=$d/card3"

# Without the preload the desktop still starts, but not for one given card.
run --preload "$t/none.so" -- start-hyprland; expect "no preload: still starts" $? 7
has "no preload: unchanged" "$t/out" "LD_PRELOAD=unset"
has "no preload: says why" "$t/err" "none.so is missing"
run --preload "$t/none.so" --card "$d/card3" -- start-hyprland; expect "no preload for a card" $? 3
run --check --preload "$t/none.so"; expect "check without the preload" $? 3
printf '#!/bin/sh\necho "$1 cap_sys_nice=ep"\n' > "$t/bin/getcap"; chmod 0755 "$t/bin/getcap"
run --preload "$pre" -- start-hyprland; expect "file capabilities: still starts" $? 7
has "file capabilities: unchanged" "$t/out" "LD_PRELOAD=unset"
has "file capabilities: says why" "$t/err" "has file capabilities"

[ "$failures" = 0 ] || exit 1
echo "hermes-kms-hyprland: all tests passed"
