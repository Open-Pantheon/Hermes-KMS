// SPDX-License-Identifier: GPL-2.0
/*
 * The KMS side: synthetic EDID, connector, CRTC, software vblank,
 * primary and cursor planes, atomic checks, frame and cursor tracking.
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

/*
 * The EDID generator lives in its own header so a host-side test can exercise
 * the exact bytes the module produces. Pin the two range-descriptor constants
 * it has to restate against the kernel's own definitions.
 */
static_assert(HERMES_KMS_EDID_OFFSET_MAX_VFREQ ==
	      DRM_EDID_RANGE_OFFSET_MAX_VFREQ);
static_assert(HERMES_KMS_EDID_OFFSET_MAX_HFREQ ==
	      DRM_EDID_RANGE_OFFSET_MAX_HFREQ);
static_assert(HERMES_KMS_EDID_RANGE_LIMITS_ONLY ==
	      DRM_EDID_RANGE_LIMITS_ONLY_FLAG);

bool hermes_kms_build_output_edid(struct hermes_kms_output *output,
				  u32 serial)
{
	const struct hermes_kms_display_config *display = &output->hdev->display;
	struct hermes_kms_edid_config config = {
		.min_width = display->min_width,
		.min_height = display->min_height,
		.max_width = display->max_width,
		.max_height = display->max_height,
		.max_refresh_hz = display->max_refresh_hz,
		.preferred_width = display->initial_width,
		.preferred_height = display->initial_height,
		.preferred_refresh_hz = display->initial_refresh_hz,
		.physical_width_mm = display->physical_width_mm,
		.physical_height_mm = display->physical_height_mm,
		.color_depth = display->color_depth,
		.manufacturer = { display->manufacturer[0], display->manufacturer[1],
				  display->manufacturer[2], 0 },
	};
	bool representable;

	/*
	 * The buffer holds a base block plus one CTA-861 extension block, so it
	 * must be exactly two EDID blocks wide. This guards the HDR extension
	 * append below against a buffer that is too small to hold both blocks.
	 */
	static_assert(sizeof(output->edid) == 2 * HERMES_KMS_EDID_SIZE);

	strscpy(config.monitor_name, display->monitor_name,
		sizeof(config.monitor_name));
	representable = hermes_kms_build_edid(output->edid, serial, &config);

	/*
	 * When HDR advertisement is enabled, promote the single base block into
	 * a two-block EDID by flipping the base extension count and appending a
	 * CTA-861 extension carrying the HDR Static Metadata and BT2020
	 * Colorimetry data blocks. This is a side effect on the buffer; the
	 * return value stays the base builder's representable flag.
	 *
	 * The append refuses a base that does not already checksum, which cannot
	 * happen for a block hermes_kms_build_edid() just finalized -- so a
	 * refusal is a driver bug and worth saying out loud rather than
	 * discarding. Nothing has to unwind: a refused append leaves the
	 * extension-count byte at 0, so hermes_kms_edid_size() keeps reporting a
	 * single block and the output degrades to advertising SDR.
	 */
	if (display->hdr_enable &&
	    !hermes_kms_append_hdr_extension(output->edid,
					    display->hdr_reference_peak_nits))
		drm_warn(&output->hdev->drm,
			 "%s: HDR extension refused an invalid base EDID; advertising SDR only\n",
			 output->output_name);

	return representable;
}

/*
 * Store the connector's current state where DRM reports it. connector->status
 * is otherwise only refreshed by a probe, so a session card nobody probes
 * once its compositor has gone kept reading "connected" in sysfs after its
 * output was turned off. The same detect-and-store drm_helper_hpd_irq_event()
 * does, for one connector.
 */
static void hermes_kms_refresh_connector_status(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;
	struct drm_connector *connector = &output->connector;

	mutex_lock(&drm->mode_config.mutex);
	connector->status = drm_helper_probe_detect(connector, NULL, false);
	mutex_unlock(&drm->mode_config.mutex);
}

/*
 * The output was connected or disconnected: record it, then tell userspace
 * unless hotplug_events is off. Callers hold neither the output's state_lock
 * nor mode_config.mutex.
 */
bool hermes_kms_hotplug_event(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;

	hermes_kms_refresh_connector_status(output);

	if (!hermes_kms_hotplug_events)
		return false;

	mutex_lock(&output->state_lock);
	output->hotplug_event_count++;
	mutex_unlock(&output->state_lock);

	drm_kms_helper_hotplug_event(drm);
	return true;
}

/*
 * Re-probe the connector so get_modes() runs again with the current
 * requested geometry. A client that requests an arbitrary mode via
 * SET_OUTPUT (e.g. 1280x720@30) needs the connector to actually advertise
 * that mode before a modeset can succeed. The userspace GETCONNECTOR path
 * re-probes on its own, but a consumer that already cached the mode list -
 * or a setup running with hotplug_events disabled - would otherwise never
 * see the new mode. Force the probe directly; it is independent of the
 * hotplug_events module parameter, which only gates connection-state events.
 */
void hermes_kms_reprobe_modes(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;

	mutex_lock(&drm->mode_config.mutex);
	drm_helper_probe_single_connector_modes(&output->connector,
						output->hdev->display.max_width,
						output->hdev->display.max_height);
	mutex_unlock(&drm->mode_config.mutex);
}

