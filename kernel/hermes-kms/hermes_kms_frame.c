// SPDX-License-Identifier: GPL-2.0
/*
 * Frame publication: what a commit of the primary plane makes visible to
 * capture, namely the framebuffer, its format, damage, colour and sequence.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_trace.h"

void hermes_kms_clear_frame_locked(struct hermes_kms_output *output)
{
	output->framebuffer_id = 0;
	output->framebuffer_width = 0;
	output->framebuffer_height = 0;
	memset(&output->framebuffer_crop, 0, sizeof(output->framebuffer_crop));
	output->framebuffer_format = 0;
	output->framebuffer_plane_count = 0;
	memset(output->framebuffer_pitch, 0, sizeof(output->framebuffer_pitch));
	memset(output->framebuffer_offset, 0, sizeof(output->framebuffer_offset));
	output->framebuffer_modifier = 0;
	output->framebuffer_imported = false;
	memset(output->framebuffer_exporter, 0, sizeof(output->framebuffer_exporter));
}

/*
 * The framebuffer keeps the attachment and the exporting module alive.
 * PRIME exporters often share the generic exp_name "drm". Prefer their
 * module name, and never use the mutable, userspace-supplied buffer name.
 */
static void hermes_kms_set_frame_origin_locked(struct hermes_kms_output *output,
					       struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);
	struct dma_buf *buf;
	const char *name;

	output->framebuffer_modifier = fb->modifier;
	output->framebuffer_imported = obj && obj->import_attach;
	memset(output->framebuffer_exporter, 0, sizeof(output->framebuffer_exporter));
	if (!output->framebuffer_imported)
		return;

	buf = obj->import_attach->dmabuf;
	name = buf->owner ? module_name(buf->owner) : buf->exp_name;
	if (name)
		strscpy(output->framebuffer_exporter, name,
			sizeof(output->framebuffer_exporter));
}

static void hermes_kms_set_frame_metadata_locked(struct hermes_kms_output *output,
						 const struct drm_plane_state *state)
{
	const struct drm_framebuffer *fb = state ? state->fb : NULL;
	unsigned int i;
	unsigned int plane_count = 0;

	if (!fb) {
		hermes_kms_clear_frame_locked(output);
		return;
	}

	output->framebuffer_id = fb->base.id;
	output->framebuffer_width = fb->width;
	output->framebuffer_height = fb->height;
	/* The atomic check has made this the size of the mode. */
	drm_rect_fp_to_int(&output->framebuffer_crop, &state->src);
	output->framebuffer_format = fb->format->format;
	hermes_kms_set_frame_origin_locked(output, state->fb);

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

/* Publish what the primary plane shows, or with a NULL @state, that it is off. */
void hermes_kms_track_frame(struct hermes_kms_output *output,
			    const struct drm_plane_state *state,
			    const struct drm_hermes_kms_frame_color *color,
			    const struct hermes_kms_damage *damage,
			    bool notify)
{
	struct drm_device *drm = &output->hdev->drm;
	struct drm_framebuffer *fb = state ? state->fb : NULL;
	struct drm_framebuffer *old_fb;
	u32 old_fb_id;
	u64 sequence, logged_modifier = 0;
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
	hermes_kms_set_frame_metadata_locked(output, state);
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
		struct hermes_kms_damage_rect box = damage->rect[0];
		unsigned int i;

		for (i = 1; i < damage->count; i++)
			box = hermes_kms_damage_union(&box, &damage->rect[i]);
		output->framebuffer_damage_valid = true;
		output->framebuffer_damage_x1 = box.x1;
		output->framebuffer_damage_y1 = box.y1;
		output->framebuffer_damage_x2 = box.x2;
		output->framebuffer_damage_y2 = box.y2;
	} else {
		output->framebuffer_damage_valid = false;
		output->framebuffer_damage_x1 = 0;
		output->framebuffer_damage_y1 = 0;
		output->framebuffer_damage_x2 = 0;
		output->framebuffer_damage_y2 = 0;
	}
	if (fb)
		hermes_kms_damage_record(output->damage_history, sequence, damage);
	else
		/* The next session must not learn what changed in this one. */
		hermes_kms_damage_forget(output->damage_history, sequence + 1);
	trace_frame_commit(output, sequence, damage);
	if (fb && !old_fb_id) {
		output->last_logged_framebuffer_id = fb->base.id;
		log_frame_connected = true;
		logged_modifier = output->framebuffer_modifier;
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
			 (unsigned long long)logged_modifier, fb->format->num_planes,
			 (unsigned long long)sequence);
	else if (log_frame_disconnected)
		drm_info(drm, "%s cleared active scanout framebuffer\n",
			 output->output_name);

	if (notify)
		wake_up_interruptible(&output->frame_wait);
}
