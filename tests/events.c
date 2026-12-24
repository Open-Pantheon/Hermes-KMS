// SPDX-License-Identifier: MIT
/*
 * EVENTS against a loaded driver: one event loop over two outputs.
 *
 * This program is the compositor and the owner of both outputs of a
 * two-output card, and binds consumers to them. It checks what epoll reports
 * and what FETCH returns for frames, cursor updates, modesets and colour
 * changes; coalescing, masks and the after_ sequences; revocation, with
 * frames piling up before it; disconnection and public subscriptions; the
 * descriptor's own rebinding and close; and a configfs card removed under a
 * blocked event loop.
 *
 *   events
 *
 * scripts/vm-events-test.sh runs it in a disposable guest, with the module
 * loaded with outputs=2 and hdr_enable=1.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define WIDTH 1280
#define HEIGHT 720
#define REFRESH 60
#define BUFFERS 2
#define OUTPUTS 2
#define CURSOR_SIZE 64
#define FROM_NOW UINT64_MAX
#define CONFIGFS "/sys/kernel/config/hermes-kms"
#define REMOVAL_GROUP CONFIGFS "/events-removal"

#define ALL HERMES_KMS_EVENT_ALL
#define FRAME HERMES_KMS_EVENT_FRAME_READY
#define CURSOR HERMES_KMS_EVENT_CURSOR_UPDATED
#define CONNECTED HERMES_KMS_EVENT_OUTPUT_CONNECTED
#define DISCONNECTED HERMES_KMS_EVENT_OUTPUT_DISCONNECTED
#define MODE HERMES_KMS_EVENT_MODE_CHANGED
#define COLOR HERMES_KMS_EVENT_COLOR_CHANGED
#define REVOKED HERMES_KMS_EVENT_SESSION_REVOKED
#define REMOVED HERMES_KMS_EVENT_DEVICE_REMOVED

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
			report(false, __LINE__, "%s: got %lld (%#llx), want %lld",   \
			       (what), got_, got_, want_);                        \
	} while (0)

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* 0 or -errno. */
static int xioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret == -1 && errno == EINTR);
	return ret ? -errno : 0;
}

/* --- EVENTS -------------------------------------------------------------- */

static int events(int fd, uint32_t operation, uint32_t flags, uint64_t mask,
		  uint64_t after_frame, uint64_t after_cursor,
		  struct drm_hermes_kms_events *reply)
{
	struct drm_hermes_kms_events request = {
		.operation = operation,
		.flags = flags,
		.mask = mask,
		.after_frame_sequence = after_frame,
		.after_cursor_sequence = after_cursor,
	};
	int ret = xioctl(fd, DRM_IOCTL_HERMES_KMS_EVENTS, &request);

	if (!ret && reply)
		*reply = request;
	return ret;
}

static int subscribe(int fd, uint64_t mask, struct drm_hermes_kms_events *reply)
{
	return events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, 0, mask, FROM_NOW,
		      FROM_NOW, reply);
}

static int subscribe_public(int fd, uint64_t mask,
			    struct drm_hermes_kms_events *reply)
{
	return events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, HERMES_KMS_EVENTS_PUBLIC,
		      mask, 0, 0, reply);
}

static int fetch(int fd, struct drm_hermes_kms_events *reply)
{
	memset(reply, 0, sizeof(*reply));
	return events(fd, HERMES_KMS_EVENTS_FETCH, 0, 0, 0, 0, reply);
}

/* The events FETCH returns, or -errno. */
static long long fetched(int fd)
{
	struct drm_hermes_kms_events reply;
	int ret = fetch(fd, &reply);

	return ret ? ret : (long long)reply.events;
}

/* Does poll() report EPOLLPRI within @timeout_ms? */
static bool prio_ready(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLPRI };

	return poll(&pfd, 1, timeout_ms) == 1 && (pfd.revents & POLLPRI);
}

static bool saw_epollin;

static int epoll_add(int ep, int fd, uint32_t index)
{
	struct epoll_event event = {
		.events = EPOLLPRI | EPOLLIN,
		.data.u32 = index,
	};

	return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event);
}

/* The indices epoll reports EPOLLPRI for within @timeout_ms, as a mask. */
static unsigned int epoll_ready(int ep, int timeout_ms)
{
	struct epoll_event got[8];
	unsigned int ready = 0;
	int n = epoll_wait(ep, got, 8, timeout_ms);

	for (int i = 0; i < n; i++) {
		if (got[i].events & EPOLLIN)
			saw_epollin = true;
		if (got[i].events & EPOLLPRI)
			ready |= 1u << got[i].data.u32;
	}
	return ready;
}

/* --- The compositor and the output owners -------------------------------- */

struct output {
	unsigned int index;
	int owner;
	uint32_t crtc;
	uint32_t connector;
	uint32_t fb[BUFFERS];
	uint32_t handle[BUFFERS];
	uint32_t cursor_handle;
	unsigned int front;
	bool lit;
	uint64_t session_id;
	__u64 token[2];
};

static char card_path[64];
static int comp = -1;
static struct output outs[OUTPUTS];

static int select_output(int fd, unsigned int index)
{
	struct drm_hermes_kms_select_output request = { .output_index = index };

	return xioctl(fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &request);
}

static int session_access(struct output *o, uint32_t operation, uint64_t token_id,
			  struct drm_hermes_kms_session_access *result)
{
	struct drm_hermes_kms_session_access request = {
		.operation = operation,
		.token_id = token_id,
	};
	int ret = xioctl(o->owner, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request);

	if (!ret && result)
		*result = request;
	return ret;
}

/* Connect or disconnect @o, refreshing its session and token on connect. */
static int set_output(struct output *o, bool enabled)
{
	for (int attempt = 0; attempt < 100; attempt++) {
		struct drm_hermes_kms_set_output request = { 0 };
		struct drm_hermes_kms_session_access token;
		int ret;

		if (enabled) {
			request.enabled = 1;
			request.width = WIDTH;
			request.height = HEIGHT;
			request.refresh_hz = REFRESH;
		}
		ret = xioctl(o->owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request);
		/* Output changes are rate limited. */
		if (ret == -EAGAIN) {
			sleep_ms(50);
			continue;
		}
		if (ret || !enabled)
			return ret;
		o->session_id = request.session_id;
		ret = session_access(o, HERMES_KMS_SESSION_ACCESS_GET_TOKEN, 0, &token);
		if (ret)
			return ret;
		o->token[0] = token.token[0];
		o->token[1] = token.token[1];
		return 0;
	}
	return -EAGAIN;
}

