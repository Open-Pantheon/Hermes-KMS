// SPDX-License-Identifier: GPL-2.0
/*
 * Hermes-KMS - reusable DRM/KMS virtual display and capture driver.
 *
 * Policy and application identity intentionally stay in userspace. The kernel
 * interface exposes generic virtual outputs, fd-scoped ownership and opaque
 * session capabilities for trusted capture handoff.
 */

#include <linux/module.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/capability.h>
#include <linux/cleanup.h>
#include <linux/compat.h>
#include <linux/configfs.h>
#include <linux/cred.h>
#include <linux/idr.h>
#include <crypto/algapi.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/nospec.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/ratelimit.h>
#include <linux/dma-buf.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-array.h>
#include <linux/dma-resv.h>
#include <linux/fdtable.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/hrtimer.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/version.h>
#include <linux/wait.h>

#ifndef HERMES_KMS_FENCE_ARRAY_SIGNAL_ON_ANY
#define HERMES_KMS_FENCE_ARRAY_SIGNAL_ON_ANY \
	(LINUX_VERSION_CODE < KERNEL_VERSION(7, 2, 0))
#endif

#include <drm/hermes_kms_drm.h>

#include "hermes_kms_edid.h"

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_mode_object.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_prime.h>
#include <drm/drm_vblank.h>
#if HERMES_KMS_HAVE_DRM_VBLANK_TIMER
#include <drm/drm_vblank_helper.h>
#endif

/*
 * Linux 7.2 renamed struct drm_atomic_state to struct drm_atomic_commit -- the
 * object was always one commit's worth of state, never the device's entire
 * state -- and retyped every atomic helper callback with it. Nothing else about
 * those callbacks changed, so the source stays on the current upstream name and
 * maps it back on older kernels.
 *
 * kbuild probes the target kernel's own drm_atomic.h and defines
 * HERMES_KMS_HAVE_DRM_ATOMIC_COMMIT, so a tree that backported the rename is
 * detected as well; LINUX_VERSION_CODE is the fallback for when that header
 * could not be read. Drop this block once 7.2 is the oldest kernel we build
 * against.
 *
 * Before 7.2 this also shadows the blocking commit function of the same name,
 * drm_atomic_commit(). The driver never calls it, and a call added later would
 * fail to build rather than do something else.
 */
#ifndef HERMES_KMS_HAVE_DRM_ATOMIC_COMMIT
#define HERMES_KMS_HAVE_DRM_ATOMIC_COMMIT \
	(LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0))
#endif

#if !HERMES_KMS_HAVE_DRM_ATOMIC_COMMIT
#define drm_atomic_commit drm_atomic_state
#endif

/*
 * Linux 7.3 gave the CRTC and plane function tables an atomic_create_state
 * callback, and 7.4 removed their .reset in its favour: drm_mode_config_reset()
 * now builds CRTC and plane state only through atomic_create_state. On 7.3,
 * which has both, it prefers .reset and falls back to the new callback, so
 * either one works there.
 *
 * kbuild probes the target kernel's own drm_crtc.h and drm_plane.h and defines
 * HERMES_KMS_HAVE_DRM_CRTC_ATOMIC_CREATE_STATE and
 * HERMES_KMS_HAVE_DRM_PLANE_ATOMIC_CREATE_STATE, so a tree that backported the
 * callback is detected as well; LINUX_VERSION_CODE is the fallback for when
 * those headers could not be read. Headers without the callback keep the
 * legacy .reset path. The connector is unaffected: it keeps .reset everywhere.
 */
#ifndef HERMES_KMS_HAVE_DRM_CRTC_ATOMIC_CREATE_STATE
#define HERMES_KMS_HAVE_DRM_CRTC_ATOMIC_CREATE_STATE \
	(LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0))
#endif

/* .fb_create gained the format info drm_mode_addfb2 already looked up. */
#ifndef HERMES_KMS_HAVE_FB_CREATE_FORMAT_INFO
#define HERMES_KMS_HAVE_FB_CREATE_FORMAT_INFO \
	(LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0))
#endif

#ifndef HERMES_KMS_HAVE_DRM_PLANE_ATOMIC_CREATE_STATE
#define HERMES_KMS_HAVE_DRM_PLANE_ATOMIC_CREATE_STATE \
	(LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0))
#endif

#define HERMES_KMS_DRIVER_NAME "hermes-kms"
#define HERMES_KMS_DRIVER_DESC "Hermes virtual KMS display"
#define HERMES_KMS_DRIVER_DATE "20260625"
#define HERMES_KMS_DRIVER_MAJOR 0
#define HERMES_KMS_DRIVER_MINOR 4
#define HERMES_KMS_DRIVER_PATCH 1
#define HERMES_KMS_OUTPUT_NAME_PREFIX "HERMES-"
#define HERMES_KMS_DEFAULT_OUTPUTS 1
#define HERMES_KMS_MAX_OUTPUTS 8
#define HERMES_KMS_DEFAULT_DEVICES 1
#define HERMES_KMS_MAX_DEVICES 8
#define HERMES_KMS_DEFAULT_SESSION_DEVICES 0
#define HERMES_KMS_MAX_SESSION_DEVICES 8
#define HERMES_KMS_MAX_REGISTERED_DEVICES \
	(1 + HERMES_KMS_MAX_SESSION_DEVICES)
/* The session token, then the consumer tokens an owner may issue. */
#define HERMES_KMS_TOKEN_SLOTS (1 + HERMES_KMS_MAX_CONSUMER_TOKENS)

#define HERMES_KMS_DEFAULT_MIN_WIDTH 640
#define HERMES_KMS_DEFAULT_MIN_HEIGHT 480
#define HERMES_KMS_MIN_FRAMEBUFFER_WIDTH 1
#define HERMES_KMS_MIN_FRAMEBUFFER_HEIGHT 1
#define HERMES_KMS_DEFAULT_MAX_WIDTH 7680
#define HERMES_KMS_DEFAULT_MAX_HEIGHT 4320
#define HERMES_KMS_DEFAULT_WIDTH 1920
#define HERMES_KMS_DEFAULT_HEIGHT 1080
#define HERMES_KMS_DEFAULT_REFRESH_HZ 60
#define HERMES_KMS_DEFAULT_MAX_REFRESH_HZ 240

/*
 * Hard envelope the mode-range module parameters are clamped into. The upper
 * dimension matches what a DRM framebuffer can address in practice; the
 * refresh ceiling is well past any real sink and only exists so a typo cannot
 * program an absurd software-vblank period.
 */
#define HERMES_KMS_LIMIT_MIN_DIMENSION 64
#define HERMES_KMS_LIMIT_MAX_DIMENSION 16384
#define HERMES_KMS_LIMIT_MAX_REFRESH_HZ 1000
#define HERMES_KMS_OUTPUT_CHANGE_INTERVAL HZ
#define HERMES_KMS_OUTPUT_CHANGE_BURST 10

/*
 * Extra scanout layouts advertised through the primary plane's IN_FORMATS,
 * on top of the always-present DRM_FORMAT_MOD_LINEAR. The list is only a
 * negotiation hint: hermes_kms_plane_format_mod_supported() accepts any
 * layout, but a compositor that allocates strictly from IN_FORMATS (KWin,
 * wlroots) can only pick what is listed here.
 */
#define HERMES_KMS_MAX_EXTRA_MODIFIERS 15
#define HERMES_KMS_PLANE_MODIFIER_SLOTS (HERMES_KMS_MAX_EXTRA_MODIFIERS + 2)

static bool initial_enabled;
static bool hotplug_events = true;
static bool non_desktop;
static bool hdr_enable = true;
static unsigned int hdr_reference_peak_nits;
static bool insecure_legacy_unbound_access;
static unsigned int initial_width = HERMES_KMS_DEFAULT_WIDTH;
static unsigned int initial_height = HERMES_KMS_DEFAULT_HEIGHT;
static unsigned int initial_refresh_hz = HERMES_KMS_DEFAULT_REFRESH_HZ;
static unsigned int outputs = HERMES_KMS_DEFAULT_OUTPUTS;
static unsigned int devices = HERMES_KMS_DEFAULT_DEVICES;
static unsigned int session_devices = HERMES_KMS_DEFAULT_SESSION_DEVICES;
static unsigned int registered_device_count;

module_param(initial_enabled, bool, 0444);
MODULE_PARM_DESC(initial_enabled, "Initial virtual output state");
module_param(hotplug_events, bool, 0644);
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
/*
 * Load-time only, deliberately. At 0600 root could widen every output's capture
 * access on a live system, silently and mid-session: hermes_kms_file_has_access
 * starts returning true for every fd and SELECT_OUTPUT starts accepting another
 * session's active output. An escape hatch for old diagnostic clients does not
 * need to be reachable without a reload, and a reload is exactly the moment to
 * reconsider it.
 */
module_param(insecure_legacy_unbound_access, bool, 0444);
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
module_param(session_devices, uint, 0444);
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

struct hermes_kms_device;

struct hermes_kms_display_config {
	u32 min_width, min_height, max_width, max_height, max_refresh_hz;
	u32 initial_width, initial_height, initial_refresh_hz;
	u32 physical_width_mm, physical_height_mm, color_depth;
	u32 hdr_reference_peak_nits;
	bool initial_enabled, non_desktop, hdr_enable;
	u32 serial_base;
	char manufacturer[4];
	char monitor_name[14];
	char output_prefix[21];
	u64 modifiers[HERMES_KMS_PLANE_MODIFIER_SLOTS];
};

static bool hermes_kms_hdr_range_supported(const struct hermes_kms_display_config *display)
{
	/* The CTA extension advertises baseline 640x480p60. */
	return display->min_width <= 640 && display->min_height <= 480 &&
	       display->max_width >= 640 && display->max_height >= 480 &&
	       display->max_refresh_hz >= 60;
}

static bool hermes_kms_color_depth_supported(u32 depth)
{
	return depth == 0 || depth == 8 || depth == 10;
}

/*
 * Per-device topology, handed to probe as platform data. The static devices
 * created at module load leave it NULL and keep reading the module parameters,
 * so their behaviour is unchanged; only configfs-created cards carry their own.
 */
struct hermes_kms_device_config {
	unsigned int outputs;
	unsigned int role;
	unsigned int session_index;
	struct hermes_kms_display_config display;
	/*
	 * uid that should own this card's render node, or 0 for none. The
	 * kernel neither enforces nor interprets it: it is published as a sysfs
	 * attribute for udev to act on, which keeps device-node policy where
	 * the rest of it already lives.
	 */
	unsigned int access_uid;
};

/*
 * Device ids and output identities are allocated rather than derived, because
 * cards now come and go at runtime. Deriving an output name from
 * device_index * output_count could only stay unique while every device had the
 * same output count and existed from the start; friendly names and EDID serials
 * have to remain globally distinct regardless of creation order.
 */
static DEFINE_IDA(hermes_kms_device_ida);
static DEFINE_IDA(hermes_kms_output_ida);
static DEFINE_MUTEX(hermes_kms_session_lock);
static unsigned long hermes_kms_session_indices;
static atomic_t hermes_kms_live_devices = ATOMIC_INIT(0);

static unsigned int hermes_kms_live_device_count(void)
{
	int count = atomic_read(&hermes_kms_live_devices);

	return count > 0 ? (unsigned int)count : 0;
}

/* Defined with the configfs subsystem, below the KMS and ioctl code. */
static bool hermes_kms_dynamic_devices_available(void);

/*
 * Room for every buffer of a compositor that keeps four, even with a format
 * whose planes sit in two separate objects.
 */
#define HERMES_KMS_EXPORT_CACHE_SIZE 8

struct hermes_kms_export_entry {
	struct drm_gem_object *obj;
	struct dma_buf *dmabuf;
	u64 last_used;
};

struct hermes_kms_export_cache {
	struct hermes_kms_export_entry entry[HERMES_KMS_EXPORT_CACHE_SIZE];
	u64 clock;
};

/*
 * A token that grants BIND to a session. Protected by the output's state_lock,
 * except generation, which waiters read without it.
 */
struct hermes_kms_token {
	u64 value[2];
	/* 0 for the session token; consumer tokens count from 1 per session. */
	u64 id;
	/* Live bindings made with this token. */
	u32 bound_count;
	/*
	 * Moves whenever the bindings made with this token are revoked, so a
	 * binding recorded under an older value is stale. A freed slot keeps
	 * its count, and the next token issued in it starts from there.
	 */
	atomic64_t generation;
};

struct hermes_kms_hold {
	struct list_head link;
	struct hermes_kms_output *output;
	u64 sequence;
	u64 id;
	int slot; /* -1 for the owner */
};

struct hermes_kms_output {
	struct hermes_kms_device *hdev;
	unsigned int index;
	/* Globally unique identity from hermes_kms_output_ida, or -1. */
	int identity;
	char output_name[HERMES_KMS_NAME_LEN];
	u8 edid[2 * HERMES_KMS_EDID_SIZE];
	/*
	 * Connected with HERMES_KMS_SET_OUTPUT_SDR_ONLY: advertise and accept SDR
	 * only, whatever the card's hdr_enable. Written under state_lock, read
	 * locklessly by get_modes and atomic_check.
	 */
	bool sdr_only;
	/*
	 * Explicit KMS objects (CRTC + encoder + primary plane), rather than
	 * drm_simple_display_pipe, so we can drive a software vblank timer the
	 * way vkms does. The simple pipe helper does not support timer-based
	 * vblank, which a virtual display needs to pace the compositor at the
	 * mode's refresh instead of its commit/ack loop (~40fps).
	 */
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_plane primary;
	struct drm_plane cursor;
	struct drm_connector connector;
	struct mutex state_lock;
	wait_queue_head_t frame_wait;
	struct drm_framebuffer *framebuffer;
	struct drm_framebuffer *cursor_framebuffer;
	struct drm_file *owner_file;
	/*
	 * dma-buf export caches. drm_gem_prime_export() always allocates a
	 * fresh dma_buf, so re-exporting a scanout BO on every ACQUIRE_FRAME
	 * (60+ times per second) would force the consumer to re-import and
	 * re-map it every frame, defeating zero-copy. Each cache keeps the
	 * dma_buf exported for every GEM object the compositor scans out, so a
	 * compositor cycling through two or three buffers hands the consumer
	 * the same few dma_bufs. An entry holds a GEM reference as well as a
	 * dma-buf reference so pointer equality cannot suffer an ABA reuse after
	 * an imported GEM wrapper is destroyed. Protected by export_lock.
	 */
	struct mutex export_lock;
	struct hermes_kms_export_cache frame_export_cache;
	struct hermes_kms_export_cache cursor_export_cache;
	/*
	 * The tokens that grant BIND to the live session: slot 0 is the session
	 * token (GET_TOKEN, ROTATE_TOKEN), the others consumer tokens the owner
	 * issued, free while their value is zero.
	 */
	struct hermes_kms_token tokens[HERMES_KMS_TOKEN_SLOTS];
	u64 next_token_id;
	atomic64_t authorization_generation;
	/*
	 * Descriptors currently bound to the live session, excluding the owner,
	 * with every token. Reset to zero whenever a session starts or its
	 * authorization is revoked, so it always describes the session in
	 * session_id and a binding left over from an older one can never
	 * decrement it.
	 */
	u32 bound_count;
	struct ratelimit_state output_change_ratelimit;
	u64 session_id;
	u64 next_session_id;
	/* Diagnostic status/debugfs value; never part of authorization. */
	pid_t owner_pid;
	bool output_enabled;
	bool output_transitioning;
	u32 requested_width;
	u32 requested_height;
	u32 requested_refresh_millihz;
	atomic64_t frame_sequence;
	struct drm_hermes_kms_frame_color frame_color;
	u64 framebuffer_generation;
	u64 last_update_ns;
	u64 last_enable_ns;
	u64 last_disable_ns;
	u32 framebuffer_id;
	u32 framebuffer_width;
	u32 framebuffer_height;
	u32 framebuffer_format;
	u32 framebuffer_plane_count;
	u32 framebuffer_pitch[4];
	u32 framebuffer_offset[4];
	u64 framebuffer_modifier;
	atomic64_t cursor_sequence;
	u64 cursor_image_sequence;
	u64 cursor_generation;
	u64 cursor_last_update_ns;
	s32 cursor_position_x;
	s32 cursor_position_y;
	s32 cursor_crtc_x;
	s32 cursor_crtc_y;
	u32 cursor_crtc_w;
	u32 cursor_crtc_h;
	u32 cursor_src_x;
	u32 cursor_src_y;
	u32 cursor_src_w;
	u32 cursor_src_h;
	s32 cursor_hotspot_x;
	s32 cursor_hotspot_y;
	bool cursor_position_valid;
	bool cursor_hotspot_valid;
	bool cursor_visible;
	u32 cursor_framebuffer_id;
	u32 cursor_width;
	u32 cursor_height;
	u32 cursor_format;
	u32 cursor_plane_count;
	u32 cursor_pitch[4];
	u32 cursor_offset[4];
	u64 cursor_modifier;
	u64 cursor_update_count;
	u64 cursor_acquire_count;
	u64 cursor_wait_count;
	/*
	 * Damage region computed from FB_DAMAGE_CLIPS and latched with the primary
	 * framebuffer at atomic_flush. damage_valid is cleared when the compositor
	 * provides no damage (treat the whole frame as dirty). Protected by
	 * state_lock.
	 */
	bool framebuffer_damage_valid;
	u32 framebuffer_damage_x1;
	u32 framebuffer_damage_y1;
	u32 framebuffer_damage_x2;
	u32 framebuffer_damage_y2;
	u64 color_state_change_count;
	u64 frame_update_count;
	atomic64_t vblank_count;	   /* vblanks the software timer has fired */
	atomic64_t vblank_overrun_count;  /* timer ticks that fell behind */
	u64 last_vblank_callback_ns;
	/* Protected by drm.event_lock, including in the vblank callback. */
	struct list_head readers;
	struct list_head retiring_readers;
	struct drm_pending_vblank_event *held_event;
	u64 flip_start;
	u64 active_frame_holds;
	u64 expired_hold_count;
	u64 deferred_flip_count;
#if !HERMES_KMS_HAVE_DRM_VBLANK_TIMER
	struct hrtimer vblank_timer;
	ktime_t vblank_period;
	bool vblank_timer_enabled;
#endif
	u64 acquire_count;
	u64 acquire_no_frame_count;
	u64 dmabuf_export_count;
	u64 dmabuf_export_fail_count;
	u64 sync_file_export_count;
	u64 sync_file_export_fail_count;
	u64 wait_count;
	u64 wait_ready_count;
	u64 wait_timeout_count;
	u64 wait_interrupted_count;
	u64 output_enable_count;
	u64 output_disable_count;
	u64 hotplug_event_count;
	u64 owner_close_disconnect_count;
	u64 bind_count;
	u64 bind_reject_count;
	u64 unbind_count;
	u64 binding_revoke_count;
	u64 consumer_token_issue_count;
	u64 consumer_token_revoke_count;
	u64 cross_session_buffer_export_count;
	bool cross_session_buffer_logged;
	u64 last_acquire_ns;
	u64 last_wait_start_ns;
	u64 last_wait_end_ns;
	u64 last_wait_duration_ns;
	u64 last_dmabuf_export_ns;
	u64 last_sync_file_export_ns;
	u64 last_logged_framebuffer_id;
	u64 acquire_no_frame_log_count;
};

