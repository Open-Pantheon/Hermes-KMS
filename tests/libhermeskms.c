// SPDX-License-Identifier: MIT
/*
 * libhermeskms against a loaded driver.
 *
 * Runs the capture cycle through the library on one Hermes-KMS output, with
 * this program as compositor and output owner: ordinary and held frames,
 * holds that expire, are cancelled or replaced, revocation, a device closed
 * before its frames, and acquires racing a producer that flips as fast as it
 * can. After every phase the process must have exactly the descriptors it
 * had before. --uapi names the driver's UAPI version; below 18 the driver
 * cannot hold a buffer, and the same calls must give ordinary frames.
 *
 *   libhermeskms --uapi N [--churn N]
 *
 * scripts/vm-libhermeskms-test.sh runs it in a disposable guest against the
 * current driver and against the last one without RELEASE_FRAME.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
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

#include "hermeskms.h"

#define WIDTH 1280
#define HEIGHT 720
#define REFRESH 60
#define BUFFERS 2

static int failures;
static unsigned int uapi;
static bool can_hold;
static unsigned int churn_rounds = 400;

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
/* Name the value a library call returned when it is not the expected one. */
#define EXPECT(expr, want, what)                                                  \
	do {                                                                      \
		int got_ = (expr);                                                \
		int want_ = (want);                                               \
		if (got_ == want_)                                                \
			report(true, __LINE__, "%s", (what));                     \
		else                                                              \
			report(false, __LINE__, "%s: got %d, want %d", (what),    \
			       got_, want_);                                      \
	} while (0)

static int count_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *entry;
	int n = 0;

	if (!dir)
		return -1;
	while ((entry = readdir(dir)))
		n += entry->d_name[0] != '.';
	closedir(dir);
	return n;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

/* --- The compositor and the output owner -------------------------------- */

static struct {
	char path[64];
	int comp;
	int owner;
	uint32_t crtc;
	uint32_t connector;
	uint32_t fb[BUFFERS];
	uint32_t handle[BUFFERS];
	unsigned int front;
	bool lit;
	struct hermeskms_credentials creds;
} out = { .comp = -1, .owner = -1 };

static int set_output(bool enabled)
{
	for (int attempt = 0; attempt < 100; attempt++) {
		struct drm_hermes_kms_set_output request = { 0 };

		if (enabled) {
			request.enabled = 1;
			request.width = WIDTH;
			request.height = HEIGHT;
			request.refresh_hz = REFRESH;
		}
		if (!ioctl(out.owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request)) {
			if (enabled)
				out.creds.session_id = request.session_id;
			return 0;
		}
		/* Output changes are rate limited. */
		if (errno != EAGAIN)
			return -1;
		sleep_ms(50);
	}
	errno = EAGAIN;
	return -1;
}

static int session_access(uint32_t operation, uint64_t token_id,
			  struct drm_hermes_kms_session_access *result)
{
	struct drm_hermes_kms_session_access request = {
		.operation = operation,
		.token_id = token_id,
	};

	if (ioctl(out.owner, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request))
		return -1;
	if (result)
		*result = request;
	return 0;
}

