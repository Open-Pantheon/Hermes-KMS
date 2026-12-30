// SPDX-License-Identifier: MIT
/*
 * GET_DAMAGE against a loaded driver.
 *
 * Without arguments this program is the compositor, the output's owner and its
 * consumers. It commits frames with known FB_DAMAGE_CLIPS and checks the
 * regions returned for one frame and for many, the limits, what makes the
 * whole frame count as changed, access, and that a session cannot ask about
 * the one before it. Then it draws at random and keeps a copy of the screen
 * that is only ever updated where GET_DAMAGE says something changed: the copy
 * must stay identical to the frame, however many frames the reader skipped.
 *
 * With --watch it owns the output and measures a compositor that runs
 * elsewhere: how much of each frame the one rectangle of ACQUIRE_FRAME covers,
 * and how much the regions do, for a reader that takes every frame and for one
 * that takes every fourth.
 *
 *   damage [--frames N]
 *   damage --watch SECONDS [--name LABEL] [--mode WxH@HZ]
 *
 * scripts/vm-damage-test.sh and scripts/vm-damage-bench.sh run it in a
 * disposable guest.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define WIDTH 640
#define HEIGHT 480
#define REFRESH 240
#define BUFFERS 2

static int failures;

static void report(bool ok, int line, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (ok) {
		fputs("ok: ", stdout);
		vprintf(fmt, ap);
		fputc('\n', stdout);
	} else {
		failures++;
		fprintf(stderr, "FAIL (line %d): ", line);
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	}
	va_end(ap);
}

#define CHECK(cond, ...) report((cond), __LINE__, __VA_ARGS__)
/* Name the value a call returned when it is not the expected one. */
#define EXPECT(expr, want, what)                                                  \
	do {                                                                      \
		long long got_ = (expr);                                          \
		long long want_ = (want);                                         \
		if (got_ == want_)                                                \
			report(true, __LINE__, "%s", (what));                     \
		else                                                              \
			report(false, __LINE__, "%s: got %lld, want %lld",        \
			       (what), got_, want_);                              \
	} while (0)

/* 0 or -errno. */
static int xioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret == -1 && errno == EINTR);
	return ret ? -errno : 0;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Deterministic, so a failure can be repeated. */
static uint32_t random_below(uint32_t limit)
{
	static uint32_t seed = 1;

	seed = seed * 1103515245u + 12345u;
	return (seed >> 16) % limit;
}

/* --- The output and its owner -------------------------------------------- */

static struct {
	char path[64];
	int comp;
	int owner;
	uint32_t crtc, plane, connector;
	uint32_t width, height, refresh;
	uint32_t fb[BUFFERS], handle[BUFFERS], pitch;
	uint32_t *pixels[BUFFERS];
	size_t size;
	unsigned int front;
	uint32_t mode_blob;
	uint32_t prop_plane_fb, prop_plane_crtc, prop_plane_src[4], prop_plane_dst[4];
	uint32_t prop_clips, prop_mode, prop_active, prop_conn_crtc, prop_colorspace;
	uint64_t bt2020;
	uint64_t session_id;
	uint64_t token[2];
} out = { .comp = -1, .owner = -1, .width = WIDTH, .height = HEIGHT, .refresh = REFRESH };

static int set_output(bool enabled)
{
	for (int attempt = 0; attempt < 100; attempt++) {
		struct drm_hermes_kms_set_output request = { 0 };
		struct drm_hermes_kms_session_access access = {
			.operation = HERMES_KMS_SESSION_ACCESS_GET_TOKEN,
		};
		int ret;

		if (enabled) {
			request.enabled = 1;
			request.width = out.width;
			request.height = out.height;
			request.refresh_hz = out.refresh;
		}
		ret = xioctl(out.owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request);
		/* Output changes are rate limited. */
		if (ret == -EAGAIN) {
			sleep_ms(50);
			continue;
		}
		if (ret || !enabled)
			return ret;
		out.session_id = request.session_id;
		ret = xioctl(out.owner, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &access);
		out.token[0] = access.token[0];
		out.token[1] = access.token[1];
		return ret;
	}
	return -EAGAIN;
}

static int find_card(void)
{
	for (int i = 0; i < 64; i++) {
		struct drm_hermes_kms_identity identity = { 0 };
		char path[64];
		drmVersionPtr version;
		bool ours;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		ours = version && !strcmp(version->name, "hermes-kms");
		drmFreeVersion(version);
		if (ours && !xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity)) {
			snprintf(out.path, sizeof(out.path), "%s", path);
			out.crtc = identity.crtc_id;
			out.plane = identity.plane_id;
			out.connector = identity.connector_id;
			close(fd);
			return 0;
		}
		close(fd);
	}
	fprintf(stderr, "damage: no Hermes-KMS card\n");
	return -1;
}

