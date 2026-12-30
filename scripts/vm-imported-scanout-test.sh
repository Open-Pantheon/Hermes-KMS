#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Exercise PRIME identity and modifier provenance without a physical GPU.
set -euo pipefail
[[ $(id -u) == 0 ]] && grep -q virtme /proc/cmdline || exit 1
cd "$(dirname "$0")/.."
[[ ! -d /sys/module/hermes_kms ]] || exit 1
modprobe udmabuf 2>/dev/null || true
[[ -c /dev/udmabuf ]] || { echo 'requires CONFIG_UDMABUF'; exit 77; }
modprobe drm_shmem_helper 2>/dev/null || true
insmod kernel/hermes-kms/hermes_kms.ko devices=1 outputs=1 initial_enabled=0 hotplug_events=0
trap 'timeout -k 1s 10s rmmod hermes_kms' EXIT
tools/hermes-imported-scanout-test/hermes-imported-scanout-test
