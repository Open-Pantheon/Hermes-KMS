KERNELRELEASE ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KERNELRELEASE)/build
PWD := $(shell pwd)
INSTALL_BROKER ?= 0

# Build the module with the same toolchain the target kernel was built with.
# A clang-built kernel (e.g. CachyOS) needs LLVM=1; a gcc-built kernel must not
# set it. Detect from the kernel config so DKMS works across distros; callers
# can still override LLVM explicitly.
ifeq ($(origin LLVM), undefined)
LLVM := $(shell grep -qx 'CONFIG_CC_IS_CLANG=y' $(KDIR)/.config 2>/dev/null && echo 1 || echo 0)
endif

# Normalize the value passed to recursive kbuild. GNU make otherwise forwards
# a caller's command-line LLVM=0 through MAKEFLAGS even when it is omitted from
# the recipe, and current kbuild rejects 0. An explicit empty LLVM= overrides
# that inherited value and selects the normal GCC toolchain. Non-empty Clang
# selectors (LLVM=1, LLVM=-18, or a tool-prefix path) are forwarded unchanged.
ifeq ($(LLVM),0)
LLVM_FLAG := LLVM=
else ifneq ($(strip $(LLVM)),)
LLVM_FLAG := LLVM=$(LLVM)
else
LLVM_FLAG := LLVM=
endif

CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra
UAPI_CFLAGS := -I$(PWD)/include/uapi
IMPORT_CHECK_CFLAGS := $(shell pkg-config --cflags libva libva-drm libdrm 2>/dev/null)
IMPORT_CHECK_LIBS := $(shell pkg-config --libs libva libva-drm libdrm 2>/dev/null)
EGL_CHECK_CFLAGS := $(shell pkg-config --cflags libdrm gbm egl gl 2>/dev/null)
EGL_CHECK_LIBS := $(shell pkg-config --libs libdrm gbm egl gl 2>/dev/null)

# The CUDA stage of the EGL checker is opt-in: the tool compiles the stage out
# when HAVE_CUDA is not set, so hosts without the CUDA toolkit still build the
# full tools target. Enable with `make tools HAVE_CUDA=1` (needs cuda.h,
# cudaGL.h and libcuda; override CUDA_CFLAGS/CUDA_LIBS for non-default
# toolkit locations).
HAVE_CUDA ?= 0
CUDA_CFLAGS ?=
CUDA_LIBS ?= -lcuda
ifeq ($(HAVE_CUDA),1)
EGL_CHECK_CUDA_CFLAGS := -DHAVE_CUDA $(CUDA_CFLAGS)
EGL_CHECK_CUDA_LIBS := $(CUDA_LIBS)
else
EGL_CHECK_CUDA_CFLAGS :=
EGL_CHECK_CUDA_LIBS :=
endif
CURSOR_PROBE_CFLAGS := $(shell pkg-config --cflags libdrm 2>/dev/null)
CURSOR_PROBE_LIBS := $(shell pkg-config --libs libdrm 2>/dev/null)
UDEV_RULE_DIR ?= /etc/udev/rules.d
SYSTEM_UDEV_RULE_DIR ?= /usr/lib/udev/rules.d
PREFIX ?= /usr
UAPI_INCLUDE_DIR ?= $(PREFIX)/include/drm
HERMES_INCLUDE_DIR ?= $(PREFIX)/include/hermes-kms
HERMES_LICENSE_DIR ?= $(PREFIX)/share/licenses/hermes-kms
LIBDIR ?= $(PREFIX)/lib
PKGCONFIG_DIR ?= $(LIBDIR)/pkgconfig

DKMS_NAME := hermes-kms
DKMS_VERSION := $(shell awk '/^#define HERMES_KMS_DRIVER_MAJOR/{maj=$$3} /^#define HERMES_KMS_DRIVER_MINOR/{min=$$3} /^#define HERMES_KMS_DRIVER_PATCH/{pat=$$3} END{print maj"."min"."pat}' kernel/hermes-kms/hermes_kms_drv.h)
DKMS_SRC := /usr/src/$(DKMS_NAME)-$(DKMS_VERSION)

# The default build needs only the kernel toolchain and headers.
.PHONY: all full help modules tools lib obs-plugin clean clean-tools
.PHONY: check check-uapi check-mode check-session check-edid check-edid-conformity check-damage check-lib
.PHONY: dkms-install dkms-uninstall modules-install install-configs install-core-configs install-broker-configs
.PHONY: install-runtime-udev uninstall-runtime-udev install-dev-udev uninstall-dev-udev
.PHONY: uninstall-core-configs uninstall-broker-configs install-uapi uninstall-uapi install-lib uninstall-lib
.PHONY: install-obs-plugin uninstall-obs-plugin

all: modules

# Opt in to developer diagnostics that need libdrm, VAAPI, GBM, EGL and GL.
full: modules tools lib

help:
	@printf '%-25s %s\n' \
		'make'                 'Build the kernel module for KDIR (defaults to the running kernel)' \
		'make full'            'Build the module, diagnostic tools and libhermeskms' \
		'make tools'           'Build the control and diagnostic tools' \
		'make lib'             'Build libhermeskms' \
		'make gpu-pair'        'Build the KWin pairing preload' \
		'make kwin-probe'      'Build the optional libkwin 6.8 scanout probe and preload' \
		'make obs-plugin'      'Build the optional OBS Studio source' \
		'make check'           'Run userspace checks without loading the driver' \
		'make check-gpu-pair'  'Test GPU pairing with simulated devices' \
		'make aquamarine-preload' 'Build the Hyprland preload' \
		'make check-hyprland-helper' 'Test the Hyprland preload and launcher' \
		'make check-kwin-helper' 'Test the KWin launcher' \
		'make test-binaries'   'Build the DRM integration tests without running them' \
		'make clean-tools'     'Remove userspace build products' \
		'make clean'           'Also remove local module products, keeping build/ intact'
	@printf '\nSee docs/installation.md and docs/testing.md for dependencies and VM tests.\n'