struct hermes_kms_device {
	struct drm_device drm;
	u64 next_hold_id; /* drm.event_lock */
	struct hermes_kms_display_config display;
	u64 plane_modifiers[HERMES_KMS_PLANE_MODIFIER_SLOTS];
	unsigned int device_index;
	unsigned int device_role;
	unsigned int session_index;
	unsigned int session_device_count;
	unsigned int access_uid;
	/*
	 * Host-namespace uid allowed to connect and reconfigure outputs, or
	 * (uid_t)-1 when none has been configured. Set by root through the
	 * hermes_kms_control_uid sysfs attribute; read locklessly.
	 */
	uid_t control_uid;
	unsigned int output_count;
	struct hermes_kms_output outputs[HERMES_KMS_MAX_OUTPUTS];
};

struct hermes_kms_file {
	struct mutex lock;
	unsigned int output_index;
	struct hermes_kms_output *bound_output;
	u64 bound_session_id;
	u64 bound_authorization_generation;
	/* The token slot the binding was made with, and its generation then. */
	unsigned int bound_slot;
	u64 bound_token_generation;
	atomic64_t binding_generation;
	struct hermes_kms_output *last_acquire_output;
	u64 last_acquire_session_id;
	u64 last_acquire_sequence;
	struct hermes_kms_hold hold;
};

/* Keep ioctl numbers/layouts identical on LP64 and newly compiled ILP32. */
static_assert(sizeof(struct drm_hermes_kms_status) == 208);
static_assert(offsetof(struct drm_hermes_kms_status, framebuffer_modifier) == 136);
static_assert(HERMES_KMS_COLORSPACE_DEFAULT == DRM_MODE_COLORIMETRY_DEFAULT);
static_assert(HERMES_KMS_COLORSPACE_BT2020_RGB == DRM_MODE_COLORIMETRY_BT2020_RGB);
static_assert(sizeof(struct drm_hermes_kms_acquire_frame2) == 224);
static_assert(sizeof(struct drm_hermes_kms_acquire_frame) == 176);
static_assert(offsetof(struct drm_hermes_kms_acquire_frame, hold_id) == 128);
static_assert(sizeof(struct drm_hermes_kms_metrics) == 312);
static_assert(sizeof(struct drm_hermes_kms_session_access) == 72);
static_assert(sizeof(struct drm_hermes_kms_acquire_cursor) == 224);
static_assert(offsetof(struct drm_hermes_kms_acquire_cursor, reserved) == 176);
static_assert(sizeof(struct drm_hermes_kms_wait_update) == 112);

static inline struct hermes_kms_device *to_hermes_kms(struct drm_device *drm)
{
	return container_of(drm, struct hermes_kms_device, drm);
}

/*
 * The account that may connect, disconnect and reconfigure outputs.
 *
 * Every private ioctl is DRM_RENDER_ALLOW, and DRM does not look at the open
 * mode, so the render node's read-only ACL alone would let any account that
 * can open the node claim an idle output: a monitor the desktop compositor
 * then extends onto. Capture stays with the owner and with descriptors that
 * BIND its session token; only taking control of an output is gated here.
 *
 * The open mode is deliberately not part of the test. Hermes opens this node
 * O_RDONLY so O_RDWR GPU probes skip it, and logind recalculates the ACL mask
 * whenever the active session changes, which can briefly leave the seat user
 * a writable entry. FMODE_WRITE therefore says nothing about intent here.
 *
 * An explicit control_uid wins, then the uid a configfs card was created for.
 * With neither, the device keeps the historical behaviour: any opener may
 * claim an idle output. The packaged udev helper sets control_uid to the
 * configured Hermes account. The credentials checked are the opener's, so a
 * descriptor handed to another process keeps the rights it was opened with.
 */
static bool hermes_kms_file_may_control(struct hermes_kms_device *hdev,
					struct drm_file *file)
{
	const struct cred *cred = file->filp->f_cred;
	uid_t raw = READ_ONCE(hdev->control_uid);
	kuid_t controller;

	if (raw != (uid_t)-1)
		controller = make_kuid(&init_user_ns, raw);
	else if (hdev->access_uid)
		controller = make_kuid(&init_user_ns, hdev->access_uid);
	else
		return true;

	if (uid_valid(controller) && uid_eq(cred->fsuid, controller))
		return true;

	return file_ns_capable(file->filp, &init_user_ns, CAP_SYS_ADMIN);
}

static inline struct hermes_kms_output *
hermes_kms_output_for_context(struct hermes_kms_device *hdev,
			      struct hermes_kms_file *context)
{
	if (!context || context->output_index >= hdev->output_count)
		return &hdev->outputs[0];

	/* The index came from userspace (SELECT_OUTPUT): no speculative overrun. */
	return &hdev->outputs[array_index_nospec(context->output_index,
						 hdev->output_count)];
}

/*
 * One descriptor's binding, captured so it can be released after the context
 * has already been pointed somewhere else.
 *
 * Releasing has to take the bound output's state_lock, and a rebind publishes
 * under the *new* output's state_lock. Holding both would let two descriptors
 * binding in opposite directions deadlock, so the old binding is copied out
 * first and released once every other lock is dropped.
 */
struct hermes_kms_binding {
	struct hermes_kms_output *output;
	u64 session_id;
	u64 authorization_generation;
	unsigned int slot;
	u64 token_generation;
};

static void hermes_kms_binding_none(struct hermes_kms_binding *binding)
{
	binding->output = NULL;
	binding->session_id = 0;
	binding->authorization_generation = 0;
	binding->slot = 0;
	binding->token_generation = 0;
}

/*
 * One hold per DRM file. context->lock serializes receipts, including the
 * output pointer. Only the list link is touched by the timer. event_lock
 * protects both lists and the deferred event. Never acquire a mutex under
 * it. Limit the total per output so expiry in interrupt context is bounded.
 */
static void hermes_kms_unlink_hold(struct hermes_kms_hold *hold)
{
	list_del_init(&hold->link);
	hold->output->active_frame_holds--;
}

/* Caller holds context->lock, or is closing the file. */
static bool hermes_kms_drop_hold(struct hermes_kms_file *context)
{
	struct hermes_kms_hold *hold = &context->hold;
	struct drm_device *drm;
	bool active;

	if (!hold->id)
		return false;
	drm = &hold->output->hdev->drm;
	spin_lock_irq(&drm->event_lock);
	active = !list_empty(&hold->link);
	if (active)
		hermes_kms_unlink_hold(hold);
	hold->id = 0;
	spin_unlock_irq(&drm->event_lock);
	return active;
}

/* Under event_lock. Never touch a reader again after unlinking it. */
static void hermes_kms_expire_readers(struct hermes_kms_output *output)
{
	struct hermes_kms_hold *hold, *next;

	list_for_each_entry_safe(hold, next, &output->retiring_readers, link) {
		hermes_kms_unlink_hold(hold);
		output->expired_hold_count++;
	}
}

/* Under state_lock. Cancel all readers, all bindings, or one token slot. */
static void hermes_kms_cancel_holds(struct hermes_kms_output *output,
				    bool include_owner, int slot)
{
	struct list_head *lists[] = { &output->readers, &output->retiring_readers };
	struct hermes_kms_hold *hold, *next;
	struct drm_device *drm = &output->hdev->drm;
	unsigned int i;

	spin_lock_irq(&drm->event_lock);
	for (i = 0; i < ARRAY_SIZE(lists); i++) {
		list_for_each_entry_safe(hold, next, lists[i], link) {
			if (hold->slot < 0 && !include_owner)
				continue;
			if (slot < 0 || hold->slot == slot)
				hermes_kms_unlink_hold(hold);
		}
	}
	spin_unlock_irq(&drm->event_lock);
}

/* Under state_lock, before exposing the next sequence to ACQUIRE_FRAME. */
static void hermes_kms_retire_readers(struct hermes_kms_output *output,
				      struct drm_framebuffer *old_fb,
				      struct drm_framebuffer *fb)
{
	struct drm_device *drm = &output->hdev->drm;

	if (!fb) {
		hermes_kms_cancel_holds(output, true, -1);
		return;
	}
	spin_lock_irq(&drm->event_lock);
	if (!list_empty(&output->readers)) {
		list_splice_tail_init(&output->readers, &output->retiring_readers);
		/* A flip cannot protect a buffer the producer already reused. */
		if (!old_fb || drm_gem_fb_get_obj(old_fb, 0) == drm_gem_fb_get_obj(fb, 0))
			hermes_kms_expire_readers(output);
	}
	spin_unlock_irq(&drm->event_lock);
}

/* Caller holds context->lock. Clears the context's binding into @binding. */
static void hermes_kms_take_binding_locked(struct hermes_kms_file *context,
					   struct hermes_kms_binding *binding)
{
	hermes_kms_drop_hold(context);
	binding->output = context->bound_output;
	binding->session_id = context->bound_session_id;
	binding->authorization_generation =
		context->bound_authorization_generation;
	binding->slot = context->bound_slot;
	binding->token_generation = context->bound_token_generation;
	context->bound_output = NULL;
	context->bound_session_id = 0;
	context->bound_authorization_generation = 0;
	context->bound_slot = 0;
	context->bound_token_generation = 0;
}

/* Caller holds output->state_lock. Is @binding one of the live session's? */
static bool hermes_kms_binding_live_locked(struct hermes_kms_output *output,
					   u64 session_id,
					   u64 authorization_generation,
					   unsigned int slot,
					   u64 token_generation)
{
	return session_id && session_id == output->session_id &&
	       authorization_generation ==
		       atomic64_read(&output->authorization_generation) &&
	       slot < HERMES_KMS_TOKEN_SLOTS &&
	       token_generation ==
		       atomic64_read(&output->tokens[slot].generation);
}

/* Caller holds no output state_lock. */
static void
hermes_kms_release_binding(const struct hermes_kms_binding *binding)
{
	struct hermes_kms_output *output = binding->output;

	if (!output)
		return;

	mutex_lock(&output->state_lock);
	/*
	 * Only a binding that is still live is counted. A session change or a
	 * revocation already took it out of bound_count, so decrementing for a
	 * stale binding would wrap it.
	 */
	if (hermes_kms_binding_live_locked(output, binding->session_id,
					   binding->authorization_generation,
					   binding->slot,
					   binding->token_generation) &&
	    !WARN_ON_ONCE(!output->bound_count ||
			  !output->tokens[binding->slot].bound_count)) {
		output->bound_count--;
		output->tokens[binding->slot].bound_count--;
	}
	mutex_unlock(&output->state_lock);
}

static void
hermes_kms_reset_acquire_history_locked(struct hermes_kms_file *context)
{
	context->last_acquire_output = NULL;
	context->last_acquire_session_id = 0;
	context->last_acquire_sequence = 0;
}

/* Caller holds both context->lock and output->state_lock. */
static bool
hermes_kms_file_has_access_locked(struct hermes_kms_output *output,
				  struct drm_file *file,
				  struct hermes_kms_file *context)
{
	if (output->owner_file == file)
		return true;

	if (insecure_legacy_unbound_access)
		return true;

	return output->owner_file && context->bound_output == output &&
	       hermes_kms_binding_live_locked(output, context->bound_session_id,
					      context->bound_authorization_generation,
					      context->bound_slot,
					      context->bound_token_generation);
}

/*
 * What an authorized call was authorized by, so that a later step can tell
 * whether it still is: the output's authorization generation, which moves
 * when the session ends or every binding is revoked, and for a descriptor
 * that holds a binding, the generation of the token it bound with, which
 * moves when that token alone is revoked. The owner's access depends on no
 * token.
 */
struct hermes_kms_grant {
	u64 authorization_generation;
	atomic64_t *token_generation;
	u64 token_generation_value;
};

/* Caller holds both locks and has checked access. */
static void hermes_kms_grant_locked(struct hermes_kms_output *output,
				    struct drm_file *file,
				    struct hermes_kms_file *context,
				    struct hermes_kms_grant *grant)
{
	grant->authorization_generation =
		atomic64_read(&output->authorization_generation);
	grant->token_generation = NULL;
	grant->token_generation_value = 0;
	if (output->owner_file != file && !insecure_legacy_unbound_access &&
	    context->bound_output == output &&
	    context->bound_slot < HERMES_KMS_TOKEN_SLOTS) {
		grant->token_generation =
			&output->tokens[context->bound_slot].generation;
		grant->token_generation_value = context->bound_token_generation;
	}
}

/* Lockless, for wait conditions; exports call it under state_lock. */
static bool hermes_kms_grant_current(struct hermes_kms_output *output,
				     const struct hermes_kms_grant *grant)
{
	return atomic64_read(&output->authorization_generation) ==
		       grant->authorization_generation &&
	       (!grant->token_generation ||
		atomic64_read(grant->token_generation) ==
			grant->token_generation_value);
}

/*
 * Return with both locks held, in context -> output order, or -EACCES.
 *
 * Every protected ioctl goes through here, and none of them has a public
 * variant: GET_STATUS is the only call with an unauthenticated path and it
 * takes the CRTC modeset lock as well, so it does its own check inline.
 */
static int
hermes_kms_lock_scoped_output(struct hermes_kms_device *hdev,
			      struct drm_file *file,
			      struct hermes_kms_file **context_out,
			      struct hermes_kms_output **output_out)
{
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_output *output;

	if (!context)
		return -EINVAL;

	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);
	mutex_lock(&output->state_lock);
	if (!hermes_kms_file_has_access_locked(output, file, context)) {
		mutex_unlock(&output->state_lock);
		mutex_unlock(&context->lock);
		return -EACCES;
	}

	*context_out = context;
	*output_out = output;
	return 0;
}

static void
hermes_kms_unlock_scoped_output(struct hermes_kms_file *context,
				struct hermes_kms_output *output)
{
	mutex_unlock(&output->state_lock);
	mutex_unlock(&context->lock);
}

static void hermes_kms_export_entry_drop(struct hermes_kms_export_entry *entry)
{
	if (entry->dmabuf)
		dma_buf_put(entry->dmabuf);
	if (entry->obj)
		drm_gem_object_put(entry->obj);
	entry->dmabuf = NULL;
	entry->obj = NULL;
	entry->last_used = 0;
}

/* Drop every cached dma-buf export. Caller must hold export_lock. */
static void
hermes_kms_drop_export_cache_locked(struct hermes_kms_export_cache *cache)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cache->entry); i++)
		hermes_kms_export_entry_drop(&cache->entry[i]);
}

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

