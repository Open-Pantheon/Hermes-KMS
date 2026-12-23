// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Modes that a DRM master may ask for and must not get.
 *
 * The vblank timer runs at the mode's own rate, so a mode is also a request to
 * interrupt the CPU that often. DRM takes any timings from userspace, checks
 * little more than their order, and computes the frame's duration in 32 bits.
 * Timings made to overflow it look like no rate at all to a check of the refresh
 * rate, and give a timer with a period of a few ns: some 200000 vblanks a
 * second, which cost half a CPU on the machine this was written on.
 *
 * Each mode below is offered to the driver in a TEST_ONLY commit, which decides
 * without programming anything.
 *
 * Usage: mode-limits [--commit N]
 *
 * --commit sets mode N for real and keeps its vblanks on until it is killed.
 *
 * Needs a free Hermes-KMS card: run it from scripts/vm-mode-limits-test.sh.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define WIDTH 1920
#define HEIGHT 1080

static struct {
	int fd;
	uint32_t crtc, connector, plane, fb;
} t = { .fd = -1 };

struct test_mode {
	const char *name;
	bool accepted;
	drmModeModeInfo mode;
};

/* 1080p with the given totals, clock in kHz and flags. */
static drmModeModeInfo timings(uint16_t htotal, uint16_t vtotal, uint32_t clock,
			       uint32_t flags, uint16_t vscan)
{
	return (drmModeModeInfo){
		.clock = clock,
		.hdisplay = WIDTH, .hsync_start = WIDTH, .hsync_end = WIDTH, .htotal = htotal,
		.vdisplay = HEIGHT, .vsync_start = HEIGHT, .vsync_end = HEIGHT, .vtotal = vtotal,
		.vscan = vscan, .flags = flags, .name = "test",
	};
}

/* The scan count that makes DRM's 16-bit product with an odd vtotal 1. */
static uint16_t vscan_to_one_line(uint16_t vtotal)
{
	uint16_t inverse = 1;

	for (int i = 0; i < 4; i++)
		inverse *= 2 - vtotal * inverse;
	return inverse;
}

/*
 * Totals whose frame, at a clock of 1 kHz, lasts a few ns after DRM keeps only
 * the low 32 bits of its duration.
 */
static drmModeModeInfo truncated_frame(void)
{
	for (uint32_t v = HEIGHT; v < 32768; v++)
		for (uint32_t h = WIDTH; h < 65536; h++)
			if ((uint32_t)((uint64_t)h * v * 1000000) - 1 < 1000 &&
			    (uint64_t)h * v <= INT_MAX)
				return timings(h, v, 1, 0, 0);
	return timings(WIDTH, HEIGHT, 1, 0, 0);
}

