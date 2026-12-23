// SPDX-License-Identifier: GPL-2.0
/*
 * Output control and status ioctls: GET_VERSION, GET_CAPS,
 * SELECT_OUTPUT, GET_STATUS, GET_METRICS, GET_IDENTITY and SET_OUTPUT.
 */

#include "hermes_kms_drv.h"

int hermes_kms_ioctl_get_version(struct drm_device *drm, void *data,
				 struct drm_file *file)
{
	struct drm_hermes_kms_version *version = data;

	memset(version, 0, sizeof(*version));
	version->uapi_version = HERMES_KMS_UAPI_VERSION;
	version->driver_major = HERMES_KMS_DRIVER_MAJOR;
	version->driver_minor = HERMES_KMS_DRIVER_MINOR;
	version->driver_patch = HERMES_KMS_DRIVER_PATCH;
	strscpy(version->driver_name, HERMES_KMS_DRIVER_NAME,
		sizeof(version->driver_name));

	return 0;
}

int hermes_kms_ioctl_get_caps(struct drm_device *drm, void *data,
			      struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct drm_hermes_kms_caps *caps = data;

	memset(caps, 0, sizeof(*caps));
	caps->flags = HERMES_KMS_CAP_VIRTUAL_OUTPUT |
		      HERMES_KMS_CAP_OUTPUT_CONTROL |
		      HERMES_KMS_CAP_DUMB_BUFFERS |
		      HERMES_KMS_CAP_PRIME_IMPORT |
		      HERMES_KMS_CAP_FRAME_METADATA |
		      HERMES_KMS_CAP_FRAME_ACQUIRE |
		      HERMES_KMS_CAP_DMABUF_EXPORT |
			      HERMES_KMS_CAP_OUTPUT_IDENTITY |
			      HERMES_KMS_CAP_SESSION_OWNER |
			      HERMES_KMS_CAP_FRAME_WAIT |
			      HERMES_KMS_CAP_METRICS |
			      HERMES_KMS_CAP_MULTI_OUTPUT |
			      HERMES_KMS_CAP_SESSION_TOKEN |
			      HERMES_KMS_CAP_SESSION_LIFECYCLE |
			      HERMES_KMS_CAP_CONSUMER_TOKENS |
			      HERMES_KMS_CAP_REFRESH_MILLIHZ |
			      HERMES_KMS_CAP_RELEASE_FRAME |
			      HERMES_KMS_CAP_EVENTS |
			      HERMES_KMS_CAP_DAMAGE_REGIONS |
			      HERMES_KMS_CAP_FRAME_ORIGIN |
			      HERMES_KMS_CAP_FRAME_COLOR |
			      HERMES_KMS_CAP_SDR_ONLY_OUTPUT |
			      HERMES_KMS_CAP_CURSOR_CAPTURE |
			      HERMES_KMS_CAP_ZERO_COPY_TARGET |
		      HERMES_KMS_CAP_SYNC_FILE;
	if (hdev->display.writeback)
		caps->flags |= HERMES_KMS_CAP_WRITEBACK_CONNECTOR;
	if (hermes_kms_live_device_count() > 1)
		caps->flags |= HERMES_KMS_CAP_MULTI_DEVICE;
	if (hermes_kms_session_devices)
		caps->flags |= HERMES_KMS_CAP_SESSION_DEVICE_POOL;
	if (hermes_kms_dynamic_devices_available())
		caps->flags |= HERMES_KMS_CAP_DYNAMIC_DEVICES;
	caps->min_width = hdev->display.min_width;
	caps->min_height = hdev->display.min_height;
	caps->max_width = hdev->display.max_width;
	caps->max_height = hdev->display.max_height;
	caps->preferred_width = hdev->display.initial_width;
	caps->preferred_height = hdev->display.initial_height;
	caps->max_refresh_hz = hdev->display.max_refresh_hz;
	caps->output_count = hdev->output_count;

	return 0;
}