/* A fresh owner descriptor for @o, its output connected. */
static int open_owner(struct output *o)
{
	o->owner = open(card_path, O_RDONLY | O_CLOEXEC);
	if (o->owner < 0)
		return -errno;
	if (select_output(o->owner, o->index))
		return -1;
	return set_output(o, true);
}

static int make_buffers(struct output *o)
{
	struct drm_mode_create_dumb cursor = {
		.width = CURSOR_SIZE,
		.height = CURSOR_SIZE,
		.bpp = 32,
	};

	for (int b = 0; b < BUFFERS; b++) {
		struct drm_mode_create_dumb create = {
			.width = WIDTH,
			.height = HEIGHT,
			.bpp = 32,
		};
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

		if (drmIoctl(comp, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			return -1;
		o->handle[b] = create.handle;
		handles[0] = create.handle;
		pitches[0] = create.pitch;
		if (drmModeAddFB2(comp, WIDTH, HEIGHT, DRM_FORMAT_XRGB8888,
				  handles, pitches, offsets, &o->fb[b], 0))
			return -1;
	}
	if (drmIoctl(comp, DRM_IOCTL_MODE_CREATE_DUMB, &cursor))
		return -1;
	o->cursor_handle = cursor.handle;
	return 0;
}

static void free_buffers(struct output *o)
{
	for (int b = 0; b < BUFFERS; b++) {
		struct drm_mode_destroy_dumb destroy = { .handle = o->handle[b] };

		if (o->fb[b])
			drmModeRmFB(comp, o->fb[b]);
		if (o->handle[b])
			drmIoctl(comp, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
		o->fb[b] = o->handle[b] = 0;
	}
	if (o->cursor_handle) {
		struct drm_mode_destroy_dumb destroy = { .handle = o->cursor_handle };

		drmIoctl(comp, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
		o->cursor_handle = 0;
	}
}

static int light(struct output *o)
{
	drmModeConnector *conn = drmModeGetConnector(comp, o->connector);
	drmModeModeInfo mode;
	bool found = false;

	if (!conn)
		return -1;
	for (int i = 0; i < conn->count_modes && !found; i++) {
		mode = conn->modes[i];
		found = mode.hdisplay == WIDTH && mode.vdisplay == HEIGHT &&
			mode.vrefresh == REFRESH;
	}
	drmModeFreeConnector(conn);
	if (!found) {
		errno = ENOENT;
		return -1;
	}
	if (drmModeSetCrtc(comp, o->crtc, o->fb[o->front], 0, 0, &o->connector,
			   1, &mode))
		return -1;
	o->lit = true;
	return 0;
}

static void dark(struct output *o)
{
	if (o->lit)
		drmModeSetCrtc(comp, o->crtc, 0, 0, 0, NULL, 0, NULL);
	o->lit = false;
}

static void flip_done(int fd, unsigned int frame, unsigned int sec,
		      unsigned int usec, void *data)
{
	(void)fd;
	(void)frame;
	(void)sec;
	(void)usec;
	*(bool *)data = true;
}

/* Show the other buffer of @o and wait until the flip completes. */
static int flip(struct output *o)
{
	drmEventContext handler = {
		.version = 2,
		.page_flip_handler = flip_done,
	};
	unsigned int back = (o->front + 1) % BUFFERS;
	bool done = false;

	if (drmModePageFlip(comp, o->crtc, o->fb[back], DRM_MODE_PAGE_FLIP_EVENT,
			    &done))
		return -1;
	while (!done) {
		struct pollfd pfd = { .fd = comp, .events = POLLIN };
		int ready = poll(&pfd, 1, 1000);

		if (ready <= 0) {
			if (!ready)
				errno = ETIMEDOUT;
			return -1;
		}
		if (drmHandleEvent(comp, &handler))
			return -1;
	}
	o->front = back;
	return 0;
}

static int flips(struct output *o, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++)
		if (flip(o))
			return -1;
	return 0;
}

static int cursor_show(struct output *o, int x, int y)
{
	if (drmModeSetCursor(comp, o->crtc, o->cursor_handle, CURSOR_SIZE,
			     CURSOR_SIZE))
		return -1;
	return drmModeMoveCursor(comp, o->crtc, x, y);
}

static int cursor_hide(struct output *o)
{
	return drmModeSetCursor(comp, o->crtc, 0, 0, 0);
}

/* --- Consumers ----------------------------------------------------------- */

/* A descriptor bound to @o with @token, or the session token when NULL. */
static int consumer(struct output *o, const __u64 *token)
{
	struct drm_hermes_kms_session_access bind = {
		.operation = HERMES_KMS_SESSION_ACCESS_BIND,
		.output_index = o->index,
		.session_id = o->session_id,
	};
	int fd = open(card_path, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		return -1;
	bind.token[0] = token ? token[0] : o->token[0];
	bind.token[1] = token ? token[1] : o->token[1];
	if (xioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &bind)) {
		close(fd);
		return -1;
	}
	return fd;
}

static int bind_again(int fd, struct output *o)
{
	struct drm_hermes_kms_session_access bind = {
		.operation = HERMES_KMS_SESSION_ACCESS_BIND,
		.output_index = o->index,
		.session_id = o->session_id,
		.token = { o->token[0], o->token[1] },
	};

	return xioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &bind);
}

/* --- Something to happen while the event loop is blocked ----------------- */

struct later {
	pthread_t thread;
	unsigned int delay_ms;
	int (*fn)(void *arg);
	void *arg;
	int result;
};

static void *later_main(void *data)
{
	struct later *later = data;

	sleep_ms(later->delay_ms);
	later->result = later->fn(later->arg);
	return NULL;
}

static int later_start(struct later *later, unsigned int delay_ms,
		       int (*fn)(void *arg), void *arg)
{
	later->delay_ms = delay_ms;
	later->fn = fn;
	later->arg = arg;
	later->result = -1;
	return pthread_create(&later->thread, NULL, later_main, later);
}

static int later_finish(struct later *later)
{
	pthread_join(later->thread, NULL);
	return later->result;
}

static int flip_one(void *arg)
{
	return flip(arg);
}

static uint64_t revoke_token_id;

static int revoke_token(void *arg)
{
	return session_access(arg, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN,
			      revoke_token_id, NULL);
}

static int remove_card(void *arg)
{
	(void)arg;
	return rmdir(REMOVAL_GROUP) ? -errno : 0;
}

/* --- Phases -------------------------------------------------------------- */

static void phase_basics(void)
{
	struct drm_hermes_kms_version version = { 0 };
	struct drm_hermes_kms_caps caps = { 0 };
	struct drm_hermes_kms_events reply;
	struct drm_hermes_kms_events raw;
	int unbound;
	int fd;

	EXPECT(xioctl(outs[0].owner, DRM_IOCTL_HERMES_KMS_GET_VERSION, &version), 0,
	       "GET_VERSION");
	CHECK(version.uapi_version >= 19, "UAPI %u has EVENTS", version.uapi_version);
	EXPECT(xioctl(outs[0].owner, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps), 0, "GET_CAPS");
	CHECK(caps.flags & HERMES_KMS_CAP_EVENTS, "CAP_EVENTS is advertised");

	fd = consumer(&outs[0], NULL);
	unbound = open(card_path, O_RDWR | O_CLOEXEC);
	if (fd < 0 || unbound < 0) {
		CHECK(false, "open the descriptors: %s", strerror(errno));
		return;
	}

	EXPECT(events(fd, 0, 0, 0, 0, 0, NULL), -EINVAL, "operation 0 is refused");
	EXPECT(events(fd, 4, 0, 0, 0, 0, NULL), -EINVAL, "an unknown operation is refused");
	EXPECT(events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, 0, ALL + 1, 0, 0, NULL),
	       -EINVAL, "an unknown event is refused");
	EXPECT(events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, 1u << 1, ALL, 0, 0, NULL),
	       -EINVAL, "an unknown flag is refused");
	EXPECT(events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, HERMES_KMS_EVENTS_PUBLIC,
		      FRAME, 0, 0, NULL),
	       -EINVAL, "a public subscription cannot ask for frames");
	EXPECT(events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, HERMES_KMS_EVENTS_PUBLIC,
		      HERMES_KMS_EVENT_PUBLIC, 1, 0, NULL),
	       -EINVAL, "a public subscription takes no sequence");
	EXPECT(events(fd, HERMES_KMS_EVENTS_FETCH, 0, ALL, 0, 0, NULL), -EINVAL,
	       "FETCH takes no mask");
	EXPECT(events(fd, HERMES_KMS_EVENTS_FETCH, 0, 0, 1, 0, NULL), -EINVAL,
	       "FETCH takes no sequence");
	EXPECT(events(fd, HERMES_KMS_EVENTS_UNSUBSCRIBE, HERMES_KMS_EVENTS_PUBLIC,
		      0, 0, 0, NULL),
	       -EINVAL, "UNSUBSCRIBE takes no flags");
	memset(&raw, 0, sizeof(raw));
	raw.operation = HERMES_KMS_EVENTS_SUBSCRIBE;
	raw.reserved[3] = 1;
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_EVENTS, &raw), -EINVAL,
	       "reserved must be zero");
	EXPECT(fetched(fd), -ENOENT, "FETCH without a subscription fails with ENOENT");
	EXPECT(events(fd, HERMES_KMS_EVENTS_UNSUBSCRIBE, 0, 0, 0, 0, NULL), 0,
	       "UNSUBSCRIBE without a subscription succeeds");

	EXPECT(subscribe(unbound, ALL, NULL), -EACCES,
	       "a descriptor without access cannot subscribe");
	EXPECT(subscribe_public(unbound, HERMES_KMS_EVENT_PUBLIC, &reply), 0,
	       "a descriptor without access can subscribe to the public events");
	EXPECT(reply.mask, HERMES_KMS_EVENT_PUBLIC | REMOVED,
	       "a public subscription gets removal and nothing private");
	CHECK(!reply.frame_sequence && !reply.cursor_sequence &&
	      !reply.session_id && !reply.status_flags && reply.output_index == 0,
	      "a public subscription reports no session state");
	EXPECT(fetched(unbound), 0, "a public FETCH with nothing new returns 0");

	EXPECT(subscribe(fd, FRAME, &reply), 0, "a bound consumer subscribes");
	EXPECT(reply.mask, FRAME | HERMES_KMS_EVENT_ALWAYS,
	       "revocation and removal are always in the mask");
	CHECK(reply.output_index == 0 && reply.session_id == outs[0].session_id &&
	      reply.frame_sequence > 0 &&
	      (reply.status_flags & HERMES_KMS_STATUS_CONNECTED),
	      "SUBSCRIBE reports the output: session %" PRIu64 ", frame %" PRIu64,
	      reply.session_id, reply.frame_sequence);
	CHECK(!reply.events, "SUBSCRIBE reports no events");
	CHECK(!prio_ready(fd, 0), "nothing is ready before anything changes");
	EXPECT(events(fd, HERMES_KMS_EVENTS_UNSUBSCRIBE, 0, 0, 0, 0, NULL), 0,
	       "UNSUBSCRIBE");
	EXPECT(fetched(fd), -ENOENT, "UNSUBSCRIBE ended the subscription");

	close(unbound);
	close(fd);
}

