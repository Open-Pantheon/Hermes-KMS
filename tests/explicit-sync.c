// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Explicit sync with timelines, the way wlroots and Aquamarine use it.
 *
 * Both ask the card they display on for DRM_CAP_SYNCOBJ_TIMELINE before they
 * offer their clients linux-drm-syncobj, or use fences for their own commits. A
 * client's timeline then comes in as a file descriptor, and one of its points
 * goes into a commit as IN_FENCE_FD.
 *
 * There is no GPU here to be late with a frame. The fence of a flip on a second
 * output that runs at 2 Hz stands in for it. A frame that waits for that fence
 * must not reach the capture consumer before it signals, and must right after.
 *
 * Needs a free Hermes-KMS card with two outputs: run it from
 * scripts/vm-explicit-sync-test.sh.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

static int failures;

#define CHECK(condition, ...)                                              \
	do {                                                               \
		bool passed = (condition);                                 \
									   \
		printf("%s: ", passed ? "ok" : "FAIL");                    \
		printf(__VA_ARGS__);                                       \
		putchar('\n');                                             \
		failures += !passed;                                       \
	} while (0)

#define DIE(what)                                                          \
	do {                                                               \
		fprintf(stderr, "explicit-sync: %s: %s\n", what, strerror(errno)); \
		exit(1);                                                   \
	} while (0)

struct output {
	int fd;			/* its owner */
	struct drm_hermes_kms_identity id;
	uint32_t width, height, hz;
	drmModeModeInfo mode;
	uint32_t fb[2];
	unsigned int front;
};

static int card = -1, render = -1;

