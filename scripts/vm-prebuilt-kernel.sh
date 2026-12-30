#!/usr/bin/env bash
# Download the kernel scripts/vm-build-kernel.sh would build, already built.
#
#   scripts/vm-prebuilt-kernel.sh fetch VERSION DIR        # download it to DIR
#   scripts/vm-prebuilt-kernel.sh pack VERSION TREE OUTDIR # what a release holds
#   scripts/vm-prebuilt-kernel.sh tag VERSION              # the release's name
#
# A release is named after what the kernel was built from, so that a change
# to scripts/vm-debug.config never runs on a kernel built without it: there
# is no release of that name until one is published. `fetch` then exits with
# 3, and the kernel has to be built. The releases are built on Ubuntu 24.04,
# and so are the host tools in them that build external modules.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RELEASES=${HERMES_VM_KERNEL_RELEASES:-https://github.com/Open-Pantheon/vm-kernels/releases/download}
# Raise it when `pack` changes what it keeps, or virtme-ng its version:
# the options virtme-ng adds to the configuration depend on it.
FORMAT='1 virtme-ng 1.42'

usage() { sed -n '/^#   /s/^#   //p' "$0" >&2; exit 2; }
die() { printf '%s\n' "$*" >&2; exit 1; }

release_tag() {
	local id
	id=$({ printf '%s\n' "$FORMAT"; cat "$REPO/scripts/vm-debug.config" "$REPO/scripts/vm-build-kernel.sh"; } | sha256sum)
	printf 'linux-%s-debug-%s\n' "$1" "${id:0:12}"
}

# What the tests use: the image and modules the guests boot, and what
# building an external module needs.
kernel_files() {
	find . \( -path ./.git -o -path ./Documentation -o -path ./tools/testing \) -prune -o \
		\( -type f -o -type l \) \( \
			-path ./.config -o -path ./Module.symvers -o -path ./System.map -o \
			-path './modules.*' -o -path './.virtme_mods/*' -o -path ./arch/x86/boot/bzImage -o \
			-path './include/*' -o -path './arch/x86/include/*' -o \
			-path './scripts/*' -o -path './tools/objtool/*' -o \
			-name 'Makefile*' -o -name 'Kbuild*' -o -name 'Kconfig*' -o -name '*.ko' \
		\) -print0 | sort -z
}

[ "$#" -ge 2 ] || usage
action=$1
version=$2
tag=$(release_tag "$version")
archive=$tag-x86_64.tar.zst

case $action:$# in
tag:2)
	printf '%s\n' "$tag"
	;;
pack:4)
	out=$(cd "$4" && pwd)
	cd "$3"
	[ -f arch/x86/boot/bzImage ] || die "$3 holds no kernel image"
	kernel_files | tar --null --no-recursion -T - --owner=0 --group=0 --numeric-owner -cf - |
		zstd -q -19 -T0 -o "$out/$archive"
	{
		printf 'Linux %s\n' "$version"
		printf 'Compiler: %s\n' "$(sed -n 's/^CONFIG_CC_VERSION_TEXT="\(.*\)"$/\1/p' .config)"
		printf 'Hermes-KMS: %s\n' "$(git -C "$REPO" rev-parse HEAD)"
		printf 'Format: %s\n' "$FORMAT"
	} > "$out/BUILD-INFO.txt"
	cp .config "$out/config"
	(cd "$out" && sha256sum -- "$archive" BUILD-INFO.txt config > SHA256SUMS)
	du -h "$out/$archive"
	;;
fetch:3)
	tree=$3
	[ ! -e "$tree" ] || die "$tree already exists"
	work=$(mktemp -d)
	trap 'rm -rf -- "$work"' EXIT
	get() { curl --silent --show-error --location --retry 3 --connect-timeout 15 --max-time 300 "$@"; }
	status=$(get --output "$work/SHA256SUMS" --write-out '%{http_code}' "$RELEASES/$tag/SHA256SUMS")
	case $status in
	200) ;;
	404) printf 'no kernel is published as %s\n' "$tag" >&2; exit 3 ;;
	*) die "$RELEASES/$tag/SHA256SUMS: HTTP $status" ;;
	esac
	get --fail --output "$work/$archive" "$RELEASES/$tag/$archive"
	(cd "$work" && grep -F "  $archive" SHA256SUMS | sha256sum --check --strict --quiet -)
	mkdir -p "$tree"
	tar --zstd -xf "$work/$archive" -C "$tree"
	printf '%s: %s\n' "$tree" "$tag"
	;;
*)
	usage
	;;
esac