/* Flips land on one output or the other; epoll names the right descriptor. */
static void phase_two_outputs(void)
{
	struct drm_hermes_kms_events reply;
	uint64_t last[OUTPUTS] = { 0 };
	unsigned int wrong = 0, ready;
	int fds[OUTPUTS];
	struct later later;
	uint64_t start;
	int ep;

	ep = epoll_create1(EPOLL_CLOEXEC);
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		fds[i] = consumer(&outs[i], NULL);
		if (fds[i] < 0 || subscribe(fds[i], ALL, &reply) ||
		    epoll_add(ep, fds[i], i)) {
			CHECK(false, "subscribe a consumer of output %u: %s", i,
			      strerror(errno));
			return;
		}
		last[i] = reply.frame_sequence;
	}
	EXPECT(epoll_ready(ep, 0), 0, "nothing is ready before a flip");

	for (unsigned int round = 0; round < 16; round++) {
		unsigned int i = (round ^ (round >> 1)) & 1;

		if (flip(&outs[i])) {
			CHECK(false, "flip output %u: %s", i, strerror(errno));
			break;
		}
		ready = epoll_ready(ep, 1000);
		if (ready != 1u << i) {
			fprintf(stderr, "round %u: flipped output %u, epoll said %#x\n",
				round, i, ready);
			wrong++;
		}
		if (fetch(fds[i], &reply) || reply.events != FRAME ||
		    reply.frame_sequence <= last[i] || reply.output_index != i) {
			fprintf(stderr, "round %u: FETCH on output %u gave %#llx at frame %llu\n",
				round, i, (unsigned long long)reply.events,
				(unsigned long long)reply.frame_sequence);
			wrong++;
		}
		last[i] = reply.frame_sequence;
		if (epoll_ready(ep, 0)) {
			fprintf(stderr, "round %u: still ready after FETCH\n", round);
			wrong++;
		}
	}
	EXPECT(wrong, 0, "16 flips across two outputs ready exactly the descriptor of each");

	start = now_ms();
	later_start(&later, 150, flip_one, &outs[1]);
	ready = epoll_ready(ep, 3000);
	EXPECT(later_finish(&later), 0, "flip output 1 from another thread");
	EXPECT(ready, 1u << 1, "a flip wakes an event loop blocked in epoll_wait");
	CHECK(now_ms() - start < 2000, "and promptly (%" PRIu64 " ms)", now_ms() - start);
	EXPECT(fetched(fds[1]), FRAME, "FETCH reports that frame");
	CHECK(!saw_epollin, "EPOLLIN stays the DRM event queue's: a consumer has none");

	for (unsigned int i = 0; i < OUTPUTS; i++)
		close(fds[i]);
	close(ep);
}

