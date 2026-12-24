// SPDX-License-Identifier: GPL-2.0
/*
 * Connector: the synthetic EDID, connection status and hotplug events, the
 * advertised modes and the connector's atomic check.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_trace.h"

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
					     &display->hdr_luminance))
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
bool hermes_kms_hotplug_event(struct hermes_kms_output *output, bool reprobe)
{
	struct drm_device *drm = &output->hdev->drm;
	bool sent = false;
	int idx;

	/* Unplug must drain both the connector probe and the notification. */
	if (!drm_dev_enter(drm, &idx))
		return false;
	if (READ_ONCE(output->hdev->removed))
		goto out;
	if (reprobe)
		hermes_kms_reprobe_modes(output);
	hermes_kms_refresh_connector_status(output);
	trace_output_hotplug(output, hermes_kms_hotplug_events);

	if (!hermes_kms_hotplug_events)
		goto out;

	mutex_lock(&output->state_lock);
	output->hotplug_event_count++;
	mutex_unlock(&output->state_lock);

	drm_kms_helper_hotplug_event(drm);
	sent = true;
out:
	drm_dev_exit(idx);
	return sent;
}

/*
 * Re-probe the connector so get_modes() runs again with the current
 * requested geometry. A client that requests an arbitrary mode via
 * SET_OUTPUT (e.g. 1280x720@30) needs the connector to actually advertise
 * that mode before a modeset can succeed. An output that comes back in the
 * mode it had needs it too: a probe while it was disconnected emptied the
 * list, and it would read connected without a single mode. The userspace
 * GETCONNECTOR path re-probes on its own, but a consumer that already cached
 * the mode list - or a setup running with hotplug_events disabled - would
 * otherwise never see the new mode. Force the probe directly; it is independent
 * of the hotplug_events module parameter, which only gates connection-state
 * events.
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
VISIBLE_IF_TESTED struct drm_display_mode *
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

/*
 * Drop the probed modes outside the card's configured range, and return how
 * many there were. It is the range that atomic_check and SET_OUTPUT enforce.
 */
int hermes_kms_prune_modes(struct drm_connector *connector,
			   const struct hermes_kms_display_config *display)
{
	struct drm_display_mode *mode;
	struct drm_display_mode *next;
	int pruned = 0;

	list_for_each_entry_safe(mode, next, &connector->probed_modes, head) {
		if (hermes_kms_plane_mode_valid(display, mode) == MODE_OK)
			continue;
		list_del(&mode->head);
		drm_mode_destroy(connector->dev, mode);
		pruned++;
	}

	return pruned;
}

/* Ask compositors to leave the output alone (non_desktop=1). */
static void hermes_kms_mark_non_desktop(struct drm_connector *connector)
{
	connector->display_info.non_desktop = true;
	drm_object_property_set_value(&connector->base,
				      connector->dev->mode_config.non_desktop_property, 1);
}