static int make_buffers(void)
{
	for (int b = 0; b < BUFFERS; b++) {
		struct drm_mode_create_dumb create = {
			.width = WIDTH,
			.height = HEIGHT,
			.bpp = 32,
		};
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

		if (drmIoctl(out.comp, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			return -1;
		out.handle[b] = create.handle;
		handles[0] = create.handle;
		pitches[0] = create.pitch;
		if (drmModeAddFB2(out.comp, WIDTH, HEIGHT, DRM_FORMAT_XRGB8888,
				  handles, pitches, offsets, &out.fb[b], 0))
			return -1;
	}
	return 0;
}

static void free_buffers(void)
{
	for (int b = 0; b < BUFFERS; b++) {
		struct drm_mode_destroy_dumb destroy = { .handle = out.handle[b] };

		if (out.fb[b])
			drmModeRmFB(out.comp, out.fb[b]);
		if (out.handle[b])
			drmIoctl(out.comp, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
		out.fb[b] = out.handle[b] = 0;
	}
}

static int light(void)
{
	drmModeConnector *conn = drmModeGetConnector(out.comp, out.connector);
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
	if (drmModeSetCrtc(out.comp, out.crtc, out.fb[out.front], 0, 0,
			   &out.connector, 1, &mode))
		return -1;
	out.lit = true;
	return 0;
}

static void dark(void)
{
	if (out.lit)
		drmModeSetCrtc(out.comp, out.crtc, 0, 0, 0, NULL, 0, NULL);
	out.lit = false;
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

/* Show the other buffer and wait until the flip completes. */
static int flip(void)
{
	drmEventContext events = {
		.version = 2,
		.page_flip_handler = flip_done,
	};
	unsigned int back = (out.front + 1) % BUFFERS;
	bool done = false;

	if (drmModePageFlip(out.comp, out.crtc, out.fb[back],
			    DRM_MODE_PAGE_FLIP_EVENT, &done))
		return -1;
	while (!done) {
		struct pollfd pfd = { .fd = out.comp, .events = POLLIN };
		int ready = poll(&pfd, 1, 1000);

		if (ready <= 0) {
			if (!ready)
				errno = ETIMEDOUT;
			return -1;
		}
		if (drmHandleEvent(out.comp, &events))
			return -1;
	}
	out.front = back;
	return 0;
}

static int active_holds(uint64_t *holds)
{
	struct drm_hermes_kms_metrics metrics = { 0 };

	if (ioctl(out.owner, DRM_IOCTL_HERMES_KMS_GET_METRICS, &metrics))
		return -1;
	*holds = metrics.active_frame_holds;
	return 0;
}

/* --- The consumer ------------------------------------------------------ */

static struct hermeskms_device *consumer(void)
{
	struct hermeskms_device *dev = NULL;
	int ret = hermeskms_open(out.path, &dev);

	if (!ret)
		ret = hermeskms_bind(dev, &out.creds);
	if (ret) {
		CHECK(false, "open and bind a consumer: %s", strerror(-ret));
		hermeskms_close(dev);
		return NULL;
	}
	return dev;
}

static int held_result(void)
{
	return can_hold ? HERMESKMS_READ_INTACT : HERMESKMS_READ_UNVERIFIED;
}

static void phase_open(void)
{
	struct hermeskms_device *dev = (struct hermeskms_device *)1;
	int base = count_fds();
	int fds[2];

	EXPECT(hermeskms_open("/dev/null", &dev), -ENODEV, "a non-DRM device is refused");
	CHECK(!dev, "and no device is returned");
	EXPECT(hermeskms_open("/nonexistent", &dev), -ENOENT, "a missing path fails");
	if (pipe2(fds, O_CLOEXEC) == 0) {
		EXPECT(hermeskms_adopt_fd(fds[0], &dev), -ENODEV, "a pipe is not adopted");
		CHECK(fcntl(fds[0], F_GETFD) >= 0, "a refused descriptor stays the caller's");
		close(fds[0]);
		close(fds[1]);
	}
	CHECK(count_fds() == base, "refused opens leave no descriptor");

	EXPECT(hermeskms_open(out.path, &dev), 0, "open the Hermes-KMS card");
	if (!dev)
		return;
	CHECK(hermeskms_version(dev)->uapi_version == uapi,
	      "UAPI version %u", hermeskms_version(dev)->uapi_version);
	CHECK(hermeskms_has_cap(dev, HERMES_KMS_CAP_RELEASE_FRAME) == can_hold,
	      "RELEASE_FRAME is %sadvertised", can_hold ? "" : "not ");
	CHECK(hermeskms_caps(dev)->output_count == 1, "one output");
	CHECK(hermeskms_fd(dev) >= 0, "the device has its descriptor");
	hermeskms_close(dev);
	CHECK(count_fds() == base, "closing the device closes its descriptor");
}

static void phase_ordinary(void)
{
	struct hermeskms_device *dev = consumer();
	const struct drm_hermes_kms_acquire_frame *info;
	struct hermeskms_frame *frame = NULL;
	uint64_t sequence = 0, published = 99;
	int base;

	if (!dev)
		return;
	base = count_fds();
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_DMABUF, &frame), -ENODATA,
	       "nothing to acquire before the compositor shows a frame");
	CHECK(!frame && count_fds() == base, "a failed acquire returns nothing");
	if (light() || flip()) {
		CHECK(false, "show a frame: %s", strerror(errno));
		goto out;
	}
	EXPECT(hermeskms_wait_frame(dev, 0, 1000, &sequence), 0, "a frame is ready");
	CHECK(sequence > 0, "at sequence %" PRIu64, sequence);
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_DMABUF | HERMESKMS_ACQUIRE_SYNC_FILE,
				 &frame), 0, "acquire with DMA-BUF and sync_file");
	if (!frame)
		goto out;
	info = hermeskms_frame_info(frame);
	CHECK(info->width == WIDTH && info->height == HEIGHT &&
	      info->format == DRM_FORMAT_XRGB8888, "geometry and format");
	CHECK(info->sequence == sequence, "the frame the wait announced");
	CHECK((info->flags & HERMES_KMS_FRAME_DMABUF_VALID) && info->plane_count == 1 &&
	      info->dma_buf_fd[0] >= 0, "one DMA-BUF plane");
	CHECK((info->flags & HERMES_KMS_FRAME_SYNC_FILE_VALID) && info->sync_file_fd >= 0,
	      "a sync_file");
	CHECK(!hermeskms_frame_held(frame), "ordinary capture is the default");
	CHECK(hermeskms_frame_color(frame) &&
	      (hermeskms_frame_color(frame)->flags & HERMES_KMS_COLOR_VALID),
	      "colour state comes with the frame");
	EXPECT(hermeskms_frame_wait(frame, 1000), 0, "the producer fence signals");
	EXPECT(hermeskms_frame_superseded(frame, &published), 0, "count newer frames");
	CHECK(published == 0, "none yet");
	if (flip())
		CHECK(false, "flip: %s", strerror(errno));
	EXPECT(hermeskms_frame_superseded(frame, &published), 0, "count newer frames");
	CHECK(published == 1, "one after a flip (%" PRIu64 ")", published);
	EXPECT(hermeskms_frame_release(frame), HERMESKMS_READ_UNVERIFIED,
	       "an unheld read cannot be vouched for");
	CHECK(count_fds() == base, "release closed the DMA-BUF and the sync_file");

	EXPECT(hermeskms_acquire(dev, 0, &frame), 0, "acquire metadata alone");
	if (frame) {
		info = hermeskms_frame_info(frame);
		CHECK(!(info->flags & (HERMES_KMS_FRAME_DMABUF_VALID |
				       HERMES_KMS_FRAME_SYNC_FILE_VALID)),
		      "no descriptors were asked for");
		CHECK(count_fds() == base, "and none arrived");
		EXPECT(hermeskms_frame_wait(frame, 0), 0, "no fence to wait for");
		EXPECT(hermeskms_frame_release(frame), HERMESKMS_READ_UNVERIFIED,
		       "release a metadata frame");
	}
	EXPECT(hermeskms_acquire(dev, 1u << 31, &frame), -EINVAL, "unknown flags are refused");
out:
	hermeskms_close(dev);
}

