// SPDX-License-Identifier: GPL-2.0
#ifndef HERMES_MODE_H
#define HERMES_MODE_H

#include <stdbool.h>
#include <stdint.h>

static inline bool hermes_parse_digits(const char **cursor, uint32_t *result)
{
	const char *p = *cursor;
	uint32_t value = 0;

	while (*p >= '0' && *p <= '9') {
		unsigned int digit = *p - '0';

		if (value > (UINT32_MAX - digit) / 10)
			return false;
		value = value * 10 + digit;
		p++;
	}
	if (p == *cursor)
		return false;
	*result = value;
	*cursor = p;
	return true;
}

/* WIDTHxHEIGHT@Hz, independent of locale. Round a ratio once to millihertz. */
static inline bool hermes_parse_mode(const char *p, uint32_t *width,
				     uint32_t *height, uint32_t *millihz)
{
	uint32_t hz, part;
	uint64_t rate;

	if (!hermes_parse_digits(&p, width) || !*width || *p++ != 'x' ||
	    !hermes_parse_digits(&p, height) || !*height || *p++ != '@' ||
	    !hermes_parse_digits(&p, &hz) || !hz)
		return false;

	rate = (uint64_t)hz * 1000;
	if (*p == '.') {
		const char *start = ++p;

		if (!hermes_parse_digits(&p, &part) || p - start > 3)
			return false;
		for (int digits = (int)(p - start); digits < 3; digits++)
			part *= 10;
		rate += part;
	} else if (*p == '/') {
		p++;
		if (!hermes_parse_digits(&p, &part) || !part || hz < part)
			return false;
		rate = (rate + part / 2) / part;
	}
	if (*p || rate > UINT32_MAX)
		return false;
	*millihz = (uint32_t)rate;
	return true;
}

#endif
