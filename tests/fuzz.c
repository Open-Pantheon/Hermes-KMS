// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Everything at once, in no order.
 *
 * The other tests check that the driver does the right thing when it is used as
 * documented, and a few that it refuses one wrong thing. This one looks for what
 * nobody thought of. For a while,
 *
 *  - compositors take cards over and commit: flips, modes, cursors, damage, VRR,
 *    HDR, writeback, fences, power off, and random values for any property;
 *  - clients open and close descriptors and make the private ioctls, on their own
 *    sessions and others', with now and then a field that is wrong;
 *  - cards come and go through configfs under all of them;
 *  - signals interrupt whoever sleeps.
 *
 * Which calls succeed does not matter, beyond that enough do for the run to mean
 * something. What must hold is that no thread hangs, that nothing survives the
 * last descriptor, and that the kernel has nothing to say about it: this is for
 * a kernel with KASAN, lockdep and kmemleak, whose log vm-guest-run.sh checks.
 *
 * Usage: fuzz [SECONDS [SEED]]
 *
 * Each thread's calls follow from the seed, but not how they interleave.
 *
 * Needs a guest of its own: run it from scripts/vm-fuzz-test.sh.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/udmabuf.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define CONFIGFS "/sys/kernel/config/hermes-kms/"
#define COMPOSITORS 3
#define CLIENTS 6
#define CARDS 3			/* that come and go, beside the static one */
#define MAX_PROPS 128
#define MAX_FDS 6
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

static atomic_bool stop;
static uint64_t seed = 1;

/* What was tried and what worked, to tell a run from a run into a wall. */
enum work { COMMITS, FRAMES, CURSORS, WAITS, SESSIONS, BINDS, EVENTS, CREATED, WORKS };
static const char *const work_names[WORKS] = {
	"commits", "frames", "cursors", "waits", "sessions", "binds", "events", "cards",
};
static atomic_ulong tried[WORKS], worked[WORKS];

static bool count(enum work work, bool ok)
{
	atomic_fetch_add(&tried[work], 1);
	if (ok)
		atomic_fetch_add(&worked[work], 1);
	return ok;
}

/* --- Chance --------------------------------------------------------------- */

static __thread uint64_t state;

static uint64_t rnd(void)
{
	state ^= state << 13;
	state ^= state >> 7;
	state ^= state << 17;
	return state * 0x2545f4914f6cdd1dULL;
}

static uint32_t below(uint32_t limit)
{
	return limit ? (uint32_t)((rnd() >> 32) % limit) : 0;
}

static bool one_in(uint32_t n)
{
	return !below(n);
}

static uint64_t odd_value(void)
{
	static const uint64_t values[] = {
		0, 1, 2, 16, 255, 4096, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000,
		0x7fffffffffffffff, 0x8000000000000000, 0xffffffffffffffff,
	};

	return one_in(3) ? rnd() : values[below(ARRAY_SIZE(values))];
}

/* Most requests go out as they are; some have a word replaced. */
static void spoil(void *data, size_t size)
{
	if (!one_in(8))
		return;
	do {
		uint64_t value = odd_value();
		size_t length = one_in(2) ? 4 : 8;

		if (length > size)
			length = size;
		memcpy((char *)data + below((uint32_t)((size - length) / 4 + 1)) * 4, &value,
		       length);
	} while (one_in(2));
}

static void nap(uint32_t max_us)
{
	struct timespec ts = { .tv_nsec = below(max_us) * 1000L };

	nanosleep(&ts, NULL);
}

/* --- Cards ---------------------------------------------------------------- */

/* Open a Hermes-KMS node, any of them. */
static int open_node(const char *prefix)
{
	int first = strcmp(prefix, "card") ? 128 : 0;

	for (int tries = 0; tries < 16; tries++) {
		drmVersionPtr version;
		char path[64];
		bool ours;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/%s%d", prefix,
			 first + (int)below(CARDS + 3));
		fd = open(path, (one_in(4) ? O_RDONLY : O_RDWR) | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		ours = version && !strcmp(version->name, "hermes-kms");
		drmFreeVersion(version);
		if (ours)
			return fd;
		close(fd);
	}
	return -1;
}