/* --- The compositor ------------------------------------------------------- */

static uint32_t property(uint32_t object, uint32_t type, const char *name,
			 const char *enumerator, uint64_t *value)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(out.comp, object, type);
	uint32_t id = 0;

	for (uint32_t i = 0; props && i < props->count_props; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(out.comp, props->props[i]);

		if (prop && !strcmp(prop->name, name)) {
			id = prop->prop_id;
			for (int j = 0; enumerator && j < prop->count_enums; j++)
				if (!strcmp(prop->enums[j].name, enumerator))
					*value = prop->enums[j].value;
		}
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static int find_properties(void)
{
	static const char *const src[] = { "SRC_X", "SRC_Y", "SRC_W", "SRC_H" };
	static const char *const dst[] = { "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H" };
	bool ok = true;

	out.prop_plane_fb = property(out.plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL, NULL);
	out.prop_plane_crtc = property(out.plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL, NULL);
	out.prop_clips = property(out.plane, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS", NULL, NULL);
	for (int i = 0; i < 4; i++) {
		out.prop_plane_src[i] = property(out.plane, DRM_MODE_OBJECT_PLANE, src[i],
						 NULL, NULL);
		out.prop_plane_dst[i] = property(out.plane, DRM_MODE_OBJECT_PLANE, dst[i],
						 NULL, NULL);
		ok = ok && out.prop_plane_src[i] && out.prop_plane_dst[i];
	}
	out.prop_mode = property(out.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL, NULL);
	out.prop_active = property(out.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL, NULL);
	out.prop_conn_crtc = property(out.connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID",
				      NULL, NULL);
	out.prop_colorspace = property(out.connector, DRM_MODE_OBJECT_CONNECTOR,
				       "Colorspace", "BT2020_RGB", &out.bt2020);
	return ok && out.prop_plane_fb && out.prop_plane_crtc && out.prop_clips &&
	       out.prop_mode && out.prop_active && out.prop_conn_crtc &&
	       out.prop_colorspace && out.bt2020 ? 0 : -1;
}

static int make_buffers(void)
{
	for (int b = 0; b < BUFFERS; b++) {
		struct drm_mode_create_dumb create = {
			.width = out.width, .height = out.height, .bpp = 32,
		};
		struct drm_mode_map_dumb map = { 0 };
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

		if (drmIoctl(out.comp, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			return -1;
		out.handle[b] = map.handle = handles[0] = create.handle;
		out.pitch = pitches[0] = create.pitch;
		out.size = create.size;
		if (drmIoctl(out.comp, DRM_IOCTL_MODE_MAP_DUMB, &map))
			return -1;
		out.pixels[b] = mmap(NULL, out.size, PROT_READ | PROT_WRITE, MAP_SHARED,
				     out.comp, (off_t)map.offset);
		if (out.pixels[b] == MAP_FAILED)
			return -1;
		memset(out.pixels[b], 0, out.size);
		if (drmModeAddFB2(out.comp, out.width, out.height, DRM_FORMAT_XRGB8888,
				  handles, pitches, offsets, &out.fb[b], 0))
			return -1;
	}
	return 0;
}

/*
 * Commit the other buffer and wait for it, with @count clips; NULL sends no
 * FB_DAMAGE_CLIPS at all. @modeset turns the CRTC on, or off when @on is false.
 */
static int commit(const struct drm_mode_rect *clips, uint32_t count, bool modeset,
		  bool on, uint64_t colorspace)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	uint32_t blob = 0, back = (out.front + 1) % BUFFERS;
	uint64_t src[4] = { 0, 0, (uint64_t)out.width << 16, (uint64_t)out.height << 16 };
	uint64_t dst[4] = { 0, 0, out.width, out.height };
	int ret = -ENOMEM;

	if (!req)
		return ret;
	if (clips && drmModeCreatePropertyBlob(out.comp, clips, count * sizeof(*clips), &blob))
		goto out;
	drmModeAtomicAddProperty(req, out.plane, out.prop_plane_fb, on ? out.fb[back] : 0);
	drmModeAtomicAddProperty(req, out.plane, out.prop_plane_crtc, on ? out.crtc : 0);
	for (int i = 0; i < 4 && on; i++) {
		drmModeAtomicAddProperty(req, out.plane, out.prop_plane_src[i], src[i]);
		drmModeAtomicAddProperty(req, out.plane, out.prop_plane_dst[i], dst[i]);
	}
	if (on)
		drmModeAtomicAddProperty(req, out.plane, out.prop_clips, blob);
	if (modeset) {
		drmModeAtomicAddProperty(req, out.crtc, out.prop_mode, on ? out.mode_blob : 0);
		drmModeAtomicAddProperty(req, out.crtc, out.prop_active, on);
		drmModeAtomicAddProperty(req, out.connector, out.prop_conn_crtc,
					 on ? out.crtc : 0);
	}
	if (on)
		drmModeAtomicAddProperty(req, out.connector, out.prop_colorspace, colorspace);
	ret = drmModeAtomicCommit(out.comp, req,
				  modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0, NULL);
	if (!ret && on)
		out.front = back;
out:
	if (blob)
		drmModeDestroyPropertyBlob(out.comp, blob);
	drmModeAtomicFree(req);
	return ret;
}

static int show(const struct drm_mode_rect *clips, uint32_t count)
{
	return commit(clips, count, false, true, 0);
}

static int light(void)
{
	drmModeConnector *conn = drmModeGetConnector(out.comp, out.connector);
	int ret = -1;

	for (int i = 0; conn && i < conn->count_modes && ret; i++) {
		drmModeModeInfo *mode = &conn->modes[i];

		if (mode->hdisplay == out.width && mode->vdisplay == out.height &&
		    mode->vrefresh == out.refresh)
			ret = drmModeCreatePropertyBlob(out.comp, mode, sizeof(*mode),
							&out.mode_blob);
	}
	drmModeFreeConnector(conn);
	return ret ? ret : commit(NULL, 0, true, true, 0);
}

static void dark(void)
{
	if (!out.mode_blob)
		return;
	commit(NULL, 0, true, false, 0);
	drmModeDestroyPropertyBlob(out.comp, out.mode_blob);
	out.mode_blob = 0;
}

/* --- Consumers ------------------------------------------------------------ */

static int bind_session(int fd)
{
	struct drm_hermes_kms_session_access bind = {
		.operation = HERMES_KMS_SESSION_ACCESS_BIND,
		.token = { out.token[0], out.token[1] },
		.session_id = out.session_id,
	};

	return xioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &bind);
}

static int consumer(void)
{
	int fd = open(out.path, O_RDONLY | O_CLOEXEC);

	if (fd >= 0 && bind_session(fd)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Acquire the frame; its DMA-BUF too when @dmabuf is not NULL. */
static int acquire(int fd, struct drm_hermes_kms_acquire_frame *frame, int *dmabuf)
{
	int ret;

	do {
		memset(frame, 0, sizeof(*frame));
		if (dmabuf)
			frame->flags = HERMES_KMS_FRAME_REQUEST_DMABUF;
		ret = xioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, frame);
	} while (ret == -ESTALE);
	if (dmabuf)
		*dmabuf = ret ? -1 : frame->dma_buf_fd[0];
	return ret;
}

static uint64_t current_sequence(int fd)
{
	struct drm_hermes_kms_acquire_frame frame;

	return acquire(fd, &frame, NULL) ? 0 : (uint64_t)frame.sequence;
}

static int get_damage(int fd, uint64_t after, uint64_t sequence,
		      struct drm_hermes_kms_get_damage *damage)
{
	memset(damage, 0, sizeof(*damage));
	damage->after_sequence = after;
	damage->sequence = sequence;
	return xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, damage);
}

static bool has_rect(const struct drm_hermes_kms_get_damage *damage,
		     const struct drm_mode_rect *want)
{
	for (uint32_t i = 0; i < damage->rect_count; i++) {
		const struct drm_hermes_kms_damage_rect *r = &damage->rects[i];

		if (r->x1 == (uint32_t)want->x1 && r->y1 == (uint32_t)want->y1 &&
		    r->x2 == (uint32_t)want->x2 && r->y2 == (uint32_t)want->y2)
			return true;
	}
	return false;
}

static uint64_t pixels_in(const struct drm_hermes_kms_get_damage *damage)
{
	uint64_t total = 0;

	for (uint32_t i = 0; i < damage->rect_count; i++) {
		const struct drm_hermes_kms_damage_rect *r = &damage->rects[i];

		total += (uint64_t)(r->x2 - r->x1) * (r->y2 - r->y1);
	}
	return total;
}

/* --- Tests ---------------------------------------------------------------- */

static const struct drm_mode_rect corners[2] = {
	{ .x1 = 0, .y1 = 0, .x2 = 16, .y2 = 16 },
	{ .x1 = WIDTH - 16, .y1 = HEIGHT - 16, .x2 = WIDTH, .y2 = HEIGHT },
};

static void test_regions(int fd)
{
	struct drm_hermes_kms_acquire_frame frame;
	struct drm_hermes_kms_get_damage damage, again;
	struct drm_mode_rect clips[40];
	uint64_t before = current_sequence(fd), start;
	bool found = true;

	EXPECT(get_damage(fd, before, before, &damage), 0, "ask about no frame at all");
	CHECK(damage.flags == HERMES_KMS_DAMAGE_VALID && !damage.rect_count,
	      "nothing changed since the frame itself");

	EXPECT(show(corners, 2), 0, "change two opposite corners");
	EXPECT(acquire(fd, &frame, NULL), 0, "acquire that frame");
	CHECK(frame.sequence == before + 1, "it is the next one");
	CHECK((frame.flags & HERMES_KMS_FRAME_DAMAGE_VALID) && !frame.damage_x1 &&
	      !frame.damage_y1 && frame.damage_x2 == WIDTH && frame.damage_y2 == HEIGHT,
	      "ACQUIRE_FRAME's one rectangle spans the whole screen");
	EXPECT(get_damage(fd, before, frame.sequence, &damage), 0, "ask for the regions");
	CHECK(damage.flags == HERMES_KMS_DAMAGE_VALID && damage.rect_count == 2 &&
	      has_rect(&damage, &corners[0]) && has_rect(&damage, &corners[1]),
	      "GET_DAMAGE returns the two corners (%u rects)", damage.rect_count);

	/* A flip after the acquire must not change the answer. */
	EXPECT(show(&corners[0], 1), 0, "flip again before asking");
	EXPECT(get_damage(fd, before, frame.sequence, &again), 0, "ask the same question");
	CHECK(!memcmp(&damage, &again, sizeof(damage)), "the answer is the same");

	/* A reader several frames behind gets all of them. */
	start = current_sequence(fd);
	for (int i = 0; i < 5; i++) {
		clips[i] = (struct drm_mode_rect){ .x1 = 100 * i, .y1 = 90 * i,
						   .x2 = 100 * i + 10, .y2 = 90 * i + 10 };
		if (show(&clips[i], 1))
			CHECK(false, "commit: %s", strerror(errno));
	}
	EXPECT(get_damage(fd, start, start + 5, &damage), 0, "ask about five frames");
	for (int i = 0; i < 5; i++)
		found = found && has_rect(&damage, &clips[i]);
	CHECK(found && damage.rect_count == 5, "one region for each of them");
	EXPECT(get_damage(fd, start + 2, start + 4, &damage), 0, "ask about two in the middle");
	CHECK(damage.rect_count == 2 && has_rect(&damage, &clips[2]) &&
	      has_rect(&damage, &clips[3]), "only those two");

	/* More clips than fit are merged, and stay inside their bounding box. */
	for (int i = 0; i < 40; i++)
		clips[i] = (struct drm_mode_rect){ .x1 = (i % 8) * 40, .y1 = (i / 8) * 40,
						   .x2 = (i % 8) * 40 + 8,
						   .y2 = (i / 8) * 40 + 8 };
	start = current_sequence(fd);
	EXPECT(show(clips, 40), 0, "change 40 small squares");
	EXPECT(get_damage(fd, start, start + 1, &damage), 0, "ask for the regions");
	CHECK((damage.flags & HERMES_KMS_DAMAGE_VALID) && damage.rect_count &&
	      damage.rect_count <= HERMES_KMS_MAX_DAMAGE_RECTS,
	      "they fit in %u rects", damage.rect_count);
	for (int i = 0; i < 40 && found; i++) {
		bool inside = false;

		for (uint32_t j = 0; j < damage.rect_count; j++)
			inside |= damage.rects[j].x1 <= (uint32_t)clips[i].x1 &&
				  damage.rects[j].y1 <= (uint32_t)clips[i].y1 &&
				  damage.rects[j].x2 >= (uint32_t)clips[i].x2 &&
				  damage.rects[j].y2 >= (uint32_t)clips[i].y2;
		found = inside;
	}
	CHECK(found, "every square is covered");
	CHECK(pixels_in(&damage) < 288 * 168, "in fewer pixels than their bounding box");
}

/* Past this many clips the driver settles for their bounding box. */
static void test_many_clips(int fd)
{
	enum { CLIPS = 4096 };
	struct drm_hermes_kms_get_damage damage;
	struct drm_mode_rect *clips = calloc(CLIPS, sizeof(*clips));
	uint64_t start = current_sequence(fd);

	if (!clips)
		return CHECK(false, "allocate clips");
	for (int i = 0; i < CLIPS; i++)
		clips[i] = (struct drm_mode_rect){ .x1 = (i % 64) * 4, .y1 = (i / 64) * 4,
						   .x2 = (i % 64) * 4 + 1,
						   .y2 = (i / 64) * 4 + 1 };
	EXPECT(show(clips, CLIPS), 0, "commit 4096 clips");
	EXPECT(get_damage(fd, start, start + 1, &damage), 0, "ask for the regions");
	CHECK((damage.flags & HERMES_KMS_DAMAGE_VALID) && damage.rect_count == 1 &&
	      damage.rects[0].x2 == 253 && damage.rects[0].y2 == 253,
	      "one rectangle around all of them");
	free(clips);
}

static void test_whole_frame(int fd)
{
	const struct drm_mode_rect outside = { .x1 = WIDTH, .y1 = 0, .x2 = WIDTH + 5, .y2 = 5 };
	struct drm_hermes_kms_get_damage damage;
	uint64_t start = current_sequence(fd);

	EXPECT(show(NULL, 0), 0, "commit without FB_DAMAGE_CLIPS");
	EXPECT(get_damage(fd, start, start + 1, &damage), 0, "ask for the regions");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID) ||
	      (damage.rect_count == 1 && pixels_in(&damage) == WIDTH * HEIGHT),
	      "the whole frame changed");

	EXPECT(show(&outside, 1), 0, "commit a clip outside the frame");
	EXPECT(get_damage(fd, start + 1, start + 2, &damage), 0, "ask for the regions");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID) && !damage.rect_count,
	      "unusable damage means the whole frame");

	EXPECT(commit(&corners[0], 1, false, true, out.bt2020), 0, "change the colour space");
	EXPECT(get_damage(fd, start + 2, start + 3, &damage), 0, "ask for the regions");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID), "the whole frame changed colour");
	EXPECT(show(&corners[0], 1), 0, "change it back");
	EXPECT(show(&corners[0], 1), 0, "and commit one corner");
	EXPECT(get_damage(fd, start + 4, start + 5, &damage), 0, "ask for the regions");
	CHECK(damage.rect_count == 1 && has_rect(&damage, &corners[0]), "just the corner");
	EXPECT(get_damage(fd, start + 1, start + 5, &damage), 0, "ask across the changes");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID), "one unknown step makes all unknown");

	/* The history has a length. */
	start = current_sequence(fd);
	for (uint32_t i = 0; i < HERMES_KMS_DAMAGE_FRAMES + 1; i++)
		if (show(&corners[i % 2], 1))
			CHECK(false, "commit: %s", strerror(errno));
	EXPECT(get_damage(fd, start + 1, start + 1 + HERMES_KMS_DAMAGE_FRAMES, &damage), 0,
	       "a reader as far behind as the history goes");
	CHECK((damage.flags & HERMES_KMS_DAMAGE_VALID) && damage.rect_count == 2,
	      "still gets regions");
	EXPECT(get_damage(fd, start, start + 1 + HERMES_KMS_DAMAGE_FRAMES, &damage), 0,
	       "one frame further");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID) && !damage.rect_count,
	      "gets the whole frame");
	EXPECT(get_damage(fd, 0, start, &damage), 0, "a reader that never read anything");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID), "gets the whole frame");
}