static int64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static uint32_t property(uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(card, object, type);
	uint32_t id = 0;

	for (uint32_t i = 0; props && i < props->count_props; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(card, props->props[i]);

		if (prop && !strcmp(prop->name, name))
			id = prop->prop_id;
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	if (!id)
		DIE(name);
	return id;
}

static void open_card(void)
{
	for (int i = 0; i < 64 && card < 0; i++) {
		drmVersionPtr version;
		char path[64], *render_path;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		if (version && !strcmp(version->name, "hermes-kms")) {
			card = fd;
			render_path = drmGetRenderDeviceNameFromFd(fd);
			render = render_path ? open(render_path, O_RDWR | O_CLOEXEC) : -1;
			free(render_path);
		} else {
			close(fd);
		}
		drmFreeVersion(version);
	}
	if (card < 0 || render < 0)
		DIE("no Hermes-KMS card with a render node");
	if (drmSetClientCap(card, DRM_CLIENT_CAP_ATOMIC, 1))
		DIE("atomic");
}

static void connect_output(struct output *out, unsigned int index)
{
	struct drm_hermes_kms_select_output select = { .output_index = index };
	struct drm_hermes_kms_set_output request = {
		.enabled = 1, .width = out->width, .height = out->height, .refresh_hz = out->hz,
	};
	char *path = drmGetRenderDeviceNameFromFd(card);
	drmModeConnector *connector;

	out->fd = open(path, O_RDWR | O_CLOEXEC);
	free(path);
	if (out->fd < 0 || ioctl(out->fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &select) ||
	    ioctl(out->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request) ||
	    ioctl(out->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &out->id))
		DIE("connecting an output");

	connector = drmModeGetConnector(card, out->id.connector_id);
	for (int i = 0; connector && i < connector->count_modes; i++)
		if (connector->modes[i].type & DRM_MODE_TYPE_PREFERRED)
			out->mode = connector->modes[i];
	drmModeFreeConnector(connector);
	if (!out->mode.clock)
		DIE("no preferred mode");

	for (int i = 0; i < 2; i++) {
		struct drm_mode_create_dumb create = {
			.width = out->width, .height = out->height, .bpp = 32,
		};
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

		if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			DIE("a buffer");
		handles[0] = create.handle;
		pitches[0] = create.pitch;
		if (drmModeAddFB2(card, out->width, out->height, DRM_FORMAT_XRGB8888, handles,
				  pitches, offsets, &out->fb[i], 0))
			DIE("a framebuffer");
	}
}

/* Show the output's other buffer. Takes and gives sync_file descriptors. */
static void commit(struct output *out, uint32_t flags, int in_fence, int *out_fence)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	uint32_t blob = 0;
	/* The kernel writes 32 bits. */
	int32_t fence = -1;

#define ADD(object, type, name, value) \
	drmModeAtomicAddProperty(req, object, property(object, DRM_MODE_OBJECT_##type, name), value)
	out->front ^= 1;
	if (flags & DRM_MODE_ATOMIC_ALLOW_MODESET) {
		drmModeCreatePropertyBlob(card, &out->mode, sizeof(out->mode), &blob);
		ADD(out->id.connector_id, CONNECTOR, "CRTC_ID", out->id.crtc_id);
		ADD(out->id.crtc_id, CRTC, "MODE_ID", blob);
		ADD(out->id.crtc_id, CRTC, "ACTIVE", 1);
		ADD(out->id.plane_id, PLANE, "CRTC_ID", out->id.crtc_id);
		ADD(out->id.plane_id, PLANE, "SRC_W", (uint64_t)out->width << 16);
		ADD(out->id.plane_id, PLANE, "SRC_H", (uint64_t)out->height << 16);
		ADD(out->id.plane_id, PLANE, "CRTC_W", out->width);
		ADD(out->id.plane_id, PLANE, "CRTC_H", out->height);
	}
	ADD(out->id.plane_id, PLANE, "FB_ID", out->fb[out->front]);
	if (in_fence >= 0)
		ADD(out->id.plane_id, PLANE, "IN_FENCE_FD", in_fence);
	if (out_fence)
		ADD(out->id.crtc_id, CRTC, "OUT_FENCE_PTR", (uintptr_t)&fence);
#undef ADD
	if (drmModeAtomicCommit(card, req, flags, NULL))
		DIE("a commit");
	drmModeAtomicFree(req);
	if (blob)
		drmModeDestroyPropertyBlob(card, blob);
	if (out_fence)
		*out_fence = fence;
}

/*
 * Hide the cursor with a fence, as a compositor that sets one on every plane
 * does. Nothing is left to wait for. The kernel used to warn about it, which
 * scripts/vm-guest-run.sh takes for a failure.
 */
static int hide_cursor(struct output *out, int in_fence)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	uint32_t plane = out->id.cursor_plane_id;
	int ret;

	drmModeAtomicAddProperty(req, plane, property(plane, DRM_MODE_OBJECT_PLANE, "FB_ID"), 0);
	drmModeAtomicAddProperty(req, plane, property(plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID"), 0);
	drmModeAtomicAddProperty(req, plane, property(plane, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD"),
				 in_fence);
	ret = drmModeAtomicCommit(card, req, 0, NULL);
	drmModeAtomicFree(req);
	return ret;
}

/* Wait for a frame after `sequence`; its sequence, or 0 after `ms`. */
static uint64_t wait_frame(struct output *out, uint64_t sequence, uint32_t ms)
{
	struct drm_hermes_kms_wait_frame wait = {
		.after_sequence = sequence, .timeout_ms = ms,
	};

	if (!ioctl(out->fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait))
		return wait.sequence;
	if (errno != ETIMEDOUT)
		DIE("WAIT_FRAME");
	return 0;
}

int main(void)
{
	struct output fast = { .width = 1920, .height = 1080, .hz = 60 };
	struct output slow = { .width = 640, .height = 480, .hz = 2 };
	uint32_t timeline, client_timeline, binary;
	uint64_t value = 0, sequence, point = 1;
	int fence = -1, timeline_fd = -1;
	int64_t start;

	open_card();
	CHECK(!drmGetCap(card, DRM_CAP_SYNCOBJ, &value) && value, "the card has syncobjs");
	value = 0;
	CHECK(!drmGetCap(card, DRM_CAP_SYNCOBJ_TIMELINE, &value) && value,
	      "the card has timelines");
	value = 0;
	CHECK(!drmGetCap(render, DRM_CAP_SYNCOBJ_TIMELINE, &value) && value,
	      "the render node has timelines");
	if (failures)
		return 1;

	connect_output(&fast, 0);
	connect_output(&slow, 1);
	commit(&fast, DRM_MODE_ATOMIC_ALLOW_MODESET, -1, NULL);
	commit(&slow, DRM_MODE_ATOMIC_ALLOW_MODESET, -1, NULL);
	sequence = wait_frame(&fast, 0, 1000);
	CHECK(sequence, "the first frame is published");

	/* This blocks until a vblank, so the next one is half a second away. */
	commit(&slow, 0, -1, NULL);
	commit(&slow, DRM_MODE_ATOMIC_NONBLOCK, -1, &fence);
	start = now_ns();
	CHECK(fence >= 0, "a commit gives its fence");

	/* A client makes its timeline on another descriptor. */
	if (drmSyncobjCreate(render, 0, &client_timeline) ||
	    drmSyncobjHandleToFD(render, client_timeline, &timeline_fd) ||
	    drmSyncobjFDToHandle(card, timeline_fd, &timeline) ||
	    drmSyncobjCreate(card, 0, &binary))
		DIE("sharing a timeline");
	if (drmSyncobjImportSyncFile(card, binary, fence) ||
	    drmSyncobjTransfer(card, timeline, point, binary, 0, 0))
		DIE("the fence into the timeline");
	close(fence);
	fence = -1;
	if (drmSyncobjTransfer(card, binary, 0, timeline, point, 0) ||
	    drmSyncobjExportSyncFile(card, binary, &fence))
		DIE("the fence out of the timeline");

	commit(&fast, DRM_MODE_ATOMIC_NONBLOCK, fence, NULL);
	CHECK(!wait_frame(&fast, sequence, 200),
	      "a frame still being drawn does not reach the consumer");
	CHECK(!drmSyncobjTimelineWait(render, &client_timeline, &point, 1,
				      now_ns() + 2000000000LL, 0, NULL),
	      "the client sees its point signal, after %" PRId64 " ms",
	      (now_ns() - start) / 1000000);
	CHECK(wait_frame(&fast, sequence, 100) == sequence + 1,
	      "the frame reaches the consumer once it is drawn");

	close(fence);
	commit(&slow, 0, -1, NULL);
	commit(&slow, DRM_MODE_ATOMIC_NONBLOCK, -1, &fence);
	start = now_ns();
	CHECK(!hide_cursor(&fast, fence), "a plane is hidden with a fence");
	CHECK(now_ns() - start < 200000000, "without waiting for it");

	close(fence);
	close(timeline_fd);
	return failures ? 1 : 0;
}