static void phase_hold(void)
{
	struct hermeskms_device *dev = consumer();
	struct hermeskms_frame *frame = NULL, *second = NULL;
	int base;

	if (!dev)
		return;
	base = count_fds();
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &frame), 0,
	       "acquire with a hold");
	if (!frame)
		goto out;
	CHECK(hermeskms_frame_held(frame) == can_hold,
	      can_hold ? "the driver holds the buffer" : "an ordinary frame without RELEASE_FRAME");
	CHECK(hermeskms_frame_info(frame)->flags & HERMES_KMS_FRAME_DMABUF_VALID,
	      "a hold implies the DMA-BUF");
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &second),
	       can_hold ? -EBUSY : 0, "a second hold on the same descriptor");
	if (second)
		hermeskms_frame_release(second);
	EXPECT(hermeskms_frame_release(frame), held_result(), "release before any flip");
	CHECK(count_fds() == base, "no descriptor left behind");

	/* The flip replacing a held buffer waits one vblank, then expires it. */
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &frame), 0, "hold again");
	if (!frame)
		goto out;
	if (flip())
		CHECK(false, "flip: %s", strerror(errno));
	EXPECT(hermeskms_frame_release(frame),
	       can_hold ? HERMESKMS_READ_EXPIRED : HERMESKMS_READ_UNVERIFIED,
	       "a read that outlived its hold must be discarded");
	CHECK(count_fds() == base, "no descriptor left behind");
out:
	hermeskms_close(dev);
}

