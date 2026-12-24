// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HDR that is left on when an output becomes an SDR monitor.
 *
 * A compositor that turned HDR on learns that the next client asked for SDR
 * from a hotplug event, and by then the output already refuses HDR. Until it has
 * read the new EDID it goes on flipping, and one that died left the connector as
 * it was, for a successor that may not know about HDR at all. None of them asks
 * for HDR, so their commits must work: above all those that turn the output off,
 * which the kernel makes by itself when a framebuffer on screen goes away.
 *
 * Needs a free Hermes-KMS card that offers HDR: run it from
 * scripts/vm-hdr-leftover-test.sh.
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
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

#define WIDTH 1280
#define HEIGHT 720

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
		fprintf(stderr, "hdr-leftover: %s: %s\n", what, strerror(errno)); \
		exit(1);                                                   \
	} while (0)

static int card = -1, owner = -1;
static struct drm_hermes_kms_identity id;

static uint32_t property(uint32_t object, uint32_t type, const char *name, uint64_t *value)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(card, object, type);
	uint32_t found = 0;

	for (uint32_t i = 0; props && i < props->count_props; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(card, props->props[i]);

		if (prop && !strcmp(prop->name, name)) {
			found = prop->prop_id;
			if (value)
				*value = props->prop_values[i];
		}
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	if (!found)
		DIE(name);
	return found;
}

static uint64_t connector_value(const char *name)
{
	uint64_t value = 0;

	property(id.connector_id, DRM_MODE_OBJECT_CONNECTOR, name, &value);
	return value;
}

static void open_card(void)
{
	for (int i = 0; i < 64 && card < 0; i++) {
		drmVersionPtr version;
		char path[64], *render;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		if (version && !strcmp(version->name, "hermes-kms")) {
			card = fd;
			render = drmGetRenderDeviceNameFromFd(fd);
			owner = render ? open(render, O_RDWR | O_CLOEXEC) : -1;
			free(render);
		} else {
			close(fd);
		}
		drmFreeVersion(version);
	}
	if (card < 0 || owner < 0)
		DIE("no Hermes-KMS card with a render node");
	if (drmSetClientCap(card, DRM_CLIENT_CAP_ATOMIC, 1))
		DIE("atomic");
}

static void connect_output(uint32_t flags)
{
	struct drm_hermes_kms_set_output request = {
		.enabled = 1, .width = WIDTH, .height = HEIGHT, .refresh_hz = 60, .flags = flags,
	};

	if (ioctl(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request) ||
	    ioctl(owner, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &id))
		DIE("connecting the output");
}

static uint32_t make_fb(void)
{
	struct drm_mode_create_dumb create = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 }, fb;

	if (drmIoctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		DIE("a buffer");
	handles[0] = create.handle;
	pitches[0] = create.pitch;
	if (drmModeAddFB2(card, WIDTH, HEIGHT, DRM_FORMAT_XRGB8888, handles, pitches, offsets,
			  &fb, 0))
		DIE("a framebuffer");
	return fb;
}

struct change {
	uint32_t object, type;
	const char *name;
	uint64_t value;
};

/* Commit the changes, up to one without a name; 0 or the error. */
static int commit(uint32_t flags, const struct change *changes)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int ret;

	for (; changes->name; changes++)
		drmModeAtomicAddProperty(req, changes->object,
					 property(changes->object, changes->type, changes->name,
						  NULL),
					 changes->value);
	ret = drmModeAtomicCommit(card, req, flags, NULL) ? errno : 0;
	drmModeAtomicFree(req);
	return ret;
}

#define CONNECTOR(name, value) { id.connector_id, DRM_MODE_OBJECT_CONNECTOR, name, value }
#define CRTC(name, value) { id.crtc_id, DRM_MODE_OBJECT_CRTC, name, value }
#define PLANE(name, value) { id.plane_id, DRM_MODE_OBJECT_PLANE, name, value }
#define COMMIT(flags, ...) commit(flags, (struct change[]){ __VA_ARGS__, { 0 } })

/* An HDR monitor, showing fb in HDR10. */
static void show_hdr(uint32_t fb)
{
	struct hdr_output_metadata hdr = { .hdmi_metadata_type1 = { .eotf = 2, .max_cll = 1000 } };
	uint32_t mode_blob = 0, hdr_blob = 0;
	drmModeModeInfo mode = { 0 };
	drmModeConnector *connector;

	connect_output(0);
	connector = drmModeGetConnector(card, id.connector_id);
	for (int i = 0; connector && i < connector->count_modes; i++)
		if (connector->modes[i].type & DRM_MODE_TYPE_PREFERRED)
			mode = connector->modes[i];
	drmModeFreeConnector(connector);
	drmModeCreatePropertyBlob(card, &mode, sizeof(mode), &mode_blob);
	drmModeCreatePropertyBlob(card, &hdr, sizeof(hdr), &hdr_blob);
	errno = COMMIT(DRM_MODE_ATOMIC_ALLOW_MODESET,
		       CONNECTOR("CRTC_ID", id.crtc_id),
		       CONNECTOR("Colorspace", HERMES_KMS_COLORSPACE_BT2020_RGB),
		       CONNECTOR("HDR_OUTPUT_METADATA", hdr_blob),
		       CRTC("MODE_ID", mode_blob), CRTC("ACTIVE", 1),
		       PLANE("CRTC_ID", id.crtc_id), PLANE("FB_ID", fb),
		       PLANE("SRC_W", (uint64_t)WIDTH << 16),
		       PLANE("SRC_H", (uint64_t)HEIGHT << 16),
		       PLANE("CRTC_W", WIDTH), PLANE("CRTC_H", HEIGHT));
	if (errno)
		DIE("turning HDR on");
	drmModeDestroyPropertyBlob(card, mode_blob);
	drmModeDestroyPropertyBlob(card, hdr_blob);
}

