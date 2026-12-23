// SPDX-License-Identifier: GPL-2.0-only
/*
 * The optional writeback connector, against a composition computed here.
 *
 *   writeback absent CARD          the default card has no writeback connector
 *   writeback compose CARD OTHER   compose every format pair with the cursor in
 *                                  several places, and compare every pixel;
 *                                  OTHER lends buffers to import
 *   writeback refuse CARD OTHER    commits that must fail, and what may not change
 *   writeback jobs CARD W H FORMAT N
 *                                  N jobs at W x H into FORMAT (a fourcc)
 *   writeback off CARD             turn the output off right after jobs
 *   writeback leave CARD           start a job and exit without waiting for it
 *   writeback loop CARD            jobs until the card goes away
 *
 * scripts/vm-writeback-test.sh runs these in a guest.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <drm/hermes_kms_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <math.h>
#include <poll.h>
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

#define CURSOR 64
/* The primary framebuffer is larger than the mode, and shown from here. */
#define PAN_X 64
#define PAN_Y 32

#define CHECK(x)                                                               \
	do {                                                                   \
		if (!(x)) {                                                    \
			fprintf(stderr, "FAIL line %d: %s: %s\n", __LINE__, #x, \
				strerror(errno));                              \
			exit(1);                                               \
		}                                                              \
	} while (0)

struct card {
	int fd;
	struct drm_hermes_kms_identity id;
	uint32_t writeback; /* connector, or 0 */
	uint32_t mode_blob;
	uint32_t width, height;
};

struct buffer {
	uint32_t format, width, height, pitch, handle, fb;
	size_t size;
	uint32_t *pixels;
	int owner; /* the device whose memory it is */
};

/* ---- pixels ------------------------------------------------------------- */

static uint32_t noise(uint32_t x, uint32_t y)
{
	uint32_t n = x * 374761393u + y * 668265263u;

	n = (n ^ (n >> 13)) * 1274126177u;
	return n ^ (n >> 16);
}

static unsigned int depth(uint32_t format)
{
	return format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888 ? 8 : 10;
}

/* The red, green and blue codes of a pixel, as fractions of full scale. */
static void unpack(uint32_t format, uint32_t pixel, double rgb[3])
{
	bool blue_first = format == DRM_FORMAT_XBGR2101010 || format == DRM_FORMAT_ABGR2101010;
	unsigned int bits = depth(format);

	for (unsigned int i = 0; i < 3; i++) {
		unsigned int shift = bits * (blue_first ? i : 2 - i);

		rgb[i] = ((pixel >> shift) & ((1u << bits) - 1)) / (double)((1u << bits) - 1);
	}
}

/*
 * A ramp over every code of either depth, then noise in all 32 bits, so that a
 * format's alpha or unused bits carry something that must not show.
 */
static uint32_t primary_pixel(uint32_t x, uint32_t y)
{
	if (y - PAN_Y < 8)
		return (x % 1024) * 0x00100401u;
	return noise(x, y);
}

/* Alpha grows to the right; the last rows are brighter than their alpha allows. */
static uint32_t cursor_pixel(uint32_t x, uint32_t y)
{
	uint32_t alpha = x * 255 / (CURSOR - 1), n = noise(x + 7, y + 7), pixel = alpha << 24;

	for (unsigned int i = 0; i < 3; i++) {
		uint32_t colour = (n >> (8 * i)) & 0xff;

		pixel |= (y < CURSOR - 8 ? colour * alpha / 255 : colour) << (8 * i);
	}
	return pixel;
}

/* ---- buffers ------------------------------------------------------------ */

static struct buffer allocate(int fd, uint32_t format, uint32_t width, uint32_t height)
{
	struct drm_mode_create_dumb dumb = {
		.width = width, .height = height,
		.bpp = format == DRM_FORMAT_XBGR16161616F ? 64 : 32,
	};
	struct drm_mode_map_dumb map = { 0 };
	struct buffer b = { .format = format, .width = width, .height = height, .owner = fd };

	CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0);
	map.handle = dumb.handle;
	CHECK(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0);
	b.pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(b.pixels != MAP_FAILED);
	b.handle = dumb.handle;
	b.pitch = dumb.pitch;
	b.size = dumb.size;
	return b;
}

/* Without a modifier, pass DRM_FORMAT_MOD_INVALID. */
static void add_fb(int fd, struct buffer *b, uint32_t handle, uint64_t modifier)
{
	uint32_t handles[4] = { handle }, pitches[4] = { b->pitch }, offsets[4] = { 0 };
	uint64_t modifiers[4] = { modifier };

	if (modifier == DRM_FORMAT_MOD_INVALID)
		CHECK(drmModeAddFB2(fd, b->width, b->height, b->format, handles, pitches,
				    offsets, &b->fb, 0) == 0);
	else
		CHECK(drmModeAddFB2WithModifiers(fd, b->width, b->height, b->format, handles,
						 pitches, offsets, modifiers, &b->fb,
						 DRM_MODE_FB_MODIFIERS) == 0);
}

static struct buffer create(int fd, uint32_t format, uint32_t width, uint32_t height)
{
	struct buffer b = allocate(fd, format, width, height);

	add_fb(fd, &b, b.handle, DRM_FORMAT_MOD_INVALID);
	return b;
}

/* A framebuffer on @fd over memory that belongs to @other. */
static struct buffer import(int fd, int other, uint32_t format, uint32_t width,
			    uint32_t height, uint64_t modifier)
{
	struct buffer b = allocate(other, format, width, height);
	uint32_t handle;
	int dmabuf;

	CHECK(drmPrimeHandleToFD(other, b.handle, DRM_CLOEXEC | DRM_RDWR, &dmabuf) == 0);
	CHECK(drmPrimeFDToHandle(fd, dmabuf, &handle) == 0);
	CHECK(close(dmabuf) == 0);
	add_fb(fd, &b, handle, modifier);
	return b;
}

static void release(int fd, struct buffer *b)
{
	struct drm_mode_destroy_dumb destroy = { .handle = b->handle };

	CHECK(drmModeRmFB(fd, b->fb) == 0);
	CHECK(munmap(b->pixels, b->size) == 0);
	CHECK(ioctl(b->owner, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0);
}

static void fill(struct buffer *b, uint32_t (*pixel)(uint32_t x, uint32_t y))
{
	for (uint32_t y = 0; y < b->height; y++)
		for (uint32_t x = 0; x < b->width; x++)
			b->pixels[(size_t)y * (b->pitch / 4) + x] = pixel(x, y);
}

/* ---- the card ----------------------------------------------------------- */

static uint32_t property(int fd, uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, object, type);
	uint32_t id = 0;

	CHECK(props);
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);

		CHECK(p);
		if (!strcmp(p->name, name))
			id = p->prop_id;
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	CHECK(id);
	return id;
}

static uint32_t find_writeback(int fd)
{
	drmModeRes *res = drmModeGetResources(fd);
	uint32_t found = 0;

	CHECK(res);
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);

		CHECK(c);
		if (c->connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
			CHECK(!found && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0);
			found = c->connector_id;
		}
		drmModeFreeConnector(c);
	}
	drmModeFreeResources(res);
	return found;
}

static bool has_cap(int fd)
{
	struct drm_hermes_kms_caps caps = { 0 };

	CHECK(ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps) == 0);
	return caps.flags & HERMES_KMS_CAP_WRITEBACK_CONNECTOR;
}

static uint64_t frame_sequence(const struct card *card)
{
	struct drm_hermes_kms_status status = { 0 };

	CHECK(ioctl(card->fd, DRM_IOCTL_HERMES_KMS_GET_STATUS, &status) == 0);
	return status.frame_sequence;
}

static struct card card_open(const char *path, uint32_t width, uint32_t height)
{
	struct drm_hermes_kms_set_output output = {
		.enabled = 1, .width = width, .height = height, .refresh_hz = 60,
	};
	struct card card = { .width = width, .height = height };
	drmModeConnector *connector;

