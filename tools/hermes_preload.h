/* SPDX-License-Identifier: MIT */
/*
 * What the compositor preloads share: taking themselves out of LD_PRELOAD, so
 * that the programs a compositor starts don't load them. Needs _GNU_SOURCE.
 */
#ifndef HERMES_PRELOAD_H
#define HERMES_PRELOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/*
 * Copy LD_PRELOAD value `in` to `out` without the entries naming the library
 * `self` (any directory). Entries are separated by spaces or colons, as ld.so
 * reads them; the result is space separated. Returns true if one was removed.
 */
static inline bool hermes_preload_strip(const char *self, const char *in,
					char *out, size_t size)
{
	size_t self_len = strlen(self);
	size_t used = 0;
	bool removed = false;

	if (!size)
		return false;
	out[0] = '\0';
	while (in && *in) {
		size_t len = strcspn(in, " :");
		const char *slash = memrchr(in, '/', len);
		const char *base = slash ? slash + 1 : in;
		size_t base_len = len - (size_t)(base - in);

		if (len && base_len == self_len && !memcmp(base, self, base_len)) {
			removed = true;
		} else if (len && used + !!used + len < size) {
			if (used)
				out[used++] = ' ';
			memcpy(out + used, in, len);
			used += len;
			out[used] = '\0';
		}
		in += len;
		in += strspn(in, " :");
	}
	return removed;
}

static inline void hermes_preload_leave(const char *self)
{
	const char *v = getenv("LD_PRELOAD");
	char *rest;

	if (!v)
		return;
	rest = malloc(strlen(v) + 1);
	if (!rest)
		return;
	if (hermes_preload_strip(self, v, rest, strlen(v) + 1)) {
		if (*rest)
			setenv("LD_PRELOAD", rest, 1);
		else
			unsetenv("LD_PRELOAD");
	}
	free(rest);
}

#endif
