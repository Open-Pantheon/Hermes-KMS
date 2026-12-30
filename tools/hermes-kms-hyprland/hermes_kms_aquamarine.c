// SPDX-License-Identifier: MIT
/*
 * hermes-kms-aquamarine: let Hyprland show its desktop on a Hermes-KMS output
 * without a CPU copy.
 *
 * Aquamarine, Hyprland's backend library, draws every output on the main GPU.
 * For an output of another card it then blits the frame with that card's own
 * renderer. A Hermes-KMS card has none, so no frame ever reaches it.
 *
 * Aquamarine also has a path for display-only cards: the buffer drawn on the
 * main GPU goes to the card as it is, by dma-buf. That is what a Hermes-KMS
 * card needs, and what makes capture free of copies. Aquamarine takes it only
 * for cards whose DRM driver is called "evdi". Preloaded into Hyprland
 * (LD_PRELOAD), this library gives it that answer for Hermes-KMS cards:
 *
 *  - drmGetVersion(): when Aquamarine asks, a Hermes-KMS card's driver name is
 *    "evdi". Every other caller sees the real name, Hyprland, Mesa and libdrm
 *    included, and so does Aquamarine for every other card.
 *
 * If the card refuses a buffer, or Aquamarine decides not to offer it,
 * Aquamarine goes on by copying each frame through system memory. The picture
 * is right, but capture is no longer free of copies, and nothing would tell the
 * user. So this library watches two more calls and says so on stderr:
 *
 *  - drmModeAddFB2WithModifiers() and drmModeAddFB2(): remembers why the card
 *    refused a buffer.
 *  - drmModeCreateDumbBuffer(): Aquamarine allocates these on a display-only
 *    card just for that copy.
 *
 * Neither changes what the call does.
 *
 * After a crash, start-hyprland starts Hyprland again with --safe-mode. There
 * this library does nothing, so a crash in the display-only path can't keep
 * the desktop from coming back.
 *
 * Environment:
 *  HERMES_KMS_AQUAMARINE_DEBUG=1                  log each card it answers for
 *  HERMES_KMS_AQUAMARINE_CALLER=libaquamarine     only calls from an object whose
 *                                                 path contains this (tests only)
 *
 * The launcher passes LD_PRELOAD through programs that start Hyprland, such as
 * start-hyprland. Once loaded into a process that uses Aquamarine, the library
 * takes itself out of LD_PRELOAD, so what Hyprland starts does not load it.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../hermes_preload.h"

#define HKA_LIBRARY "libhermes-kms-aquamarine.so"
#define HKA_EXPORT __attribute__((visibility("default")))
#define HKA_MAX_CARDS 32

/* What this library's callers see for a Hermes-KMS card. */
static const char hka_real_name[] = "hermes-kms";
static const char hka_name[] = "evdi";
_Static_assert(sizeof(hka_name) <= sizeof(hka_real_name),
	       "the name is replaced in place");

static pthread_mutex_t hka_lock = PTHREAD_MUTEX_INITIALIZER;

/* Per card: the last buffer it refused, and whether the copy was reported. */
static struct hka_card {
	dev_t rdev;
	bool reported;
	bool refused;
	uint32_t format;
	uint64_t modifier;
	bool explicit_modifier;
	unsigned int planes;
	int error;
} hka_cards[HKA_MAX_CARDS];

static void hka_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hka_say(const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	/* One write, so that lines of several threads don't mix. */
	fprintf(stderr, "hermes-kms-aquamarine: %s\n", line);
}

static bool hka_off;

static bool hka_debug(void)
{
	const char *v = getenv("HERMES_KMS_AQUAMARINE_DEBUG");

	return v && *v && strcmp(v, "0") != 0;
}

/* --- Whom to answer --------------------------------------------------------- */

static const char *hka_caller(void)
{
	const char *v = getenv("HERMES_KMS_AQUAMARINE_CALLER");

	return v && *v ? v : "libaquamarine";
}