void hermes_kms_clear_frame_locked(struct hermes_kms_output *output)
{
	output->framebuffer_id = 0;
	output->framebuffer_width = 0;
	output->framebuffer_height = 0;
	output->framebuffer_format = 0;
	output->framebuffer_plane_count = 0;
	memset(output->framebuffer_pitch, 0, sizeof(output->framebuffer_pitch));
	memset(output->framebuffer_offset, 0, sizeof(output->framebuffer_offset));
	output->framebuffer_modifier = 0;
}

static void hermes_kms_set_frame_metadata_locked(struct hermes_kms_output *output,
						 struct drm_framebuffer *fb)
{
	unsigned int i;
	unsigned int plane_count = 0;

	if (!fb) {
		hermes_kms_clear_frame_locked(output);
		return;
	}

	output->framebuffer_id = fb->base.id;
	output->framebuffer_width = fb->width;
	output->framebuffer_height = fb->height;
	output->framebuffer_format = fb->format->format;
	output->framebuffer_modifier = fb->modifier;

	if (fb->format->num_planes > ARRAY_SIZE(output->framebuffer_pitch))
		plane_count = ARRAY_SIZE(output->framebuffer_pitch);
	else
		plane_count = fb->format->num_planes;

	output->framebuffer_plane_count = plane_count;
	memset(output->framebuffer_pitch, 0, sizeof(output->framebuffer_pitch));
	memset(output->framebuffer_offset, 0, sizeof(output->framebuffer_offset));

	for (i = 0; i < plane_count; i++) {
		output->framebuffer_pitch[i] = fb->pitches[i];
		output->framebuffer_offset[i] = fb->offsets[i];
	}
}

void hermes_kms_track_frame(struct hermes_kms_output *output,
			    struct drm_framebuffer *fb,
			    const struct drm_hermes_kms_frame_color *color,
			    const struct drm_rect *damage,
			    bool notify)
{
	struct drm_device *drm = &output->hdev->drm;
	struct drm_framebuffer *old_fb;
	u32 old_fb_id;
	u64 sequence;
	bool log_frame_connected = false;
	bool log_frame_disconnected = false;
	bool log_color_change = false;
	struct drm_hermes_kms_frame_color logged_color = { 0 };

	if (fb)
		drm_framebuffer_get(fb);

	mutex_lock(&output->state_lock);
	/* Ignore late scanout commits while the connector is being handed over. */
	if (fb && (!output->output_enabled || output->output_transitioning)) {
		mutex_unlock(&output->state_lock);
		drm_framebuffer_put(fb);
		return;
	}
	old_fb = output->framebuffer;
	if (!fb && !old_fb) {
		mutex_unlock(&output->state_lock);
		/* Session handoff must invalidate exports even without a frame. */
		mutex_lock(&output->export_lock);
		hermes_kms_drop_export_cache_locked(&output->frame_export_cache);
		mutex_unlock(&output->export_lock);
		return;
	}
	hermes_kms_retire_readers(output, old_fb, fb);
	old_fb_id = old_fb ? old_fb->base.id : 0;
	output->framebuffer = fb;
	if (old_fb != fb) {
		output->framebuffer_generation++;
		if (!output->framebuffer_generation)
			output->framebuffer_generation++;
	}
	sequence = atomic64_inc_return(&output->frame_sequence);
	output->frame_update_count++;
	output->last_update_ns = ktime_get_ns();
	hermes_kms_set_frame_metadata_locked(output, fb);
	if (!color || memcmp(&output->frame_color, color, sizeof(*color)))
		damage = NULL;
	if (fb && color) {
		if (memcmp(&output->frame_color, color, sizeof(*color))) {
			output->color_state_change_count++;
			logged_color = *color;
			log_color_change = true;
		}
		output->frame_color = *color;
	} else {
		memset(&output->frame_color, 0, sizeof(output->frame_color));
	}
	if (fb && damage) {
		output->framebuffer_damage_valid = true;
		output->framebuffer_damage_x1 = max(damage->x1, 0);
		output->framebuffer_damage_y1 = max(damage->y1, 0);
		output->framebuffer_damage_x2 = max(damage->x2, 0);
		output->framebuffer_damage_y2 = max(damage->y2, 0);
	} else {
		output->framebuffer_damage_valid = false;
		output->framebuffer_damage_x1 = 0;
		output->framebuffer_damage_y1 = 0;
		output->framebuffer_damage_x2 = 0;
		output->framebuffer_damage_y2 = 0;
	}
	if (fb && !old_fb_id) {
		output->last_logged_framebuffer_id = fb->base.id;
		log_frame_connected = true;
	} else if (!fb && old_fb_id) {
		output->last_logged_framebuffer_id = 0;
		log_frame_disconnected = true;
	} else if (fb && output->last_logged_framebuffer_id != fb->base.id) {
		output->last_logged_framebuffer_id = fb->base.id;
		drm_dbg_kms(drm,
			    "%s scanout framebuffer changed: id=%u size=%ux%u format=0x%08x modifier=0x%016llx planes=%u sequence=%llu\n",
			    output->output_name, output->framebuffer_id,
			    output->framebuffer_width,
			    output->framebuffer_height,
			    output->framebuffer_format,
				    (unsigned long long)output->framebuffer_modifier,
				    output->framebuffer_plane_count,
				    (unsigned long long)sequence);
	}
	mutex_unlock(&output->state_lock);

	/*
	 * When the scanout framebuffer goes away (output disabled), drop the
	 * export cache so we do not pin the consumer's imported buffers. While
	 * a framebuffer is present the cache self-corrects: the export path
	 * re-exports whenever the compositor flips to a different BO. Taken
	 * outside state_lock to keep export_lock strictly below it.
	 */
	if (!fb) {
		mutex_lock(&output->export_lock);
		hermes_kms_drop_export_cache_locked(&output->frame_export_cache);
		mutex_unlock(&output->export_lock);
	}

	if (old_fb)
		drm_framebuffer_put(old_fb);

	if (log_color_change) {
		const struct hdr_metadata_infoframe *hdr =
			&logged_color.hdr.hdmi_metadata_type1;

		if (logged_color.flags & HERMES_KMS_COLOR_HDR_VALID)
			drm_info(drm,
				 "%s colour state: colorspace=%u eotf=%u max_cll=%u max_fall=%u mastering_luminance=%u..%u\n",
				 output->output_name, logged_color.colorspace,
				 hdr->eotf, hdr->max_cll, hdr->max_fall,
				 hdr->min_display_mastering_luminance,
				 hdr->max_display_mastering_luminance);
		else
			drm_info(drm, "%s colour state: colorspace=%u, SDR\n",
				 output->output_name, logged_color.colorspace);
	}

	if (log_frame_connected)
		drm_info(drm,
			 "%s first active scanout framebuffer: id=%u size=%ux%u format=0x%08x modifier=0x%016llx planes=%u sequence=%llu\n",
			 output->output_name, fb->base.id, fb->width, fb->height,
			 fb->format->format,
			 (unsigned long long)fb->modifier, fb->format->num_planes,
			 (unsigned long long)sequence);
	else if (log_frame_disconnected)
		drm_info(drm, "%s cleared active scanout framebuffer\n",
			 output->output_name);

	if (notify)
		wake_up_interruptible(&output->frame_wait);
}

