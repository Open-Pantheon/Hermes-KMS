// SPDX-License-Identifier: GPL-2.0
/*
 * Planes: the primary plane, with the formats and modifiers a compositor
 * composes into, and the cursor plane.
 */

#include "hermes_kms_drv.h"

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

/* The cursor plane only needs the standard alpha cursor format. */
static const u32 hermes_kms_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

enum drm_mode_status
hermes_kms_plane_mode_valid(const struct hermes_kms_display_config *display,
			    const struct drm_display_mode *mode)
{
	if (mode->hdisplay < display->min_width ||
	    mode->vdisplay < display->min_height)
		return MODE_BAD;

	if (mode->hdisplay > display->max_width ||
	    mode->vdisplay > display->max_height)
		return MODE_VIRTUAL_X;

	if (drm_mode_vrefresh(mode) > display->max_refresh_hz)
		return MODE_CLOCK_HIGH;

	return MODE_OK;
}

static int hermes_kms_plane_atomic_check(struct drm_plane *plane,
					 struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	int ret;

	if (!new_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);

	ret = drm_atomic_helper_check_plane_state(new_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, true);
	if (ret)
		return ret;

	/*
	 * A commit may disable the CRTC and leave the primary plane on it; the
	 * plane is then invisible and the CRTC state carries no mode to check.
	 */
	if (new_state->fb && crtc_state->enable) {
		enum drm_mode_status status =
			hermes_kms_plane_mode_valid(
				&to_hermes_kms(plane->dev)->display,
				&crtc_state->mode);

		if (status != MODE_OK)
			return -EINVAL;
	}

	return 0;
}

/*
 * The virtual planes have no hardware registers to program. Their coherent
 * framebuffer/cursor snapshots are latched together from the completed atomic
 * state in the CRTC's atomic_flush callback. drm_atomic_helper_commit_planes()
 * still invokes the plane update hook for every active plane, so provide an
 * explicit no-op instead of leaving a callable helper slot NULL.
 */
static void hermes_kms_plane_atomic_noop(struct drm_plane *plane,
					 struct drm_atomic_commit *state)
{
	(void)plane;
	(void)state;
}

static const struct drm_plane_helper_funcs hermes_kms_plane_helper_funcs = {
	.atomic_check = hermes_kms_plane_atomic_check,
	.atomic_update = hermes_kms_plane_atomic_noop,
	.atomic_disable = hermes_kms_plane_atomic_noop,
};

/*
 * Hermes-KMS latches the scanout framebuffer, holds a reference and hands the
 * very same buffer to the capture consumer; it never samples a pixel. Every
 * layout the compositor's render GPU can produce is therefore acceptable, and
 * ACQUIRE_FRAME preserves explicit modifiers. Implicit imports are reported
 * as DRM_FORMAT_MOD_INVALID, since their actual layout is unknown.
 *
 * Without this hook the DRM core falls back to the plane's modifier list, and
 * a plane initialised with no list gets the core default of
 * DRM_FORMAT_MOD_LINEAR alone. That rejects a tiled/compressed scanout at
 * atomic check time (drm_atomic_plane_check -> drm_plane_has_format) and costs
 * the compositor a detiled render target for no reason.
 *
 * The plane's format list is checked by drm_plane_has_format() before this
 * hook runs, and create_in_format_blob() only ever asks about listed
 * modifiers, so accepting unconditionally is correct for both callers.
 */
static bool hermes_kms_plane_format_mod_supported(struct drm_plane *plane,
						  u32 format, u64 modifier)
{
	return true;
}

static const struct drm_plane_funcs hermes_kms_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
#if HERMES_KMS_HAVE_DRM_PLANE_ATOMIC_CREATE_STATE
	.atomic_create_state = drm_atomic_helper_plane_create_state,
#else
	.reset = drm_atomic_helper_plane_reset,
#endif
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
	.format_mod_supported = hermes_kms_plane_format_mod_supported,
};

/*
 * Cursor plane. Exposing a cursor plane lets the compositor (KWin/GNOME) move
 * the pointer without recompositing the whole output every frame, which keeps
 * the captured primary framebuffer stable on cursor-only motion. The capture
 * consumer can detect the cursor plane separately and render it client-side,
 * so the cursor does not need to be blended into the captured primary plane.
 */
static int hermes_kms_cursor_atomic_check(struct drm_plane *plane,
					  struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;

	if (!new_state->crtc)
		return 0;
	if (new_state->fb &&
	    (new_state->fb->width > plane->dev->mode_config.cursor_width ||
	     new_state->fb->height > plane->dev->mode_config.cursor_height))
		return -EINVAL;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);

	/* Cursor may sit partly off-screen; the helper clips it without scaling. */
	return drm_atomic_helper_check_plane_state(new_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   true, true);
}

static const struct drm_plane_helper_funcs hermes_kms_cursor_helper_funcs = {
	.atomic_check = hermes_kms_cursor_atomic_check,
	.atomic_update = hermes_kms_plane_atomic_noop,
	.atomic_disable = hermes_kms_plane_atomic_noop,
};

/*
 * The cursor plane deliberately keeps the core's linear-only modifier list and
 * no pass-through hook. Its image is published as a separate ARGB8888 capture
 * stream that consumers are documented to composite themselves, frequently on
 * the CPU, so a tiled cursor buffer would move detiling work to every consumer
 * to save the compositor nothing measurable.
 */
static const struct drm_plane_funcs hermes_kms_cursor_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
#if HERMES_KMS_HAVE_DRM_PLANE_ATOMIC_CREATE_STATE
	.atomic_create_state = drm_atomic_helper_plane_create_state,
#else
	.reset = drm_atomic_helper_plane_reset,
#endif
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

/* Create the output's primary and cursor planes. */
int hermes_kms_planes_init(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;
	int ret;

	/* Primary plane. */
	ret = drm_universal_plane_init(drm, &output->primary, 0,
				       &hermes_kms_plane_funcs,
				       hermes_kms_formats,
				       ARRAY_SIZE(hermes_kms_formats),
				       output->hdev->plane_modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&output->primary,
			     &hermes_kms_plane_helper_funcs);

	/*
	 * Advertise FB_DAMAGE_CLIPS so the compositor can tell us which region
	 * changed each frame; we forward it to the capture consumer via
	 * ACQUIRE_FRAME's damage rect so only the dirty region is encoded.
	 */
	drm_plane_enable_fb_damage_clips(&output->primary);

	/* Cursor plane: lets the compositor offload pointer motion (no full
	 * recomposite per move). Consumed client-side, not blended into capture. */
	ret = drm_universal_plane_init(drm, &output->cursor, 0,
				       &hermes_kms_cursor_funcs,
				       hermes_kms_cursor_formats,
				       ARRAY_SIZE(hermes_kms_cursor_formats),
				       NULL, DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&output->cursor,
			     &hermes_kms_cursor_helper_funcs);

	return 0;
}