static int hermes_kms_connector_get_modes(struct drm_connector *connector)
{
	int count = 0;
	struct hermes_kms_output *output =
		container_of(connector, struct hermes_kms_output, connector);
	struct hermes_kms_hdr_luminance luminance;
	u8 edid[sizeof(output->edid)];
	const struct drm_edid *drm_edid;
	struct drm_display_mode *mode;
	u32 width;
	u32 height;
	u32 refresh_millihz;

	mutex_lock(&output->state_lock);
	width = output->requested_width;
	height = output->requested_height;
	refresh_millihz = output->requested_refresh_millihz;
	luminance = output->hdr_luminance;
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
	memcpy(edid, output->edid, sizeof(edid));
	if (hermes_kms_edid_size(edid) > HERMES_KMS_EDID_SIZE) {
		/* An SDR monitor has the base block alone. */
		if (READ_ONCE(output->sdr_only))
			hermes_kms_edid_base_only(edid, output->edid);
		else
			hermes_kms_append_hdr_extension(edid, &luminance);
	}
	drm_edid = drm_edid_alloc(edid, hermes_kms_edid_size(edid));
	if (drm_edid) {
		drm_edid_connector_update(connector, drm_edid);
		count += drm_edid_connector_add_modes(connector);
		drm_edid_free(drm_edid);
	}
	/* Reading an EDID that doesn't say so takes the mark off again. */
	if (output->hdev->display.non_desktop)
		hermes_kms_mark_non_desktop(connector);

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
			drm_dbg_kms(connector->dev,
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

	/* The EDID and the ladder may include modes this card does not take. */
	return count - hermes_kms_prune_modes(connector, &output->hdev->display);
}

/* Whether the monitor that the EDID describes can show this HDR metadata. */
static bool hermes_kms_hdr_metadata_valid(const struct drm_property_blob *blob)
{
	const struct hdr_output_metadata *hdr = blob->data;

	/* The EDID advertises traditional SDR and PQ, static type 1 only. */
	return blob->length == sizeof(*hdr) && !hdr->metadata_type &&
	       !hdr->hdmi_metadata_type1.metadata_type &&
	       (hdr->hdmi_metadata_type1.eotf == 0 ||
		hdr->hdmi_metadata_type1.eotf == 2);
}

/*
 * Judge what a commit asks for, not what it finds. SET_OUTPUT can turn an output
 * that shows HDR into an SDR monitor, and a commit that turns the output off
 * brings the connector's state along as it is. Refusing HDR that an earlier
 * commit left on would refuse that too, and removing a framebuffer and unloading
 * the driver rely on it. For the same reason each property may go back to SDR by
 * itself.
 */
static int hermes_kms_connector_atomic_check(struct drm_connector *connector,
					   struct drm_atomic_commit *state)
{
	struct drm_connector_state *new =
		drm_atomic_get_new_connector_state(state, connector);
	struct drm_connector_state *old =
		drm_atomic_get_old_connector_state(state, connector);
	struct hermes_kms_output *output =
		container_of(connector, struct hermes_kms_output, connector);
	const bool hdr_allowed = output->hdev->display.hdr_enable &&
				 !READ_ONCE(output->sdr_only);
	const bool new_colorspace = old->colorspace != new->colorspace;
	const bool new_metadata = !drm_connector_atomic_hdr_metadata_equal(old, new);
	const struct drm_property_blob *metadata = new->hdr_output_metadata;
	const struct hdr_output_metadata *hdr = metadata ? metadata->data : NULL;
	struct drm_crtc_state *crtc_state;
	struct drm_plane_state *plane_state;

	if (!new_colorspace && !new_metadata)
		return 0;

	if (new_metadata && metadata &&
	    (!hdr_allowed || !hermes_kms_hdr_metadata_valid(metadata)))
		return -EINVAL;
	if (new_colorspace && new->colorspace != DRM_MODE_COLORIMETRY_DEFAULT &&
	    (!hdr_allowed || new->colorspace != DRM_MODE_COLORIMETRY_BT2020_RGB))
		return -EINVAL;
	/*
	 * PQ is only ever BT.2020. That is not for an SDR monitor, where both have
	 * to go, nor for an output that the commit leaves off: it shows neither,
	 * and turning it off must not depend on tidying up first.
	 */
	crtc_state = new->crtc ? drm_atomic_get_new_crtc_state(state, new->crtc) : NULL;
	if (hdr_allowed && crtc_state && crtc_state->active &&
	    hdr && hdr->hdmi_metadata_type1.eotf == 2 &&
	    new->colorspace != DRM_MODE_COLORIMETRY_BT2020_RGB)
		return -EINVAL;

	if (new->crtc) {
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

/* Create the output's connector with its EDID, HDR and non-desktop properties. */
int hermes_kms_connector_init(struct hermes_kms_output *output)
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

	ret = drm_connector_attach_vrr_capable_property(&output->connector);
	if (ret)
		return ret;
	drm_connector_set_vrr_capable_property(&output->connector, true);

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

	if (output->hdev->display.non_desktop)
		hermes_kms_mark_non_desktop(&output->connector);
	output->connector.polled = DRM_CONNECTOR_POLL_CONNECT |
				   DRM_CONNECTOR_POLL_DISCONNECT;

	return 0;
}