static bool hermes_kms_build_output_edid(struct hermes_kms_output *output,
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
static bool hermes_kms_hotplug_event(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;

	hermes_kms_refresh_connector_status(output);

	if (!hotplug_events)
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
static void hermes_kms_reprobe_modes(struct hermes_kms_output *output)
{
	struct drm_device *drm = &output->hdev->drm;

	mutex_lock(&drm->mode_config.mutex);
	drm_helper_probe_single_connector_modes(&output->connector,
						output->hdev->display.max_width,
						output->hdev->display.max_height);
	mutex_unlock(&drm->mode_config.mutex);
}

static u64
hermes_kms_next_session_id_locked(struct hermes_kms_output *output)
{
	u64 session_id = output->next_session_id++;

	if (!output->next_session_id)
		output->next_session_id = 1;

	return session_id;
}

/* Caller holds output->state_lock. Forget every token of the session. */
static void hermes_kms_clear_tokens_locked(struct hermes_kms_output *output)
{
	unsigned int i;

	for (i = 0; i < HERMES_KMS_TOKEN_SLOTS; i++) {
		memzero_explicit(output->tokens[i].value,
				 sizeof(output->tokens[i].value));
		output->tokens[i].id = 0;
		output->tokens[i].bound_count = 0;
	}
	output->bound_count = 0;
}

static void hermes_kms_clear_owner_locked(struct hermes_kms_output *output)
{
	bool had_authorization = output->owner_file || output->session_id ||
				 output->tokens[0].value[0] ||
				 output->tokens[0].value[1];

	hermes_kms_cancel_holds(output, true, -1);
	output->owner_file = NULL;
	output->owner_pid = 0;
	output->session_id = 0;
	hermes_kms_clear_tokens_locked(output);
	if (had_authorization) {
		atomic64_inc(&output->authorization_generation);
		wake_up_interruptible(&output->frame_wait);
	}
}

/* An all-zero token would read as a free slot. */
static void hermes_kms_new_token_value(u64 value[2])
{
	do {
		get_random_bytes(value, 2 * sizeof(*value));
	} while (!value[0] && !value[1]);
}

/* Caller holds output->state_lock. */
static void hermes_kms_new_token_locked(struct hermes_kms_output *output)
{
	hermes_kms_new_token_value(output->tokens[0].value);
}

/*
 * Caller holds output->state_lock. Drop every binding made with the token in
 * @slot, waking nobody yet, and say how many there were.
 */
static u32 hermes_kms_revoke_slot_locked(struct hermes_kms_output *output,
					 unsigned int slot)
{
	struct hermes_kms_token *token = &output->tokens[slot];
	u32 dropped = token->bound_count;

	hermes_kms_cancel_holds(output, false, slot);
	output->bound_count -= min(dropped, output->bound_count);
	token->bound_count = 0;
	atomic64_inc(&token->generation);
	return dropped;
}

/* Caller holds output->state_lock. The slot of a live token, or -ENOENT. */
static int hermes_kms_token_slot_locked(struct hermes_kms_output *output,
					u64 token_id)
{
	unsigned int i;

	if (!token_id)
		return 0;
	for (i = 1; i < HERMES_KMS_TOKEN_SLOTS; i++)
		if (output->tokens[i].id == token_id &&
		    (output->tokens[i].value[0] || output->tokens[i].value[1]))
			return i;
	return -ENOENT;
}

/*
 * Caller holds output->state_lock. The slot whose token is @value, or -1.
 * Every live slot is compared, in constant time each.
 */
static int hermes_kms_match_token_locked(struct hermes_kms_output *output,
					 const u64 value[2])
{
	int found = -1;
	unsigned int i;

	for (i = 0; i < HERMES_KMS_TOKEN_SLOTS; i++) {
		const struct hermes_kms_token *token = &output->tokens[i];

		if (!token->value[0] && !token->value[1])
			continue;
		if (!crypto_memneq(value, token->value, sizeof(token->value)))
			found = i;
	}
	return found;
}

/* Caller holds output->state_lock. */
static void hermes_kms_start_session_locked(struct hermes_kms_output *output,
					    struct drm_file *file)
{
	hermes_kms_clear_tokens_locked(output);
	hermes_kms_new_token_locked(output);
	output->next_token_id = 1;

	output->owner_file = file;
	output->owner_pid = task_tgid_nr(current);
	output->session_id = hermes_kms_next_session_id_locked(output);
	atomic64_inc(&output->authorization_generation);
}

static void hermes_kms_clear_frame_locked(struct hermes_kms_output *output)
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

static void hermes_kms_track_frame(struct hermes_kms_output *output,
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

static void hermes_kms_clear_cursor_metadata_locked(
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
static void hermes_kms_track_cursor(struct hermes_kms_output *output,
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
static enum hrtimer_restart hermes_kms_vblank_timer(struct hrtimer *timer)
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

		if (modifier == DRM_FORMAT_MOD_INVALID) {
			pr_warn("%s: ignoring DRM_FORMAT_MOD_INVALID in scanout_modifiers\n",
				HERMES_KMS_DRIVER_NAME);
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

static int hermes_kms_ioctl_get_version(struct drm_device *drm, void *data,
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

static int hermes_kms_ioctl_get_caps(struct drm_device *drm, void *data,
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
			      HERMES_KMS_CAP_FRAME_COLOR |
			      HERMES_KMS_CAP_SDR_ONLY_OUTPUT |
			      HERMES_KMS_CAP_CURSOR_CAPTURE |
			      HERMES_KMS_CAP_ZERO_COPY_TARGET |
		      HERMES_KMS_CAP_SYNC_FILE;
	if (hermes_kms_live_device_count() > 1)
		caps->flags |= HERMES_KMS_CAP_MULTI_DEVICE;
	if (session_devices)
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

static int hermes_kms_ioctl_select_output(struct drm_device *drm, void *data,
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
	if (selected->owner_file && !insecure_legacy_unbound_access)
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

/* Mirror drm_mode_vrefresh() scan factors, rounding only at millihertz. */
static u32 hermes_kms_mode_millihz(const struct drm_display_mode *mode)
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

	return DIV64_U64_ROUND_CLOSEST(clock, pixels);
}

static int hermes_kms_ioctl_get_status(struct drm_device *drm, void *data,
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

	if (output->output_enabled)
		status->flags |= HERMES_KMS_STATUS_OUTPUT_ENABLED |
				 HERMES_KMS_STATUS_CONNECTED;
	if (hotplug_events)
		status->flags |= HERMES_KMS_STATUS_HOTPLUG_EVENTS_ENABLED;
	if (output->owner_file)
		status->flags |= HERMES_KMS_STATUS_SESSION_OWNED;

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
	if (output->framebuffer_id)
		status->flags |= HERMES_KMS_STATUS_FRAME_VALID;
	if (output->framebuffer)
		status->flags |= HERMES_KMS_STATUS_DMABUF_EXPORT_READY;

	status->connector_id = output->connector.base.id;
	status->crtc_id = output->crtc.base.id;
	status->plane_id = output->primary.base.id;
	status->encoder_id = output->encoder.base.id;

	crtc_state = output->crtc.state;
	if (crtc_state && crtc_state->enable) {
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

static int hermes_kms_ioctl_get_metrics(struct drm_device *drm, void *data,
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

static int hermes_kms_ioctl_get_identity(struct drm_device *drm, void *data,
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

static u64 hermes_kms_status_flags_locked(struct hermes_kms_output *output)
{
	u64 flags = 0;

	if (output->output_enabled)
		flags |= HERMES_KMS_STATUS_OUTPUT_ENABLED |
			 HERMES_KMS_STATUS_CONNECTED;
	if (hotplug_events)
		flags |= HERMES_KMS_STATUS_HOTPLUG_EVENTS_ENABLED;
	if (output->owner_file)
		flags |= HERMES_KMS_STATUS_SESSION_OWNED;
	if (output->framebuffer_id)
		flags |= HERMES_KMS_STATUS_FRAME_VALID;
	if (output->framebuffer)
		flags |= HERMES_KMS_STATUS_DMABUF_EXPORT_READY;

	return flags;
}

static void hermes_kms_fill_wait_frame_locked(struct hermes_kms_output *output,
					      struct drm_hermes_kms_wait_frame *wait)
{
	wait->sequence = atomic64_read(&output->frame_sequence);
	wait->timestamp_ns = output->last_update_ns;
	wait->status_flags = hermes_kms_status_flags_locked(output);
	if (output->framebuffer)
		wait->flags |= HERMES_KMS_WAIT_FRAME_READY;
}

static int hermes_kms_finish_wait_timeout(
	struct hermes_kms_device *hdev, struct drm_file *file,
	struct hermes_kms_output *expected_output, u64 binding_generation,
	const struct hermes_kms_grant *grant, u64 start_ns, int timeout_error)
{
	struct hermes_kms_file *context;
	struct hermes_kms_output *selected;
	u64 end_ns = ktime_get_ns();
	int ret;

	/* Revocation wins over a timeout, as promised by the public UAPI. */
	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &selected);
	if (ret)
		return ret;
	if (selected != expected_output ||
	    atomic64_read(&context->binding_generation) != binding_generation ||
	    !hermes_kms_grant_current(expected_output, grant)) {
		hermes_kms_unlock_scoped_output(context, selected);
		return -EACCES;
	}

	expected_output->wait_timeout_count++;
	expected_output->last_wait_end_ns = end_ns;
	expected_output->last_wait_duration_ns = end_ns - start_ns;
	hermes_kms_unlock_scoped_output(context, expected_output);
	return timeout_error;
}

static int hermes_kms_ioctl_wait_frame(struct drm_device *drm, void *data,
				       struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	struct hermes_kms_output *selected;
	struct drm_hermes_kms_wait_frame *wait = data;
	u64 after_sequence = wait->after_sequence;
	struct hermes_kms_grant grant;
	u64 binding_generation;
	u32 timeout_ms = wait->timeout_ms;
	u64 start_ns = ktime_get_ns();
	u64 end_ns;
	long timeout;
	int ret;

	if (wait->flags || wait->reserved0 ||
	    memchr_inv(wait->reserved, 0, sizeof(wait->reserved)))
		return -EINVAL;

	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &output);
	if (ret)
		return ret;
	output->wait_count++;
	output->last_wait_start_ns = start_ns;
	binding_generation = atomic64_read(&context->binding_generation);
	hermes_kms_grant_locked(output, file, context, &grant);
	hermes_kms_unlock_scoped_output(context, output);

	if (atomic64_read(&output->frame_sequence) <= after_sequence) {
		if (!timeout_ms)
			return hermes_kms_finish_wait_timeout(
				hdev, file, output, binding_generation,
				&grant, start_ns, -EAGAIN);

		timeout = wait_event_interruptible_timeout(
			output->frame_wait,
			atomic64_read(&output->frame_sequence) > after_sequence ||
			atomic64_read(&context->binding_generation) !=
				binding_generation ||
			!hermes_kms_grant_current(output, &grant),
			msecs_to_jiffies(timeout_ms));
		if (timeout < 0) {
			mutex_lock(&output->state_lock);
			output->wait_interrupted_count++;
			output->last_wait_end_ns = ktime_get_ns();
			output->last_wait_duration_ns =
				output->last_wait_end_ns - start_ns;
			mutex_unlock(&output->state_lock);
			return timeout;
		}
		if (!timeout)
			return hermes_kms_finish_wait_timeout(
				hdev, file, output, binding_generation,
				&grant, start_ns, -ETIMEDOUT);
	}

	end_ns = ktime_get_ns();
	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &selected);
	if (ret)
		return ret;
	if (selected != output ||
	    atomic64_read(&context->binding_generation) != binding_generation ||
	    !hermes_kms_grant_current(output, &grant)) {
		hermes_kms_unlock_scoped_output(context, selected);
		return -EACCES;
	}

	memset(wait, 0, sizeof(*wait));
	output->wait_ready_count++;
	output->last_wait_end_ns = end_ns;
	output->last_wait_duration_ns = end_ns - start_ns;
	hermes_kms_fill_wait_frame_locked(output, wait);
	hermes_kms_unlock_scoped_output(context, output);

	return 0;
}

static void hermes_kms_fill_wait_update_locked(
	struct hermes_kms_output *output,
	struct drm_hermes_kms_wait_update *wait,
	u64 after_frame_sequence, u64 after_cursor_sequence)
{
	wait->frame_sequence = atomic64_read(&output->frame_sequence);
	wait->cursor_sequence = atomic64_read(&output->cursor_sequence);
	wait->frame_timestamp_ns = output->last_update_ns;
	wait->cursor_timestamp_ns = output->cursor_last_update_ns;
	wait->status_flags = hermes_kms_status_flags_locked(output);
	if (wait->frame_sequence > after_frame_sequence)
		wait->flags |= HERMES_KMS_WAIT_UPDATE_FRAME_READY;
	if (wait->cursor_sequence > after_cursor_sequence)
		wait->flags |= HERMES_KMS_WAIT_UPDATE_CURSOR_READY;
}

static int hermes_kms_ioctl_wait_update(struct drm_device *drm, void *data,
					struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	struct hermes_kms_output *selected;
	struct drm_hermes_kms_wait_update *wait = data;
	u64 after_frame_sequence = wait->after_frame_sequence;
	u64 after_cursor_sequence = wait->after_cursor_sequence;
	struct hermes_kms_grant grant;
	u64 binding_generation;
	u32 timeout_ms = wait->timeout_ms;
	u64 start_ns = ktime_get_ns();
	u64 end_ns;
	long timeout;
	int ret;

	if (wait->flags || wait->reserved0 ||
	    memchr_inv(wait->reserved, 0, sizeof(wait->reserved)))
		return -EINVAL;

	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &output);
	if (ret)
		return ret;
	output->wait_count++;
	output->cursor_wait_count++;
	output->last_wait_start_ns = start_ns;
	binding_generation = atomic64_read(&context->binding_generation);
	hermes_kms_grant_locked(output, file, context, &grant);
	hermes_kms_unlock_scoped_output(context, output);

	if (atomic64_read(&output->frame_sequence) <= after_frame_sequence &&
	    atomic64_read(&output->cursor_sequence) <= after_cursor_sequence) {
		if (!timeout_ms)
			return hermes_kms_finish_wait_timeout(
				hdev, file, output, binding_generation,
				&grant, start_ns, -EAGAIN);

		timeout = wait_event_interruptible_timeout(
			output->frame_wait,
			atomic64_read(&output->frame_sequence) >
				after_frame_sequence ||
			atomic64_read(&output->cursor_sequence) >
				after_cursor_sequence ||
			atomic64_read(&context->binding_generation) !=
				binding_generation ||
			!hermes_kms_grant_current(output, &grant),
			msecs_to_jiffies(timeout_ms));
		if (timeout < 0) {
			mutex_lock(&output->state_lock);
			output->wait_interrupted_count++;
			output->last_wait_end_ns = ktime_get_ns();
			output->last_wait_duration_ns =
				output->last_wait_end_ns - start_ns;
			mutex_unlock(&output->state_lock);
			return timeout;
		}
		if (!timeout)
			return hermes_kms_finish_wait_timeout(
				hdev, file, output, binding_generation,
				&grant, start_ns, -ETIMEDOUT);
	}

	end_ns = ktime_get_ns();
	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &selected);
	if (ret)
		return ret;
	if (selected != output ||
	    atomic64_read(&context->binding_generation) != binding_generation ||
	    !hermes_kms_grant_current(output, &grant)) {
		hermes_kms_unlock_scoped_output(context, selected);
		return -EACCES;
	}

	memset(wait, 0, sizeof(*wait));
	output->wait_ready_count++;
	output->last_wait_end_ns = end_ns;
	output->last_wait_duration_ns = end_ns - start_ns;
	hermes_kms_fill_wait_update_locked(output, wait, after_frame_sequence,
					   after_cursor_sequence);
	hermes_kms_unlock_scoped_output(context, output);

	return 0;
}

/*
 * The descriptors one acquire hands back: up to four plane DMA-BUFs and a
 * sync_file. Each is reserved as it is exported and installed only once the
 * whole call has succeeded. Installing at once and closing on a later failure
 * would close by number, which another thread of the caller may by then have
 * reused for a file of its own.
 */
#define HERMES_KMS_FD_BATCH_MAX 5

struct hermes_kms_fd_batch {
	struct file *file[HERMES_KMS_FD_BATCH_MAX];
	int fd[HERMES_KMS_FD_BATCH_MAX];
	unsigned int count;
};

/*
 * Reserve a descriptor for @file and return its number. Takes over the
 * caller's reference to @file whether it succeeds or not.
 */
static int hermes_kms_fd_batch_add(struct hermes_kms_fd_batch *batch,
				   struct file *file)
{
	int fd;

	if (WARN_ON_ONCE(batch->count >= HERMES_KMS_FD_BATCH_MAX)) {
		fput(file);
		return -EINVAL;
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(file);
		return fd;
	}
	batch->file[batch->count] = file;
	batch->fd[batch->count] = fd;
	batch->count++;
	return fd;
}

/* Install every reserved descriptor. Nothing can fail from here on. */
static void hermes_kms_fd_batch_commit(struct hermes_kms_fd_batch *batch)
{
	unsigned int i;

	for (i = 0; i < batch->count; i++)
		fd_install(batch->fd[i], batch->file[i]);
	batch->count = 0;
}

/* Give back every reserved descriptor and drop its file. */
static void hermes_kms_fd_batch_abort(struct hermes_kms_fd_batch *batch)
{
	unsigned int i;

	for (i = 0; i < batch->count; i++) {
		put_unused_fd(batch->fd[i]);
		fput(batch->file[i]);
	}
	batch->count = 0;
}

static void hermes_kms_init_invalid_frame_fds(struct drm_hermes_kms_acquire_frame *frame)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(frame->dma_buf_fd); i++)
		frame->dma_buf_fd[i] = -1;

	frame->sync_file_fd = -1;
}

static void hermes_kms_close_frame_fds(struct drm_hermes_kms_acquire_frame *frame)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(frame->dma_buf_fd); i++) {
		if (frame->dma_buf_fd[i] >= 0) {
			close_fd(frame->dma_buf_fd[i]);
			frame->dma_buf_fd[i] = -1;
		}
	}

	if (frame->sync_file_fd >= 0) {
		close_fd(frame->sync_file_fd);
		frame->sync_file_fd = -1;
	}
}

/*
 * Whether only the cache keeps @entry's object alive: the compositor has
 * removed its framebuffers and closed its handles, so the buffer is not
 * coming back. The cache holds one reference, and the dma_buf exported from
 * an object of this driver holds another. Only a new reference can race with
 * the check, and it at worst keeps the entry until the next export.
 */
static bool
hermes_kms_export_entry_orphaned(const struct hermes_kms_export_entry *entry)
{
	unsigned int own = entry->obj->import_attach ? 1 : 2;

	return kref_read(&entry->obj->refcount) <= own;
}

/*
 * Keep @dmabuf, exported from @obj, in a free entry, else one whose object
 * the compositor no longer uses, else the least recently used one. Takes
 * references of its own on both.
 */
static void hermes_kms_export_cache_insert(struct hermes_kms_export_cache *cache,
					   struct drm_gem_object *obj,
					   struct dma_buf *dmabuf)
{
	struct hermes_kms_export_entry *slot = NULL;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cache->entry); i++) {
		struct hermes_kms_export_entry *entry = &cache->entry[i];

		if (entry->obj && hermes_kms_export_entry_orphaned(entry))
			hermes_kms_export_entry_drop(entry);
		if (!entry->obj) {
			if (!slot || slot->obj)
				slot = entry;
		} else if (!slot ||
			   (slot->obj && entry->last_used < slot->last_used)) {
			slot = entry;
		}
	}
	hermes_kms_export_entry_drop(slot);
	get_dma_buf(dmabuf);
	drm_gem_object_get(obj);
	slot->obj = obj;
	slot->dmabuf = dmabuf;
	slot->last_used = cache->clock;
}

/*
 * Return a dma_buf for plane @index of @fb: the one exported for its GEM
 * object before, while the cache still has it. The returned dma_buf carries
 * an extra reference owned by the caller (released via dma_buf_put,
 * typically through the installed fd). Caller must hold export_lock.
 */
static struct dma_buf *
hermes_kms_get_plane_dmabuf_locked(struct hermes_kms_export_cache *cache,
				   struct drm_framebuffer *fb,
				   unsigned int index)
{
	struct drm_gem_object *obj;
	struct dma_buf *dmabuf;
	unsigned int i;

	obj = drm_gem_fb_get_obj(fb, index);
	if (!obj)
		return ERR_PTR(-EINVAL);

	cache->clock++;
	for (i = 0; i < ARRAY_SIZE(cache->entry); i++) {
		struct hermes_kms_export_entry *entry = &cache->entry[i];

		if (entry->obj == obj) {
			entry->last_used = cache->clock;
			get_dma_buf(entry->dmabuf);
			return entry->dmabuf;
		}
	}

	/*
	 * The scanout object is not always one we allocated. A compositor that
	 * renders on the real GPU can import that buffer into this device and
	 * scan out of it directly, in which case gem_prime_import gives us a
	 * shmem object with no shmem file behind it: import_attach is set and
	 * obj->filp is NULL.
	 *
	 * Re-exporting such an object with drm_gem_prime_export() hands the
	 * consumer a dma_buf whose pages cannot be pinned. The importing driver
	 * discovers this only once it attaches - drm_gem_map_attach() ->
	 * drm_gem_shmem_pin_locked() warns on drm_gem_is_imported(), then
	 * drm_gem_get_pages() rejects the missing filp with -EINVAL - and the
	 * failure surfaces far away as EGL_BAD_ALLOC out of eglCreateImage().
	 *
	 * Hand back the dma_buf it was imported from instead. That is the
	 * buffer the GPU already understands, and the consumer imports it the
	 * same way the compositor did. Its file mode is whatever the exporter
	 * chose (usually read-write); there is one file per dma_buf, so it
	 * cannot be narrowed here without giving up zero-copy for a copy.
	 */
	if (obj->import_attach) {
		dmabuf = obj->import_attach->dmabuf;
		get_dma_buf(dmabuf);
	} else {
		/*
		 * Consumers only read the scanout. A read-only file keeps a
		 * capture descriptor from being mapped PROT_WRITE and drawn
		 * into; device importers are not bound by the file mode.
		 */
		dmabuf = drm_gem_prime_export(obj, O_RDONLY);
		if (IS_ERR(dmabuf))
			return dmabuf;
	}

	hermes_kms_export_cache_insert(cache, obj, dmabuf);
	return dmabuf;
}

static int hermes_kms_export_frame_dmabufs(struct hermes_kms_output *output,
					   struct drm_framebuffer *fb,
					   u64 framebuffer_generation,
					   const struct hermes_kms_grant *grant,
					   u64 frame_sequence,
					   struct drm_hermes_kms_acquire_frame *frame,
					   struct hermes_kms_fd_batch *batch)
{
	unsigned int i;
	int ret = 0;

	/*
	 * Hold the state lock through cache lookup and fd installation. Otherwise
	 * an acquire of an old framebuffer can repopulate the cache after a newer
	 * flip/disconnect dropped it. The generation also catches an ABA where the
	 * same framebuffer pointer is presented again by a later commit.
	 */
	mutex_lock(&output->state_lock);
	if (!hermes_kms_grant_current(output, grant)) {
		mutex_unlock(&output->state_lock);
		return -EACCES;
	}
	if (output->framebuffer != fb ||
	    output->framebuffer_generation != framebuffer_generation ||
	    atomic64_read(&output->frame_sequence) != frame_sequence) {
		mutex_unlock(&output->state_lock);
		return -ESTALE;
	}
	mutex_lock(&output->export_lock);
	for (i = 0; i < frame->plane_count; i++) {
		struct dma_buf *dmabuf;
		int fd;

		dmabuf = hermes_kms_get_plane_dmabuf_locked(
			&output->frame_export_cache, fb, i);
		if (IS_ERR(dmabuf)) {
			ret = PTR_ERR(dmabuf);
			break;
		}

		/* The batch owns the dma_buf reference from here on. */
		fd = hermes_kms_fd_batch_add(batch, dmabuf->file);
		if (fd < 0) {
			ret = fd;
			break;
		}

		frame->dma_buf_fd[i] = fd;
	}
	mutex_unlock(&output->export_lock);
	mutex_unlock(&output->state_lock);

	if (ret)
		return ret;

	frame->flags |= HERMES_KMS_FRAME_DMABUF_VALID;
	frame->flags &= ~HERMES_KMS_FRAME_COPY_FALLBACK_REQUIRED;
	return 0;
}

/*
 * Build a fence representing when the scanout buffer is safe for the consumer
 * to read. Include implicit write fences from every framebuffer object. The compositor
 * may have flipped the framebuffer while its GPU still had pending render work,
 * and the consumer (e.g. VAAPI) must wait for that before sampling. Falls back
 * to an already-signalled stub when the buffer is idle, which is the common
 * case for this driver's synchronous update path.
 */
static struct dma_fence *
hermes_kms_frame_fence(struct drm_framebuffer *fb, u64 timestamp_ns)
{
	struct dma_resv *seen[ARRAY_SIZE(fb->pitches)];
	struct dma_fence *fences[ARRAY_SIZE(fb->pitches)];
	struct dma_fence **members;
	struct dma_fence_array *array;
	unsigned int plane, j, seen_count = 0, fence_count = 0;
	int ret;

	if (!fb)
		goto idle;

	for (plane = 0;
	     plane < min_t(unsigned int, fb->format->num_planes,
			   ARRAY_SIZE(fb->pitches)); plane++) {
		struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, plane);
		struct dma_fence *fence = NULL;

		if (!obj || !obj->resv)
			continue;

		for (j = 0; j < seen_count; j++)
			if (seen[j] == obj->resv)
				break;
		if (j < seen_count)
			continue;
		seen[seen_count++] = obj->resv;

		ret = dma_resv_get_singleton(obj->resv, DMA_RESV_USAGE_WRITE,
					     &fence);
		if (ret)
			goto put_fences;
		if (fence)
			fences[fence_count++] = fence;
	}

	if (!fence_count)
		goto idle;
	if (fence_count == 1)
		return fences[0];

	ret = -ENOMEM;
	members = kmemdup(fences, fence_count * sizeof(*fences), GFP_KERNEL);
	if (!members)
		goto put_fences;

#if HERMES_KMS_FENCE_ARRAY_SIGNAL_ON_ANY
	array = dma_fence_array_create(fence_count, members,
				       dma_fence_context_alloc(1), 1, false);
#else
	array = dma_fence_array_create(fence_count, members,
				       dma_fence_context_alloc(1), 1);
#endif
	if (!array) {
		kfree(members);
		goto put_fences;
	}
	return &array->base;

put_fences:
	while (fence_count)
		dma_fence_put(fences[--fence_count]);
	return ERR_PTR(ret);

idle:
	return dma_fence_allocate_private_stub(ns_to_ktime(timestamp_ns));
}