/* --- Compositors ---------------------------------------------------------- */

struct prop {
	uint32_t object, id, type;
	char name[DRM_PROP_NAME_LEN];
};

struct buffer {
	uint32_t handle, fb, width, height;
};

struct compositor {
	int fd;
	drmModeRes *res;
	struct prop props[MAX_PROPS];
	unsigned int prop_count;
	struct drm_hermes_kms_identity out[8];
	unsigned int outs;
	struct buffer screen[4], cursor[2];
	uint32_t blob;
	int fence;
};

static const uint32_t sizes[][2] = { { 1920, 1080 }, { 1280, 720 }, { 640, 480 }, { 854, 480 } };
static const uint32_t formats[] = {
	DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010,
};

static void add_props(struct compositor *c, uint32_t object, uint32_t type)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(c->fd, object, type);

	for (uint32_t i = 0; props && i < props->count_props && c->prop_count < MAX_PROPS; i++) {
		drmModePropertyRes *res = drmModeGetProperty(c->fd, props->props[i]);
		struct prop *prop = &c->props[c->prop_count];

		if (!res)
			continue;
		prop->object = object;
		prop->id = res->prop_id;
		prop->type = res->flags;
		snprintf(prop->name, sizeof(prop->name), "%s", res->name);
		c->prop_count++;
		drmModeFreeProperty(res);
	}
	drmModeFreeObjectProperties(props);
}

/* A buffer of the card's own, or one imported from memory of ours. */
static void make_buffer(struct compositor *c, struct buffer *buffer, uint32_t width,
			uint32_t height, uint32_t format)
{
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

	*buffer = (struct buffer){ .width = width, .height = height };
	if (one_in(3)) {
		size_t size = ((size_t)width * 4 * height + 4095) & ~(size_t)4095;
		struct udmabuf_create create = { .size = size };
		int device = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
		int memory = memfd_create("fuzz", MFD_ALLOW_SEALING | MFD_CLOEXEC);
		int dmabuf;

		create.memfd = (uint32_t)memory;
		if (device >= 0 && !ftruncate(memory, (off_t)size) &&
		    !fcntl(memory, F_ADD_SEALS, F_SEAL_SHRINK)) {
			dmabuf = ioctl(device, UDMABUF_CREATE, &create);
			if (dmabuf >= 0) {
				drmPrimeFDToHandle(c->fd, dmabuf, &buffer->handle);
				close(dmabuf);
			}
		}
		pitches[0] = width * 4;
		close(memory);
		if (device >= 0)
			close(device);
	}
	if (!buffer->handle) {
		struct drm_mode_create_dumb create = {
			.width = width, .height = height, .bpp = 32,
		};

		if (drmIoctl(c->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			return;
		buffer->handle = create.handle;
		pitches[0] = create.pitch;
	}
	handles[0] = buffer->handle;
	drmModeAddFB2(c->fd, width, height, format, handles, pitches, offsets, &buffer->fb, 0);
}

static void drop_buffer(struct compositor *c, struct buffer *buffer)
{
	/* The handle may go first, and the buffer may be on screen. */
	if (one_in(2) && buffer->handle)
		drmCloseBufferHandle(c->fd, buffer->handle);
	else if (buffer->handle)
		buffer->handle |= 0x80000000;
	if (buffer->fb)
		drmModeRmFB(c->fd, buffer->fb);
	if (buffer->handle & 0x80000000)
		drmCloseBufferHandle(c->fd, buffer->handle & 0x7fffffff);
	*buffer = (struct buffer){ 0 };
}

static void close_compositor(struct compositor *c)
{
	if (c->fd < 0)
		return;
	/* Leave everything to the last close now and then. */
	if (one_in(2)) {
		for (unsigned int i = 0; i < ARRAY_SIZE(c->screen); i++)
			drop_buffer(c, &c->screen[i]);
		for (unsigned int i = 0; i < ARRAY_SIZE(c->cursor); i++)
			drop_buffer(c, &c->cursor[i]);
	}
	if (c->fence >= 0)
		close(c->fence);
	drmModeFreeResources(c->res);
	close(c->fd);
	c->fd = -1;
}

static void open_compositor(struct compositor *c)
{
	drmModePlaneRes *planes;

	memset(c, 0, sizeof(*c));
	c->fence = -1;
	c->fd = open_node("card");
	if (c->fd < 0)
		return;
	drmSetClientCap(c->fd, DRM_CLIENT_CAP_ATOMIC, 1);
	drmSetClientCap(c->fd, DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1);
	c->res = drmModeGetResources(c->fd);
	if (!drmIsMaster(c->fd) || !c->res) {
		close_compositor(c);
		return;
	}
	for (int i = 0; i < c->res->count_connectors; i++)
		add_props(c, c->res->connectors[i], DRM_MODE_OBJECT_CONNECTOR);
	for (int i = 0; i < c->res->count_crtcs; i++)
		add_props(c, c->res->crtcs[i], DRM_MODE_OBJECT_CRTC);
	planes = drmModeGetPlaneResources(c->fd);
	for (uint32_t i = 0; planes && i < planes->count_planes; i++)
		add_props(c, planes->planes[i], DRM_MODE_OBJECT_PLANE);
	drmModeFreePlaneResources(planes);

	for (c->outs = 0; c->outs < ARRAY_SIZE(c->out); c->outs++) {
		struct drm_hermes_kms_select_output select = { .output_index = c->outs };

		if (ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &select) ||
		    ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &c->out[c->outs]))
			break;
	}
	if (!c->outs)
		c->outs = !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &c->out[0]);
}

