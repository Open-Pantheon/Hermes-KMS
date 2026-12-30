#!/usr/bin/env bash
# Check libhermeskms without a driver.
#
# Builds the library with warnings as errors, runs tests/libhermeskms-host.c
# against it, and checks that it exports exactly the functions its header
# declares, all under the version nodes of lib/libhermeskms.map. The header
# must also compile as C++. A 32-bit build runs when a multilib compiler is
# present. tests/libhermeskms.c covers the capture cycle with the driver
# loaded, in a guest (scripts/vm-libhermeskms-test.sh).
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CC=${CC:-cc}
CXX=${CXX:-c++}
# shellcheck disable=SC2206 # CFLAGS is a list of words
cflags=(${CFLAGS:--O2 -g -Wall -Wextra})

tmp="$(mktemp -d "${TMPDIR:-/tmp}/libhermeskms.XXXXXX")"
trap 'rm -rf -- "$tmp"' EXIT

# build DIR [compiler flags...]: the library and the host test, then run it.
build()
{
	local dir=$1
	shift
	mkdir -p "$dir"
	"$CC" "${cflags[@]}" "$@" -std=c11 -Werror -pedantic -fPIC -shared \
		-I"$REPO/include/uapi" -Wl,-soname,libhermeskms.so.0 \
		-Wl,--version-script="$REPO/lib/libhermeskms.map" -Wl,-z,defs \
		-o "$dir/libhermeskms.so.0" "$REPO/lib/hermeskms.c"
	ln -sf libhermeskms.so.0 "$dir/libhermeskms.so"
	"$CC" "${cflags[@]}" "$@" -std=c11 -Werror -pedantic \
		-I"$REPO/lib" -I"$REPO/include/uapi" \
		-o "$dir/host-test" "$REPO/tests/libhermeskms-host.c" \
		-L"$dir" -lhermeskms -Wl,-rpath,"$dir"
	"$dir/host-test"
	"$CC" "${cflags[@]}" "$@" -std=c11 -Werror -pedantic \
		-I"$REPO/include/uapi" -o "$dir/wait-test" "$REPO/tests/libhermeskms-wait.c"
	"$dir/wait-test"
}

build "$tmp/native"
printf 'libhermeskms: native PASS\n'

exports=$(nm -D --defined-only "$tmp/native/libhermeskms.so.0" |
	awk '$2 == "T" { print $3 }' | sort)
nodes=$(sed -n 's/^\(HERMESKMS_[0-9]*\) {.*/\1/p' "$REPO/lib/libhermeskms.map" |
	paste -sd '|')
unversioned=$(printf '%s\n' "$exports" | grep -Ev "@@($nodes)\$" || true)
if [ -n "$unversioned" ]; then
	printf 'libhermeskms: exported outside the nodes of the map (%s):\n%s\n' \
		"$nodes" "$unversioned" >&2
	exit 1
fi
exported=$(printf '%s\n' "$exports" | sed 's/@@.*//')
mapped=$(sed -n 's/^[[:space:]]*\(hermeskms_[a-z_]*\);$/\1/p' \
	"$REPO/lib/libhermeskms.map" | sort)
declared=$(grep -o '\bhermeskms_[a-z_]*(' "$REPO/lib/hermeskms.h" | tr -d '(' | sort -u)
if [ "$exported" != "$mapped" ] || [ "$exported" != "$declared" ]; then
	printf 'libhermeskms: the exports, the map and the header disagree\n' >&2
	diff <(printf '%s\n' "$exported") <(printf '%s\n' "$mapped") >&2 || true
	diff <(printf '%s\n' "$exported") <(printf '%s\n' "$declared") >&2 || true
	exit 1
fi
printf 'libhermeskms: %d exports PASS\n' "$(printf '%s\n' "$exported" | wc -l)"

if command -v "$CXX" >/dev/null; then
	printf '#include "hermeskms.h"\n' |
		"$CXX" -x c++ -std=c++11 -Wall -Wextra -Werror -pedantic \
			-I"$REPO/lib" -I"$REPO/include/uapi" -fsyntax-only -
	printf 'libhermeskms: C++ header PASS\n'
else
	printf 'libhermeskms: C++ header SKIP (no %s)\n' "$CXX"
fi

if printf 'int main(void) { return 0; }\n' |
	"$CC" -m32 -x c - -o "$tmp/m32-probe" >/dev/null 2>&1; then
	build "$tmp/m32" -m32
	printf 'libhermeskms: 32-bit PASS\n'
else
	printf 'libhermeskms: 32-bit SKIP (multilib compiler/runtime unavailable)\n'
fi
