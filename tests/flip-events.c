// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Flip and vblank events across mode changes.
 *
 * A compositor waits for the event of each flip it submits. One that never
 * comes freezes it; one that comes twice makes it reuse a buffer too early.
 * Events are easiest to lose when the vblank timer stops under them: another
 * refresh rate, another size, the output off and on again.
 *
 * Each round submits a flip, waits a random part of a frame, changes the mode
 * and counts the events. It repeats that with an event queued far ahead, which
 * must arrive when the timer stops, and with a consumer holding the frame, which
 * makes the driver keep the flip's event back. Then the new mode's flips must
 * come at its rate.
 *
 * Usage: flip-events [ROUNDS]   (default 24 per transition)
 *
 * Needs a free Hermes-KMS card: run it from scripts/vm-flip-events-test.sh.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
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

#define WIDTH 1920
#define HEIGHT 1080
#define BUFFERS 3
#define FAR_AHEAD 100000	/* vblanks: never within this test */

static int failures;

#define FAIL(...)                                                  \
	do {                                                       \
		failures++;                                        \
		fprintf(stderr, "FAIL (line %d): ", __LINE__);     \
		fprintf(stderr, __VA_ARGS__);                      \
		fputc('\n', stderr);                               \
	} while (0)

struct event {
	unsigned int count;
	uint64_t sequence;
	uint64_t ns;
};

static struct {
	int fd;
	uint32_t crtc, connector;
	uint32_t dpms;
	uint32_t prop_mode, prop_active;
	uint32_t fb[BUFFERS];
	unsigned int front;
	drmModeModeInfo fast, slow, small;
	uint64_t last_ns;		/* of the newest event */
	uint64_t last_sequence;
	unsigned int events;
} t = { .fd = -1 };

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_us(uint32_t us)
{
	struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

/* Deterministic, so a failure can be repeated. */
static uint32_t random_below(uint32_t limit)
{
	static uint32_t seed = 1;

	seed = seed * 1103515245u + 12345u;
	return (seed >> 16) % limit;
}

/* --- Events --------------------------------------------------------------- */

static void got(struct event *event, uint64_t sequence, uint64_t ns)
{
	event->count++;
	event->sequence = sequence;
	event->ns = ns;
	t.events++;
	if (ns < t.last_ns)
		FAIL("an event's time went back by %" PRIu64 " ns", t.last_ns - ns);
	if (sequence < t.last_sequence)
		FAIL("an event's sequence went back from %" PRIu64 " to %" PRIu64,
		     t.last_sequence, sequence);
	t.last_ns = ns;
	t.last_sequence = sequence;
}

static void flip_handler(int fd, unsigned int sequence, unsigned int sec,
			 unsigned int usec, unsigned int crtc, void *data)
{
	(void)fd;
	(void)crtc;
	/* The sequence has 32 bits here and 64 below; the test ends long before. */
	got(data, sequence, sec * 1000000000ULL + usec * 1000ULL);
}

static void sequence_handler(int fd, uint64_t sequence, uint64_t ns, uint64_t data)
{
	(void)fd;
	/* Flip times are in microseconds; round this one alike to compare them. */
	got((struct event *)(uintptr_t)data, sequence, ns / 1000 * 1000);
}

/* Read events until `event` came, or for `ms`; with NULL always for `ms`. */
static bool wait_event(const struct event *event, int ms)
{
	drmEventContext context = {
		.version = 4,
		.page_flip_handler2 = flip_handler,
		.sequence_handler = sequence_handler,
	};
	uint64_t end = now_ns() + (uint64_t)ms * 1000000ULL;

	while (!event || !event->count) {
		struct pollfd poll_fd = { .fd = t.fd, .events = POLLIN };
		uint64_t now = now_ns();

		if (now >= end)
			return false;
		if (poll(&poll_fd, 1, (int)((end - now) / 1000000) + 1) == 1)
			drmHandleEvent(t.fd, &context);
	}
	return true;
}

/* --- The output ----------------------------------------------------------- */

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
			return 0;
		}
		close(fd);
	}
	return -1;
}