static void set(struct compositor *c, drmModeAtomicReq *req, uint32_t object, const char *name,
		uint64_t value)
{
	for (unsigned int i = 0; i < c->prop_count; i++)
		if (c->props[i].object == object && !strcmp(c->props[i].name, name))
			drmModeAtomicAddProperty(req, object, c->props[i].id, value);
}

static uint32_t make_blob(struct compositor *c, const void *data, size_t size)
{
	uint32_t id = 0;

	if (c->blob && one_in(2))
		drmModeDestroyPropertyBlob(c->fd, c->blob);
	if (!drmModeCreatePropertyBlob(c->fd, data, size, &id))
		c->blob = id;
	return id;
}

static void set_plane(struct compositor *c, drmModeAtomicReq *req, uint32_t plane, uint32_t crtc,
		      const struct buffer *buffer, int x, int y)
{
	set(c, req, plane, "FB_ID", buffer->fb);
	set(c, req, plane, "CRTC_ID", buffer->fb ? crtc : 0);
	set(c, req, plane, "SRC_X", 0);
	set(c, req, plane, "SRC_Y", 0);
	set(c, req, plane, "SRC_W", (uint64_t)buffer->width << 16);
	set(c, req, plane, "SRC_H", (uint64_t)buffer->height << 16);
	set(c, req, plane, "CRTC_X", (uint64_t)(int64_t)x);
	set(c, req, plane, "CRTC_Y", (uint64_t)(int64_t)y);
	set(c, req, plane, "CRTC_W", buffer->width);
	set(c, req, plane, "CRTC_H", buffer->height);
}

static void set_mode(struct compositor *c, drmModeAtomicReq *req,
		     const struct drm_hermes_kms_identity *out, const struct buffer *buffer)
{
	drmModeConnector *connector = drmModeGetConnector(c->fd, out->connector_id);
	drmModeModeInfo mode = { 0 };

	for (int i = 0; connector && i < connector->count_modes; i++)
		if (connector->modes[i].hdisplay == buffer->width &&
		    connector->modes[i].vdisplay == buffer->height && (!mode.clock || one_in(2)))
			mode = connector->modes[i];
	drmModeFreeConnector(connector);
	spoil(&mode, offsetof(drmModeModeInfo, type));
	set(c, req, out->connector_id, "CRTC_ID", out->crtc_id);
	set(c, req, out->crtc_id, "MODE_ID", make_blob(c, &mode, sizeof(mode)));
	set(c, req, out->crtc_id, "ACTIVE", !one_in(8));
}