static int hermes_kms_export_sync_file(struct hermes_kms_output *output,
				       struct drm_framebuffer *fb,
				       u64 buffer_generation,
				       const struct hermes_kms_grant *grant,
				       bool cursor_buffer,
				       u64 sequence,
				       u64 image_sequence,
				       u64 timestamp_ns, int *sync_file_fd,
				       struct hermes_kms_fd_batch *batch)
{
	struct dma_fence *fence;
	struct sync_file *sync_file;
	int fd;
	int ret = 0;

	/*
	 * Keep revocation and buffer replacement from racing fd installation.
	 * Without this check a caller could pass the DMA-BUF revalidation, lose
	 * its session, and still receive a new sync_file for the old buffer.
	 */
	mutex_lock(&output->state_lock);
	if (!hermes_kms_grant_current(output, grant)) {
		ret = -EACCES;
		goto out_unlock;
	}
	if (cursor_buffer) {
		if (output->cursor_framebuffer != fb ||
		    output->cursor_generation != buffer_generation ||
		    atomic64_read(&output->cursor_sequence) != sequence ||
		    output->cursor_image_sequence != image_sequence) {
			ret = -ESTALE;
			goto out_unlock;
		}
	} else if (output->framebuffer != fb ||
		   output->framebuffer_generation != buffer_generation ||
		   atomic64_read(&output->frame_sequence) != sequence) {
		ret = -ESTALE;
		goto out_unlock;
	}

	fence = hermes_kms_frame_fence(fb, timestamp_ns);
	if (IS_ERR(fence)) {
		ret = PTR_ERR(fence);
		goto out_unlock;
	}
	if (!fence) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	sync_file = sync_file_create(fence);
	dma_fence_put(fence);
	if (!sync_file) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	fd = hermes_kms_fd_batch_add(batch, sync_file->file);
	if (fd < 0) {
		ret = fd;
		goto out_unlock;
	}
	*sync_file_fd = fd;

out_unlock:
	mutex_unlock(&output->state_lock);
	return ret;
}

/*
 * Report whether @fb's buffer object is, at this moment, also the scanout of
 * another output on this device owned by a different session.
 *
 * This deliberately does not refuse the export. A compositor mirroring one
 * buffer onto two outputs does exactly this, legitimately, and refusing would
 * break mirrored capture. What it can do is record that the two consumers are
 * not isolated from each other: Linux cannot recall a DMA-BUF fd, so whoever
 * holds one for this buffer keeps reading it after the compositor moves the
 * buffer to the other session's output.
 *
 * Sessions are told apart by owner file rather than session_id, because
 * session_id is a per-output counter and repeats across outputs. Each output's
 * state_lock is taken on its own and never nested, since two concurrent
 * acquires on different outputs would otherwise be able to take them in
 * opposite orders.
 */
static bool hermes_kms_buffer_shared_with_other_session(
	struct hermes_kms_output *output, struct drm_framebuffer *fb,
	struct drm_file *owner_file)
{
	struct hermes_kms_device *hdev = output->hdev;
	struct drm_gem_object *obj;
	unsigned int i;
	bool shared = false;

	obj = drm_gem_fb_get_obj(fb, 0);
	if (!obj)
		return false;

	for (i = 0; i < hdev->output_count && !shared; i++) {
		struct hermes_kms_output *other = &hdev->outputs[i];

		if (other == output)
			continue;

		mutex_lock(&other->state_lock);
		if (other->framebuffer && other->owner_file &&
		    other->owner_file != owner_file)
			shared = drm_gem_fb_get_obj(other->framebuffer, 0) ==
				 obj;
		mutex_unlock(&other->state_lock);
	}

	return shared;
}

/*
 * Install only after both exports succeeded. An intervening flip must fail
 * the entire acquire, including its still-private descriptor batch.
 * The caller still holds context->lock.
 */
static int hermes_kms_hold_frame(struct hermes_kms_output *output,
				 struct drm_file *file,
				 struct hermes_kms_file *context,
				 struct drm_hermes_kms_acquire_frame *frame)
{
	struct hermes_kms_device *hdev = output->hdev;
	struct hermes_kms_hold *hold = &context->hold;
	int ret = 0;

	mutex_lock(&output->state_lock);
	if (!output->owner_file || (file != output->owner_file &&
	    (context->bound_output != output ||
	     !hermes_kms_binding_live_locked(output, context->bound_session_id,
					    context->bound_authorization_generation,
					    context->bound_slot,
					    context->bound_token_generation)))) {
		ret = -EACCES;
		goto out;
	}
	if (!output->output_enabled || output->output_transitioning ||
	    !output->framebuffer || atomic64_read(&output->frame_sequence) != frame->sequence) {
		ret = -ESTALE;
		goto out;
	}

	spin_lock_irq(&hdev->drm.event_lock);
	if (!list_empty(&hold->link)) {
		ret = -EBUSY;
	} else if (output->active_frame_holds >= HERMES_KMS_MAX_FRAME_HOLDS) {
		ret = -ENOSPC;
	} else {
		hold->output = output;
		hold->sequence = frame->sequence;
		hold->slot = file == output->owner_file ? -1 : (int)context->bound_slot;
		if (!++hdev->next_hold_id)
			hdev->next_hold_id++;
		hold->id = hdev->next_hold_id;
		list_add_tail(&hold->link, &output->readers);
		output->active_frame_holds++;
		frame->hold_id = hold->id;
		frame->flags |= HERMES_KMS_FRAME_HELD;
	}
	spin_unlock_irq(&hdev->drm.event_lock);
out:
	mutex_unlock(&output->state_lock);
	return ret;
}

static int hermes_kms_ioctl_release_frame(struct drm_device *drm, void *data,
					  struct drm_file *file)
{
	struct drm_hermes_kms_release_frame *request = data;
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	int ret;

	if (!request->hold_id || request->flags || request->result_flags ||
	    request->reserved[0])
		return -EINVAL;
	ret = hermes_kms_lock_scoped_output(to_hermes_kms(drm), file,
					    &context, &output);
	if (ret)
		return ret;
	if (request->hold_id != context->hold.id ||
	    request->sequence != context->hold.sequence ||
	    context->hold.output != output)
		ret = -ESTALE;
	else if (!hermes_kms_drop_hold(context))
		request->result_flags = HERMES_KMS_RELEASE_FRAME_EXPIRED;
	hermes_kms_unlock_scoped_output(context, output);
	return ret;
}

