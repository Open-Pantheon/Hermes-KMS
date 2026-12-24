// SPDX-License-Identifier: GPL-2.0
/*
 * Module, platform device and DRM driver glue: parameters, probe and
 * remove, sysfs attributes, the ioctl table, init and exit.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_formats.h"

static bool initial_enabled;
bool hermes_kms_hotplug_events = true;
static bool non_desktop;
static bool hdr_enable = true;
static unsigned int hdr_reference_peak_nits;
static bool writeback;
bool hermes_kms_insecure_legacy_unbound_access;
static unsigned int initial_width = HERMES_KMS_DEFAULT_WIDTH;
static unsigned int initial_height = HERMES_KMS_DEFAULT_HEIGHT;
static unsigned int initial_refresh_hz = HERMES_KMS_DEFAULT_REFRESH_HZ;
static unsigned int outputs = HERMES_KMS_DEFAULT_OUTPUTS;
static unsigned int devices = HERMES_KMS_DEFAULT_DEVICES;
unsigned int hermes_kms_session_devices = HERMES_KMS_DEFAULT_SESSION_DEVICES;
static unsigned int registered_device_count;

module_param(initial_enabled, bool, 0444);
MODULE_PARM_DESC(initial_enabled, "Initial virtual output state");
module_param_named(hotplug_events, hermes_kms_hotplug_events, bool, 0644);
MODULE_PARM_DESC(hotplug_events, "Emit DRM hotplug events when output state changes");
module_param(non_desktop, bool, 0444);
MODULE_PARM_DESC(non_desktop, "Mark connector as non-desktop. Default false so compositors can manage Hermes as a normal virtual monitor when connected");
/*
 * Experimental, for the NVIDIA import investigation. NVIDIA's EGL import of
 * these system-memory buffers has been seen to sample correct pixels only
 * for the first ~2 MiB physically contiguous run. Backing GEM objects with a
 * huge=within_size tmpfs gives them 2 MiB folios where memory allows, which
 * tests whether that run length is what the importer depends on.
 */
static bool huge_gem;
module_param(huge_gem, bool, 0444);
MODULE_PARM_DESC(huge_gem,
		 "EXPERIMENTAL: back buffers with 2 MiB folios where available, for testing importers that mishandle scattered pages. Needs a kernel with drm_gem_huge_mnt_create(). Default false");
module_param(hdr_enable, bool, 0444);
MODULE_PARM_DESC(hdr_enable,
		 "Advertise HDR via a CTA-861 EDID extension and connector properties when the mode range supports it (default true)");
module_param(hdr_reference_peak_nits, uint, 0444);
MODULE_PARM_DESC(hdr_reference_peak_nits,
		 "Virtual HDR display reference peak and full-frame luminance in nits (100-10000, 0 leaves the EDID values unspecified)");
module_param(writeback, bool, 0444);
MODULE_PARM_DESC(writeback,
		 "Add a DRM writeback connector to each output, which copies the composed picture with the CPU (default false)");
/*
 * Load-time only, deliberately. At 0600 root could widen every output's capture
 * access on a live system, silently and mid-session: hermes_kms_file_has_access
 * starts returning true for every fd and SELECT_OUTPUT starts accepting another
 * session's active output. An escape hatch for old diagnostic clients does not
 * need to be reachable without a reload, and a reload is exactly the moment to
 * reconsider it.
 */
module_param_named(insecure_legacy_unbound_access,
		   hermes_kms_insecure_legacy_unbound_access, bool, 0444);
MODULE_PARM_DESC(insecure_legacy_unbound_access,
		 "Allow pre-v11 unbound status/capture/wait/metrics access (unsafe, load-time only, default false)");
module_param(initial_width, uint, 0444);
MODULE_PARM_DESC(initial_width, "Initial virtual output width");
module_param(initial_height, uint, 0444);
MODULE_PARM_DESC(initial_height, "Initial virtual output height");
module_param(initial_refresh_hz, uint, 0444);
MODULE_PARM_DESC(initial_refresh_hz, "Initial virtual output refresh rate");
module_param(outputs, uint, 0444);
MODULE_PARM_DESC(outputs, "Number of virtual outputs on the DRM device (1-8, default 1)");
module_param(devices, uint, 0444);
MODULE_PARM_DESC(devices, "Number of initial virtual DRM devices (0-8, default 1); 0 uses configfs only");
module_param_named(session_devices, hermes_kms_session_devices, uint, 0444);
MODULE_PARM_DESC(session_devices, "Number of private session devices (0-8). When non-zero, also creates one seat0 host device");

/*
 * The driver never reads scanout pixels, so it has no layout preference of its
 * own. What it cannot know in the kernel is which tiled/compressed layouts the
 * compositor's render GPU and the consumer's encoder both understand, and that
 * intersection is what a compositor negotiates from IN_FORMATS. Let userspace,
 * which can query both through GBM/EGL/VA, publish the list.
 */
static unsigned long long scanout_modifiers[HERMES_KMS_MAX_EXTRA_MODIFIERS];
static unsigned int scanout_modifier_count;
static u64 hermes_kms_plane_modifiers[HERMES_KMS_PLANE_MODIFIER_SLOTS];

/*
 * The advertised mode envelope. A virtual display has no panel to constrain it,
 * so these are policy rather than hardware: a streaming host wants whatever
 * geometry its remote client asked for. GET_CAPS reports the configured values
 * and the synthetic EDID's range descriptor is derived from them, so a
 * compositor and a consumer see one consistent envelope.
 */
static unsigned int min_width = HERMES_KMS_DEFAULT_MIN_WIDTH;
static unsigned int min_height = HERMES_KMS_DEFAULT_MIN_HEIGHT;
static unsigned int max_width = HERMES_KMS_DEFAULT_MAX_WIDTH;
static unsigned int max_height = HERMES_KMS_DEFAULT_MAX_HEIGHT;
static unsigned int max_refresh_hz = HERMES_KMS_DEFAULT_MAX_REFRESH_HZ;
static unsigned int physical_width_mm;
static unsigned int physical_height_mm;
static unsigned int color_depth;