static void set_hdr(struct compositor *c, drmModeAtomicReq *req, uint32_t connector)
{
	struct hdr_output_metadata hdr = {
		.hdmi_metadata_type1 = { .eotf = one_in(3) ? 0 : 2, .max_cll = 1000 },
	};
	bool on = one_in(2);

	spoil(&hdr, sizeof(hdr));
	set(c, req, connector, "HDR_OUTPUT_METADATA", on ? make_blob(c, &hdr, sizeof(hdr)) : 0);
	set(c, req, connector, "Colorspace", on ? HERMES_KMS_COLORSPACE_BT2020_RGB : 0);
}

static void set_damage(struct compositor *c, drmModeAtomicReq *req, uint32_t plane)
{
	struct drm_mode_rect rects[300];
	unsigned int count = one_in(8) ? 300 : 1 + below(20);

	for (unsigned int i = 0; i < count; i++) {
		rects[i].x1 = (int32_t)below(1900);
		rects[i].y1 = (int32_t)below(1000);
		rects[i].x2 = rects[i].x1 + 1 + (int32_t)below(200);
		rects[i].y2 = rects[i].y1 + 1 + (int32_t)below(200);
	}
	spoil(rects, count * sizeof(rects[0]));
	set(c, req, plane, "FB_DAMAGE_CLIPS", make_blob(c, rects, count * sizeof(rects[0])));
}

/* The writeback connector of an output is the one that is not its own. */
static void set_writeback(struct compositor *c, drmModeAtomicReq *req, uint32_t crtc,
			  const struct buffer *buffer, int32_t *fence)
{
	for (unsigned int i = 0; i < c->prop_count; i++) {
		uint32_t object = c->props[i].object;

		if (strcmp(c->props[i].name, "WRITEBACK_FB_ID") || one_in(2))
			continue;
		set(c, req, object, "CRTC_ID", crtc);
		set(c, req, object, "WRITEBACK_FB_ID", buffer->fb);
		if (one_in(2))
			set(c, req, object, "WRITEBACK_OUT_FENCE_PTR", (uintptr_t)fence);
		return;
	}
}

static void compose(struct compositor *c)
{
	const struct drm_hermes_kms_identity *out = &c->out[below(c->outs)];
	struct buffer *buffer = &c->screen[below(ARRAY_SIZE(c->screen))];
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int32_t out_fence = -1, writeback_fence = -1;
	uint32_t flags = 0;

	if (!buffer->fb || one_in(32)) {
		const uint32_t *size = sizes[one_in(2) ? 0 : below(ARRAY_SIZE(sizes))];

		drop_buffer(c, buffer);
		make_buffer(c, buffer, size[0], size[1], formats[below(ARRAY_SIZE(formats))]);
	}

	if (!one_in(6))
		set_plane(c, req, out->plane_id, out->crtc_id, buffer, 0, 0);
	if (one_in(4)) {
		set_mode(c, req, out, buffer);
		flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
	}
	if (one_in(3)) {
		struct buffer *cursor = &c->cursor[below(ARRAY_SIZE(c->cursor))];

		if (!cursor->fb || one_in(16)) {
			drop_buffer(c, cursor);
			make_buffer(c, cursor, 64, 64, DRM_FORMAT_ARGB8888);
		}
		set_plane(c, req, out->cursor_plane_id, out->crtc_id,
			  one_in(8) ? &(struct buffer){ 0 } : cursor,
			  (int)below(2100) - 100, (int)below(1200) - 100);
	}
	if (one_in(3))
		set_damage(c, req, out->plane_id);
	if (one_in(8))
		set(c, req, out->crtc_id, "VRR_ENABLED", below(2));
	if (one_in(8))
		set_hdr(c, req, out->connector_id);
	if (one_in(8))
		set_writeback(c, req, out->crtc_id, &c->screen[below(ARRAY_SIZE(c->screen))],
			      &writeback_fence);
	if (one_in(16)) {
		set(c, req, out->crtc_id, "ACTIVE", below(2));
		flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
	}
	if (one_in(3))
		set(c, req, out->crtc_id, "OUT_FENCE_PTR", (uintptr_t)&out_fence);
	if (one_in(4) && c->fence >= 0)
		set(c, req, out->plane_id, "IN_FENCE_FD", (uint64_t)c->fence);
	while (one_in(8) && c->prop_count) {
		const struct prop *prop = &c->props[below(c->prop_count)];

		drmModeAtomicAddProperty(req, prop->object, prop->id, odd_value());
	}

	if (!one_in(4))
		flags |= DRM_MODE_ATOMIC_NONBLOCK;
	if (one_in(2))
		flags |= DRM_MODE_PAGE_FLIP_EVENT;
	if (one_in(16))
		flags = DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET;
	count(COMMITS, !drmModeAtomicCommit(c->fd, req, flags, NULL));
	drmModeAtomicFree(req);

	if (writeback_fence >= 0)
		close(writeback_fence);
	if (out_fence >= 0) {
		if (c->fence >= 0)
			close(c->fence);
		c->fence = out_fence;
	}
}