static uint32_t property(uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(t.fd, object, type);
	uint32_t id = 0;

	for (uint32_t i = 0; props && i < props->count_props; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(t.fd, props->props[i]);

		if (prop && !strcmp(prop->name, name))
			id = prop->prop_id;
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static int open_card(void)
{
	for (int i = 0; i < 64; i++) {
		struct drm_hermes_kms_identity identity = { 0 };
		drmVersionPtr version;
		char path[64];
		bool ours;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		ours = version && !strcmp(version->name, "hermes-kms");
		drmFreeVersion(version);
		if (ours && !ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity)) {
			t.fd = fd;
			t.crtc = identity.crtc_id;
			t.connector = identity.connector_id;
			t.plane = identity.plane_id;
			return 0;
		}
		close(fd);
	}
	return -1;
}

static int set_up(void)
{
	struct drm_hermes_kms_set_output request = {
		.enabled = 1, .width = WIDTH, .height = HEIGHT, .refresh_hz = 60,
	};
	struct drm_mode_create_dumb create = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

	if (open_card()) {
		fprintf(stderr, "mode-limits: no Hermes-KMS card\n");
		return -1;
	}
	if (drmSetClientCap(t.fd, DRM_CLIENT_CAP_ATOMIC, 1) ||
	    ioctl(t.fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request) ||
	    drmIoctl(t.fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) {
		perror("mode-limits: setting the output up");
		return -1;
	}
	handles[0] = create.handle;
	pitches[0] = create.pitch;
	return drmModeAddFB2(t.fd, WIDTH, HEIGHT, DRM_FORMAT_XRGB8888, handles, pitches,
			     offsets, &t.fb, 0);
}

/* Offer a mode. 0 when the driver takes it, else the error it refused it with. */
static int commit(const drmModeModeInfo *mode, uint32_t flags)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	uint32_t blob = 0;
	int ret;

	ret = drmModeCreatePropertyBlob(t.fd, mode, sizeof(*mode), &blob);
	if (ret)
		return -ret;

#define ADD(object, type, name, value) \
	drmModeAtomicAddProperty(req, object, property(object, type, name), value)
	ADD(t.connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", t.crtc);
	ADD(t.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
	ADD(t.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
	ADD(t.plane, DRM_MODE_OBJECT_PLANE, "FB_ID", t.fb);
	ADD(t.plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", t.crtc);
	ADD(t.plane, DRM_MODE_OBJECT_PLANE, "SRC_W", (uint64_t)WIDTH << 16);
	ADD(t.plane, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)HEIGHT << 16);
	ADD(t.plane, DRM_MODE_OBJECT_PLANE, "CRTC_W", WIDTH);
	ADD(t.plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", HEIGHT);
#undef ADD
	ret = drmModeAtomicCommit(t.fd, req, flags | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
	drmModeAtomicFree(req);
	drmModeDestroyPropertyBlob(t.fd, blob);
	return -ret;
}

int main(int argc, char **argv)
{
	const struct test_mode modes[] = {
		{ "1080p60", true, timings(2200, 1125, 148500, 0, 0) },
		{ "1080p60, scanned once", true, timings(2200, 1125, 148500, 0, 1) },
		{ "1080p at the 240 Hz limit", true, timings(2200, 1125, 594000, 0, 0) },
		{ "1080p at 1 Hz", true, timings(2200, 1125, 2475, 0, 0) },
		{ "1080p at 250 Hz", false, timings(2200, 1125, 618750, 0, 0) },
		{ "a line count that overflows to 1", false,
		  timings(2200, 1125, INT_MAX, 0, vscan_to_one_line(1125)) },
		{ "a frame time that overflows to a few ns", false, truncated_frame() },
		{ "a pixel count that overflows", false, timings(65535, 65535, 257000000, 0, 0) },
		{ "1080p below 1 Hz", false, timings(2200, 1125, 990, 0, 0) },
		{ "1 kHz pixel clock", false, timings(2200, 1125, 1, 0, 0) },
		{ "interlaced", false, timings(2200, 1125, 74250, DRM_MODE_FLAG_INTERLACE, 0) },
		{ "double-scanned", false, timings(2200, 1125, 297000, DRM_MODE_FLAG_DBLSCAN, 0) },
		{ "each line scanned twice", false, timings(2200, 1125, 297000, 0, 2) },
	};
	const unsigned int count = sizeof(modes) / sizeof(modes[0]);
	int failures = 0;

	if (set_up())
		return 1;
	if (argc == 3 && !strcmp(argv[1], "--commit")) {
		unsigned int n = (unsigned int)atoi(argv[2]);

		if (n >= count)
			return 2;
		printf("setting \"%s\"\n", modes[n].name);
		fflush(stdout);
		printf("result: %s\n", strerror(commit(&modes[n].mode, 0)));
		fflush(stdout);
		/* Waiting for vblanks keeps the timer running. */
		for (;;) {
			drmVBlank wait = { .request = {
				.type = DRM_VBLANK_RELATIVE, .sequence = 1u << 20 } };

			if (drmWaitVBlank(t.fd, &wait))
				return 1;
		}
	}

	for (unsigned int i = 0; i < count; i++) {
		const struct test_mode *test = &modes[i];
		int error = commit(&test->mode, DRM_MODE_ATOMIC_TEST_ONLY);
		bool ok = test->accepted ? !error : error == EINVAL;

		printf("%-4s %2u %s: %s\n", ok ? "ok" : "FAIL", i, test->name,
		       error ? strerror(error) : "accepted");
		failures += !ok;
	}
	return failures ? 1 : 0;
}
