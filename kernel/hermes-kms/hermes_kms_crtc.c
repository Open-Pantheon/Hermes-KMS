// SPDX-License-Identifier: GPL-2.0
/*
 * CRTC: atomic check, enable, disable and flush, which publishes the frame
 * and the cursor, and the CRTC's creation.
 */

#include "hermes_kms_drv.h"

static const struct drm_crtc_funcs hermes_kms_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
#if HERMES_KMS_HAVE_DRM_CRTC_ATOMIC_CREATE_STATE
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
#else
	.reset = drm_atomic_helper_crtc_reset,
#endif
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.get_vblank_counter = hermes_kms_vblank_counter,
	.get_vblank_timestamp = hermes_kms_vblank_timestamp,
	.enable_vblank = hermes_kms_enable_vblank,
	.disable_vblank = hermes_kms_disable_vblank,
};

static int hermes_kms_crtc_atomic_check(struct drm_crtc *crtc,
					struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	int ret;

	if (!crtc_state->enable)
		return 0;

	/*
	 * Validate the requested mode against this driver's limits up front so a
	 * malformed commit is rejected at check time (before any hardware-ish
	 * state is touched), rather than silently scanning out garbage. The
	 * single plane is the primary, so an enabled+active CRTC must drive a
	 * framebuffer; refuse an active CRTC with nothing to scan out.
	 */
	if (hermes_kms_plane_mode_valid(
			&to_hermes_kms(crtc->dev)->display,
			&crtc_state->mode) != MODE_OK) {
		drm_dbg_kms(crtc->dev,
			    "atomic_check: rejecting mode %ux%u@%d (out of range)\n",
			    crtc_state->mode.hdisplay,
			    crtc_state->mode.vdisplay,
			    drm_mode_vrefresh(&crtc_state->mode));
		return -EINVAL;
	}

	/*
	 * Only a full modeset may change the active mode; let the helper enforce
	 * the standard connector/encoder routing and event invariants too.
	 */
	ret = drm_atomic_helper_check_crtc_primary_plane(crtc_state);
	if (ret) {
		drm_dbg_kms(crtc->dev,
			    "atomic_check: active CRTC has no primary plane (%d)\n",
			    ret);
		return ret;
	}

	return 0;
}

static void hermes_kms_crtc_atomic_enable(struct drm_crtc *crtc,
					  struct drm_atomic_commit *state)
{
	struct hermes_kms_output *output =
		crtc_to_hermes_kms_output(crtc);

	mutex_lock(&output->state_lock);
	output->last_enable_ns = ktime_get_ns();
	output->mode_change_count++;
	mutex_unlock(&output->state_lock);

	/*
	 * Compute the vblank timestamping constants (framedur_ns/linedur_ns)
	 * for the active mode before enabling vblank, so the vblank timer period
	 * and get_vblank_timestamp() are accurate. Required for timer-driven
	 * vblank; without it framedur_ns stays zero.
	 */
	drm_calc_timestamping_constants(crtc, &crtc->state->mode);

	hermes_kms_vblank_reset(output, crtc->state->vrr_enabled);
	drm_crtc_vblank_on(crtc);
	/* EVENTS subscribers learn of the new mode (MODE_CHANGED). */
	wake_up_interruptible(&output->frame_wait);

	drm_info(&output->hdev->drm,
		 "%s enabled virtual display %ux%u@%d\n",
		 output->output_name,
		 crtc->state->mode.hdisplay,
		 crtc->state->mode.vdisplay,
		 drm_mode_vrefresh(&crtc->state->mode));
}

static void hermes_kms_crtc_atomic_disable(struct drm_crtc *crtc,
					   struct drm_atomic_commit *state)
{
	struct hermes_kms_output *output =
		crtc_to_hermes_kms_output(crtc);

	hermes_kms_flip_tick(output, true);
	drm_crtc_vblank_off(crtc);
	/* Do not carry a running callback into a new mode. */
	hrtimer_cancel(&output->vblank_timer);
	hermes_kms_vblank_reset(output, false);

	mutex_lock(&output->state_lock);
	output->last_disable_ns = ktime_get_ns();
	output->mode_change_count++;
	output->active_width = 0;
	output->active_height = 0;
	output->active_refresh_hz = 0;
	output->active_refresh_millihz = 0;
	mutex_unlock(&output->state_lock);
	hermes_kms_track_frame(output, NULL, NULL, NULL, false);
	hermes_kms_track_cursor(output, NULL, false);
	wake_up_interruptible(&output->frame_wait);

	drm_info(&output->hdev->drm, "%s disabled virtual display\n",
		 output->output_name);
}

/*
 * Say which mode is on screen from now on. The first frame is published before
 * atomic_enable runs, and whoever waits for that frame should find its output
 * active. So atomic_flush does this, right before the frame.
 */
static void hermes_kms_set_active_mode(struct hermes_kms_output *output,
				       const struct drm_display_mode *mode)
{
	mutex_lock(&output->state_lock);
	output->active_width = mode->hdisplay;
	output->active_height = mode->vdisplay;
	output->active_refresh_hz = drm_mode_vrefresh(mode);
	output->active_refresh_millihz = hermes_kms_mode_millihz(mode);
	mutex_unlock(&output->state_lock);
}