module_param(min_width, uint, 0444);
MODULE_PARM_DESC(min_width, "Smallest accepted display mode width (default 640)");
module_param(min_height, uint, 0444);
MODULE_PARM_DESC(min_height, "Smallest accepted display mode height (default 480)");
module_param(max_width, uint, 0444);
MODULE_PARM_DESC(max_width, "Largest accepted display mode width (default 7680)");
module_param(max_height, uint, 0444);
MODULE_PARM_DESC(max_height, "Largest accepted display mode height (default 4320)");
module_param(max_refresh_hz, uint, 0444);
MODULE_PARM_DESC(max_refresh_hz, "Largest accepted refresh rate in Hz (default 240)");
module_param(physical_width_mm, uint, 0444);
MODULE_PARM_DESC(physical_width_mm, "Reported physical panel width in mm (0 leaves it undefined)");
module_param(physical_height_mm, uint, 0444);
MODULE_PARM_DESC(physical_height_mm, "Reported physical panel height in mm (0 leaves it undefined)");
module_param(color_depth, uint, 0444);
MODULE_PARM_DESC(color_depth, "EDID bits per primary: 8, 10, or 0 for automatic (10 with HDR, 8 with SDR)");

module_param_array(scanout_modifiers, ullong, &scanout_modifier_count, 0444);
MODULE_PARM_DESC(scanout_modifiers,
		 "Extra DRM format modifiers to advertise for scanout, beyond linear (up to 15). Any modifier is accepted regardless; this list is what IN_FORMATS-driven compositors can choose from");

static bool strict_modifiers;
module_param(strict_modifiers, bool, 0444);
MODULE_PARM_DESC(strict_modifiers,
		 "Accept only linear and scanout_modifiers, so that a compositor falls back instead of sending a layout the capture consumer can't import (default false)");

/*
 * Device ids and output identities are allocated rather than derived, because
 * cards now come and go at runtime. Deriving an output name from
 * device_index * output_count could only stay unique while every device had the
 * same output count and existed from the start; friendly names and EDID serials
 * have to remain globally distinct regardless of creation order.
 */
DEFINE_IDA(hermes_kms_device_ida);
static DEFINE_IDA(hermes_kms_output_ida);
DEFINE_MUTEX(hermes_kms_session_lock);
unsigned long hermes_kms_session_indices;
static atomic_t hermes_kms_live_devices = ATOMIC_INIT(0);

unsigned int hermes_kms_live_device_count(void)
{
	int count = atomic_read(&hermes_kms_live_devices);

	return count > 0 ? (unsigned int)count : 0;
}

/* Keep ioctl numbers/layouts identical on LP64 and newly compiled ILP32. */
static_assert(sizeof(struct drm_hermes_kms_status) == 208);
static_assert(offsetof(struct drm_hermes_kms_status, framebuffer_modifier) == 136);
static_assert(HERMES_KMS_COLORSPACE_DEFAULT == DRM_MODE_COLORIMETRY_DEFAULT);
static_assert(HERMES_KMS_COLORSPACE_BT2020_RGB == DRM_MODE_COLORIMETRY_BT2020_RGB);
static_assert(sizeof(struct drm_hermes_kms_acquire_frame2) == 224);
static_assert(sizeof(struct drm_hermes_kms_acquire_frame) == 176);
static_assert(offsetof(struct drm_hermes_kms_status, framebuffer_exporter) == 176);
static_assert(offsetof(struct drm_hermes_kms_acquire_frame, exporter) == 136);
static_assert(offsetof(struct drm_hermes_kms_acquire_frame, hold_id) == 128);
static_assert(sizeof(struct drm_hermes_kms_metrics) == 312);
static_assert(sizeof(struct drm_hermes_kms_session_access) == 72);
static_assert(sizeof(struct drm_hermes_kms_acquire_cursor) == 224);
static_assert(offsetof(struct drm_hermes_kms_acquire_cursor, reserved) == 176);
static_assert(sizeof(struct drm_hermes_kms_wait_update) == 112);

/*
 * Report the ceiling once, at module load, when the configured envelope is too
 * wide for an EDID range descriptor to state.
 *
 * A generous envelope reaches this easily and it is not an error: the limit is
 * a hyperbola (CVT's 550 us minimum vertical blanking makes the line count grow
 * with the refresh rate) while the envelope is a rectangle, so the fast corner
 * of any large envelope falls outside. Saying so once, with the refresh rate
 * that is actually representable at the configured height, turns "userspace
 * quietly refuses my 8K120 mode" into something the log already answered. The
 * pixel-clock field saturating is harmless by comparison: drm_edid.c reads 255
 * as "unspecified" and stops filtering on clock entirely.
 */
static void __init hermes_kms_report_edid_range_ceiling(void)
{
	const struct hermes_kms_edid_config config = {
		.max_width = max_width,
		.max_height = max_height,
		.max_refresh_hz = max_refresh_hz,
	};
	u8 descriptor[18] = { };
	unsigned int representable_hz;

	if (hermes_kms_fill_edid_range(descriptor, &config))
		return;

	/*
	 * hfreq = R * H / (1 - 550us * R) <= 510 kHz, solved for R with the
	 * 550us term folded into the divisor as 0.000550 * 510000 = 280.5.
	 */
	representable_hz = HERMES_KMS_EDID_MAX_HFREQ_KHZ * 1000 /
			   (max_height + 281);
	if (representable_hz > HERMES_KMS_EDID_MAX_VFREQ_HZ)
		representable_hz = HERMES_KMS_EDID_MAX_VFREQ_HZ;

	pr_info("%s: mode envelope %ux%u@%u is wider than an EDID range descriptor can state; userspace may filter modes above roughly %u Hz at %u lines\n",
		HERMES_KMS_DRIVER_NAME, max_width, max_height, max_refresh_hz,
		representable_hz, max_height);
}

/*
 * Build the INVALID-terminated list handed to drm_universal_plane_init().
 * Linear is always first so it stays the safe common denominator, and a
 * repeated or unusable entry from the module parameter is dropped rather than
 * truncating the list at the terminator.
 */