	card.fd = open(path, O_RDWR | O_CLOEXEC);
	CHECK(card.fd >= 0);
	CHECK(ioctl(card.fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &output) == 0);
	CHECK(ioctl(card.fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &card.id) == 0);
	CHECK(drmSetClientCap(card.fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0);
	/* Only a client that asks is shown the connector. */
	CHECK(!find_writeback(card.fd));
	CHECK(drmSetClientCap(card.fd, DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1) == 0);
	card.writeback = find_writeback(card.fd);
	CHECK(!!card.writeback == has_cap(card.fd));

	connector = drmModeGetConnector(card.fd, card.id.connector_id);
	CHECK(connector);
	for (int i = 0; i < connector->count_modes && !card.mode_blob; i++)
		if (connector->modes[i].hdisplay == width && connector->modes[i].vdisplay == height)
			CHECK(drmModeCreatePropertyBlob(card.fd, &connector->modes[i],
							sizeof(connector->modes[i]),
							&card.mode_blob) == 0);
	CHECK(card.mode_blob);
	drmModeFreeConnector(connector);
	return card;
}

static void set(drmModeAtomicReq *req, const struct card *card, uint32_t object, uint32_t type,
		const char *name, uint64_t value)
{
	CHECK(drmModeAtomicAddProperty(req, object, property(card->fd, object, type, name),
				       value) > 0);
}

#define SET_CONNECTOR(id, name, value)                                         \
	set(req, card, id, DRM_MODE_OBJECT_CONNECTOR, name, value)
#define SET_CRTC(name, value)                                                  \
	set(req, card, card->id.crtc_id, DRM_MODE_OBJECT_CRTC, name, value)

static void place(drmModeAtomicReq *req, const struct card *card, uint32_t plane,
		  const struct buffer *b, uint32_t src_x, uint32_t src_y, int x, int y,
		  uint32_t width, uint32_t height)
{
	const struct { const char *name; uint64_t value; } props[] = {
		{ "FB_ID", b ? b->fb : 0 },
		{ "CRTC_ID", b ? card->id.crtc_id : 0 },
		{ "SRC_X", (uint64_t)src_x << 16 },
		{ "SRC_Y", (uint64_t)src_y << 16 },
		{ "SRC_W", (uint64_t)width << 16 },
		{ "SRC_H", (uint64_t)height << 16 },
		{ "CRTC_X", (uint64_t)(int64_t)x },
		{ "CRTC_Y", (uint64_t)(int64_t)y },
		{ "CRTC_W", width },
		{ "CRTC_H", height },
	};

	for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++)
		set(req, card, plane, DRM_MODE_OBJECT_PLANE, props[i].name, props[i].value);
}

static void show(drmModeAtomicReq *req, const struct card *card, const struct buffer *primary)
{
	place(req, card, card->id.plane_id, primary, PAN_X, PAN_Y, 0, 0, card->width, card->height);
}

/* Light the output, with the writeback connector on the same CRTC if it exists. */
static void light(const struct card *card, const struct buffer *primary)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();

	CHECK(req);
	SET_CRTC("MODE_ID", card->mode_blob);
	SET_CRTC("ACTIVE", 1);
	SET_CONNECTOR(card->id.connector_id, "CRTC_ID", card->id.crtc_id);
	if (card->writeback)
		SET_CONNECTOR(card->writeback, "CRTC_ID", card->id.crtc_id);
	show(req, card, primary);
	CHECK(drmModeAtomicCommit(card->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0);
	drmModeAtomicFree(req);
}

/*
 * Add a job to @req and commit it. Returns 0 once the fence has signalled
 * without an error, or the commit's errno.
 */