void hermes_kms_clear_cursor_metadata_locked(
	struct hermes_kms_output *output)
{
	output->cursor_position_x = 0;
	output->cursor_position_y = 0;
	output->cursor_crtc_x = 0;
	output->cursor_crtc_y = 0;
	output->cursor_crtc_w = 0;
	output->cursor_crtc_h = 0;
	output->cursor_src_x = 0;
	output->cursor_src_y = 0;
	output->cursor_src_w = 0;
	output->cursor_src_h = 0;
	output->cursor_hotspot_x = 0;
	output->cursor_hotspot_y = 0;
	output->cursor_position_valid = false;
	output->cursor_hotspot_valid = false;
	output->cursor_visible = false;
	output->cursor_framebuffer_id = 0;
	output->cursor_width = 0;
	output->cursor_height = 0;
	output->cursor_format = 0;
	output->cursor_plane_count = 0;
	memset(output->cursor_pitch, 0, sizeof(output->cursor_pitch));
	memset(output->cursor_offset, 0, sizeof(output->cursor_offset));
	output->cursor_modifier = 0;
}

static u32 hermes_kms_cursor_rect_coord(s32 coordinate)
{
	return coordinate > 0 ? (u32)coordinate : 0;
}

static u32 hermes_kms_cursor_rect_extent(s32 start, s32 end)
{
	s64 extent = (s64)end - (s64)start;

	return extent > 0 ? (u32)extent : 0;
}

/*
 * Latch one cursor-plane commit as an independent capture stream. @state is
 * NULL for an explicit session teardown. The stored framebuffer reference
 * keeps both metadata and later DMA-BUF export valid after atomic state cleanup.
 */