static void test_refusals(int fd)
{
	struct drm_hermes_kms_get_damage damage;
	uint64_t now = current_sequence(fd);
	int unbound = open(out.path, O_RDONLY | O_CLOEXEC);

	EXPECT(get_damage(fd, now, now + 1, &damage), -EINVAL, "a frame yet to come is refused");
	EXPECT(get_damage(fd, now, now - 1, &damage), -EINVAL, "a backwards range is refused");
	memset(&damage, 0, sizeof(damage));
	damage.sequence = damage.after_sequence = now;
	damage.flags = HERMES_KMS_DAMAGE_VALID;
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, &damage), -EINVAL, "flags must be zero");
	damage.flags = 0;
	damage.rect_count = 1;
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, &damage), -EINVAL,
	       "rect_count must be zero");
	damage.rect_count = 0;
	damage.rects[15].y2 = 1;
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, &damage), -EINVAL,
	       "rects must be zero");
	damage.rects[15].y2 = 0;
	damage.reserved[3] = 1;
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, &damage), -EINVAL,
	       "reserved must be zero");
	if (unbound >= 0) {
		EXPECT(get_damage(unbound, now, now, &damage), -EACCES,
		       "a descriptor without a session is refused");
		close(unbound);
	}
	EXPECT(get_damage(out.owner, now, now, &damage), 0, "the owner may ask");
}

