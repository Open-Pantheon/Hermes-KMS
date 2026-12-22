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
 *
 * The 16161616F entries are not a composition target: Gamescope still picks
 * a 2101010 format for its output. They exist because a compositor derives
 * the client buffer formats it accepts from the primary plane, and Mesa's
 * WSI only offers a Vulkan swapchain format on a surface when the compositor
 * accepts it. Without them, scRGB HDR (R16G16B16A16_SFLOAT with
 * EXTENDED_SRGB_LINEAR, the HDR path of most DX12 games through vkd3d-proton)
 * cannot create a swapchain inside an isolated Gamescope session.
 */
static const u32 hermes_kms_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_ABGR2101010,
	DRM_FORMAT_XBGR16161616F,
	DRM_FORMAT_ABGR16161616F,
};

/*
 * Whether a layout keeps compression metadata in memory planes of its own, on
 * top of an RGB format's single plane. The core describes these formats with
 * one plane, so ADDFB2 refuses the others. drm_fourcc.h defines the planes.
 */
static inline bool hermes_kms_modifier_has_aux_planes(u64 modifier)
{
	/* From GFX12 on, AMD keeps DCC metadata out of the buffer's planes. */
	if (IS_AMD_FMT_MOD(modifier))
		return AMD_FMT_MOD_GET(DCC, modifier) &&
		       AMD_FMT_MOD_GET(TILE_VERSION, modifier) <=
			       AMD_FMT_MOD_TILE_VER_GFX11;

	switch (modifier) {
	case I915_FORMAT_MOD_Y_TILED_CCS:
	case I915_FORMAT_MOD_Yf_TILED_CCS:
	case I915_FORMAT_MOD_Y_TILED_GEN12_RC_CCS:
	case I915_FORMAT_MOD_Y_TILED_GEN12_MC_CCS:
	case I915_FORMAT_MOD_Y_TILED_GEN12_RC_CCS_CC:
	case I915_FORMAT_MOD_4_TILED_DG2_RC_CCS_CC:
	case I915_FORMAT_MOD_4_TILED_MTL_RC_CCS:
	case I915_FORMAT_MOD_4_TILED_MTL_MC_CCS:
	case I915_FORMAT_MOD_4_TILED_MTL_RC_CCS_CC:
		return true;
	default:
		return false;
	}
}

/* Whether a card can offer this layout beside linear, which it always does. */
static inline bool hermes_kms_modifier_listable(u64 modifier)
{
	return modifier != DRM_FORMAT_MOD_INVALID &&
	       !hermes_kms_modifier_has_aux_planes(modifier);
}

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