GPU_CHECKS := check-nvidia-version check-frame-verify check-gpu-pattern check-gpu-modifiers
ifneq ($(strip $(EGL_CHECK_LIBS)),)
GPU_CHECKS += check-gpu-buffer
check-gpu-buffer: CFLAGS += $(EGL_CHECK_CFLAGS)
endif
check: check-release-version check-uapi check-mode check-session check-edid check-edid-conformity check-damage check-lib $(GPU_CHECKS)

.PHONY: $(GPU_CHECKS)
$(GPU_CHECKS): check-%: tests/%.c
	@set -eu; \
		test_bin="$$(mktemp "$${TMPDIR:-/tmp}/hermes-kms-$*.XXXXXX")"; \
		trap '$(RM) -- "$$test_bin"' EXIT; \
		$(CC) $(CFLAGS) -std=c11 -Werror -pedantic $< -o "$$test_bin"; \
		"$$test_bin"

.PHONY: check-release-version
check-release-version:
	@bash scripts/check-release-version.sh

# Pin public structure layouts and ioctl encodings on the native userspace ABI.
# When a compiler with 32-bit headers is present, compile the compat ABI too.
# All assertions are compile-time; an ABI failure remains fatal.
check-uapi:
	@set -eu; \
		test -n '$(CURSOR_PROBE_CFLAGS)' || { \
			printf 'missing libdrm pkg-config metadata\n' >&2; \
			exit 1; \
		}; \
		test_tmp="$$(mktemp -d "$${TMPDIR:-/tmp}/hermes-kms-uapi.XXXXXX")"; \
		cleanup() { $(RM) -r -- "$$test_tmp"; }; \
		trap cleanup EXIT; \
		trap 'exit 1' HUP INT TERM; \
		$(CC) $(CFLAGS) -std=c11 -Werror -pedantic \
			$(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) \
			tests/uapi-abi.c -o "$$test_tmp/uapi-abi-native"; \
		"$$test_tmp/uapi-abi-native"; \
		printf 'UAPI ABI: native PASS\n'; \
		if printf '#include <drm/hermes_kms_drm.h>\n' | \
			$(CC) -m32 $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) \
			-x c -c - -o "$$test_tmp/m32-probe.o" >/dev/null 2>&1; then \
			$(CC) -m32 $(CFLAGS) -std=c11 -Werror -pedantic \
				$(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) \
				-c tests/uapi-abi.c -o "$$test_tmp/uapi-abi-32.o"; \
			printf 'UAPI ABI: 32-bit compile PASS\n'; \
		else \
			printf 'UAPI ABI: 32-bit SKIP (32-bit compiler/headers unavailable)\n'; \
			fi

check-mode:
	@set -eu; \
		test_bin="$$(mktemp "$${TMPDIR:-/tmp}/hermes-kms-mode.XXXXXX")"; \
		trap '$(RM) -- "$$test_bin"' EXIT; \
		$(CC) $(CFLAGS) -std=c11 -Werror -pedantic tests/mode-parser.c -o "$$test_bin"; \
		"$$test_bin"

# Exercise the file-backed CLI credential transport without loading the driver.
check-session:
	@set -eu; \
		test -n '$(CURSOR_PROBE_CFLAGS)' || { \
			printf 'missing libdrm pkg-config metadata\n' >&2; \
			exit 1; \
		}; \
		test_tmp="$$(mktemp -d "$${TMPDIR:-/tmp}/hermes-kms-session.XXXXXX")"; \
		cleanup() { $(RM) -r -- "$$test_tmp"; }; \
		trap cleanup EXIT; \
		trap 'exit 1' HUP INT TERM; \
		$(CC) $(CFLAGS) -std=c11 -Werror -pedantic \
			$(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) \
			tests/session-file.c -o "$$test_tmp/session-file"; \
		"$$test_tmp/session-file"; \
		printf 'session file helper: native PASS\n'; \
		if printf 'int main(void) { return 0; }\n' | \
			$(CC) -m32 -x c - -o "$$test_tmp/m32-probe" >/dev/null 2>&1; then \
			$(CC) -m32 $(CFLAGS) -std=c11 -Werror -pedantic \
				$(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) \
				tests/session-file.c -o "$$test_tmp/session-file-32"; \
			"$$test_tmp/session-file-32"; \
			printf 'session file helper: 32-bit PASS\n'; \
		else \
			printf 'session file helper: 32-bit SKIP (multilib compiler/runtime unavailable)\n'; \
		fi

# Build libhermeskms strictly and check its refusals, exports and headers
# without a driver; tests/libhermeskms covers capture in a guest.
check-lib:
	@CC='$(CC)' CFLAGS='$(CFLAGS)' scripts/check-libhermeskms.sh

# Validate the synthetic EDID the module hands to compositors. A bad checksum
# makes the block vanish and a too-narrow range descriptor silently filters
# advertised modes, so both are pinned here rather than discovered on a desktop.
# Needs no libdrm: the generator header is deliberately free of kernel-only
# constructs so it can be compiled on the host.
check-edid:
	@set -eu; \
		test_tmp="$$(mktemp -d "$${TMPDIR:-/tmp}/hermes-kms-edid.XXXXXX")"; \
		cleanup() { $(RM) -r -- "$$test_tmp"; }; \
		trap cleanup EXIT; \
		trap 'exit 1' HUP INT TERM; \
		$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
			tests/edid.c -o "$$test_tmp/edid"; \
		"$$test_tmp/edid"; \
		printf 'synthetic EDID: PASS\n'

# The damage region list and history the module compiles, against a bitmap.
check-damage:
	@set -eu; \
		test_bin="$$(mktemp "$${TMPDIR:-/tmp}/hermes-kms-damage.XXXXXX")"; \
		trap '$(RM) -- "$$test_bin"' EXIT; \
		$(CC) $(CFLAGS) -std=c11 -Werror -pedantic tests/damage-regions.c -o "$$test_bin"; \
		"$$test_bin"; \
		printf 'damage regions: PASS\n'