/* Fill @r of the canvas with a value no other rectangle used. */
static void draw(uint32_t *canvas, const struct drm_mode_rect *r)
{
	static uint32_t colour;

	colour = (colour + 0x010203u) & 0xffffffu;
	for (int32_t y = r->y1; y < r->y2; y++)
		for (int32_t x = r->x1; x < r->x2; x++)
			canvas[(uint32_t)y * WIDTH + (uint32_t)x] = colour;
}

static void test_shadow(int fd, unsigned int frames)
{
	uint32_t stride = out.pitch / 4;
	uint32_t *canvas = calloc(WIDTH * HEIGHT, 4), *shadow = calloc(WIDTH * HEIGHT, 4);
	uint64_t seen = 0, copied = 0, possible = 0;
	unsigned int reads = 0, whole = 0, wrong = 0;

	if (!canvas || !shadow) {
		free(canvas);
		free(shadow);
		return CHECK(false, "allocate the canvas");
	}
	for (unsigned int i = 0; i < frames; i++) {
		struct drm_hermes_kms_acquire_frame frame;
		struct drm_hermes_kms_get_damage damage;
		struct drm_mode_rect clips[24];
		uint32_t count = 1 + random_below(24), back = (out.front + 1) % BUFFERS;
		const uint32_t *pixels;
		int dmabuf;

		for (uint32_t c = 0; c < count; c++) {
			int32_t w = 1 + (int32_t)random_below(80), h = 1 + (int32_t)random_below(40);
			int32_t x = (int32_t)random_below((uint32_t)(WIDTH - w + 1));
			int32_t y = (int32_t)random_below((uint32_t)(HEIGHT - h + 1));

			clips[c] = (struct drm_mode_rect){ x, y, x + w, y + h };
			draw(canvas, &clips[c]);
		}
		for (uint32_t y = 0; y < HEIGHT; y++)
			memcpy(out.pixels[back] + (size_t)y * stride, canvas + (size_t)y * WIDTH,
			       WIDTH * 4);
		/* Now and then the compositor does not say what it changed. */
		if (show(random_below(50) ? clips : NULL, count)) {
			CHECK(false, "commit frame %u: %s", i, strerror(errno));
			break;
		}
		/* Skip frames in short and, sometimes, long runs. */
		if (random_below(3) || (i / 100) % 5 == 4)
			if (i + 1 < frames)
				continue;

		if (acquire(fd, &frame, &dmabuf)) {
			CHECK(false, "acquire frame %u", i);
			break;
		}
		pixels = mmap(NULL, out.size, PROT_READ, MAP_SHARED, dmabuf, 0);
		if (pixels == MAP_FAILED || get_damage(fd, seen, frame.sequence, &damage)) {
			CHECK(false, "read frame %u: %s", i, strerror(errno));
			close(dmabuf);
			break;
		}
		if (!(damage.flags & HERMES_KMS_DAMAGE_VALID)) {
			whole++;
			damage.rect_count = 1;
			damage.rects[0] = (struct drm_hermes_kms_damage_rect){ 0, 0, WIDTH, HEIGHT };
		}
		for (uint32_t r = 0; r < damage.rect_count; r++) {
			const struct drm_hermes_kms_damage_rect *rect = &damage.rects[r];

			for (uint32_t y = rect->y1; y < rect->y2; y++)
				memcpy(shadow + (size_t)y * WIDTH + rect->x1,
				       pixels + (size_t)y * stride + rect->x1,
				       (size_t)(rect->x2 - rect->x1) * 4);
		}
		copied += pixels_in(&damage);
		possible += WIDTH * HEIGHT;
		reads++;
		if (memcmp(shadow, canvas, WIDTH * HEIGHT * 4))
			wrong++;
		seen = frame.sequence;
		munmap((void *)pixels, out.size);
		close(dmabuf);
	}
	printf("shadow: %u frames, %u read, %u of them whole, %.1f%% of the pixels copied\n",
	       frames, reads, whole, possible ? 100.0 * (double)copied / (double)possible : 0.0);
	CHECK(reads > frames / 8 && whole < reads / 2, "regions carried most of the reads");
	CHECK(!wrong, "a copy updated only where GET_DAMAGE says matches every frame (%u wrong)",
	      wrong);
	free(canvas);
	free(shadow);
}