/* Receipts the driver no longer honours: the frame goes either way. */
static void phase_stale(void)
{
	struct hermeskms_device *dev = consumer();
	struct hermeskms_frame *a = NULL, *b = NULL;
	uint64_t holds = 0;
	int base;

	if (!dev)
		return;
	base = count_fds();

	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &a), 0, "hold a frame");
	EXPECT(hermeskms_unbind(dev), 0, "drop the binding under it");
	if (a)
		EXPECT(hermeskms_frame_release(a),
		       can_hold ? -EACCES : HERMESKMS_READ_UNVERIFIED,
		       "an unbound descriptor cannot return a hold");
	CHECK(count_fds() == base, "the refused release still closed the frame");
	EXPECT(hermeskms_bind(dev, &out.creds), 0, "bind again");

	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &a), 0, "hold a frame");
	EXPECT(hermeskms_unbind(dev), 0, "unbind");
	EXPECT(hermeskms_bind(dev, &out.creds), 0, "and bind again");
	if (a)
		EXPECT(hermeskms_frame_release(a),
		       can_hold ? -ESTALE : HERMESKMS_READ_UNVERIFIED,
		       "rebinding gave up the hold, so its receipt is refused");

	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &a), 0, "hold a frame");
	EXPECT(hermeskms_unbind(dev), 0, "unbind");
	EXPECT(hermeskms_bind(dev, &out.creds), 0, "bind");
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD, &b), 0,
	       "the cancelled hold does not block a new one");
	if (a)
		EXPECT(hermeskms_frame_release(a),
		       can_hold ? -ESTALE : HERMESKMS_READ_UNVERIFIED,
		       "the old receipt is refused");
	if (can_hold)
		CHECK(!active_holds(&holds) && holds == 1, "and the new hold survives it");
	if (b)
		EXPECT(hermeskms_frame_release(b), held_result(), "release the new hold");
	if (can_hold)
		CHECK(!active_holds(&holds) && !holds, "no hold remains");
	CHECK(count_fds() == base, "no descriptor left behind");
	hermeskms_close(dev);
}

static void phase_revoke(void)
{
	struct drm_hermes_kms_session_access issued = { 0 };
	struct hermeskms_credentials creds;
	struct hermeskms_device *dev = NULL;
	struct hermeskms_frame *frame = NULL;
	uint32_t revoke = HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS;
	int base = count_fds();
	int ret;

	/*
	 * A squashed history can select the UAPI 15 compatibility driver.
	 * That driver can revoke all bindings, but not an individual token.
	 */
	if (uapi >= 16) {
		if (session_access(HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN, 0, &issued)) {
			CHECK(false, "issue a consumer token: %s", strerror(errno));
			return;
		}
		memset(&creds, 0, sizeof(creds));
		creds.token[0] = issued.token[0];
		creds.token[1] = issued.token[1];
		creds.session_id = issued.session_id;
		creds.output_index = issued.output_index;
		revoke = HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN;
	} else {
		creds = out.creds;
	}
	ret = hermeskms_open(out.path, &dev);
	if (!ret)
		ret = hermeskms_bind(dev, &creds);
	CHECK(!ret, "bind before revocation: %s", strerror(-ret));
	if (ret)
		goto out;
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD | HERMESKMS_ACQUIRE_SYNC_FILE,
				 &frame), 0, "hold a frame");
	if (session_access(revoke, issued.token_id, NULL))
		CHECK(false, "revoke the binding: %s", strerror(errno));
	if (frame)
		EXPECT(hermeskms_frame_release(frame),
		       can_hold ? -EACCES : HERMESKMS_READ_UNVERIFIED,
		       "a revoked reader must discard its frame");
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_DMABUF, &frame), -EACCES,
	       "and cannot acquire another");
	EXPECT(hermeskms_wait_frame(dev, 0, 100, NULL), -EACCES, "or wait for one");
out:
	hermeskms_close(dev);
	memset(&issued, 0, sizeof(issued));
	memset(&creds, 0, sizeof(creds));
	CHECK(count_fds() == base, "no descriptor left behind");
}

