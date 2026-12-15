#!/usr/bin/env bash
# Build a kernel.org release with the sanitizers in scripts/vm-debug.config,
# for scripts/vm-run-tests.sh --kernel.
#
#   scripts/vm-build-kernel.sh VERSION DIR
#
# DIR ends up holding what the tests use: the kernel image, the modules
# virtme-ng loads, and what building hermes_kms against it needs. Sources
# and objects are removed, so that CI can cache the tree.
set -euo pipefail

[ "$#" -eq 2 ] || { sed -n '/^#   /s/^#   //p' "$0" >&2; exit 2; }
version=$1
tree=$2
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
base="https://cdn.kernel.org/pub/linux/kernel/v${version%%.*}.x"

[ ! -e "$tree" ] || { printf '%s already exists\n' "$tree" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

curl -fsSL -o "$work/linux.tar.xz" "$base/linux-$version.tar.xz"
expected=$(curl -fsSL "$base/sha256sums.asc" | awk -v f="linux-$version.tar.xz" '$2 == f { print $1 }')
[ -n "$expected" ] || { printf 'kernel.org lists no checksum for linux-%s\n' "$version" >&2; exit 1; }
printf '%s  %s\n' "$expected" "$work/linux.tar.xz" | sha256sum -c --quiet -
tar -xf "$work/linux.tar.xz" -C "$work"
mv "$work/linux-$version" "$tree"

cd "$tree"
vng --build --config "$REPO/scripts/vm-debug.config"

# Checked only now: the options the tests rely on depend on others, and
# a missing dependency drops them from the configuration without an error.
missing=$(grep -E '^CONFIG_[A-Z0-9_]+=y$' "$REPO/scripts/vm-debug.config" | grep -vxFf .config || true)
[ -z "$missing" ] || { printf 'the kernel was built without:\n%s\n' "$missing" >&2; exit 1; }

# Building an external module needs the configuration, the headers, the
# Makefiles, Module.symvers and the host tools in scripts/ and tools/
# (objtool), not the kernel's own sources and objects.
find . \( -name '*.o' -o -name '*.c' -o -name '*.cmd' \) \
	! -path './scripts/*' ! -path './tools/*' -delete
rm -rf Documentation vmlinux.unstripped .tmp_vmlinux*
du -sh "$tree"