static int run_job(const struct card *card, drmModeAtomicReq *req, const struct buffer *target,
		   uint32_t flags)
{
	int32_t fence = -1;
	int ret;

	SET_CONNECTOR(card->writeback, "WRITEBACK_FB_ID", target->fb);
	if (!(flags & DRM_MODE_ATOMIC_TEST_ONLY))
		SET_CONNECTOR(card->writeback, "WRITEBACK_OUT_FENCE_PTR",
			      (uint64_t)(uintptr_t)&fence);
	ret = drmModeAtomicCommit(card->fd, req, flags, NULL) ? errno : 0;
	drmModeAtomicFree(req);
	if (ret || flags & DRM_MODE_ATOMIC_TEST_ONLY) {
		CHECK(fence == -1);
		return ret;
	}

	struct pollfd done = { .fd = fence, .events = POLLIN };
	struct sync_file_info info = { 0 };

	CHECK(fence >= 0);
	CHECK(poll(&done, 1, 5000) == 1);
	CHECK(ioctl(fence, SYNC_IOC_FILE_INFO, &info) == 0);
	CHECK(info.status == 1);
	CHECK(close(fence) == 0);
	return 0;
}

/* ---- composition -------------------------------------------------------- */

struct result {
	unsigned long pixels, blended;
	double worst, worst_blended;
};

/* Compare the target with what the planes should give, in codes of the target. */
static void compare(const struct card *card, const struct buffer *primary,
		    const struct buffer *cursor, int cursor_x, int cursor_y,
		    const struct buffer *target, struct result *result)
{
	const double full = (1u << depth(target->format)) - 1;

	for (int y = 0; y < (int)card->height; y++) {
		for (int x = 0; x < (int)card->width; x++) {
			int cx = x - cursor_x, cy = y - cursor_y;
			bool over = cursor && cx >= 0 && cx < CURSOR && cy >= 0 && cy < CURSOR;
			double want[3], got[3], *worst = over ? &result->worst_blended : &result->worst;

			unpack(primary->format,
			       primary->pixels[(size_t)(y + PAN_Y) * (primary->pitch / 4) + x + PAN_X],
			       want);
			unpack(target->format,
			       target->pixels[(size_t)y * (target->pitch / 4) + x], got);
			if (over) {
				uint32_t pixel = cursor->pixels[cy * (cursor->pitch / 4) + cx];
				double colour[3], alpha = (pixel >> 24) / 255.0;

				unpack(DRM_FORMAT_ARGB8888, pixel, colour);
				for (int i = 0; i < 3; i++)
					want[i] = fmin(1, colour[i] + want[i] * (1 - alpha));
				result->blended++;
			}
			for (int i = 0; i < 3; i++)
				*worst = fmax(*worst, fabs(got[i] - want[i]) * full);
			result->pixels++;
		}
	}
}

static int compose(const char *path, const char *other_path)
{
	static const uint32_t primary_formats[] = {
		DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB2101010,
		DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010,
	};
	static const uint32_t target_formats[] = {
		DRM_FORMAT_XRGB8888, DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010,
	};
	/* Inside, across two corners, and past the edge, where it does not show. */
	static const int places[][2] = { { 300, 200 }, { -20, -10 }, { 1250, 690 }, { 1280, 100 } };
	struct card card = card_open(path, 1280, 720);
	int other = open(other_path, O_RDWR | O_CLOEXEC);
	struct buffer cursor = create(card.fd, DRM_FORMAT_ARGB8888, CURSOR, CURSOR);
	bool lit = false;

	CHECK(other >= 0 && card.writeback);
	fill(&cursor, cursor_pixel);
	for (size_t p = 0; p < 6; p++) {
		/* Half of the buffers belong to another card, as a GPU's would. */
		struct buffer primary = p % 2 ?
			import(card.fd, other, primary_formats[p], 1400, 800, DRM_FORMAT_MOD_LINEAR) :
			create(card.fd, primary_formats[p], 1400, 800);

		fill(&primary, primary_pixel);
		if (!lit)
			light(&card, &primary);
		lit = true;
		for (size_t t = 0; t < 3; t++) {
			struct buffer target = (p + t) % 2 ?
				import(card.fd, other, target_formats[t], 1280, 720,
				       DRM_FORMAT_MOD_LINEAR) :
				create(card.fd, target_formats[t], 1280, 720);
			struct result result = { 0 };

			for (size_t i = 0; i < 4; i++) {
				drmModeAtomicReq *req = drmModeAtomicAlloc();
				int x = places[i][0], y = places[i][1];

				CHECK(req);
				show(req, &card, &primary);
				place(req, &card, card.id.cursor_plane_id, &cursor, 0, 0, x, y,
				      CURSOR, CURSOR);
				CHECK(run_job(&card, req, &target,
					      i % 2 ? DRM_MODE_ATOMIC_NONBLOCK : 0) == 0);
				compare(&card, &primary, &cursor, x, y, &target, &result);
			}
			printf("%.4s -> %.4s: worst error %.3f codes, %.3f under the cursor\n",
			       (const char *)&primary.format, (const char *)&target.format,
			       result.worst, result.worst_blended);
			/* Rounding once is half a code; blending and then converting is twice. */
			CHECK(result.pixels == 4ul * 1280 * 720 && result.blended > 7000);
			CHECK(result.worst <= 0.5001 && result.worst_blended <= 1);
			release(card.fd, &target);
		}
		/* Take it off the screen before its memory goes. */
		struct buffer next = create(card.fd, DRM_FORMAT_XRGB8888, 1400, 800);
		drmModeAtomicReq *req = drmModeAtomicAlloc();

		CHECK(req);
		show(req, &card, &next);
		CHECK(drmModeAtomicCommit(card.fd, req, 0, NULL) == 0);
		drmModeAtomicFree(req);
		release(card.fd, &primary);
	}
	printf("PASS: compose\n");
	return 0;
}