static bool hka_called_by_aquamarine(const void *address)
{
	Dl_info info;

	return !hka_off && address && dladdr(address, &info) && info.dli_fname &&
	       strstr(info.dli_fname, hka_caller());
}

static int hka_find_aquamarine(struct dl_phdr_info *info, size_t size, void *found)
{
	(void)size;
	if (info->dlpi_name && strstr(info->dlpi_name, hka_caller()))
		*(bool *)found = true;
	return *(bool *)found;
}

static bool hka_safe_mode(void)
{
	static const char option[] = "--safe-mode";
	char args[4096];
	ssize_t size;
	int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return false;
	size = read(fd, args, sizeof(args));
	close(fd);
	return size > 0 && memmem(args, (size_t)size, option, sizeof(option));
}

__attribute__((constructor)) static void hka_start(void)
{
	bool found = false;

	dl_iterate_phdr(hka_find_aquamarine, &found);
	if (!found)
		return;
	hermes_preload_leave(HKA_LIBRARY);
	hka_off = hka_safe_mode();
	if (hka_off)
		hka_say("Hyprland is in safe mode: Hermes-KMS displays stay without a picture");
}

/* --- The driver's name ------------------------------------------------------- */

typedef drmVersionPtr (*hka_get_version_fn)(int);

static drmVersionPtr hka_real_version(int fd)
{
	static hka_get_version_fn real;

	if (!real)
		real = (hka_get_version_fn)dlsym(RTLD_NEXT, "drmGetVersion");
	return real ? real(fd) : NULL;
}

static bool hka_is_hermes(const drmVersion *version)
{
	return version && version->name && !strcmp(version->name, hka_real_name);
}

HKA_EXPORT drmVersionPtr drmGetVersion(int fd)
{
	const void *caller = __builtin_return_address(0);
	drmVersionPtr version = hka_real_version(fd);

	if (!hka_is_hermes(version) || !hka_called_by_aquamarine(caller))
		return version;

	memcpy(version->name, hka_name, sizeof(hka_name));
	version->name_len = sizeof(hka_name) - 1;
	if (hka_debug())
		hka_say("fd %d is a Hermes-KMS card: display-only for Aquamarine", fd);
	return version;
}

/* --- Whether frames still arrive without a copy ------------------------------ */

/* This card's record, or NULL. Takes the lock when it finds one. */
static struct hka_card *hka_card_lock(int fd)
{
	drmVersionPtr version = hka_real_version(fd);
	bool hermes = hka_is_hermes(version);
	struct stat st;

	drmFreeVersion(version);
	if (!hermes || fstat(fd, &st))
		return NULL;

	pthread_mutex_lock(&hka_lock);
	for (int i = 0; i < HKA_MAX_CARDS; i++) {
		if (!hka_cards[i].rdev)
			hka_cards[i].rdev = st.st_rdev;
		if (hka_cards[i].rdev == st.st_rdev)
			return &hka_cards[i];
	}
	pthread_mutex_unlock(&hka_lock);
	return NULL;
}

static void hka_refused(int fd, uint32_t format, const uint32_t handles[4],
			const uint64_t *modifier, int error)
{
	struct hka_card *card = hka_card_lock(fd);

	if (!card)
		return;
	card->refused = true;
	card->format = format;
	card->explicit_modifier = modifier;
	card->modifier = modifier ? *modifier : 0;
	card->planes = 0;
	while (card->planes < 4 && handles[card->planes])
		card->planes++;
	card->error = error;
	pthread_mutex_unlock(&hka_lock);
}

typedef int (*hka_add_fb2_mod_fn)(int, uint32_t, uint32_t, uint32_t, const uint32_t[4],
				  const uint32_t[4], const uint32_t[4], const uint64_t[4],
				  uint32_t *, uint32_t);