int hermes_kms_ioctl_select_output(struct drm_device *drm, void *data,
				   struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct drm_hermes_kms_select_output *request = data;
	struct hermes_kms_output *current_output;
	struct hermes_kms_output *old_bound;
	struct hermes_kms_output *selected;
	struct hermes_kms_binding previous;
	unsigned int output_index = request->output_index;
	int ret = 0;

	hermes_kms_binding_none(&previous);

	if (!context)
		return -EINVAL;
	if (request->flags ||
	    memchr_inv(request->reserved, 0, sizeof(request->reserved)) ||
	    output_index >= hdev->output_count)
		return -EINVAL;

	mutex_lock(&context->lock);
	current_output = hermes_kms_output_for_context(hdev, context);
	selected = &hdev->outputs[array_index_nospec(output_index,
						     hdev->output_count)];
	if (current_output == selected) {
		mutex_lock(&selected->state_lock);
		if (selected->owner_file &&
		    !hermes_kms_file_has_access_locked(selected, file, context))
			ret = -EACCES;
		mutex_unlock(&selected->state_lock);
		if (ret)
			goto unlock_context;
		goto fill_response;
	}

	mutex_lock(&current_output->state_lock);
	if (current_output->owner_file == file) {
		ret = -EBUSY;
		goto unlock_current;
	}
	mutex_unlock(&current_output->state_lock);

	/* BIND, rather than SELECT_OUTPUT, authorizes an active foreign session. */
	mutex_lock(&selected->state_lock);
	if (selected->owner_file && !hermes_kms_insecure_legacy_unbound_access)
		ret = -EACCES;
	mutex_unlock(&selected->state_lock);
	if (ret)
		goto unlock_context;

	hermes_kms_take_binding_locked(context, &previous);
	old_bound = previous.output;
	context->output_index = output_index;
	hermes_kms_reset_acquire_history_locked(context);
	atomic64_inc(&context->binding_generation);
	/* A waiter may be authorized as the owner without bound_output set. */
	wake_up_interruptible(&current_output->frame_wait);
	if (old_bound && old_bound != current_output)
		wake_up_interruptible(&old_bound->frame_wait);

fill_response:
	memset(request, 0, sizeof(*request));
	request->output_index = output_index;
	request->selected_output_index = output_index;
	request->output_count = hdev->output_count;
	strscpy(request->output_name, selected->output_name,
		sizeof(request->output_name));
	mutex_unlock(&context->lock);
	hermes_kms_release_binding(&previous);
	return 0;

unlock_current:
	mutex_unlock(&current_output->state_lock);
unlock_context:
	mutex_unlock(&context->lock);
	return ret;
}

/*
 * Mirror drm_mode_vrefresh() scan factors, rounding only at millihertz. A rate
 * too high for the result saturates it.
 */
u32 hermes_kms_mode_millihz(const struct drm_display_mode *mode)
{
	u64 pixels = (u64)mode->htotal * mode->vtotal;
	u64 clock = (u64)mode->clock * 1000000;

	if (!pixels || mode->clock <= 0)
		return 0;
	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		clock *= 2;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		pixels *= 2;
	if (mode->vscan > 1)
		pixels *= mode->vscan;

	return min_t(u64, DIV64_U64_ROUND_CLOSEST(clock, pixels), U32_MAX);
}

