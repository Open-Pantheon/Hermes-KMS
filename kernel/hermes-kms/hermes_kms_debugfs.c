// SPDX-License-Identifier: GPL-2.0
/*
 * debugfs statistics.
 */

#include "hermes_kms_drv.h"

#ifdef CONFIG_DEBUG_FS
/*
 * /sys/kernel/debug/dri/<n>/hermes_kms_stats — a human-readable dump of the
 * telemetry counters the ioctls already maintain, so the driver can be
 * inspected (pacing, export health, vblank overruns) without a userspace
 * client. Read-only; values are sampled under state_lock for consistency.
 */
static int hermes_kms_stats_show(struct seq_file *m, void *data)
{
	struct drm_debugfs_entry *entry = m->private;
	struct drm_device *drm = entry->dev;
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	unsigned int i;

	seq_printf(m, "output_count:          %u\n", hdev->output_count);
	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];

		mutex_lock(&output->state_lock);
		seq_printf(m, "\n[%s]\n", output->output_name);
		seq_printf(m, "output_enabled:        %d\n",
			   output->output_enabled);
		seq_printf(m, "owner_pid:             %d\n", output->owner_pid);
		seq_printf(m, "session_id:            %llu\n",
			   output->session_id);
		seq_printf(m, "bound_fd_count:        %u\n",
			   output->bound_count);
		seq_printf(m, "bind_count:            %llu\n",
			   output->bind_count);
		seq_printf(m, "bind_reject_count:     %llu\n",
			   output->bind_reject_count);
		seq_printf(m, "unbind_count:          %llu\n",
			   output->unbind_count);
		seq_printf(m, "binding_revoke_count:  %llu\n",
			   output->binding_revoke_count);
		seq_printf(m, "token_issue_count:     %llu\n",
			   output->consumer_token_issue_count);
		seq_printf(m, "token_revoke_count:    %llu\n",
			   output->consumer_token_revoke_count);
		seq_printf(m, "cross_session_buffers: %llu\n",
			   output->cross_session_buffer_export_count);
		seq_printf(m, "requested_mode:        %ux%u@%u\n",
			   output->requested_width, output->requested_height,
			   DIV_ROUND_CLOSEST(output->requested_refresh_millihz, 1000));
		seq_printf(m, "requested_refresh_millihz: %u\n",
			   output->requested_refresh_millihz);
		seq_printf(m, "vrr_enabled:           %d\n",
			   READ_ONCE(output->vrr_enabled));
		seq_printf(m, "vblank_period_ns:      %d\n",
			   READ_ONCE(drm->vblank[drm_crtc_index(&output->crtc)].framedur_ns));
		seq_printf(m, "vblank_count:          %llu\n",
			   (unsigned long long)atomic64_read(
				   &output->vblank_count));
		seq_printf(m, "vblank_overrun_count:  %llu\n",
			   (unsigned long long)atomic64_read(
				   &output->vblank_overrun_count));
		seq_printf(m, "frame_sequence:        %llu\n",
			   (unsigned long long)atomic64_read(
				   &output->frame_sequence));
		seq_printf(m, "frame_update_count:    %llu\n",
			   output->frame_update_count);
		seq_printf(m, "color_state_changes:   %llu\n",
			   output->color_state_change_count);
		seq_printf(m, "color_flags:           0x%x\n",
			   output->frame_color.flags);
		seq_printf(m, "colorspace:            %u\n",
			   output->frame_color.colorspace);
		seq_printf(m, "edid_luminance:        max=%u max_average=%u min=%u\n",
			   output->hdr_luminance.max,
			   output->hdr_luminance.max_frame_average,
			   output->hdr_luminance.min);
		if (output->frame_color.flags & HERMES_KMS_COLOR_HDR_VALID) {
			const struct hdr_metadata_infoframe *hdr =
				&output->frame_color.hdr.hdmi_metadata_type1;

			seq_printf(m,
				   "hdr_metadata:          eotf=%u max_cll=%u max_fall=%u mastering=%u..%u\n",
				   hdr->eotf, hdr->max_cll, hdr->max_fall,
				   hdr->min_display_mastering_luminance,
				   hdr->max_display_mastering_luminance);
		} else {
			seq_puts(m, "hdr_metadata:          none\n");
		}
		seq_printf(m, "cursor_sequence:       %llu\n",
			   (unsigned long long)atomic64_read(
				   &output->cursor_sequence));
		seq_printf(m, "cursor_image_sequence: %llu\n",
			   output->cursor_image_sequence);
		seq_printf(m, "cursor_update_count:   %llu\n",
			   output->cursor_update_count);
		seq_printf(m, "cursor_acquire_count:  %llu\n",
			   output->cursor_acquire_count);
		seq_printf(m, "cursor_wait_count:     %llu\n",
			   output->cursor_wait_count);
		seq_printf(m, "cursor_visible:        %d\n",
			   output->cursor_visible);
		seq_printf(m, "acquire_count:         %llu\n",
			   output->acquire_count);
		seq_printf(m, "acquire_no_frame:      %llu\n",
			   output->acquire_no_frame_count);
		seq_printf(m, "dmabuf_export_count:   %llu\n",
			   output->dmabuf_export_count);
		seq_printf(m, "dmabuf_export_fail:    %llu\n",
			   output->dmabuf_export_fail_count);
		mutex_lock(&output->export_lock);
		seq_printf(m, "export_cache_frame_hit: %llu\n",
			   output->frame_export_cache.hit_count);
		seq_printf(m, "export_cache_frame_miss: %llu\n",
			   output->frame_export_cache.miss_count);
		seq_printf(m, "export_cache_cursor_hit: %llu\n",
			   output->cursor_export_cache.hit_count);
		seq_printf(m, "export_cache_cursor_miss: %llu\n",
			   output->cursor_export_cache.miss_count);
		mutex_unlock(&output->export_lock);
		seq_printf(m, "sync_file_export:      %llu\n",
			   output->sync_file_export_count);
		seq_printf(m, "sync_file_export_fail: %llu\n",
			   output->sync_file_export_fail_count);
		seq_printf(m, "wait_count:            %llu\n",
			   output->wait_count);
		seq_printf(m, "wait_timeout_count:    %llu\n",
			   output->wait_timeout_count);
		seq_printf(m, "hotplug_event_count:   %llu\n",
			   output->hotplug_event_count);
		seq_printf(m, "output_enable_count:   %llu\n",
			   output->output_enable_count);
		seq_printf(m, "output_disable_count:  %llu\n",
			   output->output_disable_count);
		mutex_unlock(&output->state_lock);
	}
	return 0;
}

static const struct drm_debugfs_info hermes_kms_debugfs_list[] = {
	{ "hermes_kms_stats", hermes_kms_stats_show, 0, NULL },
};

void hermes_kms_debugfs_init(struct drm_minor *minor)
{
	drm_debugfs_add_files(minor->dev, hermes_kms_debugfs_list,
			      ARRAY_SIZE(hermes_kms_debugfs_list));
}
#endif /* CONFIG_DEBUG_FS */