/* Frames keep the descriptor open after the device is closed. */
static void phase_close_early(void)
{
	int base = count_fds();
	struct hermeskms_device *dev = consumer();
	struct hermeskms_frame *frame = NULL;

	if (!dev)
		return;
	EXPECT(hermeskms_acquire(dev, HERMESKMS_ACQUIRE_HOLD | HERMESKMS_ACQUIRE_SYNC_FILE,
				 &frame), 0, "hold a frame");
	hermeskms_close(dev);
	if (!frame)
		return;
	CHECK(count_fds() == base + 3, "the frame keeps the DRM descriptor open");
	EXPECT(hermeskms_frame_wait(frame, 1000), 0, "the frame stays usable");
	EXPECT(hermeskms_frame_release(frame), held_result(),
	       "and its hold can be returned");
	CHECK(count_fds() == base, "the last release closes the device");
}

static void phase_events(void)
{
	int base = count_fds();
	struct drm_hermes_kms_events reply;
	struct hermeskms_device *dev = consumer();
	struct pollfd pfd;
	int ret;

	if (!dev)
		return;
	ret = hermeskms_subscribe(dev, HERMES_KMS_EVENT_FRAME_READY,
				  HERMESKMS_FROM_NOW, HERMESKMS_FROM_NOW);
	if (uapi < 19) {
		EXPECT(ret, -EOPNOTSUPP, "subscribing needs CAP_EVENTS");
		EXPECT(hermeskms_fetch_events(dev, &reply), -EOPNOTSUPP,
		       "and so does fetching");
		hermeskms_close(dev);
		return;
	}
	EXPECT(ret, 0, "subscribe to frames");
	EXPECT(flip(), 0, "flip");
	pfd = (struct pollfd){ .fd = hermeskms_fd(dev), .events = POLLPRI };
	CHECK(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLPRI),
	      "the frame makes the descriptor ready for POLLPRI");
	EXPECT(hermeskms_fetch_events(dev, &reply), 0, "fetch the events");
	CHECK(reply.events == HERMES_KMS_EVENT_FRAME_READY && reply.frame_sequence,
	      "FRAME_READY at frame %" PRIu64, (uint64_t)reply.frame_sequence);
	EXPECT(hermeskms_fetch_events(dev, &reply), 0, "fetch again");
	CHECK(!reply.events, "nothing more happened");
	EXPECT(hermeskms_watch_connection(dev, HERMES_KMS_EVENT_OUTPUT_CONNECTED |
					       HERMES_KMS_EVENT_OUTPUT_DISCONNECTED),
	       0, "watch the output's connection instead");
	EXPECT(flip(), 0, "flip");
	EXPECT(hermeskms_fetch_events(dev, &reply), 0, "fetch");
	CHECK(!reply.events && !reply.frame_sequence,
	      "a connection watch sees no frames");
	EXPECT(hermeskms_unsubscribe(dev), 0, "unsubscribe");
	EXPECT(hermeskms_fetch_events(dev, &reply), -ENOENT,
	       "fetching without a subscription fails with -ENOENT");
	EXPECT(hermeskms_subscribe(dev, 0, HERMESKMS_FROM_NOW, HERMESKMS_FROM_NOW), 0,
	       "subscribe to revocation and removal only");
	EXPECT(hermeskms_unbind(dev), 0, "unbind");
	EXPECT(hermeskms_fetch_events(dev, &reply), -ENOENT,
	       "unbinding ended the subscription");
	EXPECT(hermeskms_subscribe(dev, 0, 0, 0), -EACCES,
	       "an unbound device cannot subscribe");
	hermeskms_close(dev);
	CHECK(count_fds() == base, "closing the device leaves no descriptor behind");
}

/* This compositor sends no damage, so every flip changes the whole frame. */
static bool covers_frame(const struct drm_hermes_kms_get_damage *damage)
{
	return (damage->flags & HERMES_KMS_DAMAGE_VALID) && damage->rect_count == 1 &&
	       !damage->rects[0].x1 && !damage->rects[0].y1 &&
	       damage->rects[0].x2 == WIDTH && damage->rects[0].y2 == HEIGHT;
}