void hermes_kms_track_cursor(struct hermes_kms_output *output,
			     const struct drm_plane_state *state,
			     bool notify)
{
	struct drm_framebuffer *fb = state ? state->fb : NULL;
	struct drm_framebuffer *old_fb;
	u64 sequence;
	u64 image_sequence;
	unsigned int plane_count = 0;
	unsigned int i;
	bool shape_changed;
	bool visible;

	if (fb)
		drm_framebuffer_get(fb);

	mutex_lock(&output->state_lock);
	if (fb && (!output->output_enabled || output->output_transitioning)) {
		mutex_unlock(&output->state_lock);
		drm_framebuffer_put(fb);
		return;
	}

	old_fb = output->cursor_framebuffer;
	if (!state && !old_fb && !output->cursor_position_valid) {
		mutex_unlock(&output->state_lock);
		mutex_lock(&output->export_lock);
		hermes_kms_drop_export_cache_locked(&output->cursor_export_cache);
		mutex_unlock(&output->export_lock);
		return;
	}

	if (fb)
		plane_count = min_t(unsigned int, fb->format->num_planes,
				    ARRAY_SIZE(output->cursor_pitch));
	shape_changed = old_fb != fb ||
			output->cursor_framebuffer_id != (fb ? fb->base.id : 0) ||
			output->cursor_width != (fb ? fb->width : 0) ||
			output->cursor_height != (fb ? fb->height : 0) ||
			output->cursor_format != (fb ? fb->format->format : 0) ||
			output->cursor_plane_count != plane_count ||
			output->cursor_modifier != (fb ? fb->modifier : 0);

	output->cursor_framebuffer = fb;
	if (shape_changed) {
		output->cursor_generation++;
		if (!output->cursor_generation)
			output->cursor_generation++;
	}
	sequence = atomic64_inc_return(&output->cursor_sequence);
	output->cursor_update_count++;
	output->cursor_last_update_ns = ktime_get_ns();

	/*
	 * GEM contents can be updated in place without changing the framebuffer
	 * identity or layout.  Conservatively make every committed cursor buffer
	 * a new image; consumers may still reuse the export cache underneath.
	 */
	if (shape_changed || (state && fb)) {
		output->cursor_image_sequence++;
		if (!output->cursor_image_sequence)
			output->cursor_image_sequence++;
	}

	if (!state) {
		hermes_kms_clear_cursor_metadata_locked(output);
	} else {
		output->cursor_position_valid = !!state->crtc;
		/*
		 * This is a universal KMS cursor plane, not a paravirtualized mouse
		 * device that requires DRIVER_CURSOR_HOTSPOT.  Compositors already
		 * account for their logical hotspot when positioning the plane, so its
		 * CRTC coordinates remain sufficient for capture.  Do not claim that
		 * the optional logical-pointer metadata was supplied by userspace.
		 */
		output->cursor_hotspot_valid = false;
		output->cursor_visible = fb && state->crtc && state->visible;
		output->cursor_position_x = state->crtc_x;
		output->cursor_position_y = state->crtc_y;
		output->cursor_crtc_x = state->dst.x1;
		output->cursor_crtc_y = state->dst.y1;
		output->cursor_crtc_w = hermes_kms_cursor_rect_extent(
			state->dst.x1, state->dst.x2);
		output->cursor_crtc_h = hermes_kms_cursor_rect_extent(
			state->dst.y1, state->dst.y2);
		output->cursor_src_x = hermes_kms_cursor_rect_coord(
			state->src.x1);
		output->cursor_src_y = hermes_kms_cursor_rect_coord(
			state->src.y1);
		output->cursor_src_w = hermes_kms_cursor_rect_extent(
			state->src.x1, state->src.x2);
		output->cursor_src_h = hermes_kms_cursor_rect_extent(
			state->src.y1, state->src.y2);
		output->cursor_hotspot_x = 0;
		output->cursor_hotspot_y = 0;
		output->cursor_framebuffer_id = fb ? fb->base.id : 0;
		output->cursor_width = fb ? fb->width : 0;
		output->cursor_height = fb ? fb->height : 0;
		output->cursor_format = fb ? fb->format->format : 0;
		output->cursor_plane_count = plane_count;
		memset(output->cursor_pitch, 0, sizeof(output->cursor_pitch));
		memset(output->cursor_offset, 0, sizeof(output->cursor_offset));
		for (i = 0; i < plane_count; i++) {
			output->cursor_pitch[i] = fb->pitches[i];
			output->cursor_offset[i] = fb->offsets[i];
		}
		output->cursor_modifier = fb ? fb->modifier : 0;
	}
	image_sequence = output->cursor_image_sequence;
	visible = output->cursor_visible;
	mutex_unlock(&output->state_lock);

	/*
	 * A different cursor image must not leave stale planes pinned in the
	 * export cache (notably when the new framebuffer has fewer planes).
	 * Export revalidation makes dropping after state_lock race-safe.
	 */
	if (shape_changed) {
		mutex_lock(&output->export_lock);
		hermes_kms_drop_export_cache_locked(&output->cursor_export_cache);
		mutex_unlock(&output->export_lock);
	}
	if (old_fb)
		drm_framebuffer_put(old_fb);

	drm_dbg_kms(&output->hdev->drm,
		    "%s cursor update sequence=%llu image=%llu visible=%d\n",
		    output->output_name, (unsigned long long)sequence,
		    (unsigned long long)image_sequence, visible);
	if (notify)
		wake_up_interruptible(&output->frame_wait);
}

static enum drm_connector_status
hermes_kms_connector_detect(struct drm_connector *connector, bool force)
{
	struct hermes_kms_output *output =
		container_of(connector, struct hermes_kms_output, connector);
	enum drm_connector_status status;

	mutex_lock(&output->state_lock);
	status = output->output_enabled ? connector_status_connected :
					  connector_status_disconnected;
	mutex_unlock(&output->state_lock);

	return status;
}

/*
 * drm_cvt_mode() rounds hdisplay down to an eight-pixel character-cell
 * boundary. That is appropriate for a physical CVT sink, but not for a
 * virtual monitor whose visible size must match a remote client's framebuffer
 * exactly (854 would otherwise become 848 and the encoded image would be
 * cropped/scaled).
 *
 * Keep CVT's blanking and sync widths, translate the horizontal timings by the
 * rounded delta, then recompute the pixel clock for the requested refresh.
 * The GEM dumb-buffer pitch remains independently aligned for DMA-BUF/VAAPI.
 */
static struct drm_display_mode *
hermes_kms_exact_cvt_mode(struct drm_device *drm, u32 width, u32 height,
			  u32 refresh_millihz)
{
	struct drm_display_mode *mode;
	int horizontal_delta;

	/* CVT needs whole Hz for blanking. Retain the original rate for the clock. */
	mode = drm_cvt_mode(drm, width, height,
			    DIV_ROUND_CLOSEST(refresh_millihz, 1000),
			    false, false, false);
	if (!mode)
		return NULL;

	horizontal_delta = (int)width - mode->hdisplay;
	if (horizontal_delta) {
		mode->hdisplay += horizontal_delta;
		mode->hsync_start += horizontal_delta;
		mode->hsync_end += horizontal_delta;
		mode->htotal += horizontal_delta;
		drm_mode_set_name(mode);
	}

	/* Even for aligned widths, CVT can miss the requested refresh.
	 * Round the clock once, after the final totals are known.
	 */
	mode->clock = DIV_ROUND_CLOSEST_ULL((u64)mode->htotal *
					   mode->vtotal * refresh_millihz,
					   1000000);

	return mode;
}