int hermes_kms_ioctl_get_status(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_output *output;
	struct drm_hermes_kms_status *status = data;
	struct drm_crtc_state *crtc_state;
	bool public_idle;
	int ret;

	memset(status, 0, sizeof(*status));

	if (!context)
		return -EINVAL;

	/*
	 * Keep selection, authorization and CRTC state in one linearizable
	 * snapshot. In particular, an idle/public status call must not pass its
	 * access check and then observe a replacement session's active mode.
	 * The CRTC -> state_lock order matches the atomic modeset callbacks.
	 */
	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);
	ret = drm_modeset_lock(&output->crtc.mutex, NULL);
	if (ret) {
		mutex_unlock(&context->lock);
		return ret;
	}
	mutex_lock(&output->state_lock);
	public_idle = !output->owner_file && !output->output_enabled &&
		      !output->framebuffer;
	if (!public_idle &&
	    !hermes_kms_file_has_access_locked(output, file, context)) {
		ret = -EACCES;
		goto unlock_status;
	}

	status->flags = hermes_kms_status_flags_locked(output);

	status->requested_width = output->requested_width;
	status->requested_height = output->requested_height;
	status->requested_refresh_millihz = output->requested_refresh_millihz;
	status->requested_refresh_hz =
		DIV_ROUND_CLOSEST(output->requested_refresh_millihz, 1000);
	status->frame_sequence = atomic64_read(&output->frame_sequence);
	status->last_update_ns = output->last_update_ns;
	status->last_enable_ns = output->last_enable_ns;
	status->last_disable_ns = output->last_disable_ns;
	status->framebuffer_id = output->framebuffer_id;
	status->framebuffer_width = output->framebuffer_width;
	status->framebuffer_height = output->framebuffer_height;
	status->framebuffer_format = output->framebuffer_format;
	status->framebuffer_plane_count = output->framebuffer_plane_count;
	memcpy(status->framebuffer_pitch, output->framebuffer_pitch,
	       sizeof(status->framebuffer_pitch));
	memcpy(status->framebuffer_offset, output->framebuffer_offset,
	       sizeof(status->framebuffer_offset));
	status->framebuffer_modifier = output->framebuffer_modifier;
	status->session_id = output->session_id;
	status->owner_pid = output->owner_pid ? output->owner_pid : -1;
	status->bound_fd_count = output->bound_count;
	memcpy(status->framebuffer_exporter, output->framebuffer_exporter,
	       sizeof(status->framebuffer_exporter));

	status->connector_id = output->connector.base.id;
	status->crtc_id = output->crtc.base.id;
	status->plane_id = output->primary.base.id;
	status->encoder_id = output->encoder.base.id;

	crtc_state = output->crtc.state;
	if (crtc_state && crtc_state->active) {
		status->flags |= HERMES_KMS_STATUS_SCANOUT_ACTIVE;
		status->active_width = crtc_state->mode.hdisplay;
		status->active_height = crtc_state->mode.vdisplay;
		status->active_refresh_hz = drm_mode_vrefresh(&crtc_state->mode);
		status->active_refresh_millihz =
			hermes_kms_mode_millihz(&crtc_state->mode);
	}

unlock_status:
	mutex_unlock(&output->state_lock);
	drm_modeset_unlock(&output->crtc.mutex);
	mutex_unlock(&context->lock);

	return ret;
}

int hermes_kms_ioctl_get_metrics(struct drm_device *drm, void *data,
				 struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	struct drm_hermes_kms_metrics *metrics = data;
	int ret;

	memset(metrics, 0, sizeof(*metrics));

	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &output);
	if (ret)
		return ret;
	metrics->frame_sequence = atomic64_read(&output->frame_sequence);
	metrics->frame_update_count = output->frame_update_count;
	metrics->acquire_count = output->acquire_count;
	metrics->acquire_no_frame_count = output->acquire_no_frame_count;
	metrics->dmabuf_export_count = output->dmabuf_export_count;
	metrics->dmabuf_export_fail_count = output->dmabuf_export_fail_count;
	metrics->sync_file_export_count = output->sync_file_export_count;
	metrics->sync_file_export_fail_count = output->sync_file_export_fail_count;
	metrics->wait_count = output->wait_count;
	metrics->wait_ready_count = output->wait_ready_count;
	metrics->wait_timeout_count = output->wait_timeout_count;
	metrics->wait_interrupted_count = output->wait_interrupted_count;
	metrics->output_enable_count = output->output_enable_count;
	metrics->output_disable_count = output->output_disable_count;
	metrics->hotplug_event_count = output->hotplug_event_count;
	metrics->owner_close_disconnect_count =
		output->owner_close_disconnect_count;
	metrics->bind_count = output->bind_count;
	metrics->bind_reject_count = output->bind_reject_count;
	metrics->unbind_count = output->unbind_count;
	metrics->binding_revoke_count = output->binding_revoke_count;
	metrics->consumer_token_issue_count = output->consumer_token_issue_count;
	metrics->consumer_token_revoke_count =
		output->consumer_token_revoke_count;
	metrics->cross_session_buffer_export_count =
		output->cross_session_buffer_export_count;
	metrics->last_update_ns = output->last_update_ns;
	metrics->last_acquire_ns = output->last_acquire_ns;
	metrics->last_wait_start_ns = output->last_wait_start_ns;
	metrics->last_wait_end_ns = output->last_wait_end_ns;
	metrics->last_wait_duration_ns = output->last_wait_duration_ns;
	metrics->last_dmabuf_export_ns = output->last_dmabuf_export_ns;
	metrics->last_sync_file_export_ns = output->last_sync_file_export_ns;
	metrics->vblank_count = atomic64_read(&output->vblank_count);
	metrics->vblank_overrun_count =
		atomic64_read(&output->vblank_overrun_count);
	spin_lock_irq(&drm->event_lock);
	metrics->active_frame_holds = output->active_frame_holds;
	metrics->deferred_flip_count = output->deferred_flip_count;
	metrics->expired_hold_count = output->expired_hold_count;
	spin_unlock_irq(&drm->event_lock);
	hermes_kms_unlock_scoped_output(context, output);

	return 0;
}

