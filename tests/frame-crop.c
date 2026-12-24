// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Outputs that show a part of a larger framebuffer.
 *
 * A compositor may draw all its outputs into one framebuffer and give each CRTC
 * its own part, as X servers do. The DMA-BUF holds all of it, so a client has to
 * learn which part its output shows, together with the frame, or it streams
 * another monitor's picture.
 *
 * Needs a free Hermes-KMS card with two outputs: run it from
 * scripts/vm-frame-crop-test.sh.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define WIDTH 1280
#define HEIGHT 720
#define OUTPUTS 2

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
		fprintf(stderr, "frame-crop: %s: %s\n", what, strerror(errno)); \
		exit(1);                                                   \
	} while (0)

struct output {
	int fd;		/* the client's */
	struct drm_hermes_kms_identity id;
	drmModeModeInfo mode;
};

struct buffer {
	uint32_t width, height, fb;
};

static int card = -1;
static struct output outputs[OUTPUTS];

static uint32_t pixel(uint32_t x, uint32_t y)
{
	return y << 12 | x;
}

static struct buffer make_buffer(uint32_t width, uint32_t height, uint32_t format)
{
	struct drm_mode_create_dumb create = { .width = width, .height = height, .bpp = 32 };
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };
	struct buffer buffer = { .width = width, .height = height };
	struct drm_mode_map_dumb map = { 0 };
	uint8_t *data;

	if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		DIE("a buffer");
	map.handle = create.handle;
	if (drmIoctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map))
		DIE("mapping a buffer");
	data = mmap(NULL, create.size, PROT_WRITE, MAP_SHARED, card, (off_t)map.offset);
	if (data == MAP_FAILED)
		DIE("mmap");
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++)
			((uint32_t *)(data + (size_t)y * create.pitch))[x] = pixel(x, y);
	munmap(data, create.size);
	handles[0] = create.handle;
	pitches[0] = create.pitch;
	if (drmModeAddFB2(card, width, height, format, handles, pitches, offsets,
			  &buffer.fb, 0))
		DIE("a framebuffer");
	return buffer;
}

static void open_card(void)
{
	char *render = NULL;

	for (int i = 0; i < 64 && card < 0; i++) {
		drmVersionPtr version;
		char path[64];
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		if (version && !strcmp(version->name, "hermes-kms")) {
			card = fd;
			render = drmGetRenderDeviceNameFromFd(fd);
		} else {
			close(fd);
		}
		drmFreeVersion(version);
	}
	if (card < 0 || !render || drmSetClientCap(card, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1))
		DIE("no Hermes-KMS card with a render node");

	for (uint32_t i = 0; i < OUTPUTS; i++) {
		struct drm_hermes_kms_select_output select = { .output_index = i };
		struct drm_hermes_kms_set_output connect = {
			.enabled = 1, .width = WIDTH, .height = HEIGHT, .refresh_hz = 60,
		};
		struct output *output = &outputs[i];
		drmModeConnector *connector;

		output->fd = open(render, O_RDWR | O_CLOEXEC);
		if (output->fd < 0 ||
		    ioctl(output->fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &select) ||
		    ioctl(output->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &connect) ||
		    ioctl(output->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &output->id))
			DIE("connecting an output");
		connector = drmModeGetConnector(card, output->id.connector_id);
		for (int m = 0; connector && m < connector->count_modes; m++)
			if (connector->modes[m].type & DRM_MODE_TYPE_PREFERRED)
				output->mode = connector->modes[m];
		drmModeFreeConnector(connector);
	}
	free(render);
}

/* Show the part of the buffer at x, y, in one legacy call as X servers do. */
static void show(struct output *output, const struct buffer *buffer, uint32_t x, uint32_t y)
{
	if (drmModeSetCrtc(card, output->id.crtc_id, buffer->fb, x, y, &output->id.connector_id, 1,
			   &output->mode))
		DIE("showing a buffer");
}

