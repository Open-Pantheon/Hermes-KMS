// SPDX-License-Identifier: MIT
/*
 * Unit test for the Aquamarine preload, with stand-ins for libdrm and for
 * libaquamarine. One source, three objects (see `make check-hyprland-helper`):
 *
 *  - STAND_IN_DRM: answers for libdrm. /dev/null plays a Hermes-KMS card,
 *    /dev/full another one, and any other node a GPU.
 *  - STAND_IN_CALLER: built as libaquamarine-stand-in.so, so its calls come
 *    from an object the preload takes for Aquamarine.
 *  - neither: the test itself, whose calls are anyone else's.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#if defined(STAND_IN_DRM)

int stand_in_refuse; /* errno for ADDFB2, 0 accepts */

drmVersionPtr drmGetVersion(int fd)
{
	drmVersionPtr version;
	struct stat st;
	bool hermes;

	if (fstat(fd, &st))
		return NULL;
	hermes = S_ISCHR(st.st_mode) && major(st.st_rdev) == 1 &&
		 (minor(st.st_rdev) == 3 || minor(st.st_rdev) == 7);
	version = calloc(1, sizeof(*version));
	version->name = strdup(hermes ? "hermes-kms" : "amdgpu");
	version->name_len = (int)strlen(version->name);
	return version;
}

void drmFreeVersion(drmVersionPtr version)
{
	if (version)
		free(version->name);
	free(version);
}

char *drmGetDeviceNameFromFd2(int fd)
{
	char link[64], path[64];
	ssize_t len;

	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	len = readlink(link, path, sizeof(path) - 1);
	return len < 0 ? NULL : strndup(path, (size_t)len);
}

int drmModeAddFB2WithModifiers(int fd, uint32_t width, uint32_t height, uint32_t format,
			       const uint32_t handles[4], const uint32_t pitches[4],
			       const uint32_t offsets[4], const uint64_t modifier[4],
			       uint32_t *id, uint32_t flags)
{
	(void)fd; (void)width; (void)height; (void)format; (void)handles;
	(void)pitches; (void)offsets; (void)modifier; (void)flags;
	*id = 7;
	errno = stand_in_refuse;
	return stand_in_refuse ? -stand_in_refuse : 0;
}

int drmModeAddFB2(int fd, uint32_t width, uint32_t height, uint32_t format,
		  const uint32_t handles[4], const uint32_t pitches[4],
		  const uint32_t offsets[4], uint32_t *id, uint32_t flags)
{
	return drmModeAddFB2WithModifiers(fd, width, height, format, handles, pitches,
					  offsets, NULL, id, flags);
}

int drmModeCreateDumbBuffer(int fd, uint32_t width, uint32_t height, uint32_t bpp,
			    uint32_t flags, uint32_t *handle, uint32_t *pitch, uint64_t *size)
{
	(void)fd; (void)flags;
	*handle = 9;
	*pitch = width * bpp / 8;
	*size = (uint64_t)*pitch * height;
	return 0;
}

#elif defined(STAND_IN_CALLER)

/* volatile: these must stay calls from this object, not become jumps. */
drmVersionPtr aq_version(int fd)
{
	drmVersionPtr volatile version = drmGetVersion(fd);
	return version;
}

int aq_add_fb(int fd, const uint64_t *modifier, unsigned int planes)
{
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 }, id = 0;
	uint64_t modifiers[4] = { 0 };
	volatile int ret;

	for (unsigned int i = 0; i < planes; i++) {
		handles[i] = 1;
		modifiers[i] = modifier ? *modifier : 0;
	}
	if (modifier)
		ret = drmModeAddFB2WithModifiers(fd, 64, 64, DRM_FORMAT_XRGB8888, handles, pitches,
						 offsets, modifiers, &id, DRM_MODE_FB_MODIFIERS);
	else
		ret = drmModeAddFB2(fd, 64, 64, DRM_FORMAT_XRGB8888, handles, pitches, offsets,
				    &id, 0);
	return ret;
}