static void phase_damage(void)
{
	struct hermeskms_device *dev = consumer();
	struct drm_hermes_kms_get_damage damage;
	struct hermeskms_frame *frame = NULL;
	uint64_t first, sequence;
	bool regions;

	if (!dev)
		return;
	regions = hermeskms_has_cap(dev, HERMES_KMS_CAP_DAMAGE_REGIONS);
	CHECK(regions == (uapi >= 19), "GET_DAMAGE is %sadvertised", regions ? "" : "not ");
	EXPECT(hermeskms_acquire(dev, 0, &frame), 0, "acquire a frame");
	if (!frame)
		goto out;
	first = hermeskms_frame_info(frame)->sequence;
	EXPECT(hermeskms_frame_damage(frame, first, &damage), 0, "ask since the frame itself");
	CHECK(damage.flags == HERMES_KMS_DAMAGE_VALID && !damage.rect_count, "nothing changed");
	EXPECT(hermeskms_frame_damage(frame, first + 1, &damage), -EINVAL,
	       "a newer frame is refused");
	EXPECT(hermeskms_frame_damage(frame, first, NULL), -EINVAL, "so is no reply");
	hermeskms_frame_release(frame);

	EXPECT(flip(), 0, "flip");
	EXPECT(hermeskms_acquire(dev, 0, &frame), 0, "acquire the next frame");
	if (!frame)
		goto out;
	EXPECT(hermeskms_frame_damage(frame, first, &damage), 0, "ask since the one before");
	CHECK(covers_frame(&damage), "one rectangle, the whole frame");
	hermeskms_frame_release(frame);

	/* The same frame again: its own rectangle is empty now. */
	EXPECT(hermeskms_acquire(dev, 0, &frame), 0, "acquire it again");
	if (!frame)
		goto out;
	EXPECT(hermeskms_frame_damage(frame, first, &damage), 0, "ask since the one before");
	CHECK(regions ? covers_frame(&damage) : !damage.flags,
	      "it does not read as unchanged");
	sequence = hermeskms_frame_info(frame)->sequence;
	hermeskms_frame_release(frame);

	EXPECT(flip() || flip(), 0, "flip twice");
	EXPECT(hermeskms_acquire(dev, 0, &frame), 0, "acquire, two frames on");
	if (!frame)
		goto out;
	EXPECT(hermeskms_frame_damage(frame, sequence, &damage), 0, "ask across the gap");
	CHECK(regions ? covers_frame(&damage) : !damage.flags && !damage.rect_count,
	      regions ? "the regions of both frames" : "the whole frame without GET_DAMAGE");
	EXPECT(hermeskms_unbind(dev), 0, "unbind");
	if (regions)
		EXPECT(hermeskms_frame_damage(frame, sequence, &damage), -EACCES,
		       "an unbound device may not ask");
	hermeskms_frame_release(frame);
out:
	hermeskms_close(dev);
}

static atomic_bool producing;

static void *producer_main(void *arg)
{
	unsigned long *flips = arg;

	while (atomic_load(&producing)) {
		if (flip())
			break;
		(*flips)++;
	}
	return NULL;
}

/* Acquires race a producer flipping every vblank; nothing may leak. */
static void phase_churn(void)
{
	struct hermeskms_device *dev = consumer();
	unsigned int results[3] = { 0 }, errors = 0, held = 0;
	unsigned long flips = 0;
	uint64_t sequence = 0, holds = 0;
	pthread_t producer;
	int base, ret = 0;

	if (!dev)
		return;
	base = count_fds();
	atomic_store(&producing, true);
	if (pthread_create(&producer, NULL, producer_main, &flips)) {
		CHECK(false, "start the producer");
		hermeskms_close(dev);
		return;
	}
	for (unsigned int i = 0; i < churn_rounds; i++) {
		uint32_t flags = HERMESKMS_ACQUIRE_DMABUF | HERMESKMS_ACQUIRE_SYNC_FILE;
		struct hermeskms_frame *frame = NULL;

		if (i % 2)
			flags |= HERMESKMS_ACQUIRE_HOLD;
		ret = hermeskms_wait_frame(dev, sequence, 1000, &sequence);
		if (!ret)
			ret = hermeskms_acquire(dev, flags, &frame);
		if (!ret) {
			int released;

			held += hermeskms_frame_held(frame);
			ret = hermeskms_frame_wait(frame, 1000);
			/*
			 * Read for a while. With this producer a hold lasts
			 * about three refresh periods from publication, so
			 * the long reads outlast it. Make the first held read
			 * a long one even in a short --churn run.
			 */
			if (!ret && i % 25 == 1)
				sleep_ms(80);
			else if (!ret && i % 3 == 0)
				sleep_ms(5);
			/* Always release, even when waiting for the fence failed. */
			released = hermeskms_frame_release(frame);
			if (!ret)
				ret = released;
			if (ret >= 0 && ret <= HERMESKMS_READ_EXPIRED)
				results[ret]++;
		}
		if (ret < 0) {
			errors++;
			fprintf(stderr, "churn round %u: %s\n", i, strerror(-ret));
		}
	}
	atomic_store(&producing, false);
	pthread_join(producer, NULL);
	printf("churn: %u rounds, %lu flips, %u held, %u unverified, %u intact, %u expired\n",
	       churn_rounds, flips, held, results[HERMESKMS_READ_UNVERIFIED],
	       results[HERMESKMS_READ_INTACT], results[HERMESKMS_READ_EXPIRED]);
	CHECK(!errors, "every round completed");
	CHECK(flips > churn_rounds / 4, "the producer kept flipping");
	CHECK(held == (can_hold ? churn_rounds / 2 : 0), "every requested hold was granted");
	if (can_hold) {
		CHECK(results[HERMESKMS_READ_EXPIRED] > 0, "a long read expired");
		if (held > 1)
			CHECK(results[HERMESKMS_READ_INTACT] > 0, "a short read stayed intact");
	}
	CHECK(count_fds() == base, "no descriptor left behind");
	CHECK(!active_holds(&holds) && !holds, "no hold left behind");
	hermeskms_close(dev);
}