/* ---- refusals ----------------------------------------------------------- */

static int job_only(const struct card *card, const struct buffer *target, uint32_t flags)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();

	CHECK(req);
	return run_job(card, req, target, flags);
}

static int show_only(const struct card *card, const struct buffer *primary)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int ret;

	CHECK(req);
	show(req, card, primary);
	ret = drmModeAtomicCommit(card->fd, req, 0, NULL) ? errno : 0;
	drmModeAtomicFree(req);
	return ret;
}

static int refuse(const char *path, const char *other_path)
{
	struct card card = card_open(path, 1280, 720);
	int other = open(other_path, O_RDWR | O_CLOEXEC);
	struct buffer primary = create(card.fd, DRM_FORMAT_XRGB8888, 1400, 800);
	struct buffer target = create(card.fd, DRM_FORMAT_XRGB8888, 1280, 720);
	struct buffer small = create(card.fd, DRM_FORMAT_XRGB8888, 1280, 719);
	struct buffer alpha = create(card.fd, DRM_FORMAT_ARGB8888, 1280, 720);
	struct buffer tiled = allocate(card.fd, DRM_FORMAT_XRGB8888, 1408, 800);
	struct buffer tiled_target = allocate(card.fd, DRM_FORMAT_XRGB8888, 1280, 720);
	struct buffer half_float = create(card.fd, DRM_FORMAT_XBGR16161616F, 1400, 800);
	struct buffer unknown = import(card.fd, other, DRM_FORMAT_XRGB8888, 1280, 720,
				       DRM_FORMAT_MOD_INVALID);
	struct buffer unknown_primary = import(card.fd, other, DRM_FORMAT_XRGB8888, 1400, 800,
					       DRM_FORMAT_MOD_INVALID);
	struct buffer unknown_cursor = import(card.fd, other, DRM_FORMAT_ARGB8888, CURSOR, CURSOR,
					      DRM_FORMAT_MOD_INVALID);
	struct drm_hermes_kms_acquire_cursor shown = {
		.dma_buf_fd = { -1, -1, -1, -1 }, .sync_file_fd = -1,
	};
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	uint64_t sequence;

	CHECK(other >= 0 && card.writeback && req);
	add_fb(card.fd, &tiled, tiled.handle, I915_FORMAT_MOD_X_TILED);
	add_fb(card.fd, &tiled_target, tiled_target.handle, I915_FORMAT_MOD_X_TILED);
	fill(&primary, primary_pixel);
	light(&card, &primary);
	sequence = frame_sequence(&card);

	/* A check writes nothing, and a job alone is not a new frame to capture. */
	target.pixels[0] = 0x12345678;
	CHECK(job_only(&card, &target, DRM_MODE_ATOMIC_TEST_ONLY) == 0);
	CHECK(target.pixels[0] == 0x12345678);
	for (int i = 0; i < 3; i++)
		CHECK(job_only(&card, &target, 0) == 0);
	CHECK(target.pixels[0] != 0x12345678);
	CHECK(frame_sequence(&card) == sequence);
	/* A job runs once: the next commit does not write again. */
	target.pixels[0] = 0x12345678;
	CHECK(show_only(&card, &primary) == 0);
	CHECK(target.pixels[0] == 0x12345678);
	CHECK(frame_sequence(&card) == sequence + 1);

	CHECK(job_only(&card, &small, 0) == EINVAL);
	CHECK(job_only(&card, &alpha, 0) == EINVAL);
	CHECK(job_only(&card, &tiled_target, 0) == EINVAL);
	CHECK(job_only(&card, &unknown, 0) == EINVAL);
	/* What the CPU cannot read still scans out, without a job. */
	CHECK(show_only(&card, &half_float) == 0);
	CHECK(job_only(&card, &target, 0) == EINVAL);
	CHECK(show_only(&card, &tiled) == 0);
	CHECK(job_only(&card, &target, 0) == EINVAL);
	CHECK(show_only(&card, &unknown_primary) == 0);
	CHECK(job_only(&card, &target, 0) == EINVAL);
	CHECK(target.pixels[0] == 0x12345678);
	/* A cursor of unknown layout shows, and capture hears that it is unknown. */
	CHECK(show_only(&card, &primary) == 0);
	place(req, &card, card.id.cursor_plane_id, &unknown_cursor, 0, 0, 10, 10, CURSOR, CURSOR);
	CHECK(drmModeAtomicCommit(card.fd, req, 0, NULL) == 0);
	CHECK(ioctl(card.fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &shown) == 0);
	CHECK(shown.modifier == DRM_FORMAT_MOD_INVALID);
	CHECK(job_only(&card, &target, 0) == EINVAL);
	CHECK(target.pixels[0] == 0x12345678);
	drmModeAtomicSetCursor(req, 0);
	place(req, &card, card.id.cursor_plane_id, NULL, 0, 0, 0, 0, 0, 0);
	CHECK(drmModeAtomicCommit(card.fd, req, 0, NULL) == 0);
	drmModeAtomicFree(req);
	CHECK(job_only(&card, &target, 0) == 0);
	CHECK(target.pixels[0] != 0x12345678);
	printf("PASS: refuse\n");
	return 0;
}