static void hermes_kms_init_plane_modifiers(void)
{
	unsigned int count = 0;
	unsigned int i;
	unsigned int j;

	hermes_kms_plane_modifiers[count++] = DRM_FORMAT_MOD_LINEAR;

	for (i = 0; i < scanout_modifier_count &&
		    count < HERMES_KMS_PLANE_MODIFIER_SLOTS - 1; i++) {
		u64 modifier = scanout_modifiers[i];

		if (!hermes_kms_modifier_listable(modifier)) {
			pr_warn("%s: ignoring 0x%llx in scanout_modifiers: %s\n",
				HERMES_KMS_DRIVER_NAME, modifier,
				modifier == DRM_FORMAT_MOD_INVALID ?
				"it names no layout" :
				"its extra memory planes can't be scanned out");
			continue;
		}
		for (j = 0; j < count; j++) {
			if (hermes_kms_plane_modifiers[j] == modifier)
				break;
		}
		if (j < count)
			continue;

		hermes_kms_plane_modifiers[count++] = modifier;
	}

	hermes_kms_plane_modifiers[count] = DRM_FORMAT_MOD_INVALID;
}

/* ACQUIRE_* need to finish copying the reply before installing files. */
static const struct drm_ioctl_desc hermes_kms_ioctls[] = {
	DRM_IOCTL_DEF_DRV(HERMES_KMS_RELEASE_FRAME,
			  hermes_kms_ioctl_release_frame,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_GET_VERSION,
			  hermes_kms_ioctl_get_version,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_GET_CAPS,
			  hermes_kms_ioctl_get_caps,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_GET_STATUS,
			  hermes_kms_ioctl_get_status,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_SET_OUTPUT,
			  hermes_kms_ioctl_set_output,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_GET_IDENTITY,
			  hermes_kms_ioctl_get_identity,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_WAIT_FRAME,
			  hermes_kms_ioctl_wait_frame,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_GET_METRICS,
			  hermes_kms_ioctl_get_metrics,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_SELECT_OUTPUT,
			  hermes_kms_ioctl_select_output,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_SESSION_ACCESS,
			  hermes_kms_ioctl_session_access,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_WAIT_UPDATE,
			  hermes_kms_ioctl_wait_update,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_EVENTS,
			  hermes_kms_ioctl_events,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_GET_DAMAGE,
			  hermes_kms_ioctl_get_damage,
			  DRM_RENDER_ALLOW),
};

static const struct file_operations hermes_kms_fops = {
	.owner = THIS_MODULE,
#ifdef FOP_UNSIGNED_OFFSET
	.fop_flags = FOP_UNSIGNED_OFFSET,
#endif
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = hermes_kms_ioctl,
	.compat_ioctl = hermes_kms_compat_ioctl,
	.poll = hermes_kms_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = drm_gem_mmap,
};

/*
 * Cross-device DMA-BUF importers can impose stricter row-stride requirements
 * than the generic shmem dumb-buffer helper. In particular, radeonsi requires
 * a 256-byte-aligned pitch for linear ARGB/XRGB buffers. Keep the visible
 * width unchanged while padding each backing row so every advertised mode can
 * be imported by the encoding GPU, not only widths that happen to align.
 */
#define HERMES_KMS_PITCH_ALIGN 256

/*
 * Importers also recompute the surface layout from the geometry and refuse a
 * buffer that is smaller than that layout needs, rather than reading past its
 * end. radeonsi does exactly this: si_texture_from_winsys_buffer() rejects the
 * import when surface.total_size exceeds the buffer, and total_size is derived
 * from a *padded* height (ac_surface.c computes
 * surf_slice_size = pitch * surf_height * bpe). A buffer covering only
 * pitch x height therefore imports on hardware that pads by nothing and is
 * rejected on hardware that pads, which is invisible for the common
 * resolutions because their heights are already aligned - 1080, 720 and 1440
 * all are - and shows up on something like 1600x1068.
 *
 * Pad the backing height so the slack is always there. 16 rows covers the
 * alignments importers are known to apply and costs at most 15 rows of
 * padding: 230 KiB on a 4K buffer, nothing on the resolutions that were
 * already aligned. The visible height is untouched; only the allocation grows.
 */
#define HERMES_KMS_IMPORT_HEIGHT_ALIGN 16

static int hermes_kms_dumb_create(struct drm_file *file,
				  struct drm_device *drm,
				  struct drm_mode_create_dumb *args)
{
	struct drm_gem_shmem_object *shmem;
	u64 line_bits;
	u64 pitch;
	u64 padded_height;
	u64 padded_size;
	int ret;

	if (args->flags || !args->width || !args->height || !args->bpp)
		return -EINVAL;
	if (check_mul_overflow((u64)args->width, (u64)args->bpp,
			       &line_bits))
		return -EOVERFLOW;
	pitch = DIV_ROUND_UP_ULL(line_bits, 8);
	if (check_add_overflow(pitch, (u64)HERMES_KMS_PITCH_ALIGN - 1,
			       &pitch))
		return -EOVERFLOW;
	pitch = round_down(pitch, (u64)HERMES_KMS_PITCH_ALIGN);
	if (!pitch || pitch > U32_MAX)
		return -E2BIG;
	args->pitch = pitch;

	padded_height = ALIGN((u64)args->height,
			      HERMES_KMS_IMPORT_HEIGHT_ALIGN);
	if (check_mul_overflow((u64)args->pitch, padded_height,
			       &padded_size))
		return -EOVERFLOW;
	/* size is output-only: never let an untrusted input value choose allocation. */
	if (check_add_overflow(padded_size, (u64)PAGE_SIZE - 1,
			       &padded_size))
		return -EOVERFLOW;
	args->size = round_down(padded_size, (u64)PAGE_SIZE);
	/* drm_gem_shmem_create() takes size_t, while the dumb UAPI uses u64. */
	if (args->size > SIZE_MAX)
		return -E2BIG;

	shmem = drm_gem_shmem_create(drm, args->size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);

	ret = drm_gem_handle_create(file, &shmem->base, &args->handle);
	drm_gem_object_put(&shmem->base);
	return ret;
}