# Run a real EDID parser over the same generated bytes. check-edid proves the
# generator agrees with the test; this proves it still agrees with edid-decode,
# which is the part a shared author cannot vouch for. What the parser decodes is
# always enforced; its --check finding set is compared against
# tests/edid-conformity.expected only on the edid-decode version that recorded
# it, since rule coverage varies by version. SKIPs when edid-decode is absent.
check-edid-conformity:
	@CC='$(CC)' scripts/check-edid-conformity.sh

# Install the driver via DKMS so it persists across reboots and rebuilds for
# every new kernel (the same mechanism evdi-dkms uses). Run as root. Registered
# versions are removed before source directories so a DKMS failure leaves the
# matching /usr/src trees available for diagnosis and recovery.
dkms-install:
	@set -eu; \
		dkms_status="$$(dkms status)"; \
		versions="$$(printf '%s\n' "$$dkms_status" | \
			awk -F '[/,:]' '$$1 == "$(DKMS_NAME)" && $$2 != "" && !seen[$$2]++ { print $$2 }')"; \
		for version in $$versions; do \
			dkms remove -m '$(DKMS_NAME)' -v "$$version" --all; \
		done; \
		for src in /usr/src/$(DKMS_NAME)-*; do \
			[ -d "$$src" ] || continue; \
			$(RM) -r -- "$$src"; \
		done
	install -dm755 '$(DKMS_SRC)'
	cp -a Makefile dkms.conf include kernel '$(DKMS_SRC)/'
	@# Keep the source template release-independent; DKMS validates the installed
	@# copy against the version passed to add/build/install.
	@test "$$(grep -c '^PACKAGE_VERSION=' '$(DKMS_SRC)/dkms.conf')" -eq 1
	sed -i 's/^PACKAGE_VERSION=.*/PACKAGE_VERSION="$(DKMS_VERSION)"/' '$(DKMS_SRC)/dkms.conf'
	@grep -Fqx 'PACKAGE_VERSION="$(DKMS_VERSION)"' '$(DKMS_SRC)/dkms.conf'
	dkms add -m '$(DKMS_NAME)' -v '$(DKMS_VERSION)'
	dkms build -m '$(DKMS_NAME)' -v '$(DKMS_VERSION)'
	dkms install -m '$(DKMS_NAME)' -v '$(DKMS_VERSION)'
	$(MAKE) install-runtime-udev
	$(MAKE) install-uapi DESTDIR=
	@printf 'Hermes-KMS installed via DKMS.\n'
	@if grep -q '^hermes_kms ' /proc/modules 2>/dev/null; then \
		printf 'An older Hermes-KMS module is already loaded; reboot once to activate version %s.\n' '$(DKMS_VERSION)'; \
	else \
		modprobe hermes_kms; \
	fi
	@if [ '$(INSTALL_BROKER)' = 1 ]; then \
		printf 'To prepare the private-session pool for this user, run:\n'; \
		printf '  sudo /usr/lib/hermes-kms/hermes-kms-setup configure --user auto\n'; \
	fi

dkms-uninstall:
	@set -eu; \
		dkms_status="$$(dkms status)"; \
		versions="$$(printf '%s\n' "$$dkms_status" | \
			awk -F '[/,:]' '$$1 == "$(DKMS_NAME)" && $$2 != "" && !seen[$$2]++ { print $$2 }')"; \
		for version in $$versions; do \
			dkms remove -m '$(DKMS_NAME)' -v "$$version" --all; \
		done; \
		for src in /usr/src/$(DKMS_NAME)-*; do \
			[ -d "$$src" ] || continue; \
			$(RM) -r -- "$$src"; \
		done
	$(MAKE) uninstall-runtime-udev
	$(MAKE) uninstall-uapi DESTDIR=
	@printf 'Hermes-KMS removed from DKMS.\n'

modules:
	$(MAKE) -C $(KDIR) M=$(PWD)/kernel/hermes-kms $(LLVM_FLAG) modules

# Install a built module straight into a kernel's module tree, without DKMS.
#
# DKMS assumes a writable /usr and a kernel that can be rebuilt against on the
# running system. Image-based distributions (Bazzite, Silverblue, SteamOS and
# other bootc/ostree systems) have neither: /usr is read-only at runtime, and
# the module has to be baked in while the image is being built instead. There
# the module is compiled once against the image's kernel and dropped into
# /usr/lib/modules/$(KERNELRELEASE)/extra, which is what akmods and every
# ublue-os kmod image do.
#
#   make modules KERNELRELEASE=<kver> KDIR=/usr/lib/modules/<kver>/build
#   make modules-install KERNELRELEASE=<kver> DESTDIR=/
modules-install: MODULE_DEST := $(DESTDIR)/usr/lib/modules/$(KERNELRELEASE)/extra/hermes-kms
modules-install:
	install -Dm0644 kernel/hermes-kms/hermes_kms.ko '$(MODULE_DEST)/hermes_kms.ko'
	@# depmod resolves the tree through lib/modules, which is only the same as
	@# usr/lib/modules on a merged-/usr root. A bare staging DESTDIR has neither
	@# that symlink nor the rest of the kernel's module tree, so skip it there
	@# and say so, instead of failing a build that is otherwise complete.
	@if [ -d "$(DESTDIR)/lib/modules/$(KERNELRELEASE)" ]; then \
		depmod -b "$(DESTDIR)/" -a "$(KERNELRELEASE)"; \
	else \
		printf 'skipping depmod: no module tree at %s — run "depmod -a %s" on the target\n' \
			'$(DESTDIR)/lib/modules/$(KERNELRELEASE)' '$(KERNELRELEASE)' >&2; \
	fi
	@printf 'installed %s\n' '$(MODULE_DEST)/hermes_kms.ko'

# The module options, autoload entry, udev rules and seat helper, installed
# under /usr so they survive on an image-based system. Split out from
# install-runtime-udev because that target reloads udev and systemd, which
# cannot work inside an image build.
install-configs: install-core-configs install-broker-configs