static int hermes_kms_connector_get_modes(struct drm_connector *connector)
{
	int count = 0;
	struct hermes_kms_output *output =
		container_of(connector, struct hermes_kms_output, connector);
	const struct drm_edid *drm_edid;
	struct drm_display_mode *mode, *next;
	u32 width;
	u32 height;
	u32 refresh_millihz;

	mutex_lock(&output->state_lock);
	width = output->requested_width;
	height = output->requested_height;
	refresh_millihz = output->requested_refresh_millihz;
	mutex_unlock(&output->state_lock);

	/*
	 * Attach the synthetic EDID for identity. This makes compositors treat
	 * the connector as a normal monitor (name, manufacturer, range limits)
	 * instead of warning about a missing EDID. drm_edid_connector_update()
	 * also records the EDID so userspace can read it back. The EDID's own
	 * detailed-timing modes are added too, and its first detailed timing is
	 * preferred by definition, so the CVT mode below has to clear that flag
	 * rather than just set its own.
	 */
	if (READ_ONCE(output->sdr_only) &&
	    hermes_kms_edid_size(output->edid) > HERMES_KMS_EDID_SIZE) {
		/* An SDR monitor: the base block alone, without the HDR extension. */
		u8 base[HERMES_KMS_EDID_SIZE];

		hermes_kms_edid_base_only(base, output->edid);
		drm_edid = drm_edid_alloc(base, sizeof(base));
	} else {
		drm_edid = drm_edid_alloc(output->edid,
					  hermes_kms_edid_size(output->edid));
	}
	if (drm_edid) {
		drm_edid_connector_update(connector, drm_edid);
		count += drm_edid_connector_add_modes(connector);
		drm_edid_free(drm_edid);
	}

	/*
	 * Synthesize the exact mode the userspace owner asked for. A remote
	 * streaming client can request arbitrary geometry/refresh (e.g.
	 * 1280x720@30), which neither the EDID nor the generic ladder contains.
	 * Without a matching mode the compositor/modetest atomic commit fails
	 * with "failed to find mode". Add it via CVT and mark it preferred so it
	 * is selected by default. Preserve the visible width exactly: the generic
	 * CVT helper rounds it to eight-pixel cells, which is not valid for a
	 * remote framebuffer such as 854x480.
	 */
	if (width && height && refresh_millihz) {
		mode = hermes_kms_exact_cvt_mode(connector->dev, width, height,
						refresh_millihz);
		if (mode) {
			struct drm_display_mode *probed;

			/*
			 * A connector is meant to advertise exactly one
			 * preferred mode. The EDID above already contributed
			 * one, so setting the flag here without clearing that
			 * one leaves two, and userspace picks whichever sorts
			 * first - drm_mode_sort() orders preferred modes by
			 * area, so the larger EDID timing wins and the session
			 * comes up at the wrong geometry. A compositor told to
			 * pick for itself, as an isolated session's is, has
			 * nothing else to go on.
			 */
			list_for_each_entry(probed, &connector->probed_modes, head)
				probed->type &= ~DRM_MODE_TYPE_PREFERRED;

			mode->type |= DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
			drm_mode_probed_add(connector, mode);
			count++;
			drm_info(connector->dev,
				 "get_modes added preferred exact mode requested=%ux%u active=%dx%d clock=%d vrefresh=%d name=%s\n",
				 width, height, mode->hdisplay, mode->vdisplay,
				 mode->clock,
				 drm_mode_vrefresh(mode), mode->name);
		} else {
			drm_warn(connector->dev,
				 "get_modes: exact CVT mode %ux%u@%u mHz returned NULL\n",
				 width, height, refresh_millihz);
		}
	}

	/*
	 * Also expose the standard mode ladder so a client can pick a common
	 * resolution without a SET_OUTPUT round-trip, and so the connector is
	 * never left with zero modes if CVT synthesis fails.
	 */
	count += drm_add_modes_noedid(connector,
				      output->hdev->display.max_width,
				      output->hdev->display.max_height);

	/* EDID and the standard ladder may include modes outside this card's
	 * configured minimum or refresh ceiling. Keep the userspace mode list in
	 * the same envelope that atomic_check and SET_OUTPUT enforce.
	 */
	list_for_each_entry_safe(mode, next, &connector->probed_modes, head) {
		const struct hermes_kms_display_config *display =
			&output->hdev->display;

		if (mode->hdisplay >= display->min_width &&
		    mode->vdisplay >= display->min_height &&
		    mode->hdisplay <= display->max_width &&
		    mode->vdisplay <= display->max_height &&
		    drm_mode_vrefresh(mode) <= display->max_refresh_hz)
			continue;
		list_del(&mode->head);
		drm_mode_destroy(connector->dev, mode);
		count--;
	}

	return count;
}