/* Period of a mode in ns. */
static uint64_t period_of(const drmModeModeInfo *mode)
{
	return (uint64_t)mode->htotal * mode->vtotal * 1000000ULL / mode->clock;
}

static bool pick_modes(void)
{
	drmModeConnector *connector = drmModeGetConnector(t.fd, t.connector);

	for (int i = 0; connector && i < connector->count_modes; i++) {
		const drmModeModeInfo *mode = &connector->modes[i];
		bool full = mode->hdisplay == WIDTH && mode->vdisplay == HEIGHT;

		if (mode->flags & DRM_MODE_FLAG_INTERLACE)
			continue;
		if (full && mode->vrefresh == 144 && !t.fast.clock)
			t.fast = *mode;
		else if (full && mode->vrefresh == 60 && !t.slow.clock)
			t.slow = *mode;
		else if (mode->hdisplay == 1280 && mode->vdisplay == 720 && !t.small.clock)
			t.small = *mode;
	}
	drmModeFreeConnector(connector);
	return t.fast.clock && t.slow.clock && t.small.clock;
}

static int set_up(void)
{
	struct drm_hermes_kms_set_output request = {
		.enabled = 1, .width = WIDTH, .height = HEIGHT, .refresh_hz = 144,
	};

	if (open_card()) {
		fprintf(stderr, "flip-events: no Hermes-KMS card\n");
		return -1;
	}
	if (drmSetClientCap(t.fd, DRM_CLIENT_CAP_ATOMIC, 1) ||
	    ioctl(t.fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request)) {
		perror("flip-events: connecting the output");
		return -1;
	}
	if (!pick_modes()) {
		fprintf(stderr, "flip-events: no 1080p144, 1080p60 or 720p mode\n");
		return -1;
	}
	for (int i = 0; i < BUFFERS; i++) {
		struct drm_mode_create_dumb create = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

		if (drmIoctl(t.fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			return -1;
		handles[0] = create.handle;
		pitches[0] = create.pitch;
		if (drmModeAddFB2(t.fd, WIDTH, HEIGHT, DRM_FORMAT_XRGB8888, handles, pitches,
				  offsets, &t.fb[i], 0))
			return -1;
	}
	t.dpms = property(t.connector, DRM_MODE_OBJECT_CONNECTOR, "DPMS");
	t.prop_mode = property(t.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID");
	t.prop_active = property(t.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE");
	return t.dpms && t.prop_mode && t.prop_active ? 0 : -1;
}

static int set_mode(const drmModeModeInfo *mode)
{
	drmModeModeInfo copy;

	if (!mode)
		return drmModeSetCrtc(t.fd, t.crtc, 0, 0, 0, NULL, 0, NULL);
	copy = *mode;
	return drmModeSetCrtc(t.fd, t.crtc, t.fb[t.front], 0, 0, &t.connector, 1, &copy);
}

static int flip(struct event *event)
{
	*event = (struct event){ 0 };
	t.front = (t.front + 1) % BUFFERS;
	return drmModePageFlip(t.fd, t.crtc, t.fb[t.front], DRM_MODE_PAGE_FLIP_EVENT, event);
}

/* --- Transitions ----------------------------------------------------------- */

enum transition { REFRESH, SIZE, OFF_ON, DPMS, TRANSITIONS };

static const char *const names[] = {
	[REFRESH] = "another refresh rate",
	[SIZE] = "another size",
	[OFF_ON] = "off and on",
	[DPMS] = "DPMS off and on",
};

/* Change the output and return the mode it is in, or NULL after a failure. */
static const drmModeModeInfo *change(enum transition transition, unsigned int round,
				     struct event *pending)
{
	const drmModeModeInfo *now = round & 1 ? &t.slow : &t.fast;
	int ret = 0;

	switch (transition) {
	case REFRESH:
		now = round & 1 ? &t.fast : &t.slow;
		ret = set_mode(now);
		break;
	case SIZE:
		now = round & 1 ? &t.fast : &t.small;
		ret = set_mode(now);
		break;
	case OFF_ON:
		ret = set_mode(NULL);
		/* The timer is off: nothing else will send the event later. */
		if (!ret && !wait_event(pending, 1000))
			FAIL("%s: no event while the output is off", names[transition]);
		ret = ret ? ret : set_mode(now);
		break;
	case DPMS:
		now = &t.fast;
		ret = drmModeConnectorSetProperty(t.fd, t.connector, t.dpms, DRM_MODE_DPMS_OFF);
		if (!ret && !wait_event(pending, 1000))
			FAIL("%s: no event while the output is off", names[transition]);
		if (!ret)
			ret = drmModeConnectorSetProperty(t.fd, t.connector, t.dpms,
							  DRM_MODE_DPMS_ON);
		break;
	default:
		return NULL;
	}
	if (ret) {
		FAIL("%s: %s", names[transition], strerror(errno));
		return NULL;
	}
	return now;
}

static bool hold_frame(struct drm_hermes_kms_acquire_frame *frame)
{
	*frame = (struct drm_hermes_kms_acquire_frame){
		.flags = HERMES_KMS_FRAME_REQUEST_DMABUF | HERMES_KMS_FRAME_REQUEST_HOLD,
		.dma_buf_fd = { -1, -1, -1, -1 },
		.sync_file_fd = -1,
	};
	if (ioctl(t.fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, frame)) {
		FAIL("ACQUIRE_FRAME with a hold: %s", strerror(errno));
		return false;
	}
	for (int i = 0; i < 4; i++)
		if (frame->dma_buf_fd[i] >= 0)
			close(frame->dma_buf_fd[i]);
	if (!(frame->flags & HERMES_KMS_FRAME_HELD)) {
		FAIL("the frame was not held");
		return false;
	}
	return true;
}

/* The mode's flips come one of its periods apart. */
static void check_rate(const char *name, const drmModeModeInfo *mode)
{
	uint64_t period = period_of(mode), previous = 0;
	unsigned int on_time = 0, flips = 6;

	for (unsigned int i = 0; i < flips; i++) {
		struct event event;
		uint64_t apart, periods;

		if (flip(&event) || !wait_event(&event, 1000)) {
			FAIL("%s: no flips after it", name);
			return;
		}
		apart = event.ns - previous;
		previous = event.ns;
		if (!i)
			continue;
		periods = (apart + period / 2) / period;
		if (!periods || llabs((long long)(apart - periods * period)) >
				(long long)(periods * period / 50))
			FAIL("%s: flips %" PRIu64 " ns apart at a period of %" PRIu64,
			     name, apart, period);
		on_time += periods == 1;
	}
	/* A busy guest may be late for a vblank, not for most of them. */
	if (on_time < 3)
		FAIL("%s: %u of %u flips in the next vblank", name, on_time, flips - 1);
}

static void test_transition(enum transition transition, unsigned int rounds, bool queued,
			    bool held)
{
	const char *name = names[transition];
	const drmModeModeInfo *mode = NULL;
	int before = failures;

	if (set_mode(&t.fast)) {
		FAIL("%s: the first mode: %s", name, strerror(errno));
		return;
	}
	for (unsigned int round = 0; round < rounds && failures - before < 5; round++) {
		struct drm_hermes_kms_acquire_frame frame;
		struct event flipped, ahead = { 0 };
		uint64_t target;

		if (queued && drmCrtcQueueSequence(t.fd, t.crtc, DRM_CRTC_SEQUENCE_RELATIVE,
						   FAR_AHEAD, &target, (uintptr_t)&ahead)) {
			FAIL("%s: queueing an event: %s", name, strerror(errno));
			return;
		}
		if (held && !hold_frame(&frame))
			return;
		if (flip(&flipped)) {
			FAIL("%s: flip: %s", name, strerror(errno));
			return;
		}
		/* With a hold, up to into the vblank that sends the event late. */
		sleep_us(random_below(held ? 14000 : 8000));
		mode = change(transition, round, &flipped);
		if (!mode)
			return;
		if (!wait_event(&flipped, 1000))
			FAIL("%s: the flip's event never came", name);
		if (queued && !wait_event(&ahead, 1000))
			FAIL("%s: the event queued ahead was lost", name);
		if (held) {
			struct drm_hermes_kms_release_frame release = {
				.sequence = frame.sequence,
				.hold_id = frame.hold_id,
			};

			if (ioctl(t.fd, DRM_IOCTL_HERMES_KMS_RELEASE_FRAME, &release))
				FAIL("%s: RELEASE_FRAME: %s", name, strerror(errno));
		}
		if (round < 2)
			check_rate(name, mode);
		/* Long enough for a second event at any of the rates. */
		wait_event(NULL, 20);
		if (flipped.count > 1 || ahead.count > 1)
			FAIL("%s: %u events for one flip, %u for one queued", name,
			     flipped.count, ahead.count);
	}
	if (failures == before)
		printf("ok: %s%s%s: %u rounds, one event each\n", name,
		       queued ? ", with an event queued ahead" : "",
		       held ? ", with the frame held" : "", rounds);
}

/* Compositors ask for an event with the mode change itself, off included. */
static void test_own_events(unsigned int rounds)
{
	int before = failures;
	uint32_t blob[2] = { 0 };

	if (drmModeCreatePropertyBlob(t.fd, &t.fast, sizeof(t.fast), &blob[0]) ||
	    drmModeCreatePropertyBlob(t.fd, &t.slow, sizeof(t.slow), &blob[1]) ||
	    set_mode(&t.fast)) {
		FAIL("preparing the atomic mode changes: %s", strerror(errno));
		return;
	}
	for (unsigned int round = 0; round < rounds * 3 && failures - before < 5; round++) {
		drmModeAtomicReq *req = drmModeAtomicAlloc();
		unsigned int step = round % 3;		/* mode, off, on */
		struct event event = { 0 };
		int ret;

		if (step == 0)
			drmModeAtomicAddProperty(req, t.crtc, t.prop_mode, blob[(round / 3) & 1]);
		else
			drmModeAtomicAddProperty(req, t.crtc, t.prop_active, step == 2);
		ret = drmModeAtomicCommit(t.fd, req,
					  DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_NONBLOCK |
					  DRM_MODE_PAGE_FLIP_EVENT, &event);
		drmModeAtomicFree(req);
		if (ret)
			FAIL("atomic mode change %u: %s", round, strerror(errno));
		else if (!wait_event(&event, 1000))
			FAIL("atomic mode change %u: no event", round);
		wait_event(NULL, 20);
		if (event.count > 1)
			FAIL("atomic mode change %u: %u events", round, event.count);
	}
	for (int i = 0; i < 2; i++)
		drmModeDestroyPropertyBlob(t.fd, blob[i]);
	if (failures == before)
		printf("ok: a mode change's own event, off and on included: %u changes\n",
		       rounds * 3);
}

/* --- Adaptive refresh ----------------------------------------------------- */

static uint64_t prop_value(uint32_t object, uint32_t type, uint32_t id)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(t.fd, object, type);
	uint64_t value = UINT64_MAX;

	for (uint32_t i = 0; props && i < props->count_props; i++)
		if (props->props[i] == id)
			value = props->prop_values[i];
	drmModeFreeObjectProperties(props);
	return value;
}

static bool set_vrr(uint32_t prop, bool enabled)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	struct event event = { 0 };
	int ret = req ? drmModeAtomicAddProperty(req, t.crtc, prop, enabled) : -1;

	if (ret >= 0)
		ret = drmModeAtomicCommit(t.fd, req, DRM_MODE_PAGE_FLIP_EVENT |
					 DRM_MODE_ATOMIC_NONBLOCK, &event);
	drmModeAtomicFree(req);
	if (ret || !wait_event(&event, 1000) || event.count != 1 ||
	    prop_value(t.crtc, DRM_MODE_OBJECT_CRTC, prop) != enabled) {
		FAIL("setting VRR_ENABLED=%u without a modeset", enabled);
		return false;
	}
	return true;
}

static void check_idle_heartbeat(bool vrr, uint64_t period)
{
	drmVBlank wait = { .request = { .type = DRM_VBLANK_RELATIVE, .sequence = 3 } };
	uint64_t sequence, start;
	int64_t elapsed;

	if (drmCrtcGetSequence(t.fd, t.crtc, &sequence, &start) || drmWaitVBlank(t.fd, &wait)) {
		FAIL("idle vblank wait: %s", strerror(errno));
		return;
	}
	elapsed = wait.reply.tval_sec * 1000000000LL + wait.reply.tval_usec * 1000LL - start;
	printf("idle VRR=%d: three vblanks in %.3f ms\n", vrr, elapsed / 1e6);
	if (wait.reply.sequence < sequence + 3 ||
	    (vrr && elapsed < 99000000) ||
	    (!vrr && llabs(elapsed - (int64_t)(period * (wait.reply.sequence - sequence))) > 2000))
		FAIL("unexpected idle pacing, VRR=%d", vrr);
}

static void test_vrr(void)
{
	uint32_t capable = property(t.connector, DRM_MODE_OBJECT_CONNECTOR, "vrr_capable");
	uint32_t enabled = property(t.crtc, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED");
	uint64_t period = period_of(&t.slow), target;
	struct event prev, event, ahead = { 0 };
	struct drm_hermes_kms_acquire_frame held;
	unsigned int stretched = 0;
	uint64_t frame_seq = 0, lead[2] = { 0 }, intervals[2] = { 0 };
	int before = failures;

	if (!capable || !enabled ||
	    prop_value(t.connector, DRM_MODE_OBJECT_CONNECTOR, capable) != 1 ||
	    prop_value(t.crtc, DRM_MODE_OBJECT_CRTC, enabled) != 0) {
		FAIL("missing VRR support or unexpected initial state");
		return;
	}
	if (set_mode(&t.slow)) {
		FAIL("VRR initial modeset");
		return;
	}
	if (!set_vrr(enabled, true))
		return;
	check_idle_heartbeat(true, period);

	/* Idle delivery also tests a sequence request without a new frame. */
	if (drmCrtcQueueSequence(t.fd, t.crtc, DRM_CRTC_SEQUENCE_RELATIVE,
				 3, &target, (uintptr_t)&ahead) || !wait_event(&ahead, 1000)) {
		FAIL("VRR idle sequence wait timed out");
		return;
	}
	if (ahead.count != 1 || ahead.sequence != target)
		FAIL("idle VRR skipped a sequence");
	if (flip(&prev) || !wait_event(&prev, 1000)) {
		FAIL("VRR first flip");
		return;
	}
	for (unsigned int i = 0; i < 16; i++) {
		/* Alternate early flips and flips between two fixed slots. */
		if (i & 1)
			sleep_us(22000 + random_below(3000));
		if (flip(&event) || !wait_event(&event, 1000)) {
			FAIL("VRR flip %u", i);
			return;
		}
		uint64_t delta = event.ns - prev.ns;
		struct drm_hermes_kms_acquire_frame frame = { 0 };

		if (ioctl(t.fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame) ||
		    frame.framebuffer_id != t.fb[t.front] ||
		    (i && frame.sequence != frame_seq + 1) ||
		    !frame.timestamp_ns || frame.timestamp_ns > event.ns + 1000) {
			FAIL("VRR capture sequence, framebuffer or timestamp at flip %u", i);
			return;
		}
		frame_seq = frame.sequence;
		intervals[i & 1] += delta;
		if (event.ns > frame.timestamp_ns)
			lead[i & 1] += event.ns - frame.timestamp_ns;
		if (event.count != 1 || delta + 1000 < period)
			FAIL("VRR flip %u: count=%u interval=%" PRIu64, i, event.count, delta);
		if ((i & 1) && delta >= 21000000 && delta < 31000000) {
			stretched++;
			if (event.sequence != prev.sequence + 1)
				FAIL("VRR inserted a phantom refresh during a stretch");
		}
		prev = event;
	}
	printf("VRR early/late averages: intervals %.3f/%.3f ms, capture lead %.3f/%.3f ms\n",
	       intervals[0] / 8e6, intervals[1] / 8e6, lead[0] / 8e6, lead[1] / 8e6);
	if (stretched < 6)
		FAIL("VRR only presented %u/8 late frames between fixed slots", stretched);

	/* Retention must still expire after one extra mode period. */
	if (!hold_frame(&held))
		return;
	if (flip(&event) || !wait_event(&event, 1000)) {
		FAIL("VRR retained flip stalled");
		return;
	}
	struct drm_hermes_kms_release_frame release = {
		.sequence = held.sequence, .hold_id = held.hold_id,
	};
	if (ioctl(t.fd, DRM_IOCTL_HERMES_KMS_RELEASE_FRAME, &release) ||
	    !(release.result_flags & HERMES_KMS_RELEASE_FRAME_EXPIRED) ||
	    event.count != 1 || event.sequence < prev.sequence + 2 ||
	    event.ns - prev.ns + 1000 < 2 * period)
		FAIL("VRR retained flip finished too early or lost its hold");

	/* A modeset must change the minimum period while keeping VRR selected. */
	if (set_mode(&t.fast)) {
		FAIL("VRR refresh change");
		return;
	}
	if (!set_vrr(enabled, true))
		return;
	unsigned int fast = 0;
	for (unsigned int i = 0; i < 9; i++) {
		if (flip(&event) || !wait_event(&event, 1000)) {
			FAIL("VRR 144 Hz flip stalled");
			return;
		}
		if (i && event.ns - prev.ns + 1000 < period_of(&t.fast))
			FAIL("VRR exceeded the new mode rate");
		if (i && event.ns - prev.ns < 10000000)
			fast++;
		prev = event;
	}
	if (fast < 6)
		FAIL("VRR did not reach 144 Hz after the mode change");
	ahead = (struct event){ 0 };
	if (drmCrtcQueueSequence(t.fd, t.crtc, DRM_CRTC_SEQUENCE_RELATIVE,
				 FAR_AHEAD, &target, (uintptr_t)&ahead) ||
	    flip(&event) || set_mode(NULL) || !wait_event(&event, 1000) ||
	    !wait_event(&ahead, 1000)) {
		FAIL("VRR disable lost pending events");
		return;
	}
	wait_event(NULL, 50);
	if (event.count != 1 || ahead.count != 1)
		FAIL("VRR disable duplicated an event");

	if (set_mode(&t.slow)) {
		FAIL("VRR re-enable");
		return;
	}
	if (!set_vrr(enabled, true) || !set_vrr(enabled, false))
		return;
	check_idle_heartbeat(false, period);
	check_rate("fixed 60 Hz after VRR", &t.slow);
	if (failures == before)
		printf("ok: VRR %u/8 stretched flips, idle sequence, retention, mode, off/on, fixed\n",
		       stretched);
}

int main(int argc, char **argv)
{
	unsigned int rounds = argc > 1 ? (unsigned int)strtoul(argv[1], NULL, 10) : 24;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!rounds || set_up())
		return 2;
	test_vrr();
	for (int transition = 0; transition < TRANSITIONS; transition++) {
		test_transition(transition, rounds, false, false);
		test_transition(transition, rounds, true, false);
		test_transition(transition, rounds, false, true);
	}
	test_own_events(rounds);
	printf("flip events: %s (%u events)\n", failures ? "FAIL" : "PASS", t.events);
	return failures ? 1 : 0;
}