int hermes_kms_ioctl_get_identity(struct drm_device *drm, void *data,
				  struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_output *output;
	struct drm_hermes_kms_identity *identity = data;
	const char *connector_name;

	if (!context)
		return -EINVAL;

	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);
	connector_name = output->connector.name;

	memset(identity, 0, sizeof(*identity));
	strscpy(identity->driver_name, HERMES_KMS_DRIVER_NAME,
		sizeof(identity->driver_name));
	strscpy(identity->output_name, output->output_name,
		sizeof(identity->output_name));
	if (connector_name)
		strscpy(identity->connector_name, connector_name,
			sizeof(identity->connector_name));

	identity->connector_id = output->connector.base.id;
	identity->crtc_id = output->crtc.base.id;
	identity->plane_id = output->primary.base.id;
	identity->encoder_id = output->encoder.base.id;
	identity->output_index = output->index;
	identity->output_count = hdev->output_count;
	identity->device_index = hdev->device_index;
	identity->device_count = hermes_kms_live_device_count();
	identity->device_role = hdev->device_role;
	identity->session_index = hdev->session_index;
	identity->session_device_count = hdev->session_device_count;
	identity->cursor_plane_id = output->cursor.base.id;
	mutex_unlock(&context->lock);

	return 0;
}

bool hermes_kms_valid_requested_mode(
	const struct hermes_kms_display_config *display,
	u32 width, u32 height, u64 refresh_millihz)
{
	return width >= display->min_width &&
	       height >= display->min_height &&
	       width <= display->max_width &&
	       height <= display->max_height &&
	       refresh_millihz >= 1000 &&
	       refresh_millihz <= display->max_refresh_hz * 1000;
}

void hermes_kms_init_output_state(struct drm_device *drm,
				  struct hermes_kms_output *output)
{
	const struct hermes_kms_display_config *display = &output->hdev->display;
	u32 width = display->initial_width;
	u32 height = display->initial_height;
	u32 refresh_hz = display->initial_refresh_hz;

	if (!hermes_kms_valid_requested_mode(display, width, height,
					      (u64)refresh_hz * 1000)) {
		u32 fallback_width = clamp_t(u32, HERMES_KMS_DEFAULT_WIDTH,
					      display->min_width, display->max_width);
		u32 fallback_height = clamp_t(u32, HERMES_KMS_DEFAULT_HEIGHT,
					       display->min_height, display->max_height);
		u32 fallback_refresh = min_t(u32, HERMES_KMS_DEFAULT_REFRESH_HZ,
						     display->max_refresh_hz);

		drm_warn(drm,
			 "invalid initial mode %ux%u@%u, falling back to %ux%u@%u\n",
			 width, height, refresh_hz,
			 fallback_width, fallback_height, fallback_refresh);
		width = fallback_width;
		height = fallback_height;
		refresh_hz = fallback_refresh;
	}

	output->output_enabled = display->initial_enabled;
	output->requested_width = width;
	output->requested_height = height;
	output->requested_refresh_millihz = refresh_hz * 1000;
}