static int hermes_kms_connector_atomic_check(struct drm_connector *connector,
					   struct drm_atomic_commit *state)
{
	struct drm_connector_state *new =
		drm_atomic_get_new_connector_state(state, connector);
	struct drm_connector_state *old =
		drm_atomic_get_old_connector_state(state, connector);
	struct hermes_kms_output *output =
		container_of(connector, struct hermes_kms_output, connector);
	struct drm_plane_state *plane_state;
	const struct hdr_output_metadata *hdr;

	const bool hdr_allowed = output->hdev->display.hdr_enable &&
				 !READ_ONCE(output->sdr_only);

	if (new->hdr_output_metadata) {
		if (!hdr_allowed || new->hdr_output_metadata->length != sizeof(*hdr))
			return -EINVAL;
		hdr = new->hdr_output_metadata->data;
		/* The EDID advertises traditional SDR and PQ, static type 1 only. */
		if (hdr->metadata_type || hdr->hdmi_metadata_type1.metadata_type ||
		    (hdr->hdmi_metadata_type1.eotf != 0 &&
		     hdr->hdmi_metadata_type1.eotf != 2))
			return -EINVAL;
		if (hdr->hdmi_metadata_type1.eotf == 2 &&
		    new->colorspace != DRM_MODE_COLORIMETRY_BT2020_RGB)
			return -EINVAL;
	}
	if (new->colorspace != DRM_MODE_COLORIMETRY_DEFAULT &&
	    (!hdr_allowed || new->colorspace != DRM_MODE_COLORIMETRY_BT2020_RGB))
		return -EINVAL;

	if (new->crtc &&
	    (old->colorspace != new->colorspace ||
	     !drm_connector_atomic_hdr_metadata_equal(old, new))) {
		/* Serialize colour-only commits with primary flips and run flush. */
		plane_state = drm_atomic_get_plane_state(state, &output->primary);
		if (IS_ERR(plane_state))
			return PTR_ERR(plane_state);
	}
	return 0;
}

static const struct drm_connector_helper_funcs hermes_kms_connector_helper_funcs = {
	.get_modes = hermes_kms_connector_get_modes,
	.atomic_check = hermes_kms_connector_atomic_check,
};

static const struct drm_connector_funcs hermes_kms_connector_funcs = {
	.detect = hermes_kms_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static inline struct hermes_kms_output *
crtc_to_hermes_kms_output(struct drm_crtc *crtc)
{
	return container_of(crtc, struct hermes_kms_output, crtc);
}

/*
 * The normal flip retires on the first vblank. While the outgoing primary
 * still has readers we can skip that tick exactly once. Never sleep in the
 * timer. A hold on the newly published frame belongs to the NEXT flip.
 * Caller holds event_lock. Match each private event's vblank_get with a put.
 */
static void hermes_kms_finish_flip(struct hermes_kms_output *output, bool force)
{
	struct drm_crtc *crtc = &output->crtc;
	u64 ticks;

	if (!output->held_event)
		return;
	ticks = drm_crtc_vblank_count(crtc) - output->flip_start;
	if (!force && !ticks)
		return;
	if (!force && ticks == 1 && !list_empty(&output->retiring_readers)) {
		output->deferred_flip_count++;
		return;
	}
	hermes_kms_expire_readers(output);
	drm_crtc_send_vblank_event(crtc, output->held_event);
	output->held_event = NULL;
	drm_crtc_vblank_put(crtc);
}

static void hermes_kms_flip_tick(struct hermes_kms_output *output, bool force)
{
	struct drm_device *drm = &output->hdev->drm;
	unsigned long flags;

	spin_lock_irqsave(&drm->event_lock, flags);
	hermes_kms_finish_flip(output, force);
	spin_unlock_irqrestore(&drm->event_lock, flags);
}

#if HERMES_KMS_HAVE_DRM_VBLANK_TIMER
/*
 * The DRM core owns and cancels the hrtimer without waiting for its callback
 * under vblank_time_lock. Process retained flips after DRM updates its counter.
 */
static bool hermes_kms_handle_vblank_timeout(struct drm_crtc *crtc)
{
	struct hermes_kms_output *output =
		crtc_to_hermes_kms_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	u64 last_ns = READ_ONCE(output->last_vblank_callback_ns);
	u64 now_ns = ktime_get_ns();
	u64 elapsed_ns;
	u64 periods;
	u32 period_ns = READ_ONCE(vblank->framedur_ns);
	bool handled;

	if (last_ns && period_ns && now_ns > last_ns) {
		elapsed_ns = now_ns - last_ns;
		periods = div_u64(elapsed_ns, period_ns);
		if (periods > 1)
			atomic64_add(periods - 1,
				     &output->vblank_overrun_count);
	}
	WRITE_ONCE(output->last_vblank_callback_ns, now_ns);
	atomic64_inc(&output->vblank_count);

	handled = drm_crtc_handle_vblank(crtc);
	hermes_kms_flip_tick(output, !handled);
	if (!handled)
		drm_err_ratelimited(&output->hdev->drm,
				    "%s failure handling vblank\n",
				    output->output_name);

	return handled;
}
#else
/*
 * Before the DRM-owned timer helpers, vblank callbacks were supplied by the
 * driver. disable_vblank runs under vblank_time_lock, which the callback needs
 * inside drm_crtc_handle_vblank(), so it must never wait for the callback.
 * The final cancel at device removal runs outside that lock.
 */
enum hrtimer_restart hermes_kms_vblank_timer(struct hrtimer *timer)
{
	struct hermes_kms_output *output =
		container_of(timer, struct hermes_kms_output, vblank_timer);
	u64 periods;
	bool handled;

	if (!READ_ONCE(output->vblank_timer_enabled))
		return HRTIMER_NORESTART;

	periods = hrtimer_forward_now(timer, output->vblank_period);
	if (periods > 1)
		atomic64_add(periods - 1, &output->vblank_overrun_count);
	WRITE_ONCE(output->last_vblank_callback_ns, ktime_get_ns());
	atomic64_inc(&output->vblank_count);

	handled = drm_crtc_handle_vblank(&output->crtc);
	hermes_kms_flip_tick(output, !handled);
	if (!handled && READ_ONCE(output->vblank_timer_enabled))
		drm_err_ratelimited(&output->hdev->drm,
				    "%s failure handling vblank\n",
				    output->output_name);

	return READ_ONCE(output->vblank_timer_enabled) ?
		HRTIMER_RESTART : HRTIMER_NORESTART;
}

static int hermes_kms_enable_vblank(struct drm_crtc *crtc)
{
	struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);
	int period_ns = crtc->dev->vblank[drm_crtc_index(crtc)].framedur_ns;

	if (period_ns <= 0)
		return -EINVAL;

	output->vblank_period = ns_to_ktime(period_ns);
	WRITE_ONCE(output->vblank_timer_enabled, true);
	hrtimer_start(&output->vblank_timer, output->vblank_period,
		      HRTIMER_MODE_REL);
	return 0;
}

