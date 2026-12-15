#!/usr/bin/env bash
# Build the IGT tests scripts/vm-igt-test.sh runs, for its IGT_TESTS_DIR.
#
#   scripts/vm-build-igt.sh VERSION DIR
#
# VERSION is an igt-gpu-tools tag; tests/igt-expected.txt was recorded with
# v2.6, and another release adds and renames subtests. The tests end up in
# DIR/tests, linked against DIR/lib, and the sources and objects are removed
# so that CI can cache DIR.
set -euo pipefail

[ "$#" -eq 2 ] || { sed -n '/^#   /s/^#   //p' "$0" >&2; exit 2; }
version=$1
dir=$2
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

[ ! -e "$dir" ] || { printf '%s already exists\n' "$dir" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

git -c advice.detachedHead=false clone -q --depth 1 --branch "$version" \
	https://gitlab.freedesktop.org/drm/igt-gpu-tools.git "$work/src"
# No vendor libdrm helpers, documentation or tools: only the generic tests.
meson setup "$work/build" "$work/src" -Dlibdrm_drivers= \
	-Dchamelium=disabled -Ddocs=disabled -Dman=disabled -Doverlay=disabled \
	-Drunner=disabled -Dtestplan=disabled -Dsphinx=disabled -Dvalgrind=disabled
mapfile -t tests < <("$REPO/scripts/vm-igt-test.sh" --list)
ninja -C "$work/build" "${tests[@]/#/tests/}"

# The tests find libigt through an $ORIGIN-relative rpath (../lib).
mkdir -p "$dir/tests" "$dir/lib"
for test in "${tests[@]}"; do
	cp "$work/build/tests/$test" "$dir/tests/"
done
cp -L "$work/build/lib/libigt.so.0" "$dir/lib/"
for test in "${tests[@]}"; do
	if ldd "$dir/tests/$test" | grep -q 'not found'; then
		printf '%s does not find its libraries:\n' "$test" >&2
		ldd "$dir/tests/$test" >&2
		exit 1
	fi
done
du -sh "$dir"
