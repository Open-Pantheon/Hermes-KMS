// SPDX-License-Identifier: GPL-2.0
/*
 * Cursor publication: the cursor plane's position, geometry and image, for
 * the separate cursor capture stream.
 */

#include "hermes_kms_drv.h"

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
	/* A commit on an output that is off leaves nothing for the next session. */
	if (state && (!output->output_enabled || output->output_transitioning)) {
		mutex_unlock(&output->state_lock);
		if (fb)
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