static void phase_coalesce(void)
{
	struct drm_hermes_kms_events reply;
	uint64_t first;
	int ep;
	int fd = consumer(&outs[0], NULL);

	if (fd < 0 || subscribe(fd, ALL, &reply)) {
		CHECK(false, "subscribe a consumer: %s", strerror(errno));
		return;
	}
	first = reply.frame_sequence;
	EXPECT(flips(&outs[0], 60), 0, "60 flips without a FETCH");
	CHECK(prio_ready(fd, 0), "the descriptor is ready");
	EXPECT(fetch(fd, &reply), 0, "FETCH");
	EXPECT(reply.events, FRAME, "60 frames are one FRAME_READY");
	CHECK(reply.frame_sequence >= first + 60,
	      "and the sequence moved by %" PRIu64, reply.frame_sequence - first);
	first = reply.frame_sequence;
	EXPECT(fetch(fd, &reply), 0, "FETCH again");
	CHECK(!reply.events && reply.frame_sequence == first,
	      "nothing more is reported (%#llx)", (unsigned long long)reply.events);
	CHECK(!prio_ready(fd, 0), "FETCH cleared readiness");

	/*
	 * Nothing slips in between a capture and SUBSCRIBE, and epoll hears of
	 * it although the descriptor was added while nothing was pending.
	 */
	ep = epoll_create1(EPOLL_CLOEXEC);
	EXPECT(epoll_add(ep, fd, 0), 0, "add the descriptor to an epoll set");
	EXPECT(epoll_ready(ep, 0), 0, "nothing is ready");
	EXPECT(events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, 0, ALL, first - 1, FROM_NOW,
		      NULL), 0, "subscribe after a frame not consumed yet");
	EXPECT(epoll_ready(ep, 0), 1, "that frame is ready at once");
	close(ep);
	EXPECT(fetched(fd), FRAME, "and FETCH reports it");
	EXPECT(events(fd, HERMES_KMS_EVENTS_SUBSCRIBE, 0, ALL, first, FROM_NOW,
		      NULL), 0, "subscribe after the current frame");
	CHECK(!prio_ready(fd, 0), "nothing is ready");

	/* Subscribing again drops what was pending. */
	EXPECT(flip(&outs[0]), 0, "flip");
	CHECK(prio_ready(fd, 1000), "the frame is ready");
	EXPECT(subscribe(fd, ALL, NULL), 0, "subscribe again");
	CHECK(!prio_ready(fd, 0), "the new subscription has nothing pending");
	EXPECT(fetched(fd), 0, "FETCH agrees");
	close(fd);
}

static void phase_mask_and_cursor(void)
{
	struct drm_hermes_kms_events reply;
	int fd = consumer(&outs[0], NULL);

	if (fd < 0 || subscribe(fd, CURSOR, &reply)) {
		CHECK(false, "subscribe a consumer: %s", strerror(errno));
		return;
	}
	EXPECT(reply.mask, CURSOR | HERMES_KMS_EVENT_ALWAYS, "subscribe to the cursor only");
	EXPECT(flip(&outs[0]), 0, "flip");
	CHECK(!prio_ready(fd, 100), "a frame outside the mask readies nothing");
	EXPECT(fetched(fd), 0, "FETCH reports nothing");
	EXPECT(cursor_show(&outs[0], 10, 10), 0, "show the cursor");
	CHECK(prio_ready(fd, 1000), "the cursor update is ready");
	EXPECT(fetch(fd, &reply), 0, "FETCH");
	CHECK(reply.events == CURSOR && reply.cursor_sequence > 0,
	      "CURSOR_UPDATED at cursor %" PRIu64, reply.cursor_sequence);

	EXPECT(subscribe(fd, ALL, NULL), 0, "subscribe to everything");
	EXPECT(drmModeMoveCursor(comp, outs[0].crtc, 100, 50), 0, "move the cursor");
	CHECK(prio_ready(fd, 1000), "the move is ready");
	EXPECT(fetched(fd), CURSOR, "a cursor-only commit is CURSOR_UPDATED and no frame");
	EXPECT(cursor_hide(&outs[0]), 0, "hide the cursor");
	CHECK(prio_ready(fd, 1000), "hiding it is ready");
	EXPECT(fetched(fd), CURSOR, "and is CURSOR_UPDATED");
	close(fd);
}

static void phase_mode(void)
{
	long long got;
	int fd0 = consumer(&outs[0], NULL);
	int fd1 = consumer(&outs[1], NULL);

	if (fd0 < 0 || fd1 < 0 || subscribe(fd0, ALL, NULL) ||
	    subscribe(fd1, ALL, NULL)) {
		CHECK(false, "subscribe two consumers: %s", strerror(errno));
		return;
	}
	dark(&outs[0]);
	CHECK(prio_ready(fd0, 1000), "turning the CRTC off is ready");
	got = fetched(fd0);
	CHECK(got >= 0 && (got & MODE) && (got & FRAME) &&
	      !(got & (CONNECTED | DISCONNECTED | REVOKED)),
	      "and is MODE_CHANGED and FRAME_READY, the frame gone (%#llx)", got);
	EXPECT(light(&outs[0]), 0, "turn it back on");
	CHECK(prio_ready(fd0, 1000), "turning it on is ready");
	got = fetched(fd0);
	CHECK(got >= 0 && (got & MODE), "and is MODE_CHANGED (%#llx)", got);
	CHECK(!prio_ready(fd1, 0), "the other output saw nothing");
	EXPECT(fetched(fd1), 0, "FETCH on the other output agrees");
	close(fd0);
	close(fd1);
}