/* The same, and then the output is an SDR monitor. */
static void leave_hdr_on(uint32_t fb)
{
	show_hdr(fb);
	connect_output(HERMES_KMS_SET_OUTPUT_SDR_ONLY);
	drmModeFreeConnector(drmModeGetConnector(card, id.connector_id));
	if (connector_value("Colorspace") != HERMES_KMS_COLORSPACE_BT2020_RGB)
		DIE("the connector did not keep its colorspace");
}

int main(void)
{
	struct hdr_output_metadata pq = { .hdmi_metadata_type1 = { .eotf = 2, .max_cll = 400 } };
	uint32_t fb[2], blob = 0;
	int ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	open_card();
	fb[0] = make_fb();
	fb[1] = make_fb();

	leave_hdr_on(fb[0]);
	ret = COMMIT(0, PLANE("FB_ID", fb[1]));
	CHECK(!ret, "a flip that says nothing about color (%s)", strerror(ret));
	ret = COMMIT(DRM_MODE_ATOMIC_ALLOW_MODESET, CRTC("ACTIVE", 0));
	CHECK(!ret, "display power off (%s)", strerror(ret));
	ret = COMMIT(DRM_MODE_ATOMIC_ALLOW_MODESET, CRTC("ACTIVE", 1));
	CHECK(!ret, "display power on again (%s)", strerror(ret));

	/* Asking for HDR is still refused, also when it is on already. */
	drmModeCreatePropertyBlob(card, &pq, sizeof(pq), &blob);
	ret = COMMIT(0, CONNECTOR("HDR_OUTPUT_METADATA", blob));
	CHECK(ret == EINVAL, "other HDR metadata is refused (%s)", strerror(ret));

	/* One property at a time is all that the older calls can do. */
	ret = COMMIT(0, CONNECTOR("HDR_OUTPUT_METADATA", 0));
	CHECK(!ret, "taking the metadata away (%s)", strerror(ret));
	ret = COMMIT(0, CONNECTOR("Colorspace", 0));
	CHECK(!ret, "taking the colorspace away (%s)", strerror(ret));
	ret = COMMIT(0, CONNECTOR("Colorspace", HERMES_KMS_COLORSPACE_BT2020_RGB));
	CHECK(ret == EINVAL, "BT2020 is refused after that (%s)", strerror(ret));
	ret = COMMIT(0, CONNECTOR("Colorspace", HERMES_KMS_COLORSPACE_BT2020_RGB),
		     CONNECTOR("HDR_OUTPUT_METADATA", blob));
	CHECK(ret == EINVAL, "HDR10 is refused after that (%s)", strerror(ret));

	/* The kernel turns off what shows a removed framebuffer. */
	leave_hdr_on(fb[0]);
	ret = drmModeRmFB(card, fb[0]) ? errno : 0;
	CHECK(!ret, "removing the framebuffer on screen (%s)", strerror(ret));
	CHECK(!connector_value("CRTC_ID"), "which turns the output off");

	/*
	 * On an HDR monitor, PQ without BT.2020 is refused. A compositor on its way
	 * out may leave just that, and must still get the output off.
	 */
	fb[0] = make_fb();
	show_hdr(fb[0]);
	ret = COMMIT(0, CONNECTOR("Colorspace", 0));
	CHECK(ret == EINVAL, "PQ without BT2020 is refused on screen (%s)", strerror(ret));
	ret = COMMIT(DRM_MODE_ATOMIC_ALLOW_MODESET, CONNECTOR("Colorspace", 0), CRTC("ACTIVE", 0));
	CHECK(!ret, "power off that takes only the colorspace away (%s)", strerror(ret));
	ret = COMMIT(DRM_MODE_ATOMIC_ALLOW_MODESET, CRTC("ACTIVE", 1));
	CHECK(!ret, "power on by one that knows nothing about HDR (%s)", strerror(ret));
	show_hdr(fb[0]);
	ret = COMMIT(DRM_MODE_ATOMIC_ALLOW_MODESET, CONNECTOR("Colorspace", 0),
		     CONNECTOR("CRTC_ID", 0), CRTC("ACTIVE", 0), CRTC("MODE_ID", 0),
		     PLANE("CRTC_ID", 0), PLANE("FB_ID", 0));
	CHECK(!ret, "output off that takes only the colorspace away (%s)", strerror(ret));

	drmModeRmFB(card, fb[0]);
	drmModeRmFB(card, fb[1]);
	close(owner);
	close(card);
	printf("%s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