install-core-configs:
	install -Dm0644 packaging/modules-load.d/hermes-kms.conf \
		'$(DESTDIR)/usr/lib/modules-load.d/hermes-kms.conf'
	install -Dm0644 packaging/modprobe.d/hermes-kms.conf \
		'$(DESTDIR)/usr/lib/modprobe.d/hermes-kms.conf'
	install -Dm0644 udev/72-hermes-kms-render-access.rules \
		'$(DESTDIR)$(SYSTEM_UDEV_RULE_DIR)/72-hermes-kms-render-access.rules'
	install -Dm0644 udev/92-hermes-kms-access.rules \
		'$(DESTDIR)$(SYSTEM_UDEV_RULE_DIR)/92-hermes-kms-access.rules'
	install -Dm0644 udev/95-hermes-kms-host-access.rules \
		'$(DESTDIR)$(SYSTEM_UDEV_RULE_DIR)/95-hermes-kms-host-access.rules'
	install -Dm0755 scripts/hermes-kms-render-acl \
		'$(DESTDIR)/usr/lib/hermes-kms/hermes-kms-render-acl'
	install -Dm0755 scripts/hermes-kms-unload \
		'$(DESTDIR)/usr/bin/hermes-kms-unload'
	install -Dm0755 scripts/hermes-kms-rebind \
		'$(DESTDIR)/usr/bin/hermes-kms-rebind'
	install -Dm0755 scripts/hermes-kms-display \
		'$(DESTDIR)/usr/bin/hermes-kms-display'
	install -Dm0644 packaging/systemd/hermes-kms-displays.service \
		'$(DESTDIR)/usr/lib/systemd/system/hermes-kms-displays.service'

install-broker-configs:
	install -Dm0644 udev/72-hermes-kms-session-seats.rules \
		'$(DESTDIR)$(SYSTEM_UDEV_RULE_DIR)/72-hermes-kms-session-seats.rules'
	install -Dm0755 scripts/hermes-kms-seatd-instance \
		'$(DESTDIR)/usr/lib/hermes-kms/hermes-kms-seatd-instance'
	install -Dm0755 scripts/hermes-kms-setup \
		'$(DESTDIR)/usr/lib/hermes-kms/hermes-kms-setup'
	install -Dm0644 packaging/systemd/hermes-kms-seatd@.service \
		'$(DESTDIR)/usr/lib/systemd/system/hermes-kms-seatd@.service'
	install -Dm0644 packaging/polkit/io.github.mroz59.hermes-kms.policy \
		'$(DESTDIR)/usr/share/polkit-1/actions/io.github.mroz59.hermes-kms.policy'

# Public, application-neutral headers for external controllers and capture
# consumers. The MIT helper is optional; the DRM UAPI remains usable directly.
install-uapi:
	install -Dm0644 include/uapi/drm/hermes_kms_drm.h \
		'$(DESTDIR)$(UAPI_INCLUDE_DIR)/hermes_kms_drm.h'
	install -Dm0644 tools/hermes_session.h \
		'$(DESTDIR)$(HERMES_INCLUDE_DIR)/hermes_session.h'
	install -Dm0644 LICENSES/MIT.txt \
		'$(DESTDIR)$(HERMES_LICENSE_DIR)/MIT.txt'

uninstall-uapi:
	$(RM) '$(DESTDIR)$(UAPI_INCLUDE_DIR)/hermes_kms_drm.h'
	$(RM) '$(DESTDIR)$(HERMES_INCLUDE_DIR)/hermes_session.h'
	$(RM) '$(DESTDIR)$(HERMES_LICENSE_DIR)/MIT.txt'
	-rmdir '$(DESTDIR)$(HERMES_INCLUDE_DIR)'
	-rmdir '$(DESTDIR)$(HERMES_LICENSE_DIR)'

# libhermeskms: the capture cycle as a C library (docs/libhermeskms.md). It
# needs only the UAPI header. The soname changes only with an incompatible
# ABI; new functions go in a new node of lib/libhermeskms.map.
LIBHERMESKMS_SONAME := libhermeskms.so.0
LIBHERMESKMS := lib/$(LIBHERMESKMS_SONAME)

lib: $(LIBHERMESKMS) lib/libhermeskms.so

$(LIBHERMESKMS): lib/hermeskms.c lib/hermeskms.h lib/libhermeskms.map include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -fPIC -shared $(UAPI_CFLAGS) \
		-Wl,-soname,$(LIBHERMESKMS_SONAME) -Wl,--version-script=lib/libhermeskms.map \
		-Wl,-z,defs $(LDFLAGS) -o $@ lib/hermeskms.c

lib/libhermeskms.so: $(LIBHERMESKMS)
	ln -sf $(LIBHERMESKMS_SONAME) $@

# The OBS Studio source (docs/obs.md), with the library built in. Needs
# libobs's development files; no other target builds it.
OBS_PLUGIN := tools/obs-hermes-kms/hermes-kms.so
OBS_PLUGIN_DIR ?= $(LIBDIR)/obs-plugins
OBS_DATA_DIR ?= $(PREFIX)/share/obs/obs-plugins/hermes-kms

obs-plugin: $(OBS_PLUGIN)

$(OBS_PLUGIN): tools/obs-hermes-kms/hermes_kms_display.c lib/hermeskms.c lib/hermeskms.h \
		tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@pkg-config --exists libobs || \
		{ printf 'libobs development files not found\n' >&2; exit 1; }
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu17 -fPIC -fvisibility=hidden -shared $(UAPI_CFLAGS) \
		-I$$(pkg-config --variable=includedir libobs)/obs \
		$$(pkg-config --cflags libobs libdrm) -Wl,-z,defs $(LDFLAGS) -o $@ \
		tools/obs-hermes-kms/hermes_kms_display.c lib/hermeskms.c $$(pkg-config --libs libobs)