static const struct drm_driver hermes_kms_driver = {
	/*
	 * DRIVER_RENDER exposes a render node (/dev/dri/renderD*). The frame
	 * capture consumer opens that node to call ACQUIRE_FRAME and
	 * friends, all of which are DRM_RENDER_ALLOW. A render node never holds
	 * DRM master, so the compositor (KWin/GNOME) can own the primary node
	 * (card*) and drive the modeset without an EBUSY conflict. This mirrors
	 * the EVDI model where the compositor owns the card and the consumer
	 * pulls frames through a side channel.
	 *
	 * DRIVER_SYNCOBJ*: nothing here is submitted to a GPU, but compositors
	 * ask the card they display on for timelines, not only the GPU they draw
	 * with. Without them wlroots offers its clients no explicit sync, and
	 * Aquamarine doesn't use it for its commits. DRM implements them alone.
	 */
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC |
				   DRIVER_RENDER | DRIVER_SYNCOBJ |
				   DRIVER_SYNCOBJ_TIMELINE,
	.name = HERMES_KMS_DRIVER_NAME,
	.desc = HERMES_KMS_DRIVER_DESC,
	.major = HERMES_KMS_DRIVER_MAJOR,
	.minor = HERMES_KMS_DRIVER_MINOR,
	.patchlevel = HERMES_KMS_DRIVER_PATCH,
	.fops = &hermes_kms_fops,
	.open = hermes_kms_open,
	.postclose = hermes_kms_postclose,
#ifdef CONFIG_DEBUG_FS
	.debugfs_init = hermes_kms_debugfs_init,
#endif
	.ioctls = hermes_kms_ioctls,
	.num_ioctls = ARRAY_SIZE(hermes_kms_ioctls),
#if HERMES_KMS_HAVE_SHMEM_IMPORT_NO_MAP
	.gem_prime_import = drm_gem_shmem_prime_import_no_map,
#else
	.gem_prime_import_sg_table = drm_gem_shmem_prime_import_sg_table,
#endif
	.dumb_create = hermes_kms_dumb_create,
};

static ssize_t hermes_kms_role_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct hermes_kms_device *hdev = dev_get_drvdata(dev);
	const char *role = "general";

	if (hdev) {
		if (hdev->device_role == HERMES_KMS_DEVICE_ROLE_HOST)
			role = "host";
		else if (hdev->device_role == HERMES_KMS_DEVICE_ROLE_SESSION)
			role = "session";
	}

	return sysfs_emit(buf, "%s\n", role);
}
static DEVICE_ATTR_RO(hermes_kms_role);

static ssize_t hermes_kms_session_index_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	struct hermes_kms_device *hdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", hdev ? hdev->session_index : 0);
}
static DEVICE_ATTR_RO(hermes_kms_session_index);

/*
 * The uid a card was created for, or nothing at all.
 *
 * Reads back empty rather than "0" so a udev rule can test for it with a plain
 * "?*" match: a card that names no uid must fall through to whatever broader
 * policy the installation already has, not be assigned to root explicitly.
 */
static ssize_t hermes_kms_access_uid_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	struct hermes_kms_device *hdev = dev_get_drvdata(dev);

	if (!hdev || !hdev->access_uid)
		return sysfs_emit(buf, "\n");

	return sysfs_emit(buf, "%u\n", hdev->access_uid);
}
static DEVICE_ATTR_RO(hermes_kms_access_uid);

/*
 * The host uid allowed to take control of outputs, or empty when unset.
 *
 * Root writes a decimal uid to restrict connecting and reconfiguring outputs
 * to descriptors that account opened, or "-1" (or an empty line) to clear it.
 * Clearing restores the historical rule, which for a configfs card with
 * access_uid is that uid and otherwise is any opener. Changing it does not
 * take an output away from its current owner.
 */
static ssize_t hermes_kms_control_uid_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct hermes_kms_device *hdev = dev_get_drvdata(dev);
	uid_t raw = hdev ? READ_ONCE(hdev->control_uid) : (uid_t)-1;

	if (raw == (uid_t)-1)
		return sysfs_emit(buf, "\n");

	return sysfs_emit(buf, "%u\n", raw);
}

static ssize_t hermes_kms_control_uid_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t count)
{
	struct hermes_kms_device *hdev = dev_get_drvdata(dev);
	uid_t raw = (uid_t)-1;
	int ret;

	if (!hdev)
		return -ENODEV;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!sysfs_streq(buf, "") && !sysfs_streq(buf, "-1")) {
		ret = kstrtouint(buf, 10, &raw);
		if (ret)
			return ret;
		if (raw == (uid_t)-1 ||
		    !uid_valid(make_kuid(&init_user_ns, raw)))
			return -EINVAL;
	}

	WRITE_ONCE(hdev->control_uid, raw);
	return count;
}
static DEVICE_ATTR_RW(hermes_kms_control_uid);

static void hermes_kms_free_output_identities(struct hermes_kms_device *hdev)
{
	unsigned int i;

	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];

		if (output->identity >= 0) {
			ida_free(&hermes_kms_output_ida, output->identity);
			output->identity = -1;
		}
	}
}

void hermes_kms_default_display_config(
	struct hermes_kms_display_config *display, bool dynamic)
{
	*display = (struct hermes_kms_display_config) {
		.min_width = min_width,
		.min_height = min_height,
		.max_width = max_width,
		.max_height = max_height,
		.max_refresh_hz = max_refresh_hz,
		.initial_width = initial_width,
		.initial_height = initial_height,
		.initial_refresh_hz = initial_refresh_hz,
		.physical_width_mm = physical_width_mm,
		.physical_height_mm = physical_height_mm,
		.color_depth = color_depth,
		.initial_enabled = initial_enabled,
		.non_desktop = non_desktop,
		.hdr_enable = hdr_enable,
		/* The full-frame ceiling of a virtual monitor is its peak. */
		.hdr_luminance = {
			.max = hdr_reference_peak_nits,
			.max_frame_average = hdr_reference_peak_nits,
		},
		.writeback = writeback,
		.strict_modifiers = strict_modifiers,
	};
	memcpy(display->modifiers, hermes_kms_plane_modifiers,
	       sizeof(display->modifiers));
	if (dynamic) {
		strscpy(display->manufacturer, "VRT",
			sizeof(display->manufacturer));
		strscpy(display->monitor_name, "Virtual KMS",
			sizeof(display->monitor_name));
		strscpy(display->output_prefix, "VIRTUAL-",
			sizeof(display->output_prefix));
	} else {
		strscpy(display->output_prefix, HERMES_KMS_OUTPUT_NAME_PREFIX,
			sizeof(display->output_prefix));
	}
}