/* ---- the rest ----------------------------------------------------------- */

static int absent(const char *path)
{
	struct card card = card_open(path, 1280, 720);
	struct buffer primary = create(card.fd, DRM_FORMAT_XRGB8888, 1400, 800);

	CHECK(!card.writeback);
	light(&card, &primary);
	printf("PASS: absent\n");
	return 0;
}

static int jobs(const char *path, uint32_t width, uint32_t height, const char *format, int count)
{
	struct card card = card_open(path, width, height);
	struct buffer primary = create(card.fd, DRM_FORMAT_XRGB8888, width + PAN_X, height + PAN_Y);
	struct buffer cursor = create(card.fd, DRM_FORMAT_ARGB8888, CURSOR, CURSOR);
	struct buffer target;

	CHECK(card.writeback && strlen(format) == 4);
	target = create(card.fd, fourcc_code(format[0], format[1], format[2], format[3]), width,
			height);
	fill(&primary, primary_pixel);
	fill(&cursor, cursor_pixel);
	/* Touch the target, so that the first job does not pay for its pages. */
	memset(target.pixels, 0, target.size);
	light(&card, &primary);
	for (int i = 0; i < count; i++) {
		drmModeAtomicReq *req = drmModeAtomicAlloc();

		CHECK(req);
		place(req, &card, card.id.cursor_plane_id, &cursor, 0, 0, i * 5, i * 5, CURSOR,
		      CURSOR);
		CHECK(run_job(&card, req, &target, 0) == 0);
	}
	return 0;
}