static uint32_t object_property(uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectProperties *props =
		drmModeObjectGetProperties(comp, object, type);
	uint32_t id = 0;

	if (!props)
		return 0;
	for (uint32_t i = 0; i < props->count_props && !id; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(comp, props->props[i]);

		if (prop && !strcmp(prop->name, name))
			id = prop->prop_id;
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static int set_property(uint32_t object, uint32_t property, uint64_t value)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int ret;

	if (!req)
		return -ENOMEM;
	ret = drmModeAtomicAddProperty(req, object, property, value) < 0 ? -EINVAL :
	      drmModeAtomicCommit(comp, req, 0, NULL);
	drmModeAtomicFree(req);
	return ret;
}

/* Exactly the modes in `names`, a comma after each, in any order. */
static void check_blend_modes(uint32_t plane, const char *names)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(comp, plane,
								    DRM_MODE_OBJECT_PLANE);
	bool found = false;

	if (!props) {
		CHECK(false, "read properties on plane %u", plane);
		return;
	}
	for (uint32_t i = 0; i < props->count_props && !found; i++) {
		drmModePropertyRes *p = drmModeGetProperty(comp, props->props[i]);

		if (p && !strcmp(p->name, "pixel blend mode")) {
			size_t length = 0;
			bool current = false;

			found = true;
			for (int j = 0; j < p->count_enums; j++) {
				char name[DRM_PROP_NAME_LEN + 1];

				snprintf(name, sizeof(name), "%.*s,", DRM_PROP_NAME_LEN - 1,
					 p->enums[j].name);
				length += strstr(names, name) ? strlen(name) : 1000;
				current |= p->enums[j].value == props->prop_values[i];
			}
			CHECK(length == strlen(names) && current,
			      "plane %u offers these blend modes: %s", plane, names);
		}
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	CHECK(found, "plane %u advertises its blend modes", plane);
}

/* Every call that returns status flags returns the ones GET_STATUS does. */
static void check_status_flags(int fd, bool active, const char *when)
{
	struct drm_hermes_kms_status status = { 0 };
	struct drm_hermes_kms_wait_frame frame = { .timeout_ms = 1000 };
	struct drm_hermes_kms_wait_update update = { .timeout_ms = 1000 };
	struct drm_hermes_kms_events events;

	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_STATUS, &status), 0, "GET_STATUS for its flags");
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &frame), 0, "WAIT_FRAME for its flags");
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_WAIT_UPDATE, &update), 0, "WAIT_UPDATE for its flags");
	EXPECT(fetch(fd, &events), 0, "FETCH for its flags");
	CHECK(!(status.flags & HERMES_KMS_STATUS_SCANOUT_ACTIVE) == !active &&
	      frame.status_flags == status.flags && update.status_flags == status.flags &&
	      events.status_flags == status.flags,
	      "all report the same status %s: %llx %llx %llx %llx", when,
	      (unsigned long long)status.flags, (unsigned long long)frame.status_flags,
	      (unsigned long long)update.status_flags, (unsigned long long)events.status_flags);
}

/* DPMS retains the KMS configuration while the CRTC stops scanning out. */
static void phase_dpms(void)
{
	struct output *o = &outs[0];
	struct drm_hermes_kms_metrics before = { 0 }, after = { 0 };
	struct drm_hermes_kms_acquire_frame frame = { 0 };
	struct drm_hermes_kms_acquire_cursor cursor = { 0 };
	struct drm_hermes_kms_status status = { 0 };
	uint32_t dpms = object_property(o->connector, DRM_MODE_OBJECT_CONNECTOR, "DPMS");
	uint64_t capture = HERMES_KMS_STATUS_SCANOUT_ACTIVE | HERMES_KMS_STATUS_FRAME_VALID |
			   HERMES_KMS_STATUS_DMABUF_EXPORT_READY;
	int fd = consumer(o, NULL);
	long long got;

	if (!dpms || fd < 0 || cursor_show(o, 20, 30) || subscribe(fd, ALL, NULL)) {
		CHECK(false, "set up DPMS with a cursor and bound consumer");
		goto out;
	}
	EXPECT(drmModeConnectorSetProperty(comp, o->connector, dpms, DRM_MODE_DPMS_OFF),
	       0, "turn off the display without disconnecting it");
	got = fetched(fd);
	CHECK(got >= 0 && (got & (MODE | FRAME | CURSOR)) == (MODE | FRAME | CURSOR) &&
	      !(got & (DISCONNECTED | REVOKED)), "DPMS off invalidates both snapshots");
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_STATUS, &status), 0, "read sleeping status");
	CHECK((status.flags & HERMES_KMS_STATUS_CONNECTED) && status.session_id == o->session_id &&
	      !(status.flags & capture) && !status.active_width && !status.framebuffer_id,
	      "the sleeping output keeps its session without active scanout");
	check_status_flags(fd, false, "while asleep");
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame), -ENODATA,
	       "no stale frame while asleep");
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &cursor), 0, "query sleeping cursor");
	CHECK(!(cursor.flags & (HERMES_KMS_CURSOR_VISIBLE | HERMES_KMS_CURSOR_BUFFER_VALID)),
	      "no stale cursor while asleep");
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &before), 0, "read sleeping counters");
	EXPECT(flips(&outs[1], 6), 0, "another display can still flip");
	CHECK(!xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &after) &&
	      before.vblank_count == after.vblank_count, "no timer ticks while asleep");
	EXPECT(fetched(fd), 0, "the sleeping display stays idle");

	EXPECT(drmModeConnectorSetProperty(comp, o->connector, dpms, DRM_MODE_DPMS_ON),
	       0, "wake the display");
	CHECK(!xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_STATUS, &status) &&
	      status.session_id == o->session_id && (status.flags & capture) == capture &&
	      status.active_width == WIDTH, "the session resumes active scanout");
	got = fetched(fd);
	CHECK(got >= 0 && (got & (MODE | FRAME | CURSOR)) == (MODE | FRAME | CURSOR) &&
	      !(got & (CONNECTED | REVOKED)), "wake republishes both snapshots");
	check_status_flags(fd, true, "after waking");
	memset(&frame, 0, sizeof(frame));
	memset(&cursor, 0, sizeof(cursor));
	CHECK(!xioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame) &&
	      frame.framebuffer_id == o->fb[o->front] &&
	      !(frame.flags & HERMES_KMS_FRAME_DAMAGE_VALID), "wake needs a full frame");
	CHECK(!xioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &cursor) &&
	      (cursor.flags & HERMES_KMS_CURSOR_VISIBLE) &&
	      cursor.position_x == 20 && cursor.position_y == 30, "wake restores the cursor");