static void drain_events(int fd)
{
	char data[1024];

	while (read(fd, data, sizeof(data)) > 0)
		;
}

static void *compositor_thread(void *arg)
{
	struct compositor c = { .fd = -1, .fence = -1 };

	state = seed * 1000003 + (uintptr_t)arg;
	while (!atomic_load(&stop)) {
		if (c.fd < 0) {
			open_compositor(&c);
			if (c.fd < 0 || !c.outs) {
				close_compositor(&c);
				nap(20000);
				continue;
			}
		}
		if (one_in(16))
			drmModeMoveCursor(c.fd, c.out[0].crtc_id, (int)below(2000), 10);
		else if (one_in(32))
			drmModePageFlip(c.fd, c.out[0].crtc_id, c.screen[0].fb,
					DRM_MODE_PAGE_FLIP_EVENT, NULL);
		else if (one_in(32))
			drmCrtcQueueSequence(c.fd, c.out[0].crtc_id, DRM_CRTC_SEQUENCE_RELATIVE,
					     below(100), NULL, 0);
		else
			compose(&c);
		drain_events(c.fd);
		if (one_in(3))
			nap(17000);
		if (one_in(400))
			close_compositor(&c);
	}
	close_compositor(&c);
	return NULL;
}

/* --- Clients -------------------------------------------------------------- */

/* Sessions somebody owns, for the others to join. */
static struct ticket {
	uint64_t token[2], session_id;
	uint32_t output_index;
} tickets[16];
static pthread_mutex_t tickets_lock = PTHREAD_MUTEX_INITIALIZER;

struct client {
	int fd;
	uint64_t frame, cursor, hold_id, hold_sequence, token_id;
};

static void close_fds(const int32_t *fds, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++)
		if (fds[i] > 2)
			close(fds[i]);
}

/*
 * A spoiled request may come back untouched, with a number of ours in place of
 * a descriptor, so only a call that succeeded gives descriptors to close.
 */
static void capture(struct client *c)
{
	if (one_in(4)) {
		struct drm_hermes_kms_acquire_cursor cursor = { .flags = rnd() & 3 };

		spoil(&cursor, sizeof(cursor));
		if (count(CURSORS, !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &cursor))) {
			c->cursor = cursor.sequence;
			close_fds(cursor.dma_buf_fd, 4);
			close_fds(&cursor.sync_file_fd, 1);
		}
	} else {
		struct drm_hermes_kms_acquire_frame2 request = { 0 };
		struct drm_hermes_kms_acquire_frame *frame = &request.frame;
		bool plain = one_in(2);

		frame->flags = below(8) ? HERMES_KMS_FRAME_REQUEST_DMABUF : 0;
		if (one_in(2))
			frame->flags |= HERMES_KMS_FRAME_REQUEST_SYNC_FILE;
		if (one_in(3))
			frame->flags |= HERMES_KMS_FRAME_REQUEST_HOLD;
		spoil(&request, plain ? sizeof(*frame) : sizeof(request));
		if (!count(FRAMES, !(plain ?
			   ioctl(c->fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, frame) :
			   ioctl(c->fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2, &request))))
			return;
		c->frame = frame->sequence;
		if (frame->hold_id) {
			c->hold_id = frame->hold_id;
			c->hold_sequence = frame->sequence;
		}
		if (frame->dma_buf_fd[0] >= 0 && one_in(8)) {
			/* Faulted in here, where a page that is gone is no SIGBUS. */
			void *map = mmap(NULL, 4096, one_in(2) ? PROT_READ : PROT_WRITE,
					 MAP_SHARED | MAP_POPULATE, frame->dma_buf_fd[0], 0);

			if (map != MAP_FAILED)
				munmap(map, 4096);
		}
		close_fds(frame->dma_buf_fd, 4);
		close_fds(&frame->sync_file_fd, 1);
	}
}