static int hermes_kms_probe(struct platform_device *pdev)
{
	struct hermes_kms_device *hdev;
	struct drm_device *drm;
	const struct hermes_kms_device_config *config =
		dev_get_platdata(&pdev->dev);
	unsigned int output_count = outputs;
	unsigned int i;
	int ret;

	hdev = devm_drm_dev_alloc(&pdev->dev, &hermes_kms_driver,
				  struct hermes_kms_device, drm);
	if (IS_ERR(hdev))
		return PTR_ERR(hdev);

	drm = &hdev->drm;
	platform_set_drvdata(pdev, hdev);
	if (huge_gem) {
#if HERMES_KMS_HAVE_GEM_HUGE_MNT
		ret = drm_gem_huge_mnt_create(drm, "within_size");
		if (ret)
			drm_warn(drm, "huge_gem: could not create a huge tmpfs (%d), using regular pages\n",
				 ret);
		else if (!drm_gem_get_huge_mnt(drm))
			drm_warn(drm, "huge_gem: transparent huge pages are unavailable, using regular pages\n");
		else
			drm_info(drm, "huge_gem: buffers are backed by 2 MiB folios where available\n");
#else
		drm_warn(drm, "huge_gem: this kernel has no drm_gem_huge_mnt_create(), using regular pages\n");
#endif
	}
	hdev->device_index = pdev->id >= 0 ? pdev->id : 0;
	hdev->control_uid = (uid_t)-1;
	if (config) {
		hdev->display = config->display;
		/* A configfs-created card states its own role and topology. */
		output_count = config->outputs;
		hdev->device_role = config->role;
		hdev->session_index = config->session_index;
		hdev->session_device_count = hermes_kms_session_devices;
		hdev->access_uid = config->access_uid;
	} else if (hermes_kms_session_devices) {
		hermes_kms_default_display_config(&hdev->display, false);
		hdev->session_device_count = hermes_kms_session_devices;
		hdev->device_role = hdev->device_index == 0 ?
				      HERMES_KMS_DEVICE_ROLE_HOST :
				      HERMES_KMS_DEVICE_ROLE_SESSION;
		hdev->session_index = hdev->device_index;
	} else if (registered_device_count > 1) {
		hermes_kms_default_display_config(&hdev->display, false);
		/* Preserve the UAPI v9 devices=N all-private layout. */
		hdev->device_role = HERMES_KMS_DEVICE_ROLE_SESSION;
		hdev->session_index = hdev->device_index + 1;
		hdev->session_device_count = registered_device_count;
	} else {
		hermes_kms_default_display_config(&hdev->display, false);
		hdev->device_role = HERMES_KMS_DEVICE_ROLE_GENERAL;
		hdev->session_index = 0;
	}
	if (hdev->display.hdr_enable && !hermes_kms_hdr_range_supported(&hdev->display)) {
		drm_info(drm, "HDR unavailable: the mode range excludes CTA baseline 640x480p60\n");
		hdev->display.hdr_enable = false;
	}
	if (!hdev->display.color_depth)
		hdev->display.color_depth = hdev->display.hdr_enable ? 10 : 8;
	if (output_count < 1 || output_count > HERMES_KMS_MAX_OUTPUTS) {
		output_count = clamp(output_count, 1u,
				     (unsigned int)HERMES_KMS_MAX_OUTPUTS);
		drm_warn(drm, "outputs=%u out of range, using %u\n",
			 outputs, output_count);
	}
	hdev->output_count = output_count;

	for (i = 0; i < hdev->output_count; i++)
		hdev->outputs[i].identity = -1;

	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];
		unsigned int j;
		int identity;

		output->hdev = hdev;
		output->index = i;
		output->damage_history = drmm_kzalloc(drm,
						      sizeof(*output->damage_history),
						      GFP_KERNEL);
		if (!output->damage_history) {
			ret = -ENOMEM;
			goto err_free_identities;
		}
		/*
		 * Names and EDID serials must stay globally distinct across
		 * cards that appear and disappear independently, so take them
		 * from a module-wide allocator rather than computing them from
		 * this card's index.
		 */
		if (hdev->display.serial_base)
			identity = ida_alloc_range(&hermes_kms_output_ida,
				hdev->display.serial_base + i,
				hdev->display.serial_base + i, GFP_KERNEL);
		else
			identity = ida_alloc_min(&hermes_kms_output_ida, 1,
						 GFP_KERNEL);
		if (identity < 0) {
			if (hdev->display.serial_base)
				drm_err(drm, "serial_base=%u conflicts with a live output at offset %u\n",
					hdev->display.serial_base, i);
			ret = identity;
			goto err_free_identities;
		}
		output->identity = identity;
		snprintf(output->output_name, sizeof(output->output_name),
			 "%s%d", hdev->display.output_prefix, identity);

		if (!hermes_kms_build_output_edid(output, (u32)identity) &&
		    config && (hdev->display.max_width != max_width ||
			       hdev->display.max_height != max_height ||
			       hdev->display.max_refresh_hz != max_refresh_hz))
			drm_warn(drm, "%s: configured mode envelope exceeds the EDID range descriptor; some modes may be filtered by userspace\n",
				 output->output_name);

		mutex_init(&output->state_lock);
		INIT_LIST_HEAD(&output->readers);
		INIT_LIST_HEAD(&output->retiring_readers);
		mutex_init(&output->export_lock);
		init_waitqueue_head(&output->frame_wait);
		init_waitqueue_head(&output->connection_wait);
		atomic64_set(&output->authorization_generation, 1);
		for (j = 0; j < HERMES_KMS_TOKEN_SLOTS; j++)
			atomic64_set(&output->tokens[j].generation, 1);
		atomic64_set(&output->frame_sequence, 0);
		atomic64_set(&output->cursor_sequence, 0);
		atomic64_set(&output->vblank_count, 0);
		atomic64_set(&output->vblank_overrun_count, 0);
		spin_lock_init(&output->timer_lock);