static void set_active(const struct card *card, bool active)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();

	CHECK(req);
	SET_CRTC("ACTIVE", active);
	CHECK(drmModeAtomicCommit(card->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0);
	drmModeAtomicFree(req);
}

/*
 * A 4K job can take longer than a frame, so that its commit is still at work
 * when the vblank after it has passed. With the output off, no other one comes.
 * A commit that waits for it regardless gives up after a second, with a warning
 * in the kernel log, where scripts/vm-guest-run.sh finds it.
 */
static int off_after_jobs(const char *path)
{
	struct card card = card_open(path, 3840, 2160);
	struct buffer primary = create(card.fd, DRM_FORMAT_XRGB8888, 4000, 2300);
	struct buffer target = create(card.fd, DRM_FORMAT_XRGB2101010, 3840, 2160);

	CHECK(card.writeback);
	light(&card, &primary);
	for (int i = 0; i < 3; i++) {
		drmModeAtomicReq *req = drmModeAtomicAlloc();

		CHECK(req);
		CHECK(run_job(&card, req, &target, DRM_MODE_ATOMIC_NONBLOCK) == 0);
		set_active(&card, false);
		/* Turning it on again would bring vblanks back. */
		CHECK(usleep(1300 * 1000) == 0);
		set_active(&card, true);
	}
	return 0;
}

/* Nonblocking jobs whose fences nobody waits for. */
static int unattended(const char *path, bool forever)
{
	struct card card = card_open(path, 1280, 720);
	struct buffer primary = create(card.fd, DRM_FORMAT_XRGB8888, 1400, 800);
	struct buffer target = create(card.fd, DRM_FORMAT_XRGB2101010, 1280, 720);
	/* Looked up once: the card may go at any time in the loop. */
	const uint32_t fb_id = property(card.fd, card.writeback, DRM_MODE_OBJECT_CONNECTOR,
					"WRITEBACK_FB_ID");
	const uint32_t fence_ptr = property(card.fd, card.writeback, DRM_MODE_OBJECT_CONNECTOR,
					    "WRITEBACK_OUT_FENCE_PTR");
	unsigned long count = 0;

	CHECK(card.writeback && fb_id && fence_ptr);
	light(&card, &primary);
	do {
		drmModeAtomicReq *req = drmModeAtomicAlloc();
		int32_t fence = -1;
		int ret;

		CHECK(req);
		CHECK(drmModeAtomicAddProperty(req, card.writeback, fb_id, target.fb) >= 0);
		CHECK(drmModeAtomicAddProperty(req, card.writeback, fence_ptr,
					       (uint64_t)(uintptr_t)&fence) >= 0);
		do
			ret = drmModeAtomicCommit(card.fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL) ?
				errno : 0;
		while (ret == EBUSY && usleep(1000) == 0);
		drmModeAtomicFree(req);
		if (forever && ret == ENODEV)
			break;
		CHECK(ret == 0);
		if (fence >= 0)
			CHECK(close(fence) == 0);
		if (!count++) {
			printf("started\n");
			fflush(stdout);
		}
	} while (forever);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "absent"))
		return absent(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "compose"))
		return compose(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "refuse"))
		return refuse(argv[2], argv[3]);
	if (argc == 7 && !strcmp(argv[1], "jobs"))
		return jobs(argv[2], (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]), argv[5],
			    atoi(argv[6]));
	if (argc == 3 && !strcmp(argv[1], "off"))
		return off_after_jobs(argv[2]);
	if (argc == 3 && (!strcmp(argv[1], "leave") || !strcmp(argv[1], "loop")))
		return unattended(argv[2], !strcmp(argv[1], "loop"));
	fprintf(stderr, "usage: %s absent CARD | compose CARD OTHER | refuse CARD OTHER |\n"
			"       jobs CARD WIDTH HEIGHT FORMAT COUNT | off CARD |\n"
			"       leave CARD | loop CARD\n",
		argv[0]);
	return 2;
}