/* The colour that a commit gives its frame. hermes_kms_atomic_check() added it. */
static void hermes_kms_frame_color_of(const struct drm_connector_state *conn_state,
				      struct drm_hermes_kms_frame_color *color)
{
	const struct hdr_output_metadata *hdr;

	/* All of it, padding too, is compared and goes to userspace. */
	memset(color, 0, sizeof(*color));
	color->flags = HERMES_KMS_COLOR_VALID | HERMES_KMS_COLOR_RGB_FULL_RANGE;
	if (WARN_ON(!conn_state))
		return;
	color->colorspace = conn_state->colorspace;
	if (!conn_state->hdr_output_metadata)
		return;
	hdr = conn_state->hdr_output_metadata->data;
	color->flags |= HERMES_KMS_COLOR_HDR_VALID;
	/* Copy fields, not the blob's untrusted trailing padding. */
	color->hdr.metadata_type = hdr->metadata_type;
	color->hdr.hdmi_metadata_type1 = hdr->hdmi_metadata_type1;
}

static void hermes_kms_crtc_atomic_flush(struct drm_crtc *crtc,
					 struct drm_atomic_commit *state)
{
	struct hermes_kms_output *output =
		crtc_to_hermes_kms_output(crtc);
	struct drm_crtc_state *new_crtc = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_plane *plane = &output->primary;
	struct drm_plane_state *cursor_state;
	struct drm_plane_state *old_plane_state;
	struct drm_plane_state *new_plane_state;
	struct hermes_kms_damage damage = { 0 };
	struct drm_hermes_kms_frame_color color;

	if (new_crtc->active && drm_atomic_crtc_needs_modeset(new_crtc))
		hermes_kms_set_active_mode(output, &new_crtc->mode);

	/*
	 * DPMS off keeps the planes attached for the next wake. Do not
	 * republish the buffers that atomic_disable just retired, even if
	 * userspace stages another plane update while the CRTC is inactive.
	 * The flip event below still needs completion.
	 */
	new_plane_state = new_crtc->active ?
		drm_atomic_get_new_plane_state(state, plane) : NULL;
	if (new_plane_state) {
		hermes_kms_frame_color_of(drm_atomic_get_new_connector_state(state,
									     &output->connector),
					  &color);
		old_plane_state = drm_atomic_get_old_plane_state(state, plane);
		if (new_plane_state->fb && new_plane_state->crtc)
			hermes_kms_collect_damage(old_plane_state,
						  new_plane_state, &damage);

		/*
		 * Latch framebuffer, damage and sequence together. A cursor-only
		 * commit has no new primary state and deliberately does not advance
		 * the capture sequence.
		 */
		hermes_kms_track_frame(output, new_plane_state->fb, &color,
				       damage.valid ? &damage : NULL, false);
	}
	cursor_state = new_crtc->active ?
		drm_atomic_get_new_plane_state(state, &output->cursor) : NULL;
	if (cursor_state)
		hermes_kms_track_cursor(output, cursor_state, false);
	if (new_plane_state || cursor_state)
		wake_up_interruptible(&output->frame_wait);

	spin_lock_irq(&crtc->dev->event_lock);
	if (new_crtc->event) {
		/*
		 * Atomic helpers serialize flips on a CRTC through flip_done.
		 * A held event stays private until the timer sends it. Ordinary
		 * events and their vblank references remain managed by DRM.
		 */
		if (drm_crtc_vblank_get(crtc) != 0) {
			hermes_kms_expire_readers(output);
			drm_crtc_send_vblank_event(crtc, new_crtc->event);
		} else if (!list_empty(&output->retiring_readers) && !output->held_event) {
			output->flip_start = drm_crtc_accurate_vblank_count(crtc);
			output->held_event = new_crtc->event;
		} else {
			drm_crtc_arm_vblank_event(crtc, new_crtc->event);
		}
		new_crtc->event = NULL;
	} else if (new_plane_state && !output->held_event) {
		/* Without a completion event we cannot promise retention. */
		hermes_kms_expire_readers(output);
	}
	if (new_crtc->active && !drm_atomic_crtc_needs_modeset(new_crtc))
		hermes_kms_vblank_commit(output, new_crtc->vrr_enabled);
	spin_unlock_irq(&crtc->dev->event_lock);
}

static const struct drm_crtc_helper_funcs hermes_kms_crtc_helper_funcs = {
	.atomic_check = hermes_kms_crtc_atomic_check,
	.atomic_enable = hermes_kms_crtc_atomic_enable,
	.atomic_disable = hermes_kms_crtc_atomic_disable,
	.atomic_flush = hermes_kms_crtc_atomic_flush,
};

/* Create the output's CRTC over its two planes. */
int hermes_kms_crtc_init(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;
	int ret;

	/* CRTC driven by the software vblank timer. Use the managed variant to
	 * match vkms and pair with devm_drm_dev_alloc(). */
	drm_dbg_kms(drm,
		    "%s primary plane type=%d (PRIMARY=%d) before crtc init\n",
		    output->output_name, output->primary.type,
		    DRM_PLANE_TYPE_PRIMARY);
	ret = drmm_crtc_init_with_planes(drm, &output->crtc,
					 &output->primary, &output->cursor,
					 &hermes_kms_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&output->crtc, &hermes_kms_crtc_helper_funcs);

	return 0;
}