#if HERMES_KMS_HAVE_HRTIMER_SETUP
		hrtimer_setup(&output->vblank_timer,
			      hermes_kms_vblank_timer, CLOCK_MONOTONIC,
			      HRTIMER_MODE_ABS);
#else
		hrtimer_init(&output->vblank_timer, CLOCK_MONOTONIC,
			     HRTIMER_MODE_ABS);
		output->vblank_timer.function = hermes_kms_vblank_timer;
#endif
		ratelimit_state_init(&output->output_change_ratelimit,
				     HERMES_KMS_OUTPUT_CHANGE_INTERVAL,
				     HERMES_KMS_OUTPUT_CHANGE_BURST);
		output->next_session_id = 1;
		hermes_kms_init_output_state(output);
	}

	/*
	 * Publish parent attributes before drm_dev_register() emits the DRM card
	 * uevent. The packaged rule uses them to keep the host card on seat0 and
	 * map only private session cards to dedicated seats.
	 */
	ret = device_create_file(&pdev->dev, &dev_attr_hermes_kms_role);
	if (ret)
		goto err_free_identities;
	ret = device_create_file(&pdev->dev,
				 &dev_attr_hermes_kms_session_index);
	if (ret)
		goto err_remove_role;
	ret = device_create_file(&pdev->dev, &dev_attr_hermes_kms_access_uid);
	if (ret)
		goto err_remove_session_index;
	ret = device_create_file(&pdev->dev, &dev_attr_hermes_kms_control_uid);
	if (ret)
		goto err_remove_access_uid;

	ret = hermes_kms_modeset_init(hdev);
	if (ret)
		goto err_remove_control_uid;

	ret = drm_dev_register(drm, 0);
	if (ret)
		goto err_remove_control_uid;

	atomic_inc(&hermes_kms_live_devices);

	drm_info(drm,
		 "registered Hermes-KMS virtual DRM device index=%u/%u role=%u session_index=%u/%u outputs=%u initial_enabled=%d hotplug_events=%d non_desktop=%d initial_mode=%ux%u@%u\n",
		 hdev->device_index + 1,
		 hermes_kms_live_device_count(),
		 hdev->device_role,
		 hdev->session_index,
		 hdev->session_device_count,
		 hdev->output_count,
		 hdev->display.initial_enabled,
		 hermes_kms_hotplug_events,
		 hdev->display.non_desktop,
		 hdev->outputs[0].requested_width,
		 hdev->outputs[0].requested_height,
		 hdev->outputs[0].requested_refresh_millihz / 1000);

	/*
	 * initial_enabled exists for driver development against modetest and
	 * friends. Outside that, it hands a connected connector to whatever
	 * compositor is running before Hermes can own it: the desktop extends
	 * onto a virtual output nobody streams to and the user sees a black
	 * screen. It usually arrives from a stale
	 * /etc/modprobe.d/hermes-kms.conf, which overrides the disconnected
	 * default this driver ships, so say where to look.
	 */
	if (initial_enabled)
		drm_warn(drm,
			 "initial_enabled=1 connects a virtual output with no owner; a compositor may extend the desktop onto it. Check /etc/modprobe.d for an override of the packaged initial_enabled=0 default.\n");

	return 0;

err_remove_control_uid:
	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_control_uid);
err_remove_access_uid:
	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_access_uid);
err_remove_session_index:
	device_remove_file(&pdev->dev,
			   &dev_attr_hermes_kms_session_index);
err_remove_role:
	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_role);
err_free_identities:
	hermes_kms_free_output_identities(hdev);
	return ret;
}

static void hermes_kms_remove(struct platform_device *pdev)
{
	struct hermes_kms_device *hdev = platform_get_drvdata(pdev);
	unsigned int i;

	/* Before the wakeups below, which tell subscribers (DEVICE_REMOVED). */
	WRITE_ONCE(hdev->removed, true);
	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];

		mutex_lock(&output->state_lock);
		if (output->output_enabled) {
			output->output_enabled = false;
			output->last_disable_ns = ktime_get_ns();
			output->output_disable_count++;
		}
		hermes_kms_clear_owner_locked(output);
		mutex_unlock(&output->state_lock);
		hermes_kms_track_frame(output, NULL, NULL, NULL, false);
		hermes_kms_track_cursor(output, NULL, false);
		wake_up_interruptible(&output->frame_wait);
		wake_up_interruptible(&output->connection_wait);
	}

	/*
	 * configfs makes removal an ordinary runtime operation, so a compositor
	 * can still hold this card open when it goes. drm_dev_unplug() is what
	 * makes that safe: it marks the device unplugged, so drm_ioctl() answers
	 * -ENODEV instead of running against a device that is being torn down,
	 * and it tears down userspace mappings. Plain drm_dev_unregister() only
	 * covers a device that nothing can be using any more.
	 */
	atomic_dec(&hermes_kms_live_devices);
	drm_dev_unplug(&hdev->drm);
	drm_atomic_helper_shutdown(&hdev->drm);
	/* Drain a callback that raced the final disable, outside DRM locks. */
	for (i = 0; i < hdev->output_count; i++)
		hermes_kms_vblank_shutdown(&hdev->outputs[i]);

	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];
		struct drm_framebuffer *fb;
		struct drm_framebuffer *cursor_fb;

		mutex_lock(&output->state_lock);
		fb = output->framebuffer;
		cursor_fb = output->cursor_framebuffer;
		output->framebuffer = NULL;
		output->cursor_framebuffer = NULL;
		hermes_kms_clear_frame_locked(output);
		hermes_kms_clear_cursor_metadata_locked(output);
		mutex_unlock(&output->state_lock);

		hermes_kms_drop_export_caches(output);

		if (fb)
			drm_framebuffer_put(fb);
		if (cursor_fb)
			drm_framebuffer_put(cursor_fb);
	}

	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_control_uid);
	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_access_uid);
	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_session_index);
	device_remove_file(&pdev->dev, &dev_attr_hermes_kms_role);
	hermes_kms_free_output_identities(hdev);
}

