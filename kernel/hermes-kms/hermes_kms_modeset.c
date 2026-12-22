// SPDX-License-Identifier: GPL-2.0
/*
 * Mode configuration: framebuffer creation, the device-wide atomic check
 * and commit tail, and the assembly of each output's connector, planes,
 * CRTC and encoder.
 */

#include "hermes_kms_drv.h"

static const struct drm_encoder_funcs hermes_kms_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int hermes_kms_atomic_check(struct drm_device *drm,
				   struct drm_atomic_commit *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *crtc_state;
	struct drm_connector_state *conn_state;
	int i;

	/*
	 * Keep connector colour state owned by this transaction. Reading the
	 * live connector during flush can observe a later nonblocking swap.
	 */
	for_each_new_crtc_in_state(state, crtc, crtc_state, i) {
		struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);

		conn_state = drm_atomic_get_connector_state(state, &output->connector);
		if (IS_ERR(conn_state))
			return PTR_ERR(conn_state);
	}
	return drm_atomic_helper_check(drm, state);
}

/* Enforce per-card restrictions even on kernels whose GEM helper does
 * not check plane support during ADDFB2. An implicit import has no layout
 * to check. DRM_FORMAT_MOD_INVALID is never a valid explicit modifier.
 */
static bool hermes_kms_fb_modifier_valid(struct drm_device *drm,
					 const struct drm_mode_fb_cmd2 *cmd)
{
	if (!(cmd->flags & DRM_MODE_FB_MODIFIERS))
		return true;
	return cmd->modifier[0] != DRM_FORMAT_MOD_INVALID &&
	       hermes_kms_format_mod_supported(&to_hermes_kms(drm)->display,
					       cmd->pixel_format, cmd->modifier[0]);
}

/*
 * An import without a modifier may be tiled, and only its exporter knows. Core
 * leaves zero in fb->modifier, which means linear, and GETFB2 passes that on as
 * if it had been declared. Screen grabbers then misread the buffer. Say that the
 * layout is unknown, or refuse the buffer on a card that takes listed layouts
 * alone. The card's own buffers are linear, whatever ADDFB2 was told.
 */
static struct drm_framebuffer *
hermes_kms_fb_mark_implicit(struct drm_device *drm,
			    const struct drm_mode_fb_cmd2 *cmd,
			    struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj;

	if (IS_ERR(fb) || (cmd->flags & DRM_MODE_FB_MODIFIERS))
		return fb;

	obj = drm_gem_fb_get_obj(fb, 0);
	if (!obj || !obj->import_attach)
		return fb;

	if (to_hermes_kms(drm)->display.strict_modifiers) {
		drm_dbg_kms(drm, "refusing an import without a modifier (strict_modifiers)\n");
		drm_framebuffer_put(fb);
		return ERR_PTR(-EINVAL);
	}
	fb->modifier = DRM_FORMAT_MOD_INVALID;
	return fb;
}

#if HERMES_KMS_HAVE_FB_CREATE_FORMAT_INFO
static struct drm_framebuffer *
hermes_kms_fb_create(struct drm_device *drm, struct drm_file *file,
		     const struct drm_format_info *info,
		     const struct drm_mode_fb_cmd2 *cmd)
{
	if (!hermes_kms_fb_modifier_valid(drm, cmd))
		return ERR_PTR(-EINVAL);
	return hermes_kms_fb_mark_implicit(drm, cmd,
					   drm_gem_fb_create(drm, file, info, cmd));
}
#else
static struct drm_framebuffer *
hermes_kms_fb_create(struct drm_device *drm, struct drm_file *file,
		     const struct drm_mode_fb_cmd2 *cmd)
{
	if (!hermes_kms_fb_modifier_valid(drm, cmd))
		return ERR_PTR(-EINVAL);
	return hermes_kms_fb_mark_implicit(drm, cmd,
					   drm_gem_fb_create(drm, file, cmd));
}
#endif

/*
 * The default commit tail cleans up after one vblank. For a retained
 * buffer that could let a blocking modeset return and recycle the old
 * buffer before its event. Wait for flip_done on those commits instead.
 * Nonblocking callers still leave this work to the atomic helper worker.
 */