static int hermes_kms_acquire_frame_core(struct drm_device *drm, void *data,
				       struct drm_file *file,
				       struct drm_hermes_kms_frame_color *color,
				       struct hermes_kms_fd_batch *batch)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	struct drm_hermes_kms_acquire_frame *frame = data;
	struct drm_framebuffer *fb;
	u64 requested_flags = frame->flags;
	struct hermes_kms_grant grant;
	u64 framebuffer_generation;
	u64 sequence;
	u64 session_id;
	struct drm_file *owner_file;
	bool damage_valid = false;
	bool log_shared = false;
	int ret = 0;

	if (requested_flags & ~(HERMES_KMS_FRAME_REQUEST_DMABUF |
				HERMES_KMS_FRAME_REQUEST_SYNC_FILE |
				HERMES_KMS_FRAME_REQUEST_HOLD))
		return -EINVAL;
	if ((requested_flags & HERMES_KMS_FRAME_REQUEST_HOLD) &&
	    !(requested_flags & HERMES_KMS_FRAME_REQUEST_DMABUF))
		return -EINVAL;
	if (frame->hold_id || frame->reserved0 ||
	    memchr_inv(frame->reserved, 0, sizeof(frame->reserved)))
		return -EINVAL;

	memset(frame, 0, sizeof(*frame));
	hermes_kms_init_invalid_frame_fds(frame);

	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &output);
	if (ret)
		return ret;
	output->acquire_count++;
	output->last_acquire_ns = ktime_get_ns();
	if (!output->framebuffer) {
		output->acquire_no_frame_count++;
		if (output->acquire_no_frame_log_count < 5) {
			output->acquire_no_frame_log_count++;
			drm_info(drm,
				 "%s ACQUIRE_FRAME has no framebuffer yet: output_enabled=%d owner_pid=%d session=%llu sequence=%llu\n",
				 output->output_name, output->output_enabled,
					 output->owner_pid ? output->owner_pid : -1,
					 (unsigned long long)output->session_id,
					 (unsigned long long)atomic64_read(
						 &output->frame_sequence));
		} else {
			drm_dbg_kms_ratelimited(drm,
						"%s ACQUIRE_FRAME has no framebuffer yet: output_enabled=%d owner_pid=%d session=%llu sequence=%llu\n",
						output->output_name,
						output->output_enabled,
						output->owner_pid ? output->owner_pid : -1,
						(unsigned long long)output->session_id,
						(unsigned long long)atomic64_read(
							&output->frame_sequence));
		}
		hermes_kms_unlock_scoped_output(context, output);
		return -ENODATA;
	}

	fb = output->framebuffer;
	drm_framebuffer_get(fb);
	framebuffer_generation = output->framebuffer_generation;
	hermes_kms_grant_locked(output, file, context, &grant);
	sequence = atomic64_read(&output->frame_sequence);
	session_id = output->session_id;
	owner_file = output->owner_file;
	if (color)
		*color = output->frame_color;
	frame->flags = HERMES_KMS_FRAME_METADATA_VALID;
	frame->sequence = sequence;
	frame->timestamp_ns = output->last_update_ns;
	frame->modifier = output->framebuffer_modifier;
	frame->framebuffer_id = output->framebuffer_id;
	frame->width = output->framebuffer_width;
	frame->height = output->framebuffer_height;
	frame->format = output->framebuffer_format;
	frame->plane_count = output->framebuffer_plane_count;
	memcpy(frame->pitch, output->framebuffer_pitch, sizeof(frame->pitch));
	memcpy(frame->offset, output->framebuffer_offset, sizeof(frame->offset));
	/*
	 * Damage describes one transition only. A repeated acquire is an empty
	 * change; a consecutive new sequence may use the latched clip. The first
	 * acquire, a session/output change, or any sequence gap is full-frame.
	 */
	if (context->last_acquire_output == output &&
	    context->last_acquire_session_id == session_id) {
		if (context->last_acquire_sequence == sequence) {
			damage_valid = true;
		} else if (sequence > context->last_acquire_sequence &&
			   sequence - context->last_acquire_sequence == 1 &&
			   output->framebuffer_damage_valid) {
			damage_valid = true;
			frame->damage_x1 = output->framebuffer_damage_x1;
			frame->damage_y1 = output->framebuffer_damage_y1;
			frame->damage_x2 = output->framebuffer_damage_x2;
			frame->damage_y2 = output->framebuffer_damage_y2;
		}
	}
	if (damage_valid)
		frame->flags |= HERMES_KMS_FRAME_DAMAGE_VALID;
	mutex_unlock(&output->state_lock);

	/*
	 * Only meaningful once this device has more than one output; a single
	 * output has nobody to share a buffer with.
	 */
	if ((requested_flags & HERMES_KMS_FRAME_REQUEST_DMABUF) &&
	    hdev->output_count > 1 &&
	    hermes_kms_buffer_shared_with_other_session(output, fb,
							owner_file)) {
		mutex_lock(&output->state_lock);
		output->cross_session_buffer_export_count++;
		log_shared = !output->cross_session_buffer_logged;
		output->cross_session_buffer_logged = true;
		mutex_unlock(&output->state_lock);
		if (log_shared)
			drm_info(drm,
				 "%s scanout buffer is also another session's scanout; a DMA-BUF exported here cannot be recalled, so those consumers are not isolated from each other\n",
				 output->output_name);
	}

	if (requested_flags & HERMES_KMS_FRAME_REQUEST_DMABUF) {
		ret = hermes_kms_export_frame_dmabufs(output, fb,
						     framebuffer_generation,
						     &grant,
						     sequence,
						     frame, batch);
		mutex_lock(&output->state_lock);
		if (ret) {
			output->dmabuf_export_fail_count++;
			mutex_unlock(&output->state_lock);
		} else {
			output->dmabuf_export_count++;
			output->last_dmabuf_export_ns = ktime_get_ns();
			mutex_unlock(&output->state_lock);
		}
		if (ret)
			goto out_put_fb;
	} else {
		frame->flags |= HERMES_KMS_FRAME_COPY_FALLBACK_REQUIRED;
	}

	if (requested_flags & HERMES_KMS_FRAME_REQUEST_SYNC_FILE) {
		ret = hermes_kms_export_sync_file(
			output, fb, framebuffer_generation,
			&grant, false, sequence, 0,
			frame->timestamp_ns,
			&frame->sync_file_fd, batch);
		mutex_lock(&output->state_lock);
		if (ret) {
			output->sync_file_export_fail_count++;
			mutex_unlock(&output->state_lock);
		} else {
			output->sync_file_export_count++;
			output->last_sync_file_export_ns = ktime_get_ns();
			frame->flags |= HERMES_KMS_FRAME_SYNC_FILE_VALID;
			mutex_unlock(&output->state_lock);
		}
	}
	if (!ret && (requested_flags & HERMES_KMS_FRAME_REQUEST_HOLD))
		ret = hermes_kms_hold_frame(output, file, context, frame);
	if (!ret) {
		context->last_acquire_output = output;
		context->last_acquire_session_id = session_id;
		context->last_acquire_sequence = sequence;
	}

out_put_fb:
	drm_framebuffer_put(fb);
	mutex_unlock(&context->lock);
	return ret;
}

/* Install the frame's descriptors only if the whole acquire succeeded. */
static int hermes_kms_acquire_frame(struct drm_device *drm, void *data,
				  struct drm_file *file,
				  struct drm_hermes_kms_frame_color *color)
{
	struct drm_hermes_kms_acquire_frame *frame = data;
	struct hermes_kms_fd_batch batch = { };
	int ret;

	ret = hermes_kms_acquire_frame_core(drm, data, file, color, &batch);
	if (ret) {
		hermes_kms_fd_batch_abort(&batch);
		hermes_kms_init_invalid_frame_fds(frame);
		frame->flags &= ~(HERMES_KMS_FRAME_DMABUF_VALID |
				  HERMES_KMS_FRAME_SYNC_FILE_VALID);
	} else {
		hermes_kms_fd_batch_commit(&batch);
	}
	return ret;
}

static int hermes_kms_ioctl_acquire_frame(struct drm_device *drm, void *data,
					  struct drm_file *file)
{
	return hermes_kms_acquire_frame(drm, data, file, NULL);
}

static int hermes_kms_ioctl_acquire_frame2(struct drm_device *drm, void *data,
					   struct drm_file *file)
{
	struct drm_hermes_kms_acquire_frame2 *request = data;

	if (memchr_inv(&request->color, 0, sizeof(request->color)))
		return -EINVAL;
	return hermes_kms_acquire_frame(drm, &request->frame, file,
				      &request->color);
}

static void hermes_kms_init_invalid_cursor_fds(
	struct drm_hermes_kms_acquire_cursor *cursor)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cursor->dma_buf_fd); i++)
		cursor->dma_buf_fd[i] = -1;
	cursor->sync_file_fd = -1;
}

static int hermes_kms_export_cursor_dmabufs(
	struct hermes_kms_output *output, struct drm_framebuffer *fb,
	u64 cursor_generation, const struct hermes_kms_grant *grant,
	u64 cursor_sequence, u64 cursor_image_sequence,
	struct drm_hermes_kms_acquire_cursor *cursor,
	struct hermes_kms_fd_batch *batch)
{
	unsigned int i;
	int ret = 0;

	mutex_lock(&output->state_lock);
	if (!hermes_kms_grant_current(output, grant)) {
		mutex_unlock(&output->state_lock);
		return -EACCES;
	}
	if (output->cursor_framebuffer != fb ||
	    output->cursor_generation != cursor_generation ||
	    atomic64_read(&output->cursor_sequence) != cursor_sequence ||
	    output->cursor_image_sequence != cursor_image_sequence) {
		mutex_unlock(&output->state_lock);
		return -ESTALE;
	}

	mutex_lock(&output->export_lock);
	for (i = 0; i < cursor->plane_count; i++) {
		struct dma_buf *dmabuf;
		int fd;

		dmabuf = hermes_kms_get_plane_dmabuf_locked(
			&output->cursor_export_cache, fb, i);
		if (IS_ERR(dmabuf)) {
			ret = PTR_ERR(dmabuf);
			break;
		}
		/* The batch owns the dma_buf reference from here on. */
		fd = hermes_kms_fd_batch_add(batch, dmabuf->file);
		if (fd < 0) {
			ret = fd;
			break;
		}
		cursor->dma_buf_fd[i] = fd;
	}
	mutex_unlock(&output->export_lock);
	mutex_unlock(&output->state_lock);

	if (!ret)
		cursor->flags |= HERMES_KMS_CURSOR_DMABUF_VALID;
	return ret;
}

static int hermes_kms_acquire_cursor_core(struct drm_device *drm, void *data,
					  struct drm_file *file,
					  struct hermes_kms_fd_batch *batch)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	struct drm_hermes_kms_acquire_cursor *cursor = data;
	struct drm_framebuffer *fb = NULL;
	u64 requested_flags = cursor->flags;
	struct hermes_kms_grant grant = { 0 };
	u64 cursor_generation = 0;
	int ret;

	if (requested_flags & ~(HERMES_KMS_CURSOR_REQUEST_DMABUF |
				HERMES_KMS_CURSOR_REQUEST_SYNC_FILE))
		return -EINVAL;
	if (cursor->reserved0 || cursor->reserved_alignment ||
	    memchr_inv(cursor->reserved, 0, sizeof(cursor->reserved)))
		return -EINVAL;

	memset(cursor, 0, sizeof(*cursor));
	hermes_kms_init_invalid_cursor_fds(cursor);

	ret = hermes_kms_lock_scoped_output(hdev, file,
					    &context, &output);
	if (ret)
		return ret;
	output->cursor_acquire_count++;
	cursor->flags = HERMES_KMS_CURSOR_METADATA_VALID;
	cursor->sequence = atomic64_read(&output->cursor_sequence);
	cursor->image_sequence = output->cursor_image_sequence;
	cursor->timestamp_ns = output->cursor_last_update_ns;
	cursor->session_id = output->session_id;
	cursor->position_x = output->cursor_position_x;
	cursor->position_y = output->cursor_position_y;
	cursor->crtc_x = output->cursor_crtc_x;
	cursor->crtc_y = output->cursor_crtc_y;
	cursor->crtc_w = output->cursor_crtc_w;
	cursor->crtc_h = output->cursor_crtc_h;
	cursor->src_x = output->cursor_src_x;
	cursor->src_y = output->cursor_src_y;
	cursor->src_w = output->cursor_src_w;
	cursor->src_h = output->cursor_src_h;
	cursor->hotspot_x = output->cursor_hotspot_x;
	cursor->hotspot_y = output->cursor_hotspot_y;
	if (output->cursor_position_valid)
		cursor->flags |= HERMES_KMS_CURSOR_POSITION_VALID |
				 HERMES_KMS_CURSOR_GEOMETRY_VALID;
	if (output->cursor_hotspot_valid)
		cursor->flags |= HERMES_KMS_CURSOR_HOTSPOT_VALID;
	if (output->cursor_visible)
		cursor->flags |= HERMES_KMS_CURSOR_VISIBLE;
	if (output->cursor_framebuffer) {
		fb = output->cursor_framebuffer;
		drm_framebuffer_get(fb);
		cursor_generation = output->cursor_generation;
		hermes_kms_grant_locked(output, file, context, &grant);
		cursor->flags |= HERMES_KMS_CURSOR_BUFFER_VALID;
		cursor->modifier = output->cursor_modifier;
		cursor->framebuffer_id = output->cursor_framebuffer_id;
		cursor->width = output->cursor_width;
		cursor->height = output->cursor_height;
		cursor->format = output->cursor_format;
		cursor->plane_count = output->cursor_plane_count;
		memcpy(cursor->pitch, output->cursor_pitch,
		       sizeof(cursor->pitch));
		memcpy(cursor->offset, output->cursor_offset,
		       sizeof(cursor->offset));
	}
	mutex_unlock(&output->state_lock);

	if (!fb)
		goto out_unlock_context;

	if (requested_flags & HERMES_KMS_CURSOR_REQUEST_DMABUF) {
		ret = hermes_kms_export_cursor_dmabufs(
			output, fb, cursor_generation, &grant,
			cursor->sequence, cursor->image_sequence,
			cursor, batch);
		mutex_lock(&output->state_lock);
		if (ret) {
			output->dmabuf_export_fail_count++;
			mutex_unlock(&output->state_lock);
			goto out_put_fb;
		}
		output->dmabuf_export_count++;
		output->last_dmabuf_export_ns = ktime_get_ns();
		mutex_unlock(&output->state_lock);
	}
	if (requested_flags & HERMES_KMS_CURSOR_REQUEST_SYNC_FILE) {
		ret = hermes_kms_export_sync_file(
			output, fb, cursor_generation, &grant,
			true, cursor->sequence, cursor->image_sequence,
			cursor->timestamp_ns, &cursor->sync_file_fd, batch);
		mutex_lock(&output->state_lock);
		if (ret) {
			output->sync_file_export_fail_count++;
			mutex_unlock(&output->state_lock);
			goto out_put_fb;
		}
		output->sync_file_export_count++;
		output->last_sync_file_export_ns = ktime_get_ns();
		cursor->flags |= HERMES_KMS_CURSOR_SYNC_FILE_VALID;
		mutex_unlock(&output->state_lock);
	}

out_put_fb:
	drm_framebuffer_put(fb);
out_unlock_context:
	mutex_unlock(&context->lock);
	return ret;
}

/* Install the cursor's descriptors only if the whole acquire succeeded. */
static int hermes_kms_ioctl_acquire_cursor(struct drm_device *drm, void *data,
					   struct drm_file *file)
{
	struct drm_hermes_kms_acquire_cursor *cursor = data;
	struct hermes_kms_fd_batch batch = { };
	int ret;

	ret = hermes_kms_acquire_cursor_core(drm, data, file, &batch);
	if (ret) {
		hermes_kms_fd_batch_abort(&batch);
		hermes_kms_init_invalid_cursor_fds(cursor);
		cursor->flags &= ~(HERMES_KMS_CURSOR_DMABUF_VALID |
				   HERMES_KMS_CURSOR_SYNC_FILE_VALID);
	} else {
		hermes_kms_fd_batch_commit(&batch);
	}
	return ret;
}