static struct platform_driver hermes_kms_platform_driver = {
	.probe = hermes_kms_probe,
#if HERMES_KMS_HAVE_PLATFORM_REMOVE_VOID
	.remove = hermes_kms_remove,
#else
	.remove_new = hermes_kms_remove,
#endif
	.driver = {
		.name = HERMES_KMS_DRIVER_NAME,
		/*
		 * There is no hardware to wait for, and both module load and
		 * configfs look at the card as soon as they have added it.
		 */
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
	},
};

static struct platform_device *
hermes_kms_platform_devices[HERMES_KMS_MAX_REGISTERED_DEVICES];

/*
 * Clamp the mode-range parameters into the hard envelope and keep them
 * mutually consistent. Everything downstream -- mode validation, GET_CAPS, the
 * EDID range descriptor, mode_config's framebuffer limits -- reads these, so a
 * nonsensical combination has to be corrected once, here, rather than produce
 * an envelope that disagrees with itself.
 */
static void __init hermes_kms_sanitize_mode_range(void)
{
	unsigned int requested_initial_width = initial_width;
	unsigned int requested_initial_height = initial_height;
	unsigned int requested_initial_refresh_hz = initial_refresh_hz;
	struct hermes_kms_display_config range;
	unsigned int requested_min_width = min_width;
	unsigned int requested_min_height = min_height;
	unsigned int requested_max_width = max_width;
	unsigned int requested_max_height = max_height;
	unsigned int requested_max_refresh_hz = max_refresh_hz;

	min_width = clamp_t(unsigned int, min_width,
			    HERMES_KMS_LIMIT_MIN_DIMENSION,
			    HERMES_KMS_LIMIT_MAX_DIMENSION);
	min_height = clamp_t(unsigned int, min_height,
			     HERMES_KMS_LIMIT_MIN_DIMENSION,
			     HERMES_KMS_LIMIT_MAX_DIMENSION);
	max_width = clamp_t(unsigned int, max_width, min_width,
			    HERMES_KMS_LIMIT_MAX_DIMENSION);
	max_height = clamp_t(unsigned int, max_height, min_height,
			     HERMES_KMS_LIMIT_MAX_DIMENSION);
	max_refresh_hz = clamp_t(unsigned int, max_refresh_hz, 1,
				 HERMES_KMS_LIMIT_MAX_REFRESH_HZ);
	if (min_width > 4095 || min_height > 4095) {
		pr_warn("%s: minimum mode exceeds EDID detailed-timing limits; limiting the minimum to 4095 pixels per axis\n",
			HERMES_KMS_DRIVER_NAME);
		min_width = min(min_width, 4095u);
		min_height = min(min_height, 4095u);
	}

	/* Static cards start in this mode, and GET_CAPS and the EDID recommend it. */
	range = (struct hermes_kms_display_config) {
		.min_width = min_width,
		.min_height = min_height,
		.max_width = max_width,
		.max_height = max_height,
		.max_refresh_hz = max_refresh_hz,
	};
	if (!hermes_kms_valid_requested_mode(&range, initial_width, initial_height,
					     (u64)initial_refresh_hz * 1000)) {
		initial_width = clamp_t(unsigned int, HERMES_KMS_DEFAULT_WIDTH,
					min_width, max_width);
		initial_height = clamp_t(unsigned int, HERMES_KMS_DEFAULT_HEIGHT,
					 min_height, max_height);
		initial_refresh_hz = min_t(unsigned int, HERMES_KMS_DEFAULT_REFRESH_HZ,
					   max_refresh_hz);
		pr_warn("%s: initial mode %ux%u@%u is out of range, using %ux%u@%u\n",
			HERMES_KMS_DRIVER_NAME, requested_initial_width,
			requested_initial_height, requested_initial_refresh_hz,
			initial_width, initial_height, initial_refresh_hz);
	}

	if (!hermes_kms_color_depth_supported(color_depth)) {
		pr_warn("%s: color_depth=%u has no matching scanout format, using automatic depth\n",
			HERMES_KMS_DRIVER_NAME, color_depth);
		color_depth = 0;
	}
	if (hdr_reference_peak_nits &&
	    (hdr_reference_peak_nits < HERMES_KMS_HDR_MIN_PEAK ||
	     hdr_reference_peak_nits > HERMES_KMS_HDR_MAX_PEAK)) {
		pr_warn("%s: hdr_reference_peak_nits=%u is outside 100-10000, leaving EDID luminance unspecified\n",
			HERMES_KMS_DRIVER_NAME, hdr_reference_peak_nits);
		hdr_reference_peak_nits = 0;
	}
	physical_width_mm = min(physical_width_mm,
				(unsigned int)HERMES_KMS_EDID_MAX_SIZE_MM);
	physical_height_mm = min(physical_height_mm,
				 (unsigned int)HERMES_KMS_EDID_MAX_SIZE_MM);
	if (!!physical_width_mm != !!physical_height_mm) {
		pr_warn("%s: physical size needs both dimensions; leaving it undefined\n",
			HERMES_KMS_DRIVER_NAME);
		physical_width_mm = physical_height_mm = 0;
	}
	if (min_width != requested_min_width ||
	    min_height != requested_min_height ||
	    max_width != requested_max_width ||
	    max_height != requested_max_height ||
	    max_refresh_hz != requested_max_refresh_hz)
		pr_warn("%s: mode range %ux%u-%ux%u@%u out of range, using %ux%u-%ux%u@%u\n",
			HERMES_KMS_DRIVER_NAME,
			requested_min_width, requested_min_height,
			requested_max_width, requested_max_height,
			requested_max_refresh_hz,
			min_width, min_height, max_width, max_height,
			max_refresh_hz);

	hermes_kms_report_edid_range_ceiling();

	if (hermes_kms_insecure_legacy_unbound_access)
		pr_warn("%s: insecure_legacy_unbound_access=1 lets any file descriptor read every output's capture stream; local capture isolation is disabled\n",
			HERMES_KMS_DRIVER_NAME);
}