static void session(struct client *c)
{
	struct drm_hermes_kms_session_access request = {
		.operation = 1 + below(8),
	};
	struct ticket *ticket = &tickets[below(ARRAY_SIZE(tickets))];
	bool bind = one_in(2);

	if (bind) {
		request.operation = HERMES_KMS_SESSION_ACCESS_BIND;
		pthread_mutex_lock(&tickets_lock);
		memcpy(request.token, ticket->token, sizeof(request.token));
		request.session_id = ticket->session_id;
		request.output_index = ticket->output_index;
		pthread_mutex_unlock(&tickets_lock);
	} else if (request.operation == HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN ||
		   request.operation == HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN) {
		request.token_id = c->token_id;
	}
	spoil(&request, sizeof(request));
	if (!count(bind ? BINDS : SESSIONS,
		   !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request)))
		return;
	if (request.result_flags & HERMES_KMS_SESSION_ACCESS_RESULT_TOKEN_VALID) {
		c->token_id = request.token_id;
		pthread_mutex_lock(&tickets_lock);
		memcpy(ticket->token, request.token, sizeof(ticket->token));
		ticket->session_id = request.session_id;
		ticket->output_index = request.output_index;
		pthread_mutex_unlock(&tickets_lock);
	}
}

static void output(struct client *c)
{
	const uint32_t *size = sizes[one_in(2) ? 0 : below(ARRAY_SIZE(sizes))];
	struct drm_hermes_kms_set_output request = {
		.enabled = !one_in(5), .width = size[0], .height = size[1],
		.refresh_hz = one_in(2) ? 60 : 1 + below(240),
	};
	struct drm_hermes_kms_session_access token = {
		.operation = HERMES_KMS_SESSION_ACCESS_GET_TOKEN,
	};

	if (request.enabled && one_in(4)) {
		request.flags |= HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ;
		request.refresh_hz = 1000 + below(240000);
	}
	if (request.enabled && one_in(4)) {
		request.flags |= HERMES_KMS_SET_OUTPUT_SDR_ONLY;
	} else if (request.enabled && one_in(3)) {
		request.flags |= HERMES_KMS_SET_OUTPUT_HDR_LUMINANCE;
		request.hdr_max_luminance = 100 + below(9901);
		request.hdr_max_frame_average_luminance =
			one_in(2) ? 0 : 52 + below(request.hdr_max_luminance - 51);
		request.hdr_min_luminance = below(request.hdr_max_luminance * 100 + 1);
	}
	if (!request.enabled)
		request.width = request.height = request.refresh_hz = 0;
	spoil(&request, sizeof(request));
	if (!count(SESSIONS, !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request)) ||
	    ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &token))
		return;
	pthread_mutex_lock(&tickets_lock);
	struct ticket *ticket = &tickets[below(ARRAY_SIZE(tickets))];

	memcpy(ticket->token, token.token, sizeof(ticket->token));
	ticket->session_id = token.session_id;
	ticket->output_index = token.output_index;
	pthread_mutex_unlock(&tickets_lock);
}