HKA_EXPORT int drmModeAddFB2WithModifiers(int fd, uint32_t width, uint32_t height,
					  uint32_t format, const uint32_t handles[4],
					  const uint32_t pitches[4], const uint32_t offsets[4],
					  const uint64_t modifier[4], uint32_t *id,
					  uint32_t flags)
{
	static hka_add_fb2_mod_fn real;
	const void *caller = __builtin_return_address(0);
	int ret, error;

	if (!real)
		real = (hka_add_fb2_mod_fn)dlsym(RTLD_NEXT, "drmModeAddFB2WithModifiers");
	if (!real)
		return -ENOSYS;
	ret = real(fd, width, height, format, handles, pitches, offsets, modifier, id, flags);
	error = errno;
	if (ret && hka_called_by_aquamarine(caller))
		hka_refused(fd, format, handles,
			    (flags & DRM_MODE_FB_MODIFIERS) && modifier ? modifier : NULL, error);
	errno = error;
	return ret;
}

typedef int (*hka_add_fb2_fn)(int, uint32_t, uint32_t, uint32_t, const uint32_t[4],
			      const uint32_t[4], const uint32_t[4], uint32_t *, uint32_t);

HKA_EXPORT int drmModeAddFB2(int fd, uint32_t width, uint32_t height, uint32_t format,
			     const uint32_t handles[4], const uint32_t pitches[4],
			     const uint32_t offsets[4], uint32_t *id, uint32_t flags)
{
	static hka_add_fb2_fn real;
	const void *caller = __builtin_return_address(0);
	int ret, error;

	if (!real)
		real = (hka_add_fb2_fn)dlsym(RTLD_NEXT, "drmModeAddFB2");
	if (!real)
		return -ENOSYS;
	ret = real(fd, width, height, format, handles, pitches, offsets, id, flags);
	error = errno;
	if (ret && hka_called_by_aquamarine(caller))
		hka_refused(fd, format, handles, NULL, error);
	errno = error;
	return ret;
}

static void hka_report_copy(int fd)
{
	struct hka_card *card = hka_card_lock(fd), seen;
	char why[256], layout[64], *node;

	if (!card)
		return;
	seen = *card;
	card->reported = true;
	pthread_mutex_unlock(&hka_lock);
	if (seen.reported)
		return;

	if (seen.refused) {
		if (seen.explicit_modifier)
			snprintf(layout, sizeof(layout), "modifier 0x%016" PRIx64, seen.modifier);
		else
			snprintf(layout, sizeof(layout), "no modifier");
		snprintf(why, sizeof(why), "the card refused the GPU's buffer (%.4s, %s, %u plane%s: %s)",
			 (const char *)&seen.format, layout, seen.planes,
			 seen.planes == 1 ? "" : "s", strerror(seen.error));
	} else {
		snprintf(why, sizeof(why), "Aquamarine did not offer the GPU's buffer, whose layout the card doesn't list");
	}
	node = drmGetDeviceNameFromFd2(fd);
	hka_say("%s: frames are now copied through system memory, not zero-copy: %s. "
		"See \"When the copy comes back\" in Hermes-KMS's docs/compositors.md",
		node ? node : "Hermes-KMS card", why);
	free(node);
}

typedef int (*hka_create_dumb_fn)(int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *,
				  uint32_t *, uint64_t *);

HKA_EXPORT int drmModeCreateDumbBuffer(int fd, uint32_t width, uint32_t height, uint32_t bpp,
				       uint32_t flags, uint32_t *handle, uint32_t *pitch,
				       uint64_t *size)
{
	static hka_create_dumb_fn real;
	const void *caller = __builtin_return_address(0);
	int ret, error;

	if (!real)
		real = (hka_create_dumb_fn)dlsym(RTLD_NEXT, "drmModeCreateDumbBuffer");
	if (!real)
		return -ENOSYS;
	ret = real(fd, width, height, bpp, flags, handle, pitch, size);
	error = errno;
	if (!ret && hka_called_by_aquamarine(caller))
		hka_report_copy(fd);
	errno = error;
	return ret;
}