int hermes_kms_ioctl_set_output(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_output *output;
	struct drm_hermes_kms_set_output *request = data;
	u32 width = request->width;
	u32 height = request->height;
	u64 refresh_millihz;
	pid_t owner_pid;
	bool hotplug_sent = false;
	bool may_control;
	bool mode_changed;
	bool owner_assigned;
	bool session_transition = false;
	bool sdr_changed;
	bool sdr_only;
	bool state_changed;
	bool was_enabled;

	if (!context)
		return -EINVAL;
	if ((request->flags & ~(HERMES_KMS_SET_OUTPUT_SDR_ONLY |
				HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ)) ||
	    (request->flags && !request->enabled) || request->enabled > 1)
		return -EINVAL;
	sdr_only = request->flags & HERMES_KMS_SET_OUTPUT_SDR_ONLY;
	may_control = hermes_kms_file_may_control(hdev, file);

	request->result_flags = 0;
	request->session_id = 0;
	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);

	if (!request->enabled) {
		u64 session_id;

		mutex_lock(&output->state_lock);
		if (READ_ONCE(hdev->removed)) {
			hermes_kms_unlock_scoped_output(context, output);
			return -ENODEV;
		}
		if (output->output_transitioning) {
			mutex_unlock(&output->state_lock);
			mutex_unlock(&context->lock);
			return -EAGAIN;
		}
		if (!output->owner_file && !output->output_enabled) {
			/* A disconnected output is already in the requested state. */
			request->width = output->requested_width;
			request->height = output->requested_height;
			request->refresh_hz = DIV_ROUND_CLOSEST(
				output->requested_refresh_millihz, 1000);
			mutex_unlock(&output->state_lock);
			mutex_unlock(&context->lock);
			return 0;
		}
		/*
		 * An output exposed by initial_enabled=1 has no owner or session.
		 * Let the controller disconnect that legacy state. Another
		 * owner's live session is never ours to end.
		 */
		if (output->owner_file != file &&
		    (output->owner_file || !may_control)) {
			mutex_unlock(&output->state_lock);
			mutex_unlock(&context->lock);
			return -EACCES;
		}

		session_id = output->session_id;
		owner_pid = output->owner_pid;
		was_enabled = output->output_enabled;
		if (was_enabled &&
		    !__ratelimit(&output->output_change_ratelimit)) {
			mutex_unlock(&output->state_lock);
			mutex_unlock(&context->lock);
			return -EAGAIN;
		}
		output->output_transitioning = true;
		output->output_enabled = false;
		hermes_kms_clear_owner_locked(output);
		output->last_disable_ns = ktime_get_ns();
		if (was_enabled)
			output->output_disable_count++;
		mutex_unlock(&output->state_lock);
		hermes_kms_track_frame(output, NULL, NULL, NULL, false);
		hermes_kms_track_cursor(output, NULL, false);
		wake_up_interruptible(&output->frame_wait);
		if (was_enabled) {
			wake_up_interruptible(&output->connection_wait);
			hotplug_sent = hermes_kms_hotplug_event(output, false);
		}
		mutex_lock(&output->state_lock);
		output->output_transitioning = false;
		mutex_unlock(&output->state_lock);
		request->session_id = session_id;
		if (hotplug_sent)
			request->result_flags |= HERMES_KMS_SET_OUTPUT_RESULT_HOTPLUG_SENT;
		drm_dbg_kms(drm,
			    "%s disconnected virtual output session=%llu owner_pid=%d hotplug_sent=%d\n",
			    output->output_name, (unsigned long long)session_id,
			    owner_pid ? owner_pid : -1, hotplug_sent);
		mutex_unlock(&context->lock);
		return 0;
	}

	if (!width)
		width = HERMES_KMS_DEFAULT_WIDTH;
	if (!height)
		height = HERMES_KMS_DEFAULT_HEIGHT;
	if (request->flags & HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ) {
		refresh_millihz = request->refresh_hz;
	} else {
		if (!request->refresh_hz)
			request->refresh_hz = HERMES_KMS_DEFAULT_REFRESH_HZ;
		refresh_millihz = (u64)request->refresh_hz * 1000;
	}

	if (!hermes_kms_valid_requested_mode(&hdev->display, width, height,
					     refresh_millihz)) {
		mutex_unlock(&context->lock);
		return -EINVAL;
	}

	mutex_lock(&output->state_lock);
	if (READ_ONCE(hdev->removed)) {
		hermes_kms_unlock_scoped_output(context, output);
		return -ENODEV;
	}
	if (output->output_transitioning) {
		mutex_unlock(&output->state_lock);
		mutex_unlock(&context->lock);
		return -EAGAIN;
	}
	if (output->owner_file && output->owner_file != file) {
		mutex_unlock(&output->state_lock);
		mutex_unlock(&context->lock);
		return -EBUSY;
	}
	/* The owner keeps its output even if the controller changes later. */
	if (output->owner_file != file && !may_control) {
		mutex_unlock(&output->state_lock);
		mutex_unlock(&context->lock);
		drm_dbg_kms(drm,
			    "%s: SET_OUTPUT refused for a descriptor not opened by the configured controller\n",
			    output->output_name);
		return -EACCES;
	}

	was_enabled = output->output_enabled;
	mode_changed = output->requested_width != width ||
		       output->requested_height != height ||
		       output->requested_refresh_millihz != refresh_millihz;
	sdr_changed = output->sdr_only != sdr_only;
	owner_assigned = output->owner_file != file || !output->session_id;
	state_changed = !was_enabled || mode_changed || sdr_changed ||
			owner_assigned;
	if (state_changed &&
	    !__ratelimit(&output->output_change_ratelimit)) {
		mutex_unlock(&output->state_lock);
		mutex_unlock(&context->lock);
		return -EAGAIN;
	}
	/*
	 * What an output shows when it changes hands is not for the new session,
	 * and frames are ignored until it is gone. An output that was off shows
	 * nothing, and must not miss a frame: a compositor may commit as soon as
	 * the connector reads connected, and then have nothing more to draw.
	 */
	if (owner_assigned &&
	    (output->framebuffer || output->cursor_framebuffer ||
	     output->cursor_position_valid)) {
		output->output_transitioning = true;
		session_transition = true;
	}
	output->output_enabled = true;
	if (owner_assigned) {
		hermes_kms_start_session_locked(output, file);
		hermes_kms_reset_acquire_history_locked(context);
	}
	output->requested_width = width;
	output->requested_height = height;
	output->requested_refresh_millihz = refresh_millihz;
	WRITE_ONCE(output->sdr_only, sdr_only);
	if (state_changed)
		output->last_enable_ns = ktime_get_ns();
	if (!was_enabled)
		output->output_enable_count++;
	request->session_id = output->session_id;
	owner_pid = output->owner_pid;
	mutex_unlock(&output->state_lock);

	request->width = width;
	request->height = height;
	request->result_flags |= HERMES_KMS_SET_OUTPUT_RESULT_CONNECTED |
		HERMES_KMS_SET_OUTPUT_RESULT_OWNER_ASSIGNED;
	if (session_transition) {
		hermes_kms_track_frame(output, NULL, NULL, NULL, false);
		hermes_kms_track_cursor(output, NULL, false);
		mutex_lock(&output->state_lock);
		output->output_transitioning = false;
		mutex_unlock(&output->state_lock);
	} else if (owner_assigned) {
		/* An export that raced with the last session's end may be back. */
		hermes_kms_drop_export_caches(output);
	}
	if (owner_assigned)
		wake_up_interruptible(&output->frame_wait);
	if (!was_enabled)
		wake_up_interruptible(&output->connection_wait);

	/* Exact repeats are successful without reprobe, hotplug, counters or logs. */
	if (!state_changed) {
		mutex_unlock(&context->lock);
		return 0;
	}

	hotplug_sent = hermes_kms_hotplug_event(output, mode_changed || sdr_changed);
	if (hotplug_sent)
		request->result_flags |= HERMES_KMS_SET_OUTPUT_RESULT_HOTPLUG_SENT;
	drm_dbg_kms(drm,
		    "%s connected virtual output %ux%u@%u mHz%s session=%llu owner_pid=%d hotplug_sent=%d\n",
		    output->output_name, width, height, (u32)refresh_millihz,
		    sdr_only ? " sdr-only" : "",
		    (unsigned long long)request->session_id,
		    owner_pid ? owner_pid : -1, hotplug_sent);
	mutex_unlock(&context->lock);

	return 0;
}