static void wait_update(struct client *c)
{
	if (one_in(2)) {
		struct drm_hermes_kms_wait_frame request = {
			.after_sequence = c->frame, .timeout_ms = below(50),
		};

		if (one_in(8))
			request.reserved0 = below(2);
		if (count(WAITS, !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &request)))
			c->frame = request.sequence;
	} else {
		struct drm_hermes_kms_wait_update request = {
			.after_frame_sequence = c->frame, .after_cursor_sequence = c->cursor,
			.timeout_ms = below(50),
		};

		if (count(WAITS, !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_WAIT_UPDATE, &request))) {
			c->frame = request.frame_sequence;
			c->cursor = request.cursor_sequence;
		}
	}
}

static void events(struct client *c)
{
	struct drm_hermes_kms_events request = { .operation = below(4) };
	struct pollfd poll_fd = { .fd = c->fd, .events = POLLIN | POLLPRI };

	if (request.operation == HERMES_KMS_EVENTS_SUBSCRIBE) {
		request.flags = one_in(3) ? HERMES_KMS_EVENTS_PUBLIC : 0;
		request.mask = request.flags ? HERMES_KMS_EVENT_PUBLIC : HERMES_KMS_EVENT_ALL;
	}
	spoil(&request, sizeof(request));
	count(EVENTS, !ioctl(c->fd, DRM_IOCTL_HERMES_KMS_EVENTS, &request));
	poll(&poll_fd, 1, (int)below(10));
}

/* Any number in the driver's range, any size, any bytes. */
static void nonsense(struct client *c)
{
	uint64_t data[64];
	unsigned int size = below(sizeof(data));

	for (unsigned int i = 0; i < ARRAY_SIZE(data); i++)
		data[i] = one_in(2) ? 0 : odd_value();
	/* This can be a wait with no end but a signal. */
	ioctl(c->fd, _IOC(below(4), DRM_IOCTL_BASE, DRM_COMMAND_BASE + below(18), size),
	      one_in(8) ? (void *)(uintptr_t)odd_value() : data);
}

static void ask(struct client *c)
{
	union {
		struct drm_hermes_kms_version version;
		struct drm_hermes_kms_caps caps;
		struct drm_hermes_kms_identity identity;
		struct drm_hermes_kms_status status;
		struct drm_hermes_kms_metrics metrics;
		struct drm_hermes_kms_get_damage damage;
		struct drm_hermes_kms_select_output select;
		struct drm_hermes_kms_release_frame release;
	} u = { 0 };

	switch (below(8)) {
	case 0:
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_VERSION, &u.version);
		break;
	case 1:
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_CAPS, &u.caps);
		break;
	case 2:
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &u.identity);
		break;
	case 3:
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_STATUS, &u.status);
		break;
	case 4:
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &u.metrics);
		break;
	case 5:
		u.damage.sequence = c->frame;
		u.damage.after_sequence = c->frame - below(20);
		spoil(&u.damage, sizeof(u.damage));
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE, &u.damage);
		break;
	case 6:
		u.select.output_index = below(3);
		spoil(&u.select, sizeof(u.select));
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &u.select);
		break;
	default:
		u.release.hold_id = c->hold_id;
		u.release.sequence = c->hold_sequence;
		spoil(&u.release, sizeof(u.release));
		ioctl(c->fd, DRM_IOCTL_HERMES_KMS_RELEASE_FRAME, &u.release);
		break;
	}
}

static void *client_thread(void *arg)
{
	struct client clients[MAX_FDS];

	state = seed * 1000003 + (uintptr_t)arg;
	for (unsigned int i = 0; i < MAX_FDS; i++)
		clients[i].fd = -1;
	while (!atomic_load(&stop)) {
		struct client *c = &clients[below(MAX_FDS)];

		if (c->fd < 0) {
			*c = (struct client){ .fd = open_node("renderD") };
			if (c->fd < 0) {
				nap(5000);
				continue;
			}
		}
		switch (below(16)) {
		case 0 ... 4: capture(c); break;
		case 5 ... 7: session(c); break;
		case 8: output(c); break;
		case 9 ... 10: wait_update(c); break;
		case 11: events(c); break;
		case 12: nonsense(c); break;
		default: ask(c); break;
		}
		if (one_in(64)) {
			close(c->fd);
			c->fd = -1;
		}
	}
	for (unsigned int i = 0; i < MAX_FDS; i++)
		if (clients[i].fd >= 0)
			close(clients[i].fd);
	return NULL;
}

