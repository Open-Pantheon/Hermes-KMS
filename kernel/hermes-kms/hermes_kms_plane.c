// SPDX-License-Identifier: GPL-2.0
/*
 * Planes: the primary plane, with the formats and modifiers a compositor
 * composes into, and the cursor plane.
 */

#include <linux/dma-fence.h>

#include <drm/drm_blend.h>

#include "hermes_kms_drv.h"
#include "hermes_kms_formats.h"

/* The cursor plane only needs the standard alpha cursor format. */
static const u32 hermes_kms_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

/*
 * Whether the card can run @mode, which any DRM master may make up. The vblank
 * timer fires at the mode's own rate, and drm_calc_timestamping_constants()
 * works that out in 32 bits. Timings that overflow it, or drm_mode_vrefresh(),
 * which answers 0 then, would interrupt the CPU as fast as it can go. So bound
 * the rate at both ends, computed in 64 bits, and the size of a frame. There is
 * no use for a picture scanned in fields or several times over either, and their
 * line counts can overflow as well.
 */
enum drm_mode_status
hermes_kms_plane_mode_valid(const struct hermes_kms_display_config *display,
			    const struct drm_display_mode *mode)
{
	u32 refresh_hz;

	if (mode->hdisplay < display->min_width ||
	    mode->vdisplay < display->min_height)
		return MODE_BAD;

	if (mode->hdisplay > display->max_width ||
	    mode->vdisplay > display->max_height)
		return MODE_VIRTUAL_X;

	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		return MODE_NO_INTERLACE;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		return MODE_NO_DBLESCAN;
	if (mode->vscan > 1)
		return MODE_NO_VSCAN;
	if ((u64)mode->htotal * mode->vtotal > INT_MAX)
		return MODE_BAD;

	/* To the nearest Hz, as the limit is. At 0.5 Hz a frame still fits. */
	refresh_hz = DIV_ROUND_CLOSEST_ULL(hermes_kms_mode_millihz(mode), 1000);
	if (refresh_hz > display->max_refresh_hz)
		return MODE_CLOCK_HIGH;
	if (!refresh_hz)
		return MODE_CLOCK_LOW;

	return MODE_OK;
}

/*
 * A fence says when the framebuffer is drawn. DRM takes one for a plane that is
 * being hidden too, but its commit helper then warns, and waits although nothing
 * will be read. A compositor may well do it, so drop the fence instead of failing
 * the commit.
 */
static void hermes_kms_plane_drop_stray_fence(struct drm_plane_state *new_state)
{
	if (new_state->fb)
		return;
	dma_fence_put(new_state->fence);
	new_state->fence = NULL;
}

static int hermes_kms_plane_atomic_check(struct drm_plane *plane,
					 struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	int ret;

	hermes_kms_plane_drop_stray_fence(new_state);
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
 * DRM calls this both to build IN_FORMATS and to validate framebuffers.
 * A per-card mask confines a modifier to tested RGB formats. The virtual
 * primary only holds a reference to the buffer and never samples it, so an
 * unlisted layout passes through too. A compositor can pick one from its GPU's
 * own list, for example when linear cannot be rendered. That keeps the frame
 * free of copies, but only a consumer that can import the layout can use it.
 * strict_modifiers is for the others: it makes the compositor fall back.
 */
bool hermes_kms_format_mod_supported(const struct hermes_kms_display_config *display,
				     u32 format, u64 modifier)
{
	unsigned int i;

	for (i = 1; i < ARRAY_SIZE(display->modifiers); i++) {
		if (display->modifiers[i] == DRM_FORMAT_MOD_INVALID)
			break;
		if (display->modifiers[i] == modifier)
			return !display->modifier_formats[i] ||
			       (display->modifier_formats[i] & hermes_kms_format_bit(format));
	}
	return modifier == DRM_FORMAT_MOD_LINEAR || !display->strict_modifiers;
}

static bool hermes_kms_plane_format_mod_supported(struct drm_plane *plane,
						  u32 format, u64 modifier)
{
	return hermes_kms_format_mod_supported(&to_hermes_kms(plane->dev)->display,
					       format, modifier);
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

	hermes_kms_plane_drop_stray_fence(new_state);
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
 * The cursor plane deliberately lists linear alone and passes no other layout
 * through. It still takes an import that names none, whose layout is recorded
 * as INVALID (hermes_kms_fb_mark_implicit()). Its image is published as a separate ARGB8888 capture
 * stream that consumers are documented to composite themselves, frequently on
 * the CPU, so a tiled cursor buffer would move detiling work to every consumer
 * to save the compositor nothing measurable.
 */
static bool hermes_kms_cursor_format_mod_supported(struct drm_plane *plane,
						   u32 format, u64 modifier)
{
	return modifier == DRM_FORMAT_MOD_LINEAR ||
	       modifier == DRM_FORMAT_MOD_INVALID;
}

static const struct drm_plane_funcs hermes_kms_cursor_funcs = {
	.format_mod_supported = hermes_kms_cursor_format_mod_supported,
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
				       output->hdev->display.modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&output->primary,
			     &hermes_kms_plane_helper_funcs);

	/*
	 * The base image is opaque, even in ARGB buffers. Nothing but black is
	 * behind it, so ignoring alpha and pre-multiplied alpha give the same
	 * picture. Offer both: clients expect Pre-multiplied in this property,
	 * and DRM helpers before 7.3 require it.
	 */
	ret = drm_plane_create_blend_mode_property(&output->primary,
						   BIT(DRM_MODE_BLEND_PIXEL_NONE) |
						   BIT(DRM_MODE_BLEND_PREMULTI));
	if (ret)
		return ret;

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

	return drm_plane_create_blend_mode_property(&output->cursor,
						    BIT(DRM_MODE_BLEND_PREMULTI));
}