/* What changed in one session is not for the next one to know. */
static void test_sessions(void)
{
	struct drm_hermes_kms_get_damage damage;
	int fd = consumer();
	uint64_t old, now;

	if (fd < 0)
		return CHECK(false, "bind a consumer");
	EXPECT(show(corners, 2), 0, "one more frame");
	old = current_sequence(fd);
	EXPECT(get_damage(fd, old - 1, old, &damage), 0, "ask about it");
	CHECK(damage.rect_count == 2, "it has two regions");

	dark();
	EXPECT(set_output(false), 0, "end the session");
	EXPECT(get_damage(fd, old - 1, old, &damage), -EACCES, "its consumer has no access left");
	EXPECT(set_output(true), 0, "start another");
	EXPECT(bind_session(fd), 0, "and bind to it");
	EXPECT(get_damage(fd, old - 1, old, &damage), 0, "ask about the old session's frame");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID) && !damage.rect_count,
	      "nothing is said about it");
	if (light())
		CHECK(false, "light the output: %s", strerror(errno));
	EXPECT(show(&corners[0], 1), 0, "commit one corner");
	now = current_sequence(fd);
	EXPECT(get_damage(fd, old, now, &damage), 0, "ask from the old session's frame on");
	CHECK(!(damage.flags & HERMES_KMS_DAMAGE_VALID), "the whole frame");
	EXPECT(get_damage(fd, now - 1, now, &damage), 0, "ask within the new session");
	CHECK(damage.rect_count == 1 && has_rect(&damage, &corners[0]), "one region");
	close(fd);
}