out:
	cursor_hide(o);
	if (fd >= 0)
		close(fd);
}

static void phase_color(void)
{
	struct drm_hermes_kms_identity id = { 0 };
	uint32_t colorspace;
	long long got;
	int fd;

	if (drmSetClientCap(comp, DRM_CLIENT_CAP_ATOMIC, 1)) {
		CHECK(false, "enable atomic: %s", strerror(errno));
		return;
	}
	EXPECT(xioctl(comp, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &id), 0, "read plane ids");
	check_blend_modes(id.plane_id, "None,Pre-multiplied,");
	check_blend_modes(id.cursor_plane_id, "Pre-multiplied,");
	colorspace = object_property(outs[0].connector, DRM_MODE_OBJECT_CONNECTOR, "Colorspace");
	if (!colorspace) {
		CHECK(false, "the connector has a Colorspace property (load with hdr_enable=1)");
		return;
	}
	fd = consumer(&outs[0], NULL);
	if (fd < 0 || subscribe(fd, ALL, NULL)) {
		CHECK(false, "subscribe a consumer: %s", strerror(errno));
		return;
	}
	/* DRM_MODE_COLORIMETRY_BT2020_RGB = 9, a stable property ABI value. */
	EXPECT(set_property(outs[0].connector, colorspace, 9), 0,
	       "switch the output to BT.2020");
	CHECK(prio_ready(fd, 1000), "the colour change is ready");
	got = fetched(fd);
	CHECK(got >= 0 && (got & COLOR) && (got & FRAME),
	      "and is COLOR_CHANGED with its frame (%#llx)", got);
	EXPECT(flip(&outs[0]), 0, "flip");
	EXPECT(fetched(fd), FRAME, "a frame in the same colour is FRAME_READY alone");
	EXPECT(set_property(outs[0].connector, colorspace, 0), 0,
	       "switch back to the default colorimetry");
	CHECK(prio_ready(fd, 1000), "that is ready");
	got = fetched(fd);
	CHECK(got >= 0 && (got & COLOR), "and is COLOR_CHANGED (%#llx)", got);
	close(fd);
}

/*
 * Revocation is never lost: not behind frames nobody fetched, not for a
 * subscription that asked for nothing, and only for the consumers it hits.
 */
static void phase_revoke(void)
{
	struct drm_hermes_kms_session_access issued, revoked;
	struct drm_hermes_kms_events reply;
	struct later later;
	unsigned int ready;
	uint64_t start;
	int session_fd, own_fd, owner_ok;
	int ep;

	if (session_access(&outs[0], HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN, 0, &issued)) {
		CHECK(false, "issue a consumer token: %s", strerror(errno));
		return;
	}
	session_fd = consumer(&outs[0], NULL);
	own_fd = consumer(&outs[0], issued.token);
	ep = epoll_create1(EPOLL_CLOEXEC);
	if (session_fd < 0 || own_fd < 0 || subscribe(session_fd, ALL, NULL) ||
	    events(own_fd, HERMES_KMS_EVENTS_SUBSCRIBE, 0, 0, FROM_NOW, FROM_NOW, &reply) ||
	    epoll_add(ep, session_fd, 0) || epoll_add(ep, own_fd, 1)) {
		CHECK(false, "subscribe two consumers: %s", strerror(errno));
		return;
	}
	EXPECT(reply.mask, HERMES_KMS_EVENT_ALWAYS,
	       "a subscription that asks for nothing still gets revocation and removal");
	owner_ok = subscribe(outs[0].owner, ALL, NULL);
	EXPECT(owner_ok, 0, "the owner subscribes too");

	EXPECT(flips(&outs[0], 120), 0, "120 frames nobody fetches");
	EXPECT(epoll_ready(ep, 0), 1u << 0,
	       "they ready the consumer that asked for frames, not the other");
	EXPECT(fetched(session_fd), FRAME, "FETCH reports them as one FRAME_READY");

	revoke_token_id = issued.token_id;
	start = now_ms();
	later_start(&later, 150, revoke_token, &outs[0]);
	ready = epoll_ready(ep, 3000);
	EXPECT(later_finish(&later), 0, "revoke one consumer's token from another thread");
	CHECK(ready & (1u << 1), "the revocation wakes the blocked event loop (%#x)", ready);
	CHECK(now_ms() - start < 2000, "promptly (%" PRIu64 " ms)", now_ms() - start);
	EXPECT(fetch(own_fd, &reply), 0, "FETCH on the revoked consumer");
	EXPECT(reply.events, REVOKED, "it reports SESSION_REVOKED");
	CHECK(!reply.frame_sequence && !reply.cursor_sequence && !reply.session_id &&
	      !reply.status_flags && reply.output_index == 0,
	      "with no session state left in the reply");
	EXPECT(fetched(own_fd), -ENOENT, "that FETCH ended the subscription");
	CHECK(!prio_ready(own_fd, 0), "and the descriptor is not ready any more");
	EXPECT(subscribe(own_fd, ALL, NULL), -EACCES, "the revoked consumer cannot subscribe");
	EXPECT(fetched(session_fd), 0, "the other consumer was not revoked");

	EXPECT(flips(&outs[0], 30), 0, "30 more frames");
	if (session_access(&outs[0], HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, 0,
			   &revoked)) {
		CHECK(false, "revoke every binding: %s", strerror(errno));
	} else {
		outs[0].token[0] = revoked.token[0];
		outs[0].token[1] = revoked.token[1];
	}
	EXPECT(flips(&outs[0], 10), 0, "and 10 after the revocation");
	EXPECT(fetched(session_fd), REVOKED,
	       "frames before and after leave SESSION_REVOKED alone in the reply");
	EXPECT(fetched(session_fd), -ENOENT, "and the subscription is over");
	if (!owner_ok) {
		long long got = fetched(outs[0].owner);

		CHECK(got >= 0 && !(got & REVOKED) && (got & FRAME),
		      "REVOKE_BINDINGS leaves the owner's subscription alone (%#llx)", got);
		EXPECT(events(outs[0].owner, HERMES_KMS_EVENTS_UNSUBSCRIBE, 0, 0, 0, 0,
			      NULL), 0, "the owner unsubscribes");
	}

	EXPECT(bind_again(own_fd, &outs[0]), 0, "the revoked consumer binds with the new token");
	EXPECT(subscribe(own_fd, ALL, NULL), 0, "and can subscribe again");
	close(own_fd);
	close(session_fd);
	close(ep);
}