static int __init hermes_kms_init(void)
{
	struct hermes_kms_edid_config static_edid_config;
	u8 static_edid[HERMES_KMS_EDID_SIZE];
	unsigned int device_count = devices;
	unsigned int i;
	int ret;

	if (hermes_kms_session_devices > HERMES_KMS_MAX_SESSION_DEVICES) {
		pr_warn("%s: session_devices=%u out of range, using %u\n",
			HERMES_KMS_DRIVER_NAME, hermes_kms_session_devices,
			HERMES_KMS_MAX_SESSION_DEVICES);
		hermes_kms_session_devices = HERMES_KMS_MAX_SESSION_DEVICES;
	}

	if (hermes_kms_session_devices) {
		if (devices != HERMES_KMS_DEFAULT_DEVICES)
			pr_warn("%s: session_devices=%u overrides devices=%u\n",
				HERMES_KMS_DRIVER_NAME, hermes_kms_session_devices, devices);
		device_count = 1 + hermes_kms_session_devices;
	} else if (device_count > HERMES_KMS_MAX_DEVICES) {
		device_count = clamp(device_count, 0u,
				     (unsigned int)HERMES_KMS_MAX_DEVICES);
		pr_warn("%s: devices=%u out of range, using %u\n",
			HERMES_KMS_DRIVER_NAME, devices, device_count);
		devices = device_count;
	}
	if (!device_count && !IS_ENABLED(CONFIG_CONFIGFS_FS))
		return -EOPNOTSUPP;
	registered_device_count = device_count;
	hermes_kms_session_indices = 0;
	if (hermes_kms_session_devices) {
		for (i = 1; i <= hermes_kms_session_devices; i++)
			set_bit(i, &hermes_kms_session_indices);
	} else if (device_count > 1) {
		for (i = 1; i <= device_count; i++)
			set_bit(i, &hermes_kms_session_indices);
	}

	hermes_kms_sanitize_mode_range();
	if (device_count) {
		static_edid_config = (struct hermes_kms_edid_config) {
			.min_width = min_width,
			.min_height = min_height,
			.max_width = max_width,
			.max_height = max_height,
			.max_refresh_hz = max_refresh_hz,
			.preferred_width = initial_width,
			.preferred_height = initial_height,
			.preferred_refresh_hz = initial_refresh_hz,
		};
		hermes_kms_build_edid(static_edid, 1, &static_edid_config);
		if (!static_edid[HERMES_KMS_EDID_DTD_OFFSET] &&
		    !static_edid[HERMES_KMS_EDID_DTD_OFFSET + 1]) {
			pr_err("%s: static mode range has no EDID-encodable preferred timing\n",
			       HERMES_KMS_DRIVER_NAME);
			return -EINVAL;
		}
	}
	hermes_kms_init_plane_modifiers();

	/*
	 * Reserve the ids the statically created cards will use, including the
	 * PLATFORM_DEVID_NONE case that probe maps to device_index 0, so a
	 * configfs card can never be handed an index that already identifies
	 * another card.
	 */
	for (i = 0; i < device_count; i++) {
		ret = ida_alloc_range(&hermes_kms_device_ida, i, i, GFP_KERNEL);
		if (ret < 0)
			goto err_free_ids;
	}

	ret = platform_driver_register(&hermes_kms_platform_driver);
	if (ret)
		goto err_free_ids;

	for (i = 0; i < device_count; i++) {
		struct platform_device *pdev;

		/*
		 * Preserve the original "hermes-kms" platform path for devices=1.
		 * Multi-device mode deliberately uses hermes-kms.0..N so udev can
		 * assign every independent DRM-master domain to a stable seat.
		 */
		pdev = platform_device_alloc(HERMES_KMS_DRIVER_NAME,
					     device_count == 1 ?
					     PLATFORM_DEVID_NONE : (int)i);
		if (!pdev) {
			ret = -ENOMEM;
			goto err_unregister_devices;
		}
		ret = platform_device_add(pdev);
		if (ret) {
			platform_device_put(pdev);
			goto err_unregister_devices;
		}
		hermes_kms_platform_devices[i] = pdev;
	}

	hermes_kms_configfs_register();
	if (!device_count && !hermes_kms_dynamic_devices_available()) {
		ret = -EOPNOTSUPP;
		goto err_unregister_devices;
	}

	pr_info("%s: module loaded devices=%u session_devices=%u outputs_per_device=%u dynamic_devices=%d\n",
		HERMES_KMS_DRIVER_NAME, device_count, hermes_kms_session_devices, outputs,
		hermes_kms_dynamic_devices_available());
	return 0;

err_unregister_devices:
	while (i > 0) {
		i--;
		platform_device_unregister(hermes_kms_platform_devices[i]);
		hermes_kms_platform_devices[i] = NULL;
	}
	platform_driver_unregister(&hermes_kms_platform_driver);
	i = device_count;
err_free_ids:
	while (i > 0)
		ida_free(&hermes_kms_device_ida, --i);
	return ret;
}

static void __exit hermes_kms_exit(void)
{
	unsigned int i;

	/*
	 * Drop the configfs groups first: each one still holding a card removes
	 * it from its release callback, and the subsystem must be gone before
	 * the platform driver it creates devices against.
	 */
	hermes_kms_configfs_unregister();

	for (i = registered_device_count; i > 0; i--) {
		if (hermes_kms_platform_devices[i - 1]) {
			platform_device_unregister(
				hermes_kms_platform_devices[i - 1]);
			hermes_kms_platform_devices[i - 1] = NULL;
		}
	}
	platform_driver_unregister(&hermes_kms_platform_driver);

	for (i = registered_device_count; i > 0; i--)
		ida_free(&hermes_kms_device_ida, i - 1);
	ida_destroy(&hermes_kms_device_ida);
	ida_destroy(&hermes_kms_output_ida);
	pr_info("%s: module unloaded\n", HERMES_KMS_DRIVER_NAME);
}

module_init(hermes_kms_init);
module_exit(hermes_kms_exit);

MODULE_AUTHOR("Hermes contributors");
MODULE_DESCRIPTION(HERMES_KMS_DRIVER_DESC);
MODULE_LICENSE("GPL");
#if HERMES_KMS_MODULE_NS_STRINGIFY
MODULE_IMPORT_NS(DMA_BUF);
#else
MODULE_IMPORT_NS("DMA_BUF");
#endif