/* --- Cards that come and go ------------------------------------------------ */

static bool put(const char *card, const char *name, const char *value)
{
	char path[160];
	bool ok;
	int fd;

	snprintf(path, sizeof(path), CONFIGFS "%s/%s", card, name);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ok = write(fd, value, strlen(value)) >= 0;
	close(fd);
	return ok;
}

static void *cards_thread(void *arg)
{
	state = seed * 1000003 + (uintptr_t)arg;
	while (!atomic_load(&stop)) {
		char card[32], path[96], value[32];

		snprintf(card, sizeof(card), "fuzz%u", below(CARDS));
		snprintf(path, sizeof(path), CONFIGFS "%s", card);
		if (!mkdir(path, 0755)) {
			snprintf(value, sizeof(value), "%u", 1 + below(3));
			put(card, "outputs", value);
			put(card, "writeback", one_in(2) ? "1" : "0");
			put(card, "initial_enabled", one_in(3) ? "1" : "0");
			put(card, "strict_modifiers", one_in(4) ? "1" : "0");
			put(card, "hdr_enable", one_in(4) ? "0" : "1");
			count(CREATED, put(card, "enabled", "1"));
		} else if (one_in(3)) {
			/* Off and on again keeps the directory. */
			put(card, "enabled", "0");
			put(card, "enabled", "1");
		} else {
			rmdir(path);
		}
		nap(400000);
	}
	return NULL;
}

/* --- The run -------------------------------------------------------------- */

static void interrupted(int number)
{
	(void)number;
}

int main(int argc, char **argv)
{
	unsigned int seconds = argc > 1 ? (unsigned int)atoi(argv[1]) : 60;
	pthread_t threads[COMPOSITORS + CLIENTS + 2];
	unsigned int count_threads = 0;
	int failures = 0;
	struct timespec end, now;

	if (argc > 2)
		seed = strtoull(argv[2], NULL, 0);
	/* No SA_RESTART: a signal must get a sleeping thread out of the kernel. */
	sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = interrupted }, NULL);

	state = seed;
	printf("fuzz: %u s with seed %" PRIu64 "\n", seconds, seed);
	fflush(stdout);
	for (uintptr_t i = 0; i < COMPOSITORS; i++)
		pthread_create(&threads[count_threads++], NULL, compositor_thread,
			       (void *)(i + 1));
	for (uintptr_t i = 0; i < CLIENTS; i++)
		pthread_create(&threads[count_threads++], NULL, client_thread, (void *)(i + 101));
	for (uintptr_t i = 0; i < 2; i++)
		pthread_create(&threads[count_threads++], NULL, cards_thread, (void *)(i + 201));

	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += seconds;
	do {
		nap(20000);
		pthread_kill(threads[below(count_threads)], SIGUSR1);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (now.tv_sec < end.tv_sec);

	/* A signal ends any wait, so whoever does not come back now is stuck. */
	atomic_store(&stop, true);
	end.tv_sec = now.tv_sec + 30;
	for (unsigned int i = 0; i < count_threads; i++) {
		while (pthread_tryjoin_np(threads[i], NULL)) {
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (now.tv_sec >= end.tv_sec) {
				printf("FAIL: thread %u is stuck\n", i);
				failures++;
				break;
			}
			pthread_kill(threads[i], SIGUSR1);
			nap(20000);
		}
	}
	for (unsigned int i = 0; i < CARDS; i++) {
		char path[96];

		snprintf(path, sizeof(path), CONFIGFS "fuzz%u", i);
		rmdir(path);
	}

	for (unsigned int i = 0; i < WORKS; i++) {
		unsigned long ok = atomic_load(&worked[i]);

		printf("%-9s %lu of %lu\n", work_names[i], ok, atomic_load(&tried[i]));
		if (!ok) {
			printf("FAIL: no %s got through, so this tested little\n", work_names[i]);
			failures++;
		}
	}
	return failures ? 1 : 0;
}