/* --- Watching a compositor ------------------------------------------------ */

struct reader {
	const char *name;
	unsigned int every;
	int fd;
	uint64_t seen, frames, whole, rects, box_whole, box_pixels, region_pixels, calls_ns;
};

static int watch(unsigned int seconds, const char *label)
{
	struct reader readers[] = { { .name = "every frame", .every = 1 },
				    { .name = "every 4th", .every = 4 } };
	uint64_t screen = (uint64_t)out.width * out.height, after = 0, published = 0;
	uint64_t end;
	int ret = set_output(true);

	if (ret) {
		fprintf(stderr, "damage: connect the output: %s\n", strerror(-ret));
		return 2;
	}
	/* The compositor lights the output when it sees the monitor. */
	for (int i = 0; i < 200 && !after; i++) {
		after = current_sequence(out.owner);
		sleep_ms(50);
	}
	if (!after) {
		fprintf(stderr, "damage: no compositor showed a frame\n");
		return 2;
	}
	sleep_ms(2000);
	/* ACQUIRE_FRAME remembers per descriptor what was read last. */
	for (size_t r = 0; r < 2; r++) {
		readers[r].fd = consumer();
		readers[r].seen = after = current_sequence(readers[r].fd);
		if (!after)
			return 2;
	}
	end = now_ns() + seconds * 1000000000ULL;
	while (now_ns() < end) {
		struct drm_hermes_kms_wait_frame wait = { .after_sequence = after, .timeout_ms = 200 };

		ret = xioctl(out.owner, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait);
		if (ret == -ETIMEDOUT)
			continue;
		if (ret)
			break;
		published += wait.sequence - after;
		after = wait.sequence;
		for (size_t i = 0; i < 2; i++) {
			struct reader *r = &readers[i];
			struct drm_hermes_kms_acquire_frame frame;
			struct drm_hermes_kms_get_damage damage;
			uint64_t start;

			if (after - r->seen < r->every)
				continue;
			ret = acquire(r->fd, &frame, NULL);
			if (ret)
				break;
			start = now_ns();
			ret = get_damage(r->fd, r->seen, frame.sequence, &damage);
			r->calls_ns += now_ns() - start;
			if (ret)
				break;
			r->seen = frame.sequence;
			r->frames++;
			if (frame.flags & HERMES_KMS_FRAME_DAMAGE_VALID) {
				r->box_pixels += (uint64_t)(frame.damage_x2 - frame.damage_x1) *
						 (frame.damage_y2 - frame.damage_y1);
			} else {
				r->box_whole++;
				r->box_pixels += screen;
			}
			if (damage.flags & HERMES_KMS_DAMAGE_VALID) {
				r->rects += damage.rect_count;
				r->region_pixels += pixels_in(&damage);
			} else {
				r->whole++;
				r->region_pixels += screen;
			}
		}
	}
	for (size_t i = 0; i < 2; i++) {
		struct reader *r = &readers[i];
		double n = r->frames ? (double)r->frames : 1;

		printf("{\"workload\":\"%s\",\"mode\":\"%ux%u\",\"reader\":\"%s\",\"published\":%" PRIu64
		       ",\"reads\":%" PRIu64 ",\"acquire_whole\":%" PRIu64
		       ",\"regions_whole\":%" PRIu64 ",\"rects_mean\":%.2f,\"acquire_pct\":%.3f,\"regions_pct\":%.3f,\"call_us\":%.2f}\n",
		       label, out.width, out.height, r->name, published, r->frames,
		       r->box_whole, r->whole,
		       (double)r->rects / n,
		       100.0 * (double)r->box_pixels / n / (double)screen,
		       100.0 * (double)r->region_pixels / n / (double)screen,
		       (double)r->calls_ns / n / 1000.0);
		close(r->fd);
	}
	set_output(false);
	return ret && ret != -ETIMEDOUT ? 2 : 0;
}

