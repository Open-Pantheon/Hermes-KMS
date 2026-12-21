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

/*
 * Every real buffer layout is accepted (see
 * hermes_kms_plane_format_mod_supported()), but DRM_FORMAT_MOD_INVALID is not
 * a layout. Userspace uses it to mean "no explicit modifier", and then leaves
 * DRM_MODE_FB_MODIFIERS unset. The DRM core does not check ADDFB2's modifier
 * against the planes, so without this a framebuffer claiming the invalid
 * modifier was created and ACQUIRE_FRAME reported it to the consumer.
 */
static bool hermes_kms_fb_modifier_valid(const struct drm_mode_fb_cmd2 *cmd)
{
	return !(cmd->flags & DRM_MODE_FB_MODIFIERS) ||
	       cmd->modifier[0] != DRM_FORMAT_MOD_INVALID;
}

#if HERMES_KMS_HAVE_FB_CREATE_FORMAT_INFO
static struct drm_framebuffer *
hermes_kms_fb_create(struct drm_device *drm, struct drm_file *file,
		     const struct drm_format_info *info,
		     const struct drm_mode_fb_cmd2 *cmd)
{
	if (!hermes_kms_fb_modifier_valid(cmd))
		return ERR_PTR(-EINVAL);
	return drm_gem_fb_create(drm, file, info, cmd);
}
#else
static struct drm_framebuffer *
hermes_kms_fb_create(struct drm_device *drm, struct drm_file *file,
		     const struct drm_mode_fb_cmd2 *cmd)
{
	if (!hermes_kms_fb_modifier_valid(cmd))
		return ERR_PTR(-EINVAL);
	return drm_gem_fb_create(drm, file, cmd);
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
	bool held = false;
	int i;

	drm_atomic_helper_commit_modeset_disables(drm, state);
	drm_atomic_helper_commit_planes(drm, state, 0);
	drm_atomic_helper_commit_modeset_enables(drm, state);
	drm_atomic_helper_fake_vblank(state);

	spin_lock_irq(&drm->event_lock);
	for_each_new_crtc_in_state(state, crtc, crtc_state, i) {
		if (crtc_to_hermes_kms_output(crtc)->held_event)
			held = true;
	}
	spin_unlock_irq(&drm->event_lock);
	drm_atomic_helper_commit_hw_done(state);
	if (held)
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

	/* One independently paced software-vblank CRTC per virtual output. */
	ret = drm_vblank_init(drm, hdev->output_count);
	if (ret)
		return ret;

	drm_mode_config_reset(drm);
	return 0;
}