static bool hermes_kms_valid_requested_mode(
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

static void hermes_kms_init_output_state(struct drm_device *drm,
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

static int hermes_kms_ioctl_set_output(struct drm_device *drm, void *data,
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
		if (was_enabled)
			hotplug_sent = hermes_kms_hotplug_event(output);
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
	if (owner_assigned) {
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
		wake_up_interruptible(&output->frame_wait);
	}

	/* Exact repeats are successful without reprobe, hotplug, counters or logs. */
	if (!state_changed) {
		if (session_transition) {
			mutex_lock(&output->state_lock);
			output->output_transitioning = false;
			mutex_unlock(&output->state_lock);
		}
		mutex_unlock(&context->lock);
		return 0;
	}

	/* Make the connector advertise the freshly requested mode and EDID. */
	if (mode_changed || sdr_changed)
		hermes_kms_reprobe_modes(output);

	hotplug_sent = hermes_kms_hotplug_event(output);
	if (session_transition) {
		mutex_lock(&output->state_lock);
		output->output_transitioning = false;
		mutex_unlock(&output->state_lock);
	}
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

/*
 * The owner-only operations: GET_TOKEN, ROTATE_TOKEN, REVOKE_BINDINGS,
 * ISSUE_TOKEN, QUERY_TOKEN and REVOKE_TOKEN, each on the session the calling
 * descriptor owns. The request's fields are already validated.
 */
static int hermes_kms_session_owner_op(struct hermes_kms_device *hdev,
				       struct drm_file *file,
				       struct hermes_kms_file *context,
				       struct drm_hermes_kms_session_access *request)
{
	u32 operation = request->operation;
	struct hermes_kms_output *output;
	u64 token_id = request->token_id;
	u64 token[2] = { 0, 0 };
	u64 bound = 0;
	u64 session_id = 0;
	u32 output_index = 0;
	u32 result = 0;
	int slot = 0;
	int ret = 0;

	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);
	mutex_lock(&output->state_lock);
	if (output->owner_file != file || !output->session_id) {
		ret = -EACCES;
		goto unlock;
	}

	switch (operation) {
	case HERMES_KMS_SESSION_ACCESS_GET_TOKEN:
		break;
	case HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN:
		/*
		 * Rotating alone stops the old token from granting new binds
		 * while the consumers already running keep their access.
		 */
		hermes_kms_new_token_locked(output);
		break;
	case HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS:
		/*
		 * Revoking has to replace every token as well: bumping the
		 * generation and leaving a token usable would let its holder
		 * bind again immediately, which is not a revocation at all. The
		 * consumer tokens go, and the session token is replaced.
		 */
		hermes_kms_clear_tokens_locked(output);
		hermes_kms_new_token_locked(output);
		hermes_kms_cancel_holds(output, false, -1);
		output->binding_revoke_count++;
		atomic64_inc(&output->authorization_generation);
		result = HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED;
		break;
	case HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN:
		for (slot = 1; slot < HERMES_KMS_TOKEN_SLOTS; slot++)
			if (!output->tokens[slot].value[0] &&
			    !output->tokens[slot].value[1])
				break;
		if (slot == HERMES_KMS_TOKEN_SLOTS) {
			ret = -ENOSPC;
			goto unlock;
		}
		hermes_kms_new_token_value(output->tokens[slot].value);
		output->tokens[slot].id = output->next_token_id++;
		output->tokens[slot].bound_count = 0;
		output->consumer_token_issue_count++;
		token_id = output->tokens[slot].id;
		break;
	case HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN:
		slot = hermes_kms_token_slot_locked(output, token_id);
		if (slot < 0) {
			ret = slot;
			goto unlock;
		}
		bound = output->tokens[slot].bound_count;
		break;
	case HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN:
		/*
		 * Only this token's bindings go. Revoking the session token
		 * replaces it, as REVOKE_BINDINGS would; a consumer token is
		 * retired, and its slot can hold the next one issued.
		 */
		slot = hermes_kms_token_slot_locked(output, token_id);
		if (slot < 0) {
			ret = slot;
			goto unlock;
		}
		bound = hermes_kms_revoke_slot_locked(output, slot);
		if (!slot) {
			hermes_kms_new_token_locked(output);
		} else {
			memzero_explicit(output->tokens[slot].value,
					 sizeof(output->tokens[slot].value));
			output->tokens[slot].id = 0;
		}
		output->consumer_token_revoke_count++;
		result = HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED;
		break;
	}

	/* The operations that hand out a token: which one, and what it is. */
	if (operation != HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN &&
	    !(operation == HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN && slot)) {
		token[0] = output->tokens[slot].value[0];
		token[1] = output->tokens[slot].value[1];
		result |= HERMES_KMS_SESSION_ACCESS_RESULT_TOKEN_VALID;
	}
	session_id = output->session_id;
	output_index = output->index;
unlock:
	mutex_unlock(&output->state_lock);
	mutex_unlock(&context->lock);
	if (ret)
		return ret;

	/* Blocked waiters revalidate, and the revoked ones fail with EACCES. */
	if (result & HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED)
		wake_up_interruptible(&output->frame_wait);

	memset(request, 0, sizeof(*request));
	request->token[0] = token[0];
	request->token[1] = token[1];
	request->session_id = session_id;
	request->operation = operation;
	request->output_index = output_index;
	request->token_id = token_id;
	request->bound_count = bound;
	request->result_flags = result;
	memzero_explicit(token, sizeof(token));
	return 0;
}

static int hermes_kms_ioctl_session_access(struct drm_device *drm, void *data,
					   struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct drm_hermes_kms_session_access *request = data;
	struct hermes_kms_output *current_output;
	struct hermes_kms_output *old_bound = NULL;
	struct hermes_kms_output *output;
	struct hermes_kms_binding previous;
	bool no_target = !request->token[0] && !request->token[1] &&
			 !request->session_id && !request->output_index;
	u64 token[2];
	u64 token_id = 0;
	u64 session_id;
	u32 operation = request->operation;
	u32 output_index = request->output_index;
	int slot;
	int ret = 0;

	hermes_kms_binding_none(&previous);

	if (!context)
		return -EINVAL;
	/* bound_count is only ever an output. */
	if (request->flags || request->result_flags || request->bound_count ||
	    memchr_inv(request->reserved, 0, sizeof(request->reserved)))
		return -EINVAL;

	switch (operation) {
	case HERMES_KMS_SESSION_ACCESS_GET_TOKEN:
	case HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN:
	case HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS:
	case HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN:
		if (!no_target || request->token_id)
			return -EINVAL;
		return hermes_kms_session_owner_op(hdev, file, context, request);

	case HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN:
	case HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN:
		if (!no_target)
			return -EINVAL;
		return hermes_kms_session_owner_op(hdev, file, context, request);

	case HERMES_KMS_SESSION_ACCESS_BIND:
		if (!request->session_id || request->token_id ||
		    (!request->token[0] && !request->token[1]) ||
		    output_index >= hdev->output_count)
			return -EINVAL;
		token[0] = request->token[0];
		token[1] = request->token[1];
		session_id = request->session_id;

		mutex_lock(&context->lock);
		current_output = hermes_kms_output_for_context(hdev, context);
		output = &hdev->outputs[array_index_nospec(output_index,
							   hdev->output_count)];
		if (current_output != output) {
			mutex_lock(&current_output->state_lock);
			if (current_output->owner_file == file)
				ret = -EBUSY;
			mutex_unlock(&current_output->state_lock);
			if (ret)
				goto bind_unlock_context;
		}

		mutex_lock(&output->state_lock);
		slot = -1;
		if (output->owner_file && output->output_enabled &&
		    output->session_id == session_id)
			slot = hermes_kms_match_token_locked(output, token);
		if (slot < 0) {
			output->bind_reject_count++;
			ret = -EACCES;
			goto bind_unlock_output;
		}
		token_id = output->tokens[slot].id;
		/*
		 * The owner is authorized by owning the session. Recording a
		 * binding as well would count it among the consumers in
		 * bound_fd_count, which promises to leave the owner out, so a
		 * valid BIND from the owner succeeds and changes nothing.
		 */
		if (output->owner_file == file)
			goto bind_unlock_output;

		/*
		 * Publish selection and authorization while the verified session is
		 * still locked. This is the BIND linearization point: revocation can
		 * happen wholly before it (and fail) or after it (and invalidate the
		 * recorded generations), never in between validation and
		 * publication.
		 *
		 * The previous binding is only copied out here; releasing it needs
		 * its own output's state_lock, which cannot be taken while this one
		 * is held.
		 */
		hermes_kms_take_binding_locked(context, &previous);
		old_bound = previous.output;
		context->output_index = output_index;
		context->bound_output = output;
		context->bound_session_id = session_id;
		context->bound_authorization_generation =
			atomic64_read(&output->authorization_generation);
		context->bound_slot = slot;
		context->bound_token_generation =
			atomic64_read(&output->tokens[slot].generation);
		output->bound_count++;
		output->tokens[slot].bound_count++;
		output->bind_count++;
		hermes_kms_reset_acquire_history_locked(context);
		atomic64_inc(&context->binding_generation);
bind_unlock_output:
		mutex_unlock(&output->state_lock);
bind_unlock_context:
		mutex_unlock(&context->lock);
		memzero_explicit(token, sizeof(token));
		if (ret)
			return ret;
		hermes_kms_release_binding(&previous);
		/* Wake owner/unbound waiters too; they may have no old_bound. */
		wake_up_interruptible(&current_output->frame_wait);
		if (old_bound && old_bound != current_output)
			wake_up_interruptible(&old_bound->frame_wait);

		memset(request, 0, sizeof(*request));
		request->session_id = session_id;
		request->operation = operation;
		request->output_index = output_index;
		request->token_id = token_id;
		request->result_flags =
			HERMES_KMS_SESSION_ACCESS_RESULT_BOUND;
		return 0;

	case HERMES_KMS_SESSION_ACCESS_UNBIND:
		if (!no_target || request->token_id)
			return -EINVAL;

		mutex_lock(&context->lock);
		current_output = hermes_kms_output_for_context(hdev, context);
		hermes_kms_take_binding_locked(context, &previous);
		old_bound = previous.output;
		output_index = context->output_index;
		hermes_kms_reset_acquire_history_locked(context);
		atomic64_inc(&context->binding_generation);
		mutex_unlock(&context->lock);
		if (old_bound) {
			hermes_kms_release_binding(&previous);
			mutex_lock(&old_bound->state_lock);
			old_bound->unbind_count++;
			mutex_unlock(&old_bound->state_lock);
		}
		/* The owner is authorized without bound_output, but may be waiting. */
		wake_up_interruptible(&current_output->frame_wait);
		if (old_bound && old_bound != current_output)
			wake_up_interruptible(&old_bound->frame_wait);

		memset(request, 0, sizeof(*request));
		request->operation = operation;
		request->output_index = output_index;
		return 0;

	default:
		return -EINVAL;
	}
}

static int hermes_kms_open(struct drm_device *drm, struct drm_file *file)
{
	struct hermes_kms_file *context;

	context = kzalloc(sizeof(*context), GFP_KERNEL);
	if (!context)
		return -ENOMEM;

	/* UAPI <= 7 compatibility: an unselected fd controls HERMES-1. */
	mutex_init(&context->lock);
	INIT_LIST_HEAD(&context->hold.link);
	atomic64_set(&context->binding_generation, 1);
	context->output_index = 0;
	file->driver_priv = context;
	return 0;
}

static void hermes_kms_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_binding binding;
	unsigned int i;

	/*
	 * Nothing else can reach this context any more -- an in-flight ioctl
	 * holds a reference to the file -- so its binding can be taken without
	 * context->lock. Do it before the owner loop, while no state_lock is
	 * held.
	 */
	hermes_kms_binding_none(&binding);
	if (context)
		hermes_kms_take_binding_locked(context, &binding);
	hermes_kms_release_binding(&binding);

	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];
		bool disconnected = false;

		mutex_lock(&output->state_lock);
		if (output->owner_file == file) {
			output->output_transitioning = true;
			output->output_enabled = false;
			hermes_kms_clear_owner_locked(output);
			output->last_disable_ns = ktime_get_ns();
			output->output_disable_count++;
			output->owner_close_disconnect_count++;
			disconnected = true;
		}
		mutex_unlock(&output->state_lock);

		if (!disconnected)
			continue;

		hermes_kms_track_frame(output, NULL, NULL, NULL, false);
		hermes_kms_track_cursor(output, NULL, false);
		wake_up_interruptible(&output->frame_wait);
		hermes_kms_hotplug_event(output);
		mutex_lock(&output->state_lock);
		output->output_transitioning = false;
		mutex_unlock(&output->state_lock);
		drm_info(drm,
			 "%s disconnected after owner fd closed\n",
			 output->output_name);
	}

	kfree(file->driver_priv);
	file->driver_priv = NULL;
}

static const struct drm_ioctl_desc hermes_kms_ioctls[] = {
	DRM_IOCTL_DEF_DRV(HERMES_KMS_RELEASE_FRAME,
			  hermes_kms_ioctl_release_frame,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_ACQUIRE_FRAME2,
			  hermes_kms_ioctl_acquire_frame2,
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
	DRM_IOCTL_DEF_DRV(HERMES_KMS_ACQUIRE_FRAME,
			  hermes_kms_ioctl_acquire_frame,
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
	DRM_IOCTL_DEF_DRV(HERMES_KMS_ACQUIRE_CURSOR,
			  hermes_kms_ioctl_acquire_cursor,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(HERMES_KMS_WAIT_UPDATE,
			  hermes_kms_ioctl_wait_update,
			  DRM_RENDER_ALLOW),
};

#ifdef CONFIG_COMPAT
/*
 * UAPI <= 10 used plain __u64. On i386 that gave these two structures a
 * different size (and therefore a different ioctl command) from LP64. Keep
 * accepting already-built 32-bit clients while UAPI 11's __aligned_u64 makes
 * newly compiled ILP32 and LP64 layouts identical.
 */
struct drm_hermes_kms_status_v10_compat {
	__u64 flags;
	__u64 frame_sequence;
	__u64 last_update_ns;
	__u64 last_enable_ns;
	__u64 last_disable_ns;
	__u32 connector_id;
	__u32 crtc_id;
	__u32 plane_id;
	__u32 encoder_id;
	__u32 requested_width;
	__u32 requested_height;
	__u32 requested_refresh_hz;
	__u32 active_width;
	__u32 active_height;
	__u32 active_refresh_hz;
	__u32 framebuffer_id;
	__u32 framebuffer_width;
	__u32 framebuffer_height;
	__u32 framebuffer_format;
	__u32 framebuffer_plane_count;
	__u32 framebuffer_pitch[4];
	__u32 framebuffer_offset[4];
	__u64 framebuffer_modifier;
	__u64 session_id;
	__s32 owner_pid;
	__u32 reserved0;
	__u64 reserved[6];
} __packed;

struct drm_hermes_kms_acquire_frame_v10_compat {
	__u64 flags;
	__u64 sequence;
	__u64 timestamp_ns;
	__u64 modifier;
	__u32 framebuffer_id;
	__u32 width;
	__u32 height;
	__u32 format;
	__u32 plane_count;
	__u32 pitch[4];
	__u32 offset[4];
	__s32 dma_buf_fd[4];
	__s32 sync_file_fd;
	__u32 reserved0;
	__u32 damage_x1;
	__u32 damage_y1;
	__u32 damage_x2;
	__u32 damage_y2;
	__u64 reserved[6];
} __packed;

static_assert(sizeof(struct drm_hermes_kms_status_v10_compat) == 204);
static_assert(offsetof(struct drm_hermes_kms_status_v10_compat,
		       framebuffer_modifier) == 132);
static_assert(sizeof(struct drm_hermes_kms_acquire_frame_v10_compat) == 172);
static_assert(offsetof(struct drm_hermes_kms_acquire_frame_v10_compat,
		       reserved) == 124);
/*
 * The v10 status tail maps onto what now follows bound_fd_count in the native
 * structure, word for word, as it does for an unmodified LP64 v10 client.
 */
static_assert(sizeof_field(struct drm_hermes_kms_status_v10_compat, reserved) ==
	      sizeof(struct drm_hermes_kms_status) -
	      offsetof(struct drm_hermes_kms_status, bound_fd_count));

#define DRM_IOCTL_HERMES_KMS_GET_STATUS_V10_COMPAT \
	DRM_IOR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_STATUS, \
		struct drm_hermes_kms_status_v10_compat)
#define DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME_V10_COMPAT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_ACQUIRE_FRAME, \
		 struct drm_hermes_kms_acquire_frame_v10_compat)

static long hermes_kms_compat_get_status(struct file *filp, unsigned long arg)
{
	struct drm_hermes_kms_status_v10_compat status32 = { };
	struct drm_hermes_kms_status status = { };
	int ret;

	ret = drm_ioctl_kernel(filp, hermes_kms_ioctl_get_status, &status,
			       DRM_RENDER_ALLOW);
	if (ret)
		return ret;

	/* Everything before LP64's old implicit pad has an identical layout. */
	memcpy(&status32, &status,
	       offsetof(struct drm_hermes_kms_status, reserved_alignment));
	status32.framebuffer_modifier = status.framebuffer_modifier;
	status32.session_id = status.session_id;
	status32.owner_pid = status.owner_pid;
	status32.reserved0 = status.reserved0;
	/*
	 * The v10 tail was six reserved words. In the native structure the same
	 * 48 bytes now start at bound_fd_count, which UAPI 13 took from the first
	 * of them. Copy from there: compat clients see exactly what an unmodified
	 * LP64 v10 client reads, and the copy never runs past the native
	 * structure (copying 48 bytes from reserved did, by eight bytes of kernel
	 * stack).
	 */
	memcpy(status32.reserved,
	       (const u8 *)&status + offsetof(struct drm_hermes_kms_status,
					      bound_fd_count),
	       sizeof(status32.reserved));

	if (copy_to_user(compat_ptr(arg), &status32, sizeof(status32)))
		return -EFAULT;
	return 0;
}

static long hermes_kms_compat_acquire_frame(struct file *filp,
					    unsigned long arg)
{
	struct drm_hermes_kms_acquire_frame_v10_compat frame32;
	struct drm_hermes_kms_acquire_frame frame = { };
	unsigned int i;
	int ret;

	if (copy_from_user(&frame32, compat_ptr(arg), sizeof(frame32)))
		return -EFAULT;

	/* The packed pre-v11 ABI has no receipt field. */
	if ((frame32.flags & HERMES_KMS_FRAME_REQUEST_HOLD) || frame32.reserved[0])
		return -EINVAL;
	frame.flags = frame32.flags;
	frame.reserved0 = frame32.reserved0;
	for (i = 0; i < ARRAY_SIZE(frame.reserved); i++)
		frame.reserved[i] = frame32.reserved[i + 1];

	ret = drm_ioctl_kernel(filp, hermes_kms_ioctl_acquire_frame, &frame,
			       DRM_RENDER_ALLOW);
	if (ret)
		return ret;

	/* Actual fields through damage_x2 precede the divergent trailing pad. */
	memcpy(&frame32, &frame,
	       offsetof(struct drm_hermes_kms_acquire_frame_v10_compat,
			damage_x2) + sizeof(frame32.damage_x2));
	memset(frame32.reserved, 0, sizeof(frame32.reserved));
	if (copy_to_user(compat_ptr(arg), &frame32, sizeof(frame32))) {
		hermes_kms_close_frame_fds(&frame);
		return -EFAULT;
	}
	return 0;
}

static long hermes_kms_compat_ioctl(struct file *filp, unsigned int cmd,
				    unsigned long arg)
{
	if (cmd == DRM_IOCTL_HERMES_KMS_GET_STATUS_V10_COMPAT)
		return hermes_kms_compat_get_status(filp, arg);
	if (cmd == DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME_V10_COMPAT)
		return hermes_kms_compat_acquire_frame(filp, arg);

	return drm_compat_ioctl(filp, cmd, arg);
}
#else
#define hermes_kms_compat_ioctl NULL
#endif

static const struct file_operations hermes_kms_fops = {
	.owner = THIS_MODULE,
#ifdef FOP_UNSIGNED_OFFSET
	.fop_flags = FOP_UNSIGNED_OFFSET,
#endif
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = hermes_kms_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = drm_gem_mmap,
};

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

static void hermes_kms_debugfs_init(struct drm_minor *minor)
{
	drm_debugfs_add_files(minor->dev, hermes_kms_debugfs_list,
			      ARRAY_SIZE(hermes_kms_debugfs_list));
}
#endif /* CONFIG_DEBUG_FS */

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
	 */
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC |
				   DRIVER_RENDER,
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

static int hermes_kms_modeset_init(struct hermes_kms_device *hdev)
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

static void hermes_kms_default_display_config(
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
		.hdr_reference_peak_nits = hdr_reference_peak_nits,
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
		hdev->session_device_count = session_devices;
		hdev->access_uid = config->access_uid;
	} else if (session_devices) {
		hermes_kms_default_display_config(&hdev->display, false);
		hdev->session_device_count = session_devices;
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
	memcpy(hdev->plane_modifiers, hdev->display.modifiers,
	       sizeof(hdev->plane_modifiers));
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
		atomic64_set(&output->authorization_generation, 1);
		for (j = 0; j < HERMES_KMS_TOKEN_SLOTS; j++)
			atomic64_set(&output->tokens[j].generation, 1);
		atomic64_set(&output->frame_sequence, 0);
		atomic64_set(&output->cursor_sequence, 0);
		atomic64_set(&output->vblank_count, 0);
		atomic64_set(&output->vblank_overrun_count, 0);
#if !HERMES_KMS_HAVE_DRM_VBLANK_TIMER
#if HERMES_KMS_HAVE_HRTIMER_SETUP
		hrtimer_setup(&output->vblank_timer,
			      hermes_kms_vblank_timer, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL);
#else
		hrtimer_init(&output->vblank_timer, CLOCK_MONOTONIC,
			     HRTIMER_MODE_REL);
		output->vblank_timer.function = hermes_kms_vblank_timer;
#endif
#endif
		ratelimit_state_init(&output->output_change_ratelimit,
				     HERMES_KMS_OUTPUT_CHANGE_INTERVAL,
				     HERMES_KMS_OUTPUT_CHANGE_BURST);
		output->next_session_id = 1;
		hermes_kms_init_output_state(drm, output);
	}

	/*
	 * Publish parent attributes before drm_dev_register() emits the DRM card
	 * uevent. The packaged rule uses them to keep the host card on seat0 and
	 * map only private session cards to dedicated seats.
	 */
	ret = device_create_file(&pdev->dev, &dev_attr_hermes_kms_role);
	if (ret)
		return ret;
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
		 hotplug_events,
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
#if !HERMES_KMS_HAVE_DRM_VBLANK_TIMER
	/* Device removal may race the final callback after try_to_cancel(). */
	for (i = 0; i < hdev->output_count; i++) {
		WRITE_ONCE(hdev->outputs[i].vblank_timer_enabled, false);
		hrtimer_cancel(&hdev->outputs[i].vblank_timer);
	}
#endif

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

		mutex_lock(&output->export_lock);
		hermes_kms_drop_export_cache_locked(&output->frame_export_cache);
		hermes_kms_drop_export_cache_locked(&output->cursor_export_cache);
		mutex_unlock(&output->export_lock);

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
	},
};