static void hermes_kms_commit_tail(struct drm_atomic_commit *state)
{
	struct drm_device *drm = state->dev;
	struct drm_crtc_state *crtc_state;
	struct drm_crtc *crtc;
	bool wait_flip = false;
	int i;

	drm_atomic_helper_commit_modeset_disables(drm, state);
	drm_atomic_helper_commit_planes(drm, state, 0);
	drm_atomic_helper_commit_modeset_enables(drm, state);
	drm_atomic_helper_fake_vblank(state);

	spin_lock_irq(&drm->event_lock);
	for_each_new_crtc_in_state(state, crtc, crtc_state, i) {
		/* A VRR flip can complete before the helper starts waiting.
		 * Waiting for another vblank would stall until the idle tick.
		 */
		if (crtc_to_hermes_kms_output(crtc)->held_event ||
		    (crtc_state->active && crtc_state->vrr_enabled))
			wait_flip = true;
	}
	spin_unlock_irq(&drm->event_lock);
	drm_atomic_helper_commit_hw_done(state);
	if (wait_flip)
		drm_atomic_helper_wait_for_flip_done(drm, state);
	else
		drm_atomic_helper_wait_for_vblanks(drm, state);
	drm_atomic_helper_cleanup_planes(drm, state);
}

static const struct drm_mode_config_helper_funcs hermes_kms_mode_helpers = {
	.atomic_commit_tail = hermes_kms_commit_tail,
};

static const struct drm_mode_config_funcs hermes_kms_mode_config_funcs = {
	.fb_create = hermes_kms_fb_create,
	.atomic_check = hermes_kms_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static int hermes_kms_output_modeset_init(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;
	int ret;

	ret = hermes_kms_connector_init(output);
	if (ret)
		return ret;
	ret = hermes_kms_planes_init(output);
	if (ret)
		return ret;
	ret = hermes_kms_crtc_init(output);
	if (ret)
		return ret;

	/* Encoder linking the CRTC to the connector. */
	ret = drm_encoder_init(drm, &output->encoder,
			       &hermes_kms_encoder_funcs,
			       DRM_MODE_ENCODER_VIRTUAL, NULL);
	if (ret)
		return ret;
	output->encoder.possible_crtcs = drm_crtc_mask(&output->crtc);

	ret = drm_connector_attach_encoder(&output->connector,
					   &output->encoder);
	if (ret)
		return ret;

	if (output->hdev->display.writeback)
		return hermes_kms_writeback_init(output);
	return 0;
}

int hermes_kms_modeset_init(struct hermes_kms_device *hdev)
{
	struct drm_device *drm = &hdev->drm;
	unsigned int i;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	/*
	 * These are framebuffer limits, not display-mode limits.  Keep them low
	 * enough for cursor buffers; the connector and SET_OUTPUT paths enforce
	 * min_width/min_height for actual modes.
	 * Setting these to the minimum mode size makes the DRM core reject cursor
	 * ADDFB2 requests before fb_create is reached.
	 */
	drm->mode_config.min_width = HERMES_KMS_MIN_FRAMEBUFFER_WIDTH;
	drm->mode_config.min_height = HERMES_KMS_MIN_FRAMEBUFFER_HEIGHT;
	drm->mode_config.max_width = hdev->display.max_width;
	drm->mode_config.max_height = hdev->display.max_height;
	drm->mode_config.preferred_depth = 24;
	/* Standard 256x256 cursor envelope so compositors size HW cursors. */
	drm->mode_config.cursor_width = 256;
	drm->mode_config.cursor_height = 256;
	drm->mode_config.funcs = &hermes_kms_mode_config_funcs;
	drm->mode_config.helper_private = &hermes_kms_mode_helpers;

	for (i = 0; i < hdev->output_count; i++) {
		ret = hermes_kms_output_modeset_init(&hdev->outputs[i]);
		if (ret)
			return ret;
	}

	/* A long VRR interval represents one refresh, not N fixed frames. */
	drm->max_vblank_count = U32_MAX;
	ret = drm_vblank_init(drm, hdev->output_count);
	if (ret)
		return ret;

	drm_mode_config_reset(drm);
	return 0;
}
