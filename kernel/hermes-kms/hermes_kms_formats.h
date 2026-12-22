/* SPDX-License-Identifier: GPL-2.0 */
#ifndef HERMES_KMS_FORMATS_H
#define HERMES_KMS_FORMATS_H

#include <drm/drm_fourcc.h>

/*
 * Scanout formats offered to the compositor. The driver stores no pixels and
 * reports the fourcc verbatim through ACQUIRE_FRAME, so the list only has to
 * cover what a compositor might reasonably compose into and an encoder might
 * import.
 *
 * The 2101010 entries make ten-bit-per-channel composition possible, which is
 * the prerequisite for wide gamut and HDR. The EDID defaults to ten bits per
 * primary when it advertises HDR, and eight bits for SDR-only cards.
 */
static const u32 hermes_kms_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_ABGR2101010,
};

static inline u8 hermes_kms_format_bit(u32 format)
{
	unsigned int i;

	BUILD_BUG_ON(ARRAY_SIZE(hermes_kms_formats) > 8);
	for (i = 0; i < ARRAY_SIZE(hermes_kms_formats); i++)
		if (hermes_kms_formats[i] == format)
			return BIT(i);
	return 0;
}

#endif