static struct platform_device *
hermes_kms_platform_devices[HERMES_KMS_MAX_REGISTERED_DEVICES];

/* ------------------------------------------------------------------------- */
/* configfs: create and remove Hermes cards at runtime                        */
/* ------------------------------------------------------------------------- */

/*
 * A virtual display driver whose topology is fixed at module load can only
 * offer a pre-allocated pool, and changing that pool means reloading a module
 * a compositor is holding. configfs is how vkms solved the same problem
 * upstream, and it is what lets a host add exactly the cards it needs, when it
 * needs them:
 *
 *	mkdir  /sys/kernel/config/hermes-kms/stream-1
 *	echo 1 > /sys/kernel/config/hermes-kms/stream-1/outputs
 *	echo session > /sys/kernel/config/hermes-kms/stream-1/role
 *	echo 3 > /sys/kernel/config/hermes-kms/stream-1/session_index
 *	echo 1 > /sys/kernel/config/hermes-kms/stream-1/enabled
 *	cat    /sys/kernel/config/hermes-kms/stream-1/card
 *	rmdir  /sys/kernel/config/hermes-kms/stream-1
 *
 * Everything a card's identity needs is settable before it is enabled, so a
 * dynamically created session card lands on the same udev seat and private
 * broker as a pool card would. The topology attributes are read-only while the
 * card exists, because the KMS object graph is built once at probe.
 *
 * The card and render_node attributes report the device nodes the card got, so
 * a controller can find what it just created without racing udev.
 */

#if IS_ENABLED(CONFIG_CONFIGFS_FS)

#define HERMES_KMS_MAX_DEVICE_ID 255

struct hermes_kms_config_device {
	struct config_group group;
	/* Serialises attribute access against create/destroy. */
	struct mutex lock;
	struct platform_device *pdev;
	int device_id;
	unsigned int outputs;
	unsigned int role;
	unsigned int session_index;
	unsigned int access_uid;
	struct hermes_kms_display_config display;
	bool enabled;
	bool hdr_explicit;
};

static bool hermes_kms_configfs_registered;

static struct hermes_kms_config_device *
to_hermes_kms_config_device(struct config_item *item)
{
	return container_of(to_config_group(item),
			    struct hermes_kms_config_device, group);
}

static const char *hermes_kms_role_name(unsigned int role)
{
	switch (role) {
	case HERMES_KMS_DEVICE_ROLE_HOST:
		return "host";
	case HERMES_KMS_DEVICE_ROLE_SESSION:
		return "session";
	default:
		return "general";
	}
}

static int hermes_kms_parse_role(const char *page, unsigned int *role)
{
	if (sysfs_streq(page, "general"))
		*role = HERMES_KMS_DEVICE_ROLE_GENERAL;
	else if (sysfs_streq(page, "host"))
		*role = HERMES_KMS_DEVICE_ROLE_HOST;
	else if (sysfs_streq(page, "session"))
		*role = HERMES_KMS_DEVICE_ROLE_SESSION;
	else
		return -EINVAL;

	return 0;
}

/* Caller holds cfg->lock. */
static int hermes_kms_config_create(struct hermes_kms_config_device *cfg)
{
	const struct hermes_kms_device_config data = {
		.outputs = cfg->outputs,
		.role = cfg->role,
		.session_index = cfg->session_index,
		.access_uid = cfg->access_uid,
		.display = cfg->display,
	};
	struct platform_device *pdev;
	int id;
	int ret;
	bool session_reserved = false;

	if (cfg->role == HERMES_KMS_DEVICE_ROLE_SESSION) {
		mutex_lock(&hermes_kms_session_lock);
		if (test_bit(cfg->session_index, &hermes_kms_session_indices)) {
			mutex_unlock(&hermes_kms_session_lock);
			return -EBUSY;
		}
		set_bit(cfg->session_index, &hermes_kms_session_indices);
		mutex_unlock(&hermes_kms_session_lock);
		session_reserved = true;
	}

	id = ida_alloc_max(&hermes_kms_device_ida, HERMES_KMS_MAX_DEVICE_ID,
			   GFP_KERNEL);
	if (id < 0) {
		ret = id;
		goto err_release_session;
	}

	pdev = platform_device_alloc(HERMES_KMS_DRIVER_NAME, id);
	if (!pdev) {
		ret = -ENOMEM;
		goto err_free_id;
	}

	ret = platform_device_add_data(pdev, &data, sizeof(data));
	if (ret)
		goto err_put_device;

	ret = platform_device_add(pdev);
	if (ret)
		goto err_put_device;

	/*
	 * platform_device_add() succeeds even when probe fails, leaving an
	 * unbound device and no DRM card. Report that as an error rather than
	 * an "enabled" card that does not exist.
	 */
	if (!pdev->dev.driver) {
		platform_device_unregister(pdev);
		ret = -ENODEV;
		goto err_free_id;
	}

	cfg->pdev = pdev;
	cfg->device_id = id;
	return 0;

err_put_device:
	platform_device_put(pdev);
err_free_id:
	ida_free(&hermes_kms_device_ida, id);

err_release_session:
	if (session_reserved) {
		mutex_lock(&hermes_kms_session_lock);
		clear_bit(cfg->session_index, &hermes_kms_session_indices);
		mutex_unlock(&hermes_kms_session_lock);
	}
	return ret;
}

/* Caller holds cfg->lock. */
static void hermes_kms_config_destroy(struct hermes_kms_config_device *cfg)
{
	if (!cfg->pdev)
		return;

	platform_device_unregister(cfg->pdev);
	ida_free(&hermes_kms_device_ida, cfg->device_id);
	if (cfg->role == HERMES_KMS_DEVICE_ROLE_SESSION) {
		mutex_lock(&hermes_kms_session_lock);
		clear_bit(cfg->session_index, &hermes_kms_session_indices);
		mutex_unlock(&hermes_kms_session_lock);
	}
	cfg->pdev = NULL;
	cfg->device_id = -1;
}

