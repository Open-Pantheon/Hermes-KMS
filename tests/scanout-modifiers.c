// SPDX-License-Identifier: GPL-2.0
// Exercise the two-output profile in vm-configfs-test.sh without a GPU.
// Synthetic layout metadata only. Never display or sample the dumb BO.
//
// Usage: scanout-modifiers CARD OTHER_CARD [strict]
// OTHER_CARD exports the buffer that CARD imports. With strict, CARD has
// strict_modifiers=1 and must refuse what its profile does not list.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static const uint32_t formats[] = {
	DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XRGB2101010, DRM_FORMAT_ABGR2101010, DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_ABGR16161616F, DRM_FORMAT_XBGR16161616F,
};
static const uint64_t layouts[] = {
	DRM_FORMAT_MOD_LINEAR,
	UINT64_C(0x0300000000e08014), /* AR24 and XR24 */
	UINT64_C(0x0300000000608014), /* AB30 */
	UINT64_C(0x0300000000608013), /* unrestricted */
	UINT64_C(0x0300000000608012), /* unlisted passthrough */
};

static bool strict;

static bool allowed(uint32_t format, uint64_t mod)
{
	if (strict && mod == layouts[4])
		return false;
	if (mod == layouts[1])
		return format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888;
	if (mod == layouts[2])
		return format == DRM_FORMAT_ABGR2101010;
	return true;
}

static int check_planes(int fd)
{
	drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
	int primary = 0, cursor = 0;

	CHECK(planes);
	for (uint32_t i = 0; i < planes->count_planes; i++) {
		drmModeObjectProperties *props = drmModeObjectGetProperties(fd,
			planes->planes[i], DRM_MODE_OBJECT_PLANE);
		uint32_t type = UINT32_MAX, id = 0;

		CHECK(props);
		for (uint32_t j = 0; j < props->count_props; j++) {
			drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[j]);
			CHECK(prop);
			if (!strcmp(prop->name, "type"))
				type = props->prop_values[j];
			if (!strcmp(prop->name, "IN_FORMATS"))
				id = props->prop_values[j];
			drmModeFreeProperty(prop);
		}
		drmModeFreeObjectProperties(props);
		CHECK(type == DRM_PLANE_TYPE_PRIMARY || type == DRM_PLANE_TYPE_CURSOR);
		bool is_cursor = type == DRM_PLANE_TYPE_CURSOR;
		if (is_cursor)
			cursor++;
		else
			primary++;
		drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(fd, id);
		CHECK(blob);
		for (size_t f = 0; f < ARRAY_SIZE(formats); f++) {
			for (size_t m = 0; m < ARRAY_SIZE(layouts); m++) {
				drmModeFormatModifierIterator it = {0};
				int found = 0;
				while (drmModeFormatModifierBlobIterNext(blob, &it))
					found += it.fmt == formats[f] && it.mod == layouts[m];
				bool expected = is_cursor ? !f && !m :
					m + 1 < ARRAY_SIZE(layouts) && allowed(formats[f], layouts[m]);
				CHECK(found == expected);
			}
		}
		drmModeFreePropertyBlob(blob);
	}
	drmModeFreePlaneResources(planes);
	CHECK(primary == 2 && cursor == 2);
	return 0;
}

/* The layout that a screen grabber learns from GETFB2. */
static uint64_t reported_layout(int fd, uint32_t fb)
{
	drmModeFB2 *info = drmModeGetFB2(fd, fb);
	uint64_t layout = info && info->flags & DRM_MODE_FB_MODIFIERS ?
		info->modifier : UINT64_MAX;

	drmModeFreeFB2(info);
	return layout;
}

/* A buffer from elsewhere: only a named layout says how to read it. */
static int check_import(int fd, const char *exporter)
{
	uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0}, local, fb;
	uint64_t size, linear[4] = {DRM_FORMAT_MOD_LINEAR};
	int other = open(exporter, O_RDWR | O_CLOEXEC), dmabuf = -1, ret;

	CHECK(other >= 0);
	CHECK(!drmModeCreateDumbBuffer(other, 640, 480, 32, 0, &local, pitches, &size));
	CHECK(!drmPrimeHandleToFD(other, local, DRM_CLOEXEC, &dmabuf));
	CHECK(!drmPrimeFDToHandle(fd, dmabuf, handles));

	CHECK(!drmModeAddFB2WithModifiers(fd, 640, 480, DRM_FORMAT_XRGB8888, handles,
		pitches, offsets, linear, &fb, DRM_MODE_FB_MODIFIERS));
	CHECK(reported_layout(fd, fb) == DRM_FORMAT_MOD_LINEAR);
	CHECK(!drmModeRmFB(fd, fb));

	fb = 0;
	ret = drmModeAddFB2(fd, 640, 480, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb, 0);
	if (strict) {
		CHECK(ret && errno == EINVAL && !fb);
	} else {
		CHECK(!ret);
		CHECK(reported_layout(fd, fb) == DRM_FORMAT_MOD_INVALID);
		CHECK(!drmModeRmFB(fd, fb));
	}
	CHECK(!drmCloseBufferHandle(fd, handles[0]));
	CHECK(!drmModeDestroyDumbBuffer(other, local));
	close(dmabuf);
	close(other);
	return 0;
}

int main(int argc, char **argv)
{
	CHECK(argc == 3 || (argc == 4 && !strcmp(argv[3], "strict")));
	strict = argc == 4;
	int fd = open(argv[1], O_RDWR | O_CLOEXEC);
	CHECK(fd >= 0);
	CHECK(!drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1));
	CHECK(!check_planes(fd));
	uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
	uint64_t size;
	/* Wide enough for the formats with 64 bits per pixel. */
	CHECK(!drmModeCreateDumbBuffer(fd, 640, 480, 64, 0, handles, pitches, &size));
	for (size_t f = 0; f < ARRAY_SIZE(formats); f++) {
		for (size_t m = 0; m < ARRAY_SIZE(layouts); m++) {
			uint64_t modifiers[4] = {layouts[m]};
			uint32_t fb = 0;
			int ret = drmModeAddFB2WithModifiers(fd, 640, 480, formats[f],
				handles, pitches, offsets, modifiers, &fb, DRM_MODE_FB_MODIFIERS);
			if (allowed(formats[f], layouts[m])) {
				CHECK(!ret);
				CHECK(!drmModeRmFB(fd, fb));
			} else {
				CHECK(ret && errno == EINVAL);
			}
		}
	}
	/* The card's own buffers are linear, so naming no layout is fine. */
	uint32_t implicit = 0;
	CHECK(!drmModeAddFB2(fd, 640, 480, DRM_FORMAT_XRGB8888, handles, pitches, offsets,
		&implicit, 0));
	CHECK(reported_layout(fd, implicit) == DRM_FORMAT_MOD_LINEAR);
	CHECK(!drmModeRmFB(fd, implicit));
	CHECK(!drmModeDestroyDumbBuffer(fd, handles[0]));
	CHECK(!check_import(fd, argv[2]));
	close(fd);
	printf("PASS: two primary and two cursor IN_FORMATS blobs, 40 ADDFB2 combinations, imports%s\n",
	       strict ? ", strict" : "");
	return 0;
}