int aq_create_dumb(int fd)
{
	uint32_t handle, pitch;
	uint64_t size;
	volatile int ret = drmModeCreateDumbBuffer(fd, 64, 64, 32, 0, &handle, &pitch, &size);

	return ret || handle != 9 || pitch != 256 || size != 16384;
}

#else

extern int stand_in_refuse;
drmVersionPtr aq_version(int fd);
int aq_add_fb(int fd, const uint64_t *modifier, unsigned int planes);
int aq_create_dumb(int fd);

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stdout, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static bool named(drmVersionPtr version, const char *name)
{
	bool same = version && !strcmp(version->name, name) &&
		    version->name_len == (int)strlen(name);

	drmFreeVersion(version);
	return same;
}

/* What the library printed since the last call. */
static const char *said(int log)
{
	static char text[2048];
	ssize_t size;

	fflush(stderr);
	size = read(log, text, sizeof(text) - 1);
	text[size > 0 ? size : 0] = '\0';
	return text;
}

int main(int argc, char **argv)
{
	const uint64_t tiled = UINT64_C(0x0300000000606014);
	bool safe_mode = argc > 1 && !strcmp(argv[1], "--safe-mode");
	int hermes = open("/dev/null", O_RDWR), other = open("/dev/full", O_RDWR);
	int gpu = open("/dev/zero", O_RDWR);
	char path[] = "/tmp/hka-test-XXXXXX";
	int log = mkstemp(path);
	const char *text;

	if (hermes < 0 || other < 0 || gpu < 0 || log < 0)
		return 2;
	/* Reads and writes of the same file, each with its own position. */
	if (dup2(open(path, O_WRONLY | O_APPEND), STDERR_FILENO) < 0 || unlink(path))
		return 2;

	/* This process uses Aquamarine, so its children must not load the preload. */
	CHECK(!getenv("LD_PRELOAD") || !strstr(getenv("LD_PRELOAD"), "libhermes-kms-aquamarine.so"));

	if (safe_mode) {
		CHECK(named(aq_version(hermes), "hermes-kms"));
		CHECK(!aq_create_dumb(hermes));
		CHECK(!*said(log));
		if (!failures)
			puts("hermes-kms-aquamarine: inert in safe mode");
		return failures ? 1 : 0;
	}

	/* Only Aquamarine, and only for Hermes-KMS cards. */
	CHECK(named(aq_version(hermes), "evdi"));
	CHECK(named(aq_version(gpu), "amdgpu"));
	CHECK(named(drmGetVersion(hermes), "hermes-kms"));
	CHECK(!aq_version(-1));

	/* Accepted buffers, and another card's copies, are nobody's business. */
	CHECK(!aq_add_fb(hermes, &tiled, 1));
	CHECK(!aq_create_dumb(gpu));
	CHECK(!*said(log));

	/* A refusal by itself is no news: Aquamarine may only be trying. */
	stand_in_refuse = EINVAL;
	CHECK(aq_add_fb(hermes, &tiled, 2) == -EINVAL && errno == EINVAL);
	CHECK(!*said(log));
	/* The copy is, with the reason, once. */
	CHECK(!aq_create_dumb(hermes));
	text = said(log);
	CHECK(strstr(text, "/dev/null: frames are now copied") != NULL);
	CHECK(strstr(text, "XR24, modifier 0x0300000000606014, 2 planes: Invalid argument") != NULL);
	CHECK(!aq_create_dumb(hermes));
	CHECK(!*said(log));

	/* Another card has a report of its own, and an implicit layout. */
	CHECK(aq_add_fb(other, NULL, 1) == -EINVAL);
	CHECK(!aq_create_dumb(other));
	text = said(log);
	CHECK(strstr(text, "/dev/full: ") && strstr(text, "XR24, no modifier, 1 plane: "));

	if (failures)
		return 1;
	puts("hermes-kms-aquamarine: all tests passed");
	return 0;
}

#endif