static void teardown(void)
{
	if (out.comp >= 0)
		dark();
	for (int b = 0; b < BUFFERS; b++) {
		struct drm_mode_destroy_dumb destroy = { .handle = out.handle[b] };

		if (out.fb[b])
			drmModeRmFB(out.comp, out.fb[b]);
		if (out.pixels[b] && out.pixels[b] != MAP_FAILED)
			munmap(out.pixels[b], out.size);
		if (out.handle[b])
			drmIoctl(out.comp, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
	}
	if (out.owner >= 0) {
		set_output(false);
		close(out.owner);
	}
	if (out.comp >= 0)
		close(out.comp);
}

static int usage(const char *name)
{
	fprintf(stderr, "usage: %s [--frames N] | --watch SECONDS [--name LABEL] [--mode WxH@HZ]\n",
		name);
	return 2;
}

int main(int argc, char **argv)
{
	unsigned int frames = 2000, seconds = 0;
	const char *label = "compositor";
	struct drm_hermes_kms_caps caps = { 0 };
	int fd;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (i + 1 == argc)
			return usage(argv[0]);
		if (!strcmp(argv[i], "--frames"))
			frames = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--watch"))
			seconds = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--name"))
			label = argv[++i];
		else if (!strcmp(argv[i], "--mode") &&
			 sscanf(argv[++i], "%ux%u@%u", &out.width, &out.height,
				&out.refresh) == 3)
			continue;
		else
			return usage(argv[0]);
	}
	if (find_card())
		return 2;
	/* The first descriptor open becomes DRM master: the compositor's here. */
	if (!seconds)
		out.comp = open(out.path, O_RDWR | O_CLOEXEC);
	out.owner = open(out.path, O_RDONLY | O_CLOEXEC);
	if (out.owner < 0 || xioctl(out.owner, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps))
		return 2;
	if (seconds)
		drmDropMaster(out.owner);
	if (!(caps.flags & HERMES_KMS_CAP_DAMAGE_REGIONS)) {
		fprintf(stderr, "damage: the driver has no GET_DAMAGE\n");
		return 2;
	}
	if (seconds)
		return watch(seconds, label);

	if (out.comp < 0 || drmSetMaster(out.comp) ||
	    drmSetClientCap(out.comp, DRM_CLIENT_CAP_ATOMIC, 1) || set_output(true) ||
	    find_properties() || make_buffers() || light()) {
		fprintf(stderr, "damage: cannot drive %s: %s\n", out.path, strerror(errno));
		teardown();
		return 2;
	}
	fd = consumer();
	if (fd < 0) {
		CHECK(false, "bind a consumer");
	} else {
		test_regions(fd);
		test_many_clips(fd);
		test_whole_frame(fd);
		test_refusals(fd);
		test_shadow(fd, frames);
		close(fd);
		test_sessions();
	}
	teardown();
	if (failures) {
		fprintf(stderr, "damage: %d check(s) failed\n", failures);
		return 1;
	}
	printf("damage: PASS\n");
	return 0;
}