static ssize_t hermes_kms_config_outputs_show(struct config_item *item,
					      char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;

	mutex_lock(&cfg->lock);
	value = cfg->outputs;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_outputs_store(struct config_item *item,
					       const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;
	int ret;

	ret = kstrtouint(page, 0, &value);
	if (ret)
		return ret;
	if (value < 1 || value > HERMES_KMS_MAX_OUTPUTS)
		return -EINVAL;

	mutex_lock(&cfg->lock);
	/* The KMS object graph is built once, at probe. */
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->outputs = value;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_role_show(struct config_item *item, char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int role;

	mutex_lock(&cfg->lock);
	role = cfg->role;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%s\n", hermes_kms_role_name(role));
}

static ssize_t hermes_kms_config_role_store(struct config_item *item,
					    const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int role;
	int ret;

	ret = hermes_kms_parse_role(page, &role);
	if (ret)
		return ret;

	mutex_lock(&cfg->lock);
	/* udev reads the role when the DRM card uevent fires. */
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->role = role;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_session_index_show(struct config_item *item,
						    char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;

	mutex_lock(&cfg->lock);
	value = cfg->session_index;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_session_index_store(struct config_item *item,
						     const char *page,
						     size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;
	int ret;

	ret = kstrtouint(page, 0, &value);
	if (ret)
		return ret;
	if (value > HERMES_KMS_MAX_SESSION_DEVICES)
		return -EINVAL;

	mutex_lock(&cfg->lock);
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->session_index = value;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_access_uid_show(struct config_item *item,
						char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;

	mutex_lock(&cfg->lock);
	value = cfg->access_uid;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_access_uid_store(struct config_item *item,
						  const char *page,
						  size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;
	int ret;

	ret = kstrtouint(page, 0, &value);
	if (ret)
		return ret;
	/*
	 * Reject (unsigned)-1, which is the "invalid uid" sentinel, and leave 0
	 * meaning "no uid named": root already reaches every node through
	 * CAP_DAC_OVERRIDE, so naming it would say nothing.
	 */
	if (value == (unsigned int)-1)
		return -EINVAL;

	mutex_lock(&cfg->lock);
	/* udev reads the attribute when the render-node uevent fires. */
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->access_uid = value;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static bool hermes_kms_config_display_valid(
	const struct hermes_kms_config_device *cfg);

static ssize_t hermes_kms_config_enabled_show(struct config_item *item,
					      char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool enabled;

	mutex_lock(&cfg->lock);
	enabled = cfg->enabled;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%d\n", enabled);
}

static ssize_t hermes_kms_config_enabled_store(struct config_item *item,
					       const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool enabled;
	int ret = 0;

	if (kstrtobool(page, &enabled))
		return -EINVAL;

	mutex_lock(&cfg->lock);
	if (enabled && !cfg->enabled) {
		if (cfg->role == HERMES_KMS_DEVICE_ROLE_SESSION &&
		    !cfg->session_index) {
			/*
			 * udev maps hermes-kms-<session_index> to a seat and a
			 * private broker; index 0 would land on none of them.
			 */
			ret = -EINVAL;
		} else if (!hermes_kms_config_display_valid(cfg)) {
			ret = -EINVAL;
		} else {
			ret = hermes_kms_config_create(cfg);
		}
	} else if (!enabled && cfg->enabled) {
		hermes_kms_config_destroy(cfg);
	}
	if (!ret)
		cfg->enabled = enabled;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_card_show(struct config_item *item, char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	struct hermes_kms_device *hdev;
	ssize_t ret;

	mutex_lock(&cfg->lock);
	hdev = cfg->pdev ? platform_get_drvdata(cfg->pdev) : NULL;
	ret = hdev ? sysfs_emit(page, "card%d\n", hdev->drm.primary->index) :
		     sysfs_emit(page, "\n");
	mutex_unlock(&cfg->lock);

	return ret;
}

static ssize_t hermes_kms_config_render_node_show(struct config_item *item,
						  char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	struct hermes_kms_device *hdev;
	ssize_t ret;

	mutex_lock(&cfg->lock);
	hdev = cfg->pdev ? platform_get_drvdata(cfg->pdev) : NULL;
	ret = hdev && hdev->drm.render ?
		      sysfs_emit(page, "renderD%d\n", hdev->drm.render->index) :
		      sysfs_emit(page, "\n");
	mutex_unlock(&cfg->lock);

	return ret;
}

static ssize_t hermes_kms_config_device_index_show(struct config_item *item,
						   char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	int value;

	mutex_lock(&cfg->lock);
	value = cfg->device_id;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%d\n", value);
}

#define HERMES_KMS_CONFIG_U32_VALIDATED_ATTR(name, valid)                  \
static ssize_t hermes_kms_config_##name##_show(struct config_item *item,    \
					      char *page)                      \
{                                                                          \
	struct hermes_kms_config_device *cfg =                               \
		to_hermes_kms_config_device(item);                             \
	u32 value;                                                             \
	mutex_lock(&cfg->lock);                                               \
	value = cfg->display.name;                                            \
	mutex_unlock(&cfg->lock);                                             \
	return sysfs_emit(page, "%u\n", value);                              \
}                                                                          \
static ssize_t hermes_kms_config_##name##_store(struct config_item *item,   \
					       const char *page, size_t count)   \
{                                                                          \
	struct hermes_kms_config_device *cfg =                               \
		to_hermes_kms_config_device(item);                             \
	unsigned int value;                                                   \
	int ret = kstrtouint(page, 0, &value);                                 \
	if (ret)                                                               \
		return ret;                                                     \
	if (!(valid))                                                         \
		return -EINVAL;                                                \
	mutex_lock(&cfg->lock);                                               \
	if (cfg->enabled)                                                      \
		ret = -EBUSY;                                                  \
	else                                                                   \
		cfg->display.name = value;                                     \
	mutex_unlock(&cfg->lock);                                             \
	return ret ? ret : (ssize_t)count;                                    \
}

#define HERMES_KMS_CONFIG_U32_ATTR(name, low, high) \
	HERMES_KMS_CONFIG_U32_VALIDATED_ATTR(name, value >= (low) && value <= (high))

HERMES_KMS_CONFIG_U32_ATTR(min_width, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(min_height, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(max_width, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(max_height, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(max_refresh_hz, 1, 1000)
HERMES_KMS_CONFIG_U32_ATTR(initial_width, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(initial_height, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(initial_refresh_hz, 1, 1000)
HERMES_KMS_CONFIG_U32_ATTR(physical_width_mm, 0, 2550)
HERMES_KMS_CONFIG_U32_ATTR(physical_height_mm, 0, 2550)
HERMES_KMS_CONFIG_U32_VALIDATED_ATTR(color_depth, hermes_kms_color_depth_supported(value))
HERMES_KMS_CONFIG_U32_ATTR(serial_base, 0, INT_MAX - HERMES_KMS_MAX_OUTPUTS)

#define HERMES_KMS_CONFIG_BOOL_SHOW(name)                                 \
static ssize_t hermes_kms_config_##name##_show(struct config_item *item,    \
					       char *page)                     \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	bool value;                                                           \
	mutex_lock(&cfg->lock);                                              \
	value = cfg->display.name;                                           \
	mutex_unlock(&cfg->lock);                                            \
	return sysfs_emit(page, "%u\n", value);                             \
}

#define HERMES_KMS_CONFIG_BOOL_ATTR(name)                                 \
HERMES_KMS_CONFIG_BOOL_SHOW(name)                                         \
static ssize_t hermes_kms_config_##name##_store(struct config_item *item,  \
					       const char *page, size_t count)  \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	bool value;                                                           \
	int ret = kstrtobool(page, &value);                                   \
	if (ret)                                                              \
		return ret;                                                    \
	mutex_lock(&cfg->lock);                                              \
	if (cfg->enabled)                                                     \
		ret = -EBUSY;                                                 \
	else                                                                  \
		cfg->display.name = value;                                    \
	mutex_unlock(&cfg->lock);                                            \
	return ret ? ret : (ssize_t)count;                                   \
}

HERMES_KMS_CONFIG_BOOL_ATTR(initial_enabled)
HERMES_KMS_CONFIG_BOOL_ATTR(non_desktop)
HERMES_KMS_CONFIG_BOOL_SHOW(hdr_enable)

static ssize_t hermes_kms_config_hdr_enable_store(struct config_item *item,
						 const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool value;
	int ret = kstrtobool(page, &value);

	if (ret)
		return ret;
	mutex_lock(&cfg->lock);
	if (cfg->enabled) {
		ret = -EBUSY;
	} else {
		cfg->display.hdr_enable = value;
		cfg->hdr_explicit = true;
	}
	mutex_unlock(&cfg->lock);
	return ret ? ret : (ssize_t)count;
}

static bool hermes_kms_valid_manufacturer(const char *value)
{
	return strlen(value) == 3 && value[0] >= 'A' && value[0] <= 'Z' &&
		value[1] >= 'A' && value[1] <= 'Z' &&
		value[2] >= 'A' && value[2] <= 'Z';
}

static bool hermes_kms_valid_monitor_name(const char *value)
{
	size_t i, len = strlen(value);

	if (!len || len > 12)
		return false;
	for (i = 0; i < len; i++)
		if (value[i] < 32 || value[i] > 126)
			return false;
	return true;
}

static bool hermes_kms_valid_output_prefix(const char *value)
{
	size_t i, len = strlen(value);

	if (!len || len > 20)
		return false;
	for (i = 0; i < len; i++)
		if (!((value[i] >= 'A' && value[i] <= 'Z') ||
		      (value[i] >= 'a' && value[i] <= 'z') ||
		      (value[i] >= '0' && value[i] <= '9') ||
		      value[i] == '-' || value[i] == '_'))
			return false;
	return true;
}

#define HERMES_KMS_CONFIG_STRING_ATTR(name, valid)                         \
static ssize_t hermes_kms_config_##name##_show(struct config_item *item,    \
					       char *page)                     \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	ssize_t ret;                                                          \
	mutex_lock(&cfg->lock);                                              \
	ret = sysfs_emit(page, "%s\n", cfg->display.name);                  \
	mutex_unlock(&cfg->lock);                                            \
	return ret;                                                           \
}                                                                         \
static ssize_t hermes_kms_config_##name##_store(struct config_item *item,  \
					       const char *page, size_t count)  \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	char value[sizeof(cfg->display.name)];                               \
	size_t len = count;                                                   \
	int ret = 0;                                                          \
	if (len && page[len - 1] == '\n')                                    \
		len--;                                                        \
	if (len >= sizeof(value))                                             \
		return -EINVAL;                                                \
	memcpy(value, page, len);                                             \
	value[len] = 0;                                                       \
	if (!(valid)(value))                                                  \
		return -EINVAL;                                                \
	mutex_lock(&cfg->lock);                                              \
	if (cfg->enabled)                                                     \
		ret = -EBUSY;                                                 \
	else                                                                  \
		strscpy(cfg->display.name, value,                           \
			sizeof(cfg->display.name));                            \
	mutex_unlock(&cfg->lock);                                            \
	return ret ? ret : (ssize_t)count;                                   \
}

HERMES_KMS_CONFIG_STRING_ATTR(manufacturer, hermes_kms_valid_manufacturer)
HERMES_KMS_CONFIG_STRING_ATTR(monitor_name, hermes_kms_valid_monitor_name)
HERMES_KMS_CONFIG_STRING_ATTR(output_prefix, hermes_kms_valid_output_prefix)

static ssize_t hermes_kms_config_scanout_modifiers_show(
	struct config_item *item, char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	ssize_t used = 0;
	unsigned int i;

	mutex_lock(&cfg->lock);
	for (i = 1; i < HERMES_KMS_PLANE_MODIFIER_SLOTS &&
	     cfg->display.modifiers[i] != DRM_FORMAT_MOD_INVALID; i++)
		used += sysfs_emit_at(page, used, "%s0x%llx",
				      i == 1 ? "" : ",",
				      cfg->display.modifiers[i]);
	used += sysfs_emit_at(page, used, "\n");
	mutex_unlock(&cfg->lock);
	return used;
}

static ssize_t hermes_kms_config_scanout_modifiers_store(
	struct config_item *item, const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	u64 parsed[HERMES_KMS_PLANE_MODIFIER_SLOTS] = {
		DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID,
	};
	char *input, *cursor, *part;
	unsigned int n = 1, j;
	int ret = 0;

	input = kmemdup_nul(page, count, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	cursor = strim(input);
	while (*cursor) {
		u64 modifier;

		part = strsep(&cursor, ",");
		if (!part || !*strim(part) ||
		    n >= HERMES_KMS_PLANE_MODIFIER_SLOTS - 1 ||
		    kstrtoull(strim(part), 0, &modifier) ||
		    modifier == DRM_FORMAT_MOD_INVALID) {
			ret = -EINVAL;
			goto out;
		}
		for (j = 0; j < n; j++)
			if (parsed[j] == modifier) {
				ret = -EINVAL;
				goto out;
			}
		parsed[n++] = modifier;
		if (!cursor)
			break;
		if (!*cursor) {
			ret = -EINVAL;
			goto out;
		}
	}
	parsed[n] = DRM_FORMAT_MOD_INVALID;
	mutex_lock(&cfg->lock);
	if (cfg->enabled)
		ret = -EBUSY;
	else
		memcpy(cfg->display.modifiers, parsed, sizeof(parsed));
	mutex_unlock(&cfg->lock);
out:
	kfree(input);
	return ret ? ret : (ssize_t)count;
}

static bool hermes_kms_config_display_valid(
	const struct hermes_kms_config_device *cfg)
{
	const struct hermes_kms_display_config *d = &cfg->display;
	struct hermes_kms_edid_config edid_config = {
		.min_width = d->min_width,
		.min_height = d->min_height,
		.max_width = d->max_width,
		.max_height = d->max_height,
		.max_refresh_hz = d->max_refresh_hz,
		.preferred_width = d->initial_width,
		.preferred_height = d->initial_height,
		.preferred_refresh_hz = d->initial_refresh_hz,
	};
	u8 edid[HERMES_KMS_EDID_SIZE];

	if (d->min_width > d->max_width || d->min_height > d->max_height ||
	    d->min_width > 4095 || d->min_height > 4095 ||
	    (cfg->hdr_explicit && d->hdr_enable && !hermes_kms_hdr_range_supported(d)) ||
	    (!!d->physical_width_mm != !!d->physical_height_mm) ||
	    !hermes_kms_valid_requested_mode(d, d->initial_width,
					     d->initial_height,
					     (u64)d->initial_refresh_hz * 1000) ||
	    (d->serial_base && d->serial_base > INT_MAX - cfg->outputs + 1))
		return false;

	hermes_kms_build_edid(edid, d->serial_base, &edid_config);
	return edid[HERMES_KMS_EDID_DTD_OFFSET] ||
	       edid[HERMES_KMS_EDID_DTD_OFFSET + 1];
}

CONFIGFS_ATTR(hermes_kms_config_, outputs);
CONFIGFS_ATTR(hermes_kms_config_, role);
CONFIGFS_ATTR(hermes_kms_config_, session_index);
CONFIGFS_ATTR(hermes_kms_config_, access_uid);
CONFIGFS_ATTR(hermes_kms_config_, min_width);
CONFIGFS_ATTR(hermes_kms_config_, min_height);
CONFIGFS_ATTR(hermes_kms_config_, max_width);
CONFIGFS_ATTR(hermes_kms_config_, max_height);
CONFIGFS_ATTR(hermes_kms_config_, max_refresh_hz);
CONFIGFS_ATTR(hermes_kms_config_, initial_width);
CONFIGFS_ATTR(hermes_kms_config_, initial_height);
CONFIGFS_ATTR(hermes_kms_config_, initial_refresh_hz);
CONFIGFS_ATTR(hermes_kms_config_, physical_width_mm);
CONFIGFS_ATTR(hermes_kms_config_, physical_height_mm);
CONFIGFS_ATTR(hermes_kms_config_, color_depth);
CONFIGFS_ATTR(hermes_kms_config_, initial_enabled);
CONFIGFS_ATTR(hermes_kms_config_, non_desktop);
CONFIGFS_ATTR(hermes_kms_config_, hdr_enable);
CONFIGFS_ATTR(hermes_kms_config_, serial_base);
CONFIGFS_ATTR(hermes_kms_config_, manufacturer);
CONFIGFS_ATTR(hermes_kms_config_, monitor_name);
CONFIGFS_ATTR(hermes_kms_config_, output_prefix);
CONFIGFS_ATTR(hermes_kms_config_, scanout_modifiers);
CONFIGFS_ATTR(hermes_kms_config_, enabled);
CONFIGFS_ATTR_RO(hermes_kms_config_, card);
CONFIGFS_ATTR_RO(hermes_kms_config_, render_node);
CONFIGFS_ATTR_RO(hermes_kms_config_, device_index);

static struct configfs_attribute *hermes_kms_config_attrs[] = {
	&hermes_kms_config_attr_outputs,
	&hermes_kms_config_attr_role,
	&hermes_kms_config_attr_session_index,
	&hermes_kms_config_attr_access_uid,
	&hermes_kms_config_attr_min_width,
	&hermes_kms_config_attr_min_height,
	&hermes_kms_config_attr_max_width,
	&hermes_kms_config_attr_max_height,
	&hermes_kms_config_attr_max_refresh_hz,
	&hermes_kms_config_attr_initial_width,
	&hermes_kms_config_attr_initial_height,
	&hermes_kms_config_attr_initial_refresh_hz,
	&hermes_kms_config_attr_physical_width_mm,
	&hermes_kms_config_attr_physical_height_mm,
	&hermes_kms_config_attr_color_depth,
	&hermes_kms_config_attr_initial_enabled,
	&hermes_kms_config_attr_non_desktop,
	&hermes_kms_config_attr_hdr_enable,
	&hermes_kms_config_attr_serial_base,
	&hermes_kms_config_attr_manufacturer,
	&hermes_kms_config_attr_monitor_name,
	&hermes_kms_config_attr_output_prefix,
	&hermes_kms_config_attr_scanout_modifiers,
	&hermes_kms_config_attr_enabled,
	&hermes_kms_config_attr_card,
	&hermes_kms_config_attr_render_node,
	&hermes_kms_config_attr_device_index,
	NULL,
};

static void hermes_kms_config_release(struct config_item *item)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);

	/* An rmdir on a live card removes it, as a hot-unplug would. */
	mutex_lock(&cfg->lock);
	hermes_kms_config_destroy(cfg);
	mutex_unlock(&cfg->lock);

	mutex_destroy(&cfg->lock);
	kfree(cfg);
}

static struct configfs_item_operations hermes_kms_config_item_ops = {
	.release = hermes_kms_config_release,
};

static const struct config_item_type hermes_kms_config_device_type = {
	.ct_attrs = hermes_kms_config_attrs,
	.ct_item_ops = &hermes_kms_config_item_ops,
	.ct_owner = THIS_MODULE,
};

/* Stable across boots and independent of the order configfs cards appear. */
static u32 hermes_kms_serial_from_name(const char *name)
{
	u32 hash = 2166136261u;
	const unsigned char *p = (const unsigned char *)name;

	while (*p) {
		hash ^= *p++;
		hash *= 16777619u;
	}
	return 1 + hash % (INT_MAX - HERMES_KMS_MAX_OUTPUTS);
}

static struct config_group *hermes_kms_config_make_group(
	struct config_group *group, const char *name)
{
	struct hermes_kms_config_device *cfg;

	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	if (!cfg)
		return ERR_PTR(-ENOMEM);

	mutex_init(&cfg->lock);
	cfg->device_id = -1;
	cfg->outputs = HERMES_KMS_DEFAULT_OUTPUTS;
	cfg->role = HERMES_KMS_DEVICE_ROLE_GENERAL;
	hermes_kms_default_display_config(&cfg->display, true);
	cfg->display.serial_base = hermes_kms_serial_from_name(name);
	config_group_init_type_name(&cfg->group, name,
				    &hermes_kms_config_device_type);

	return &cfg->group;
}

static struct configfs_group_operations hermes_kms_config_group_ops = {
	.make_group = hermes_kms_config_make_group,
};

static const struct config_item_type hermes_kms_config_root_type = {
	.ct_group_ops = &hermes_kms_config_group_ops,
	.ct_owner = THIS_MODULE,
};

static struct configfs_subsystem hermes_kms_configfs_subsys = {
	.su_group = {
		.cg_item = {
			.ci_namebuf = HERMES_KMS_DRIVER_NAME,
			.ci_type = &hermes_kms_config_root_type,
		},
	},
	.su_mutex = __MUTEX_INITIALIZER(hermes_kms_configfs_subsys.su_mutex),
};

static void hermes_kms_configfs_register(void)
{
	int ret;

	config_group_init(&hermes_kms_configfs_subsys.su_group);
	ret = configfs_register_subsystem(&hermes_kms_configfs_subsys);
	if (ret) {
		/*
		 * The statically configured cards still work, so this is a lost
		 * capability rather than a failed module load.
		 */
		pr_warn("%s: cannot register configfs subsystem (%d); runtime card creation is unavailable\n",
			HERMES_KMS_DRIVER_NAME, ret);
		return;
	}
	hermes_kms_configfs_registered = true;
}

static void hermes_kms_configfs_unregister(void)
{
	if (hermes_kms_configfs_registered)
		configfs_unregister_subsystem(&hermes_kms_configfs_subsys);
	hermes_kms_configfs_registered = false;
}

static bool hermes_kms_dynamic_devices_available(void)
{
	return hermes_kms_configfs_registered;
}

#else /* !CONFIG_CONFIGFS_FS */

static void hermes_kms_configfs_register(void) { }
static void hermes_kms_configfs_unregister(void) { }
static bool hermes_kms_dynamic_devices_available(void) { return false; }

#endif /* CONFIG_CONFIGFS_FS */

/*
 * Clamp the mode-range parameters into the hard envelope and keep them
 * mutually consistent. Everything downstream -- mode validation, GET_CAPS, the
 * EDID range descriptor, mode_config's framebuffer limits -- reads these, so a
 * nonsensical combination has to be corrected once, here, rather than produce
 * an envelope that disagrees with itself.
 */
static void __init hermes_kms_sanitize_mode_range(void)
{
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

	if (!hermes_kms_color_depth_supported(color_depth)) {
		pr_warn("%s: color_depth=%u has no matching scanout format, using automatic depth\n",
			HERMES_KMS_DRIVER_NAME, color_depth);
		color_depth = 0;
	}
	if (hdr_reference_peak_nits &&
	    !hermes_kms_edid_hdr_peak_code(hdr_reference_peak_nits)) {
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

	if (insecure_legacy_unbound_access)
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

	if (session_devices > HERMES_KMS_MAX_SESSION_DEVICES) {
		pr_warn("%s: session_devices=%u out of range, using %u\n",
			HERMES_KMS_DRIVER_NAME, session_devices,
			HERMES_KMS_MAX_SESSION_DEVICES);
		session_devices = HERMES_KMS_MAX_SESSION_DEVICES;
	}

	if (session_devices) {
		if (devices != HERMES_KMS_DEFAULT_DEVICES)
			pr_warn("%s: session_devices=%u overrides devices=%u\n",
				HERMES_KMS_DRIVER_NAME, session_devices, devices);
		device_count = 1 + session_devices;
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
	if (session_devices) {
		for (i = 1; i <= session_devices; i++)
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
		HERMES_KMS_DRIVER_NAME, device_count, session_devices, outputs,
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