static void hermes_kms_disable_vblank(struct drm_crtc *crtc)
{
	struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);

	WRITE_ONCE(output->vblank_timer_enabled, false);
	hrtimer_try_to_cancel(&output->vblank_timer);
}
#endif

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
#if HERMES_KMS_HAVE_DRM_VBLANK_TIMER
	DRM_CRTC_VBLANK_TIMER_FUNCS,
#else
	.enable_vblank = hermes_kms_enable_vblank,
	.disable_vblank = hermes_kms_disable_vblank,
#endif
};

static enum drm_mode_status
hermes_kms_plane_mode_valid(const struct hermes_kms_display_config *display,
			    const struct drm_display_mode *mode);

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
	WRITE_ONCE(output->last_vblank_callback_ns, 0);
	mutex_unlock(&output->state_lock);

	/*
	 * Compute the vblank timestamping constants (framedur_ns/linedur_ns)
	 * for the active mode before enabling vblank, so the vblank timer period
	 * and get_vblank_timestamp() are accurate. Required for timer-driven
	 * vblank; without it framedur_ns stays zero.
	 */
	drm_calc_timestamping_constants(crtc, &crtc->state->mode);

	drm_crtc_vblank_on(crtc);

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

	mutex_lock(&output->state_lock);
	output->last_disable_ns = ktime_get_ns();
	mutex_unlock(&output->state_lock);
	hermes_kms_track_frame(output, NULL, NULL, NULL, false);
	hermes_kms_track_cursor(output, NULL, false);
	wake_up_interruptible(&output->frame_wait);

	drm_info(&output->hdev->drm, "%s disabled virtual display\n",
		 output->output_name);
}