/* The descriptor's own BIND, UNBIND, SELECT_OUTPUT and close end it. */
static void phase_own_scope(void)
{
	struct drm_hermes_kms_session_access unbind = {
		.operation = HERMES_KMS_SESSION_ACCESS_UNBIND,
	};
	int fds[24];
	int fd = consumer(&outs[0], NULL);

	if (fd < 0 || subscribe(fd, ALL, NULL)) {
		CHECK(false, "subscribe a consumer: %s", strerror(errno));
		return;
	}
	EXPECT(xioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &unbind), 0, "UNBIND");
	EXPECT(fetched(fd), -ENOENT, "UNBIND ended the subscription");
	EXPECT(bind_again(fd, &outs[0]), 0, "BIND");
	EXPECT(subscribe(fd, ALL, NULL), 0, "subscribe");
	EXPECT(flip(&outs[0]), 0, "flip");
	EXPECT(bind_again(fd, &outs[0]), 0, "BIND again");
	EXPECT(fetched(fd), -ENOENT, "BIND ended it, with the frame it had pending");
	EXPECT(subscribe(fd, ALL, NULL), 0, "subscribe");
	EXPECT(select_output(fd, 1), -EACCES, "an owned output cannot be selected");
	EXPECT(fetched(fd), 0, "and the refusal left the subscription alone");
	EXPECT(select_output(fd, 0), 0, "selecting the output already in scope");
	EXPECT(fetched(fd), 0, "moves nothing and ends nothing");
	close(fd);

	/*
	 * Closing a subscribed descriptor takes its link off the output: the
	 * frames that follow would otherwise wake freed memory.
	 */
	for (unsigned int i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
		fds[i] = consumer(&outs[i % OUTPUTS], NULL);
		if (fds[i] >= 0 && (i % 3 ? subscribe(fds[i], ALL, NULL) :
				    subscribe_public(fds[i], HERMES_KMS_EVENT_PUBLIC, NULL)))
			CHECK(false, "subscribe descriptor %u: %s", i, strerror(errno));
	}
	for (unsigned int i = 0; i < sizeof(fds) / sizeof(fds[0]); i++)
		if (fds[i] >= 0)
			close(fds[i]);
	EXPECT(flips(&outs[0], 5) || flips(&outs[1], 5), 0,
	       "frames after 24 subscribed descriptors closed");
}

/* Disconnection, for consumers, the owner and public subscribers. */
static void phase_disconnect(void)
{
	struct output *o = &outs[1];
	struct drm_hermes_kms_events reply;
	int consumer_fd, watcher;
	long long got;

	dark(o);
	consumer_fd = consumer(o, NULL);
	if (consumer_fd < 0 || subscribe(consumer_fd, ALL, NULL) ||
	    subscribe(o->owner, ALL, NULL)) {
		CHECK(false, "subscribe the consumer and the owner: %s", strerror(errno));
		return;
	}
	EXPECT(set_output(o, false), 0, "the owner disconnects output 1");
	CHECK(prio_ready(consumer_fd, 1000) && prio_ready(o->owner, 0),
	      "the consumer and the owner are ready");
	EXPECT(fetched(consumer_fd), REVOKED | DISCONNECTED,
	       "the consumer sees its session end with the disconnection");
	EXPECT(fetched(o->owner), REVOKED | DISCONNECTED,
	       "so does the owner, whose session ended");

	/* Nobody owns output 1 now: anyone may select it and watch. */
	watcher = open(card_path, O_RDWR | O_CLOEXEC);
	EXPECT(subscribe_public(watcher, HERMES_KMS_EVENT_PUBLIC, NULL), 0,
	       "a watcher subscribes on output 0");
	EXPECT(select_output(watcher, 1), 0, "and selects the idle output 1");
	EXPECT(fetched(watcher), -ENOENT, "moving to another output ended its subscription");
	EXPECT(subscribe(watcher, ALL, NULL), -EACCES,
	       "it cannot subscribe to private events without a session");
	EXPECT(subscribe_public(watcher, HERMES_KMS_EVENT_PUBLIC, &reply), 0,
	       "but can watch for the output to connect");
	CHECK(reply.output_index == 1, "the public subscription is on output 1");

	EXPECT(set_output(o, true), 0, "the owner connects output 1 again");
	CHECK(prio_ready(watcher, 1000), "the watcher is ready");
	EXPECT(fetch(watcher, &reply), 0, "FETCH");
	EXPECT(reply.events, CONNECTED, "it reports OUTPUT_CONNECTED");
	CHECK(!reply.frame_sequence && !reply.session_id && !reply.status_flags,
	      "and nothing about the new session");
	EXPECT(light(o), 0, "light the output");
	EXPECT(flips(o, 3), 0, "flip it");
	CHECK(!prio_ready(watcher, 50), "frames do not ready a public subscription");

	EXPECT(set_output(o, false), 0, "disconnect it again");
	EXPECT(fetched(watcher), DISCONNECTED, "the watcher sees OUTPUT_DISCONNECTED");
	EXPECT(set_output(o, true), 0, "connect it again");
	EXPECT(fetched(watcher), CONNECTED, "the subscription survives sessions");

	/* The owner closing disconnects the output, and revokes. */
	consumer_fd = (close(consumer_fd), consumer(o, NULL));
	if (consumer_fd < 0 || subscribe(consumer_fd, ALL, NULL)) {
		CHECK(false, "subscribe a consumer of the new session: %s", strerror(errno));
	} else {
		dark(o);
		close(o->owner);
		o->owner = -1;
		CHECK(prio_ready(consumer_fd, 1000), "the owner closing readies the consumer");
		got = fetched(consumer_fd);
		CHECK(got >= 0 && (got & REVOKED) && (got & DISCONNECTED),
		      "with SESSION_REVOKED and OUTPUT_DISCONNECTED (%#llx)", got);
		EXPECT(fetched(watcher), DISCONNECTED, "and the watcher OUTPUT_DISCONNECTED");
		close(consumer_fd);
	}
	close(watcher);
	if (o->owner < 0)
		EXPECT(open_owner(o), 0, "reopen the owner of output 1");
	EXPECT(light(o), 0, "light output 1 again");
}

static int write_file(const char *path, const char *value)
{
	FILE *file = fopen(path, "w");
	int ret = 0;

	if (!file)
		return -errno;
	if (fputs(value, file) < 0)
		ret = -EIO;
	if (fclose(file))
		ret = -errno;
	return ret;
}