install-obs-plugin: $(OBS_PLUGIN)
	install -Dm0755 $(OBS_PLUGIN) '$(DESTDIR)$(OBS_PLUGIN_DIR)/hermes-kms.so'
	install -d '$(DESTDIR)$(OBS_DATA_DIR)/locale'
	install -m0644 tools/obs-hermes-kms/data/locale/*.ini '$(DESTDIR)$(OBS_DATA_DIR)/locale/'

uninstall-obs-plugin:
	$(RM) '$(DESTDIR)$(OBS_PLUGIN_DIR)/hermes-kms.so'
	$(RM) '$(DESTDIR)$(OBS_DATA_DIR)/locale/en-US.ini'
	$(RM) '$(DESTDIR)$(OBS_DATA_DIR)/locale/pt-BR.ini'

install-lib: install-uapi $(LIBHERMESKMS)
	install -Dm0755 $(LIBHERMESKMS) '$(DESTDIR)$(LIBDIR)/$(LIBHERMESKMS_SONAME)'
	ln -sf $(LIBHERMESKMS_SONAME) '$(DESTDIR)$(LIBDIR)/libhermeskms.so'
	install -Dm0644 lib/hermeskms.h '$(DESTDIR)$(HERMES_INCLUDE_DIR)/hermeskms.h'
	install -d '$(DESTDIR)$(PKGCONFIG_DIR)'
	sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@LIBDIR@|$(LIBDIR)|' \
		-e 's|@INCLUDEDIR@|$(PREFIX)/include|' -e 's|@VERSION@|$(DKMS_VERSION)|' \
		lib/libhermeskms.pc.in > '$(DESTDIR)$(PKGCONFIG_DIR)/libhermeskms.pc'

uninstall-lib:
	$(RM) '$(DESTDIR)$(LIBDIR)/$(LIBHERMESKMS_SONAME)' '$(DESTDIR)$(LIBDIR)/libhermeskms.so'
	$(RM) '$(DESTDIR)$(HERMES_INCLUDE_DIR)/hermeskms.h'
	$(RM) '$(DESTDIR)$(PKGCONFIG_DIR)/libhermeskms.pc'
	-rmdir '$(DESTDIR)$(HERMES_INCLUDE_DIR)'

# Compositor preload that pairs Hermes-KMS cards with the real GPU so the
# compositor renders on the GPU and hands buffers to the card by dma-buf,
# instead of a per-frame CPU copy. Needs libdrm and gbm headers only.
GPU_PAIR_CFLAGS := $(shell pkg-config --cflags libdrm gbm 2>/dev/null)
GPU_PAIR_LIBS := $(shell pkg-config --libs libdrm 2>/dev/null)

# Keep the compositor development files optional, including for packagers.
KWIN_PROBE := tools/hermes-kwin-probe/hermes-kwin-probe
KWIN_INCLUDE ?= /usr/include/kwin
KWIN_PROBE_DEPS := Qt6Gui Qt6Qml libdrm gbm epoxy
.PHONY: kwin-probe
kwin-probe: gpu-pair $(KWIN_PROBE)

$(KWIN_PROBE): tools/hermes-kwin-probe/hermes_kwin_probe.cpp tools/hermes-kwin-probe/pixels.h \
	tools/hermes-gpu-scanout-test/pattern.h tools/hermes-gpu-scanout-test/pattern_gl.h
	@test -f "$(KWIN_INCLUDE)/core/gpumanager.h" || { echo 'Set KWIN_INCLUDE to the KWin 6.8 include directory' >&2; exit 1; }
	@pkg-config --print-errors --exists $(KWIN_PROBE_DEPS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++23 -fPIC -Wall -Wextra -I"$(KWIN_INCLUDE)" \
		$$(pkg-config --cflags $(KWIN_PROBE_DEPS)) -o $@ $< $(LDFLAGS) \
		-lkwin $$(pkg-config --libs $(KWIN_PROBE_DEPS))

.PHONY: gpu-pair check-gpu-pair check-kwin-helper install-compositor
gpu-pair: tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so

tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so: tools/hermes-kms-gpu-pair/hermes_kms_gpu_pair.c tools/hermes_preload.h
	@test -n "$(GPU_PAIR_CFLAGS)$(GPU_PAIR_LIBS)" || { printf 'missing libdrm/gbm pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -shared $(GPU_PAIR_CFLAGS) $(LDFLAGS) -o $@ $< -ldl $(GPU_PAIR_LIBS)

check-gpu-pair: tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so
	$(CC) $(CFLAGS) $(GPU_PAIR_CFLAGS) -o tools/hermes-kms-gpu-pair/test_gpu_pair \
		tools/hermes-kms-gpu-pair/test_gpu_pair.c tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so \
		-Wl,-rpath,'$$ORIGIN' $(GPU_PAIR_LIBS)
	tools/hermes-kms-gpu-pair/test_gpu_pair

# hermes-kms-kwin runs stock KWin on a Hermes-KMS card with the preload above
# (see docs/compositors.md). Its test uses stand-in devices and a stand-in KWin.
check-kwin-helper: tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so
	HERMES_KMS_KWIN_TEST_PRELOAD=tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so \
		sh tools/hermes-kms-kwin/test-hermes-kms-kwin.sh

# The same for Hyprland, where one answer of libdrm's is enough. Its test runs
# the preload between stand-ins for libdrm and for libaquamarine.
HYPRLAND_DIR := tools/hermes-kms-hyprland
AQUAMARINE_PRELOAD := $(HYPRLAND_DIR)/libhermes-kms-aquamarine.so

.PHONY: aquamarine-preload check-hyprland-helper
aquamarine-preload: $(AQUAMARINE_PRELOAD)

$(AQUAMARINE_PRELOAD): $(HYPRLAND_DIR)/hermes_kms_aquamarine.c tools/hermes_preload.h
	@test -n "$(GPU_PAIR_LIBS)" || { printf 'missing libdrm pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -shared $(GPU_PAIR_CFLAGS) $(LDFLAGS) -o $@ $< -ldl $(GPU_PAIR_LIBS)

check-hyprland-helper: $(AQUAMARINE_PRELOAD)
	$(CC) $(CFLAGS) $(GPU_PAIR_CFLAGS) -DSTAND_IN_DRM -fPIC -shared \
		-o $(HYPRLAND_DIR)/libdrm-stand-in.so $(HYPRLAND_DIR)/test_aquamarine.c
	$(CC) $(CFLAGS) $(GPU_PAIR_CFLAGS) -DSTAND_IN_CALLER -fPIC -shared \
		-o $(HYPRLAND_DIR)/libaquamarine-stand-in.so $(HYPRLAND_DIR)/test_aquamarine.c
	$(CC) $(CFLAGS) $(GPU_PAIR_CFLAGS) -o $(HYPRLAND_DIR)/test_aquamarine \
		$(HYPRLAND_DIR)/test_aquamarine.c $(HYPRLAND_DIR)/libaquamarine-stand-in.so \
		$(HYPRLAND_DIR)/libdrm-stand-in.so -Wl,-rpath,'$$ORIGIN'
	LD_PRELOAD="$(CURDIR)/$(AQUAMARINE_PRELOAD)" $(HYPRLAND_DIR)/test_aquamarine
	LD_PRELOAD="$(CURDIR)/$(AQUAMARINE_PRELOAD)" $(HYPRLAND_DIR)/test_aquamarine --safe-mode
	HERMES_KMS_HYPRLAND_TEST_PRELOAD=$(AQUAMARINE_PRELOAD) \
		sh $(HYPRLAND_DIR)/test-hermes-kms-hyprland.sh

# The compositor support files, at the paths hermes-kms-kwin and its callers expect.
install-compositor: tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so $(AQUAMARINE_PRELOAD)
	install -Dm0755 $(AQUAMARINE_PRELOAD) \
		'$(DESTDIR)/usr/lib/hermes-kms/libhermes-kms-aquamarine.so'
	install -Dm0755 $(HYPRLAND_DIR)/hermes-kms-hyprland \
		'$(DESTDIR)/usr/lib/hermes-kms/hermes-kms-hyprland'
	install -Dm0644 $(HYPRLAND_DIR)/hyprland-hermes-kms.desktop \
		'$(DESTDIR)/usr/share/wayland-sessions/hyprland-hermes-kms.desktop'
	install -Dm0755 tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so \
		'$(DESTDIR)/usr/lib/hermes-kms/libhermes-kms-gpu-pair.so'
	install -Dm0755 tools/hermes-kms-kwin/hermes-kms-kwin \
		'$(DESTDIR)/usr/lib/hermes-kms/hermes-kms-kwin'
	install -Dm0644 packaging/systemd/plasma-kwin_wayland.service.d/hermes-kms.conf \
		'$(DESTDIR)/usr/lib/systemd/user/plasma-kwin_wayland.service.d/hermes-kms.conf'

TOOL_BINARIES := tools/hermes-cursor-probe/hermes_cursor_probe \
	tools/hermes-egl-import-check/hermes-egl-import-check \
	tools/hermes-egl-import-check/pitch-detect \
	tools/hermes-gpu-scanout-test/hermes-gpu-scanout-test \
	tools/hermes-hdr-metadata-test/hermes-hdr-metadata-test \
	tools/hermes-import-cache-check/hermes-import-cache-check \
	tools/hermes-imported-scanout-test/hermes-imported-scanout-test \
	tools/hermes-kms-import-check/hermes-kms-import-check \
	tools/hermes-kmsctl/hermes-kmsctl \
	tools/hermes-pixel-peek/hermes_pixel_peek \
	tools/hermes-sysmem-import-check/hermes-sysmem-import-check

tools: $(TOOL_BINARIES)

tools/hermes-kmsctl/hermes-kmsctl: tools/hermes-kmsctl/hermes_kmsctl.c tools/hermes_mode.h tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) -o $@ $<

tools/hermes-kms-import-check/hermes-kms-import-check: tools/hermes-kms-import-check/hermes_kms_import_check.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@test -n "$(IMPORT_CHECK_LIBS)" || { printf 'missing libva/libva-drm/libdrm pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) $(IMPORT_CHECK_CFLAGS) -o $@ $< $(IMPORT_CHECK_LIBS)

tools/hermes-gpu-scanout-test/hermes-gpu-scanout-test: tools/hermes-gpu-scanout-test/hermes_gpu_scanout_test.c tools/hermes-gpu-scanout-test/gpu_buffer.h tools/hermes-gpu-scanout-test/modifiers.h tools/hermes-gpu-scanout-test/pattern.h tools/hermes-gpu-scanout-test/pattern_gl.h tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h tools/hermes_nvidia_version.h
	@test -n "$(EGL_CHECK_LIBS)" || { printf 'missing libdrm/gbm/egl/gl pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) -std=c11 -Werror $(UAPI_CFLAGS) $(EGL_CHECK_CFLAGS) -o $@ $< $(EGL_CHECK_LIBS)

tools/hermes-import-cache-check/hermes-import-cache-check: tools/hermes-import-cache-check/hermes_import_cache_check.c tools/hermes-gpu-scanout-test/gpu_buffer.h tools/hermes-gpu-scanout-test/modifiers.h tools/hermes-gpu-scanout-test/pattern.h tools/hermes_nvidia_version.h
	@test -n "$(EGL_CHECK_LIBS)" || { printf 'missing libdrm/gbm/egl/gl pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) -std=c11 -Werror $(EGL_CHECK_CFLAGS) -o $@ $< $(EGL_CHECK_LIBS)

tools/hermes-egl-import-check/hermes-egl-import-check: tools/hermes-egl-import-check/hermes_egl_import_check.c tools/hermes-egl-import-check/frame_verify.h tools/hermes-gpu-scanout-test/pattern.h tools/hermes_nvidia_version.h tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@test -n "$(EGL_CHECK_LIBS)" || { printf 'missing libdrm/gbm/egl/gl pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) $(EGL_CHECK_CFLAGS) $(EGL_CHECK_CUDA_CFLAGS) -o $@ $< $(EGL_CHECK_LIBS) $(EGL_CHECK_CUDA_LIBS)

tools/hermes-imported-scanout-test/hermes-imported-scanout-test: tools/hermes-imported-scanout-test/hermes_imported_scanout_test.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@test -n "$(CURSOR_PROBE_LIBS)" || { printf 'missing libdrm pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tools/hermes-hdr-metadata-test/hermes-hdr-metadata-test: tools/hermes-hdr-metadata-test/hermes_hdr_metadata_test.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@test -n "$(CURSOR_PROBE_LIBS)" || { printf 'missing libdrm pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) -std=c11 -Werror $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tools/hermes-sysmem-import-check/hermes-sysmem-import-check: tools/hermes-sysmem-import-check/hermes_sysmem_import_check.c
	@test -n "$(EGL_CHECK_LIBS)" || { printf 'missing libdrm/gbm/egl/gl pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) $(EGL_CHECK_CFLAGS) -o $@ $< $(EGL_CHECK_LIBS)

tools/hermes-egl-import-check/pitch-detect: tools/hermes-egl-import-check/pitch_detect.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@test -n "$(EGL_CHECK_LIBS)" || { printf 'missing libdrm/gbm/egl/gl pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) $(EGL_CHECK_CFLAGS) -o $@ $< $(EGL_CHECK_LIBS)

tools/hermes-pixel-peek/hermes_pixel_peek: tools/hermes-pixel-peek/hermes_pixel_peek.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) -o $@ $<

tools/hermes-cursor-probe/hermes_cursor_probe: tools/hermes-cursor-probe/hermes_cursor_probe.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	@test -n "$(CURSOR_PROBE_LIBS)" || { printf 'missing libdrm pkg-config metadata\n' >&2; exit 1; }
	$(CC) $(CFLAGS) $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

install-runtime-udev:
	$(MAKE) install-core-configs DESTDIR=
	@if [ '$(INSTALL_BROKER)' = 1 ]; then \
		$(MAKE) install-broker-configs DESTDIR=; \
	fi
	@# The rule moved from 70- to 72- so systemd's 70-uaccess.rules cannot
	@# re-add the tag it removes; drop the stale copy from older installs.
	$(RM) $(SYSTEM_UDEV_RULE_DIR)/70-hermes-kms-session-seats.rules
	@if [ -f /etc/udev/rules.d/90-hermes-kms-user.rules ] && \
		grep -qx '# Managed by hermes-kms-setup. Grants one configured UID render-node access.' \
			/etc/udev/rules.d/90-hermes-kms-user.rules; then \
		$(RM) /etc/udev/rules.d/90-hermes-kms-user.rules; \
	fi
	-systemctl daemon-reload
	-udevadm control --reload-rules
	-udevadm trigger --subsystem-match=drm --action=change

uninstall-runtime-udev:
	$(MAKE) uninstall-core-configs
	@if [ '$(INSTALL_BROKER)' = 1 ]; then \
		$(MAKE) uninstall-broker-configs; \
	fi
	-systemctl daemon-reload
	-udevadm control --reload-rules
	-udevadm trigger --subsystem-match=drm --action=change

uninstall-core-configs:
	$(RM) /usr/lib/modules-load.d/hermes-kms.conf
	$(RM) /usr/lib/modprobe.d/hermes-kms.conf
	$(RM) $(SYSTEM_UDEV_RULE_DIR)/72-hermes-kms-render-access.rules
	$(RM) $(SYSTEM_UDEV_RULE_DIR)/92-hermes-kms-access.rules
	$(RM) $(SYSTEM_UDEV_RULE_DIR)/95-hermes-kms-host-access.rules
	$(RM) /usr/lib/hermes-kms/hermes-kms-render-acl
	$(RM) /usr/bin/hermes-kms-unload
	$(RM) /usr/bin/hermes-kms-rebind
	-systemctl disable hermes-kms-displays.service
	$(RM) /usr/bin/hermes-kms-display
	$(RM) /usr/lib/systemd/system/hermes-kms-displays.service

uninstall-broker-configs:
	-systemctl stop 'hermes-kms-seatd@*.service'
	@if [ -f /etc/udev/rules.d/90-hermes-kms-user.rules ] && \
		grep -qx '# Managed by hermes-kms-setup. Grants one configured UID render-node access.' \
			/etc/udev/rules.d/90-hermes-kms-user.rules; then \
		$(RM) /etc/udev/rules.d/90-hermes-kms-user.rules; \
	fi
	@if [ -f /etc/modprobe.d/hermes-kms.conf ] && \
		grep -qx '# Managed by hermes-kms-setup. Connectors stay disabled until owned.' \
			/etc/modprobe.d/hermes-kms.conf; then \
		$(RM) /etc/modprobe.d/hermes-kms.conf; \
	fi
	@if [ -f /etc/modules-load.d/hermes-kms.conf ] && \
		[ "$$(cat /etc/modules-load.d/hermes-kms.conf)" = hermes_kms ]; then \
		$(RM) /etc/modules-load.d/hermes-kms.conf; \
	fi
	@if [ -f /etc/hermes-kms/session-user ] && \
		grep -Eq '^[0-9]+$$' /etc/hermes-kms/session-user && \
		[ "$$(wc -l </etc/hermes-kms/session-user)" -eq 1 ]; then \
		$(RM) /etc/hermes-kms/session-user; \
	fi
	-rmdir /etc/hermes-kms
	$(RM) -r -- /run/hermes-kms-seatd
	$(RM) $(SYSTEM_UDEV_RULE_DIR)/72-hermes-kms-session-seats.rules
	$(RM) $(SYSTEM_UDEV_RULE_DIR)/70-hermes-kms-session-seats.rules
	$(RM) /usr/lib/systemd/system/hermes-kms-seatd@.service
	$(RM) /usr/lib/hermes-kms/hermes-kms-seatd-instance
	$(RM) /usr/lib/hermes-kms/hermes-kms-setup
	$(RM) /usr/share/polkit-1/actions/io.github.mroz59.hermes-kms.policy

install-dev-udev:
	install -m 0644 udev/99-hermes-kms-ignore-seat.rules $(UDEV_RULE_DIR)/99-hermes-kms-ignore-seat.rules
	$(RM) $(UDEV_RULE_DIR)/70-hermes-kms-ignore-seat.rules
	udevadm control --reload-rules
	udevadm trigger --subsystem-match=drm --action=change || true
	@printf 'installed %s\n' '$(UDEV_RULE_DIR)/99-hermes-kms-ignore-seat.rules'
	@printf 'Hermes-KMS primary nodes use group video, mode 0660, and uaccess for non-root control.\n'
	@printf 'If an old hermes_kms module is still open, log out/in or close openers, then run sudo rmmod hermes_kms.\n'

uninstall-dev-udev:
	$(RM) $(UDEV_RULE_DIR)/70-hermes-kms-ignore-seat.rules
	$(RM) $(UDEV_RULE_DIR)/99-hermes-kms-ignore-seat.rules
	udevadm control --reload-rules
	udevadm trigger --subsystem-match=drm --action=change || true
	@printf 'removed Hermes-KMS development udev rules\n'

# Keep the guest runner and cleanup in sync with the integration build.
TEST_BINARIES := tests/capture-bench tests/color-pipeline tests/damage tests/events \
	tests/explicit-sync tests/flip-events tests/frame-crop tests/fuzz tests/hdr-capture \
	tests/hdr-leftover tests/hdr-luminance tests/hotplug-races tests/libhermeskms \
	tests/mode-limits \
	tests/scanout-modifiers tests/session-isolation tests/writeback
OPTIONAL_BINARIES := $(OBS_PLUGIN) tests/obs-source $(KWIN_PROBE) \
	tools/hermes-kms-gpu-pair/libhermes-kms-gpu-pair.so tools/hermes-kms-gpu-pair/test_gpu_pair \
	$(AQUAMARINE_PRELOAD) $(HYPRLAND_DIR)/test_aquamarine \
	$(HYPRLAND_DIR)/libdrm-stand-in.so $(HYPRLAND_DIR)/libaquamarine-stand-in.so

clean-tools:
	$(RM) -- $(TOOL_BINARIES) $(TEST_BINARIES) $(OPTIONAL_BINARIES)
	$(RM) -- $(LIBHERMESKMS) lib/libhermeskms.so

clean: clean-tools
	@if [ -f '$(KDIR)/Makefile' ]; then \
		$(MAKE) -C '$(KDIR)' M='$(PWD)/kernel/hermes-kms' $(LLVM_FLAG) clean; \
	else \
		$(RM) kernel/hermes-kms/*.o kernel/hermes-kms/*.ko \
			kernel/hermes-kms/*.mod kernel/hermes-kms/*.mod.c \
			kernel/hermes-kms/Module.symvers kernel/hermes-kms/modules.order \
			kernel/hermes-kms/.*.cmd kernel/hermes-kms/.module-common.o; \
		$(RM) -r -- kernel/hermes-kms/.tmp_versions; \
		printf 'kernel build tree unavailable; removed local module artifacts directly\n'; \
	fi

.PHONY: test-binaries check-hdr-build
# Build only. The tests run under scripts/vm-run-tests.sh in disposable guests.
test-binaries: $(TEST_BINARIES)

# Keep the existing target for CI, packagers and older instructions.
check-hdr-build: test-binaries tools/hermes-hdr-metadata-test/hermes-hdr-metadata-test

tests/hdr-capture: tests/hdr-capture.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror -pthread $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/capture-bench: tests/capture-bench.c tools/hermes_mode.h include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror -pthread $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/session-isolation: tests/session-isolation.c include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror -pthread $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/events: tests/events.c include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror -pthread $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/damage: tests/damage.c include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/flip-events tests/explicit-sync tests/frame-crop tests/hdr-leftover tests/hdr-luminance tests/mode-limits: %: %.c include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/fuzz tests/hotplug-races: %: %.c include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=gnu11 -Werror -pthread $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/scanout-modifiers: tests/scanout-modifiers.c
	$(CC) $(CFLAGS) -std=c11 -Werror $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS)

tests/writeback: tests/writeback.c include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=c11 -Werror $(UAPI_CFLAGS) $(CURSOR_PROBE_CFLAGS) -o $@ $< $(CURSOR_PROBE_LIBS) -lm

# Hosts a real libobs with the plugin in it.
tests/obs-source: tests/obs-source.c tools/hermes_session.h include/uapi/drm/hermes_kms_drm.h
	$(CC) $(CFLAGS) -std=gnu17 $(UAPI_CFLAGS) -I$$(pkg-config --variable=includedir libobs)/obs \
		$$(pkg-config --cflags libobs libdrm wayland-client) -o $@ $< \
		$$(pkg-config --libs libobs libdrm wayland-client) -lm -pthread

# Links the built library, found next to the test through its rpath.
tests/color-pipeline: tests/color-pipeline.c lib/libhermeskms.so lib/hermeskms.h
	$(CC) $(CFLAGS) -std=c11 -Werror $(UAPI_CFLAGS) -Ilib $(CURSOR_PROBE_CFLAGS) \
		-o $@ $< -Llib -lhermeskms -Wl,-rpath,'$$ORIGIN/../lib' $(CURSOR_PROBE_LIBS) -lm

tests/libhermeskms: tests/libhermeskms.c lib/libhermeskms.so lib/hermeskms.h
	$(CC) $(CFLAGS) -std=c11 -Werror -pthread $(UAPI_CFLAGS) -Ilib $(CURSOR_PROBE_CFLAGS) \
		-o $@ $< -Llib -lhermeskms -Wl,-rpath,'$$ORIGIN/../lib' $(CURSOR_PROBE_LIBS)