static void hermes_kms_crtc_atomic_flush(struct drm_crtc *crtc,
					 struct drm_atomic_commit *state)
{
	struct hermes_kms_output *output =
		crtc_to_hermes_kms_output(crtc);
	struct drm_plane *plane = &output->primary;
	struct drm_plane_state *cursor_state;
	struct drm_plane_state *old_plane_state;
	struct drm_plane_state *new_plane_state;
	struct drm_rect damage;
	bool have_damage = false;
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, &output->connector);
	struct drm_hermes_kms_frame_color color = {
		.flags = HERMES_KMS_COLOR_VALID | HERMES_KMS_COLOR_RGB_FULL_RANGE,
	};

	if (WARN_ON(!conn_state))
		return;
	color.colorspace = conn_state->colorspace;
	if (conn_state->hdr_output_metadata) {
		const struct hdr_output_metadata *hdr =
			conn_state->hdr_output_metadata->data;

		color.flags |= HERMES_KMS_COLOR_HDR_VALID;
		/* Copy fields, not the blob's untrusted trailing padding. */
		color.hdr.metadata_type = hdr->metadata_type;
		color.hdr.hdmi_metadata_type1 = hdr->hdmi_metadata_type1;
	}

	new_plane_state = drm_atomic_get_new_plane_state(state, plane);
	if (new_plane_state) {
		old_plane_state = drm_atomic_get_old_plane_state(state, plane);
		if (new_plane_state->fb && new_plane_state->crtc)
			have_damage = drm_atomic_helper_damage_merged(
				old_plane_state, new_plane_state, &damage);

		/*
		 * Latch framebuffer, damage and sequence together. A cursor-only
		 * commit has no new primary state and deliberately does not advance
		 * the capture sequence.
		 */
		hermes_kms_track_frame(output, new_plane_state->fb, &color,
				       have_damage ? &damage : NULL, false);
	}
	cursor_state = drm_atomic_get_new_plane_state(state, &output->cursor);
	if (cursor_state)
		hermes_kms_track_cursor(output, cursor_state, false);
	if (new_plane_state || cursor_state)
		wake_up_interruptible(&output->frame_wait);

	spin_lock_irq(&crtc->dev->event_lock);
	if (crtc->state->event) {
		/*
		 * Atomic helpers serialize flips on a CRTC through flip_done.
		 * A held event stays private until the timer sends it. Ordinary
		 * events and their vblank references remain managed by DRM.
		 */
		if (drm_crtc_vblank_get(crtc) != 0) {
			hermes_kms_expire_readers(output);
			drm_crtc_send_vblank_event(crtc, crtc->state->event);
		} else if (!list_empty(&output->retiring_readers) && !output->held_event) {
			output->flip_start = drm_crtc_vblank_count(crtc);
			output->held_event = crtc->state->event;
		} else {
			drm_crtc_arm_vblank_event(crtc, crtc->state->event);
		}
		crtc->state->event = NULL;
	} else if (new_plane_state && !output->held_event) {
		/* Without a completion event we cannot promise retention. */
		hermes_kms_expire_readers(output);
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

static const struct drm_crtc_helper_funcs hermes_kms_crtc_helper_funcs = {
	.atomic_check = hermes_kms_crtc_atomic_check,
	.atomic_enable = hermes_kms_crtc_atomic_enable,
	.atomic_disable = hermes_kms_crtc_atomic_disable,
	.atomic_flush = hermes_kms_crtc_atomic_flush,
#if HERMES_KMS_HAVE_DRM_VBLANK_TIMER
	.handle_vblank_timeout = hermes_kms_handle_vblank_timeout,
#endif
};

static enum drm_mode_status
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
 * ACQUIRE_FRAME reports the modifier verbatim so the encoder imports exactly
 * what was scanned out.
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

	ret = drm_connector_init(drm, &output->connector,
				 &hermes_kms_connector_funcs,
				 DRM_MODE_CONNECTOR_VIRTUAL);
	if (ret)
		return ret;

	drm_connector_helper_add(&output->connector,
				 &hermes_kms_connector_helper_funcs);

	/*
	 * drm_connector_init() attaches the EDID property to every connector
	 * type except VIRTUAL and WRITEBACK, on the assumption that neither has
	 * an EDID to publish. This one does, so attach it explicitly. Without
	 * this, drm_edid_connector_update() fails with -EINVAL because the
	 * property is not on the object, the synthetic EDID never reaches
	 * userspace, and the connector's sysfs "edid" reads back empty — so the
	 * identity and range limits it carries are silently absent, which is
	 * precisely what they exist to provide.
	 */
	drm_connector_attach_edid_property(&output->connector);

	/*
	 * HDR advertisement needs the EDID CTA extension (HDR Static Metadata +
	 * BT2020 Colorimetry blocks, built when hdr_enable is set) together with
	 * two connector properties: HDR_OUTPUT_METADATA, so a compositor has
	 * somewhere to write HDR output state, and Colorspace, so it can select
	 * BT2020. Gated by the same hdr_enable flag so all three mechanisms are
	 * always enabled together.
	 */
	if (output->hdev->display.hdr_enable) {
		/*
		 * Deliberately called for its effect only. This helper returned
		 * int through 7.1 and returns void from 7.2 on, so assigning the
		 * result is a compile error on current kernels and testing it
		 * would not build across the range the driver supports. It has no
		 * failure path worth branching on either way: it attaches a
		 * property the DRM core created at init.
		 */
		drm_connector_attach_hdr_output_metadata_property(&output->connector);

		/*
		 * KWin gates HDR behind Capability::WideColorGamut, which needs a
		 * connector "Colorspace" property advertising BT2020 (together with
		 * the EDID's BT2020 Colorimetry block) before it will set
		 * HighDynamicRange. Create and attach it here so all three HDR
		 * advertisement mechanisms flip together with hdr_enable.
		 *
		 * Only BT2020_RGB is requested: drm_mode_create_colorspace_property()
		 * ORs in BIT(DRM_MODE_COLORIMETRY_DEFAULT) itself, so naming Default
		 * here would just restate what the helper already guarantees.
		 */
		ret = drm_mode_create_hdmi_colorspace_property(
			&output->connector,
			BIT(DRM_MODE_COLORIMETRY_BT2020_RGB));
		if (ret)
			return ret;

		ret = drm_connector_attach_colorspace_property(&output->connector);
		if (ret)
			return ret;
	}

	/*
	 * Do not set the connector PATH property here. That property is
	 * reserved for DP-MST tunnelled connectors: drm_connector_set_path_property()
	 * returns -EINVAL on a plain DRM_MODE_CONNECTOR_VIRTUAL connector, and a
	 * PATH blob would mislead userspace (KScreen/KWin) into treating Hermes as
	 * an MST sink. The connector keeps its kernel-assigned "Virtual-N" name,
	 * which is what compositors enumerate. The friendly identity is reported
	 * separately via DRM_IOCTL_HERMES_KMS_GET_IDENTITY (output_name).
	 */

	output->connector.display_info.non_desktop =
		output->hdev->display.non_desktop;
	if (drm->mode_config.non_desktop_property)
		drm_object_attach_property(&output->connector.base,
					   drm->mode_config.non_desktop_property,
					   output->hdev->display.non_desktop ? 1 : 0);
	output->connector.polled = DRM_CONNECTOR_POLL_CONNECT |
				   DRM_CONNECTOR_POLL_DISCONNECT;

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
