// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Compositors that are faster than the driver.
 *
 * A session starts while a compositor waits for the connector, and commits the
 * moment it reads connected. That frame must reach the client: on a desktop
 * where nothing moves there is no second one. Whoever waited for it must also
 * read that the output is active.
 *
 * A card is removed while its compositor closes it. The kernel then takes the
 * compositor's framebuffers off the screen by itself, with the connector gone
 * already, and warns when the driver refuses. scripts/vm-guest-run.sh takes that
 * for a failure.
 *
 * Makes its own cards through configfs: run it from
 * scripts/vm-hotplug-races-test.sh.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define CARD_DIR "/sys/kernel/config/hermes-kms/races"
#define WIDTH 1280
#define HEIGHT 720

#define DIE(what)                                                          \
	do {                                                               \
		fprintf(stderr, "hotplug-races: %s: %s\n", what, strerror(errno)); \
		exit(1);                                                   \
	} while (0)

struct card {
	int fd;		/* the compositor's */
	int owner;	/* the client's */
	struct drm_hermes_kms_identity id;
	uint32_t fb;
};

static void put(const char *name, const char *value)
{
	char path[128];
	int fd;

	snprintf(path, sizeof(path), CARD_DIR "/%s", name);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, value, strlen(value)) < 0)
		DIE(path);
	close(fd);
}

static uint32_t make_fb(int fd, uint32_t width, uint32_t height, uint32_t format)
{
	struct drm_mode_create_dumb create = { .width = width, .height = height, .bpp = 32 };
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 }, fb;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		DIE("a buffer");
	handles[0] = create.handle;
	pitches[0] = create.pitch;
	if (drmModeAddFB2(fd, width, height, format, handles, pitches, offsets, &fb, 0))
		DIE("a framebuffer");
	return fb;
}

static struct card add_card(void)
{
	struct card card = { .fd = -1, .owner = -1 };

	if (mkdir(CARD_DIR, 0755))
		DIE("mkdir " CARD_DIR);
	put("initial_enabled", "0");
	put("enabled", "1");
	for (int i = 0; i < 64 && card.fd < 0; i++) {
		drmVersionPtr version;
		char path[64], *render;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		if (version && !strcmp(version->name, "hermes-kms")) {
			card.fd = fd;
			render = drmGetRenderDeviceNameFromFd(fd);
			card.owner = render ? open(render, O_RDWR | O_CLOEXEC) : -1;
			free(render);
		} else {
			close(fd);
		}
		drmFreeVersion(version);
	}
	if (card.fd < 0 || card.owner < 0 || drmSetClientCap(card.fd, DRM_CLIENT_CAP_ATOMIC, 1) ||
	    ioctl(card.owner, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &card.id))
		DIE("opening the card");
	card.fb = make_fb(card.fd, WIDTH, HEIGHT, DRM_FORMAT_XRGB8888);
	return card;
}

/* Show the framebuffer if the connector reads connected. */
static bool show(struct card *card)
{
	drmModeConnector *connector =
		drmModeGetConnectorCurrent(card->fd, card->id.connector_id);
	bool shown = false;

	for (int i = 0; connector && connector->connection == DRM_MODE_CONNECTED &&
			i < connector->count_modes && !shown; i++) {
		drmModeModeInfo *mode = &connector->modes[i];

		if (mode->hdisplay != WIDTH || mode->vdisplay != HEIGHT)
			continue;
		if (drmModeSetCrtc(card->fd, card->id.crtc_id, card->fb, 0, 0,
				   &card->id.connector_id, 1, mode))
			DIE("a modeset");
		shown = true;
	}
	drmModeFreeConnector(connector);
	return shown;
}

static atomic_bool waiting, finished;

static void *eager_compositor(void *card)
{
	while (!atomic_load(&finished))
		if (atomic_load(&waiting) && show(card))
			atomic_store(&waiting, false);
	return NULL;
}