static int start_vrr(struct output *o)
{
	struct drm_hermes_kms_identity identity = { 0 };
	uint64_t target;
	uint32_t vrr;

	if (ioctl(o->owner, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity))
		return -1;
	o->crtc = identity.crtc_id;
	o->connector = identity.connector_id;
	if (drmSetMaster(comp) || make_buffers(o) || light(o) || flip(o) ||
	    drmSetClientCap(comp, DRM_CLIENT_CAP_ATOMIC, 1))
		return -1;
	vrr = object_property(o->crtc, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED");
	if (!vrr || set_property(o->crtc, vrr, 1))
		return -1;
	/* Keep the idle timer running well past the scheduled removal. */
	return drmCrtcQueueSequence(comp, o->crtc, DRM_CRTC_SEQUENCE_RELATIVE,
				    600, &target, 0);
}

/* A card removed under a blocked event loop. */
static void phase_removal(void)
{
	struct output card = { .index = 0, .owner = -1 };
	struct drm_hermes_kms_acquire_frame frame = { 0 };
	int saved_comp = comp;
	char saved_path[sizeof(card_path)];
	char name[32] = "";
	struct later later;
	unsigned int ready;
	FILE *file;
	int consumer_fd = -1, watcher = -1;
	int ep;

	if (access(CONFIGFS, F_OK)) {
		CHECK(false, "configfs is mounted at " CONFIGFS);
		return;
	}
	if (mkdir(REMOVAL_GROUP, 0755) || write_file(REMOVAL_GROUP "/enabled", "1")) {
		CHECK(false, "create a configfs card: %s", strerror(errno));
		rmdir(REMOVAL_GROUP);
		return;
	}
	file = fopen(REMOVAL_GROUP "/card", "r");
	if (!file || !fgets(name, sizeof(name), file)) {
		CHECK(false, "read the card's name");
		if (file)
			fclose(file);
		rmdir(REMOVAL_GROUP);
		return;
	}
	fclose(file);
	name[strcspn(name, "\n")] = '\0';

	memcpy(saved_path, card_path, sizeof(saved_path));
	snprintf(card_path, sizeof(card_path), "/dev/dri/%s", name);
	for (int i = 0; i < 50 && access(card_path, F_OK); i++)
		sleep_ms(20);
	comp = open(card_path, O_RDWR | O_CLOEXEC);
	EXPECT(open_owner(&card), 0, "own the configfs card's output");
	consumer_fd = consumer(&card, NULL);
	EXPECT(start_vrr(&card), 0, "queue a future vblank on the active VRR output");
	watcher = open(card_path, O_RDWR | O_CLOEXEC);
	memcpy(card_path, saved_path, sizeof(card_path));
	ep = epoll_create1(EPOLL_CLOEXEC);
	if (consumer_fd < 0 || watcher < 0 || subscribe(consumer_fd, 0, NULL) ||
	    subscribe_public(watcher, 0, NULL) || epoll_add(ep, consumer_fd, 0) ||
	    epoll_add(ep, watcher, 1)) {
		CHECK(false, "subscribe a consumer and a watcher: %s", strerror(errno));
		goto out;
	}

	later_start(&later, 150, remove_card, NULL);
	ready = 0;
	for (uint64_t start = now_ms(); ready != 3 && now_ms() - start < 3000;)
		ready |= epoll_ready(ep, 3000);
	EXPECT(later_finish(&later), 0, "remove the card from another thread");
	EXPECT(ready, 3, "removal wakes both subscriptions in the blocked event loop");
	EXPECT(fetched(consumer_fd), -ENODEV, "FETCH after the removal fails with ENODEV");
	EXPECT(fetched(watcher), -ENODEV, "for the public subscription too");
	EXPECT(set_output(&card, true), -ENODEV, "cannot reconnect the removed output");
	EXPECT(xioctl(consumer_fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame),
	       -ENODEV, "cannot capture after unplug");
	CHECK(prio_ready(consumer_fd, 0) && prio_ready(watcher, 0),
	      "and the descriptors stay ready until they are closed");
out:
	close(ep);
	if (consumer_fd >= 0)
		close(consumer_fd);
	if (watcher >= 0)
		close(watcher);
	if (card.owner >= 0)
		close(card.owner);
	/* Closing the unplugged master releases its remaining FBs and handles. */
	if (comp >= 0)
		close(comp);
	comp = saved_comp;
	rmdir(REMOVAL_GROUP);
}

static int setup(void)
{
	for (int i = 0; i < 64 && !card_path[0]; i++) {
		struct drm_hermes_kms_identity identity = { 0 };
		char path[64];
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity) &&
		    identity.output_count == OUTPUTS)
			snprintf(card_path, sizeof(card_path), "%s", path);
		close(fd);
	}
	if (!card_path[0]) {
		fprintf(stderr, "events: no Hermes-KMS card with %d outputs\n", OUTPUTS);
		return -1;
	}
	comp = open(card_path, O_RDWR | O_CLOEXEC);
	if (comp < 0 || drmSetMaster(comp)) {
		fprintf(stderr, "events: cannot drive %s: %s\n", card_path, strerror(errno));
		return -1;
	}
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		struct drm_hermes_kms_identity identity = { 0 };
		struct output *o = &outs[i];

		o->index = i;
		if (open_owner(o) ||
		    ioctl(o->owner, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity)) {
			fprintf(stderr, "events: cannot set up output %u: %s\n", i,
				strerror(errno));
			return -1;
		}
		o->crtc = identity.crtc_id;
		o->connector = identity.connector_id;
		if (make_buffers(o) || light(o)) {
			fprintf(stderr, "events: cannot light output %u: %s\n", i,
				strerror(errno));
			return -1;
		}
	}
	return 0;
}

static void teardown(void)
{
	for (unsigned int i = 0; i < OUTPUTS; i++) {
		struct output *o = &outs[i];

		dark(o);
		free_buffers(o);
		if (o->owner >= 0) {
			set_output(o, false);
			close(o->owner);
		}
	}
	if (comp >= 0)
		close(comp);
}

int main(int argc, char **argv)
{
	(void)argv;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 1) {
		fprintf(stderr, "usage: events\n");
		return 2;
	}
	for (unsigned int i = 0; i < OUTPUTS; i++)
		outs[i].owner = -1;
	if (setup()) {
		teardown();
		return 2;
	}
	printf("events: %s\n", card_path);

	phase_basics();
	phase_two_outputs();
	phase_coalesce();
	phase_mask_and_cursor();
	phase_dpms();
	phase_mode();
	phase_color();
	phase_revoke();
	phase_own_scope();
	phase_disconnect();
	phase_removal();
	teardown();

	if (failures) {
		fprintf(stderr, "events: %d check(s) failed\n", failures);
		return 1;
	}
	printf("events: PASS\n");
	return 0;
}