/* What the client gets, down to the pixels at the corners of its picture. */
static void check_frame(struct output *output, const struct buffer *buffer, uint32_t x,
			uint32_t y, const char *what)
{
	struct drm_hermes_kms_acquire_frame2 request = {
		.frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF,
	};
	struct drm_hermes_kms_acquire_frame *frame = &request.frame;
	uint32_t right = x + WIDTH - 1, bottom = y + HEIGHT - 1;
	const uint8_t *data;
	size_t size;

	if (ioctl(output->fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2, &request)) {
		CHECK(false, "%s: ACQUIRE_FRAME2: %s", what, strerror(errno));
		return;
	}
	CHECK(frame->width == buffer->width && frame->height == buffer->height &&
	      frame->crop_x == x && frame->crop_y == y &&
	      frame->crop_width == WIDTH && frame->crop_height == HEIGHT,
	      "%s: %ux%u at %u,%u of %ux%u", what, frame->crop_width, frame->crop_height,
	      frame->crop_x, frame->crop_y, frame->width, frame->height);
	/* Damage is in the framebuffer's coordinates, and empty for the same frame again. */
	if (frame->flags & HERMES_KMS_FRAME_DAMAGE_VALID && frame->damage_x2)
		CHECK(frame->damage_x1 == x && frame->damage_y1 == y &&
		      frame->damage_x2 == right + 1 && frame->damage_y2 == bottom + 1,
		      "%s: all of the part is damaged", what);

	size = (size_t)frame->pitch[0] * frame->height;
	data = mmap(NULL, size, PROT_READ, MAP_SHARED, frame->dma_buf_fd[0], 0);
	if (data == MAP_FAILED)
		DIE("mapping the frame");
#define AT(x, y) ((const uint32_t *)(data + (size_t)(y) * frame->pitch[0]))[x]
	CHECK(AT(frame->crop_x, frame->crop_y) == pixel(x, y) &&
	      AT(frame->crop_x + frame->crop_width - 1, frame->crop_y + frame->crop_height - 1) ==
		      pixel(right, bottom),
	      "%s: the pixels are those on screen", what);
#undef AT
	munmap((void *)data, size);
	close(frame->dma_buf_fd[0]);
}

int main(void)
{
	struct drm_hermes_kms_acquire_cursor pointer = { 0 };
	struct drm_hermes_kms_caps caps = { 0 };
	struct buffer desktop, screen, cursor;

	setvbuf(stdout, NULL, _IOLBF, 0);
	open_card();
	if (ioctl(outputs[0].fd, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps))
		DIE("GET_CAPS");
	CHECK(caps.flags & HERMES_KMS_CAP_FRAME_CROP, "the driver says that it reports the part");

	screen = make_buffer(WIDTH, HEIGHT, DRM_FORMAT_XRGB8888);
	show(&outputs[0], &screen, 0, 0);
	check_frame(&outputs[0], &screen, 0, 0, "a framebuffer of its own");

	/* Two monitors side by side, the second one a bit lower. */
	desktop = make_buffer(2 * WIDTH, HEIGHT + 100, DRM_FORMAT_XRGB8888);
	show(&outputs[0], &desktop, 0, 0);
	show(&outputs[1], &desktop, WIDTH, 100);
	check_frame(&outputs[0], &desktop, 0, 0, "left monitor");
	check_frame(&outputs[1], &desktop, WIDTH, 100, "right monitor");

	/* The same framebuffer again, moved: nothing but the part changes. */
	show(&outputs[1], &desktop, WIDTH - 200, 60);
	check_frame(&outputs[1], &desktop, WIDTH - 200, 60, "right monitor after panning");
	check_frame(&outputs[0], &desktop, 0, 0, "left monitor after that");

	/* Cursor positions count from the corner of the output's part. */
	cursor = make_buffer(64, 64, DRM_FORMAT_ARGB8888);
	if (drmModeSetPlane(card, outputs[1].id.cursor_plane_id, outputs[1].id.crtc_id, cursor.fb,
			    0, 30, 40, 64, 64, 0, 0, 64 << 16, 64 << 16) ||
	    ioctl(outputs[1].fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &pointer))
		DIE("a cursor");
	CHECK(pointer.crtc_x == 30 && pointer.crtc_y == 40, "the cursor is at 30,40 of its part");

	printf("%s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