/* SET_OUTPUT, as often as the driver's rate limit asks for. */
static void set_output(const struct card *card, uint32_t enabled)
{
	struct drm_hermes_kms_set_output request = {
		.enabled = enabled, .width = enabled ? WIDTH : 0, .height = enabled ? HEIGHT : 0,
		.refresh_hz = enabled ? 60 : 0,
	};

	while (ioctl(card->owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request)) {
		if (errno != EAGAIN)
			DIE("SET_OUTPUT");
		usleep(10000);
	}
}

static int first_frames(int rounds)
{
	struct card card = add_card();
	pthread_t compositor;
	int lost = 0, inactive = 0;

	pthread_create(&compositor, NULL, eager_compositor, &card);
	for (int i = 0; i < rounds; i++) {
		struct drm_hermes_kms_wait_frame wait = { .timeout_ms = 1000 };
		struct drm_hermes_kms_status status;

		if (ioctl(card.owner, DRM_IOCTL_HERMES_KMS_GET_STATUS, &status))
			DIE("GET_STATUS");
		wait.after_sequence = status.frame_sequence;
		atomic_store(&waiting, true);
		set_output(&card, 1);
		if (!ioctl(card.owner, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait))
			inactive += !(wait.status_flags & HERMES_KMS_STATUS_SCANOUT_ACTIVE);
		else if (errno != ETIMEDOUT)
			DIE("WAIT_FRAME");
		while (atomic_load(&waiting))
			usleep(100);
		if (ioctl(card.owner, DRM_IOCTL_HERMES_KMS_GET_STATUS, &status))
			DIE("GET_STATUS");
		lost += !status.framebuffer_id;
		set_output(&card, 0);
		drmModeSetCrtc(card.fd, card.id.crtc_id, 0, 0, 0, NULL, 0, NULL);
	}
	atomic_store(&finished, true);
	pthread_join(compositor, NULL);
	close(card.owner);
	close(card.fd);
	put("enabled", "0");
	rmdir(CARD_DIR);
	printf("%s: %d of %d first frames were lost\n", lost ? "FAIL" : "ok", lost, rounds);
	printf("%s: %d of %d came from an output that read inactive\n", inactive ? "FAIL" : "ok",
	       inactive, rounds);
	return lost + inactive;
}

struct closer {
	int fd;
	useconds_t delay;
};

static void *close_later(void *arg)
{
	struct closer *closer = arg;

	usleep(closer->delay);
	close(closer->fd);
	return NULL;
}

/*
 * Close a compositor at any point of the removal of its card. What it made last
 * goes first, so that is the cursor: a commit that leaves the output on.
 */
static void removals(int rounds)
{
	useconds_t longest = 1000;

	for (int i = 0; i < rounds; i++) {
		struct card card = add_card();
		struct closer closer = { .fd = card.fd };
		uint32_t cursor = make_fb(card.fd, 64, 64, DRM_FORMAT_ARGB8888);
		struct timespec start, end;
		pthread_t thread;
		useconds_t took;

		set_output(&card, 1);
		if (!show(&card) ||
		    drmModeSetPlane(card.fd, card.id.cursor_plane_id, card.id.crtc_id, cursor, 0,
				    10, 10, 64, 64, 0, 0, 64 << 16, 64 << 16))
			DIE("showing a picture");

		closer.delay = (useconds_t)rand() % longest;
		pthread_create(&thread, NULL, close_later, &closer);
		clock_gettime(CLOCK_MONOTONIC, &start);
		put("enabled", "0");
		clock_gettime(CLOCK_MONOTONIC, &end);
		pthread_join(thread, NULL);
		took = (useconds_t)((end.tv_sec - start.tv_sec) * 1000000 +
				    (end.tv_nsec - start.tv_nsec) / 1000);
		if (took > longest && took < 1000000)
			longest = took;
		close(card.owner);
		if (rmdir(CARD_DIR))
			DIE("rmdir " CARD_DIR);
	}
	printf("ok: %d cards were removed under a closing compositor, in up to %u us\n", rounds,
	       longest);
}

int main(void)
{
	int lost;

	setvbuf(stdout, NULL, _IOLBF, 0);
	lost = first_frames(100);
	removals(100);
	return lost ? 1 : 0;
}