static int setup(void)
{
	struct drm_hermes_kms_session_access token = { 0 };

	for (int i = 0; i < 64 && !out.path[0]; i++) {
		struct drm_hermes_kms_identity identity = { 0 };
		struct hermeskms_device *dev = NULL;
		char path[64];

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		if (hermeskms_open(path, &dev))
			continue;
		if (!ioctl(hermeskms_fd(dev), DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity)) {
			snprintf(out.path, sizeof(out.path), "%s", path);
			out.crtc = identity.crtc_id;
			out.connector = identity.connector_id;
		}
		hermeskms_close(dev);
	}
	if (!out.path[0]) {
		fprintf(stderr, "libhermeskms: no Hermes-KMS card\n");
		return -1;
	}
	out.comp = open(out.path, O_RDWR | O_CLOEXEC);
	out.owner = open(out.path, O_RDONLY | O_CLOEXEC);
	if (out.comp < 0 || out.owner < 0 || drmSetMaster(out.comp)) {
		fprintf(stderr, "libhermeskms: cannot drive %s: %s\n", out.path, strerror(errno));
		return -1;
	}
	if (set_output(true) || make_buffers() ||
	    session_access(HERMES_KMS_SESSION_ACCESS_GET_TOKEN, 0, &token)) {
		fprintf(stderr, "libhermeskms: cannot set up the output: %s\n", strerror(errno));
		return -1;
	}
	out.creds.token[0] = token.token[0];
	out.creds.token[1] = token.token[1];
	memset(&token, 0, sizeof(token));
	return 0;
}

static void teardown(void)
{
	dark();
	free_buffers();
	if (out.owner >= 0)
		set_output(false);
	if (out.owner >= 0)
		close(out.owner);
	if (out.comp >= 0)
		close(out.comp);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--uapi") && i + 1 < argc) {
			uapi = (unsigned int)strtoul(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--churn") && i + 1 < argc) {
			churn_rounds = (unsigned int)strtoul(argv[++i], NULL, 10);
		} else {
			fprintf(stderr, "usage: %s --uapi N [--churn N]\n", argv[0]);
			return 2;
		}
	}
	if (!uapi || churn_rounds < 2) {
		fprintf(stderr, "usage: %s --uapi N [--churn N]\n", argv[0]);
		return 2;
	}
	can_hold = uapi >= 18;
	if (setup()) {
		teardown();
		return 2;
	}
	printf("libhermeskms: %s, UAPI %u, holds %s\n", out.path, uapi,
	       can_hold ? "supported" : "not supported");

	phase_open();
	phase_ordinary();
	phase_hold();
	phase_stale();
	phase_close_early();
	phase_churn();
	phase_events();
	phase_damage();
	phase_revoke();
	teardown();

	if (failures) {
		fprintf(stderr, "libhermeskms: %d check(s) failed\n", failures);
		return 1;
	}
	printf("libhermeskms: PASS\n");
	return 0;
}
