/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Hermes-KMS - reusable DRM/KMS virtual display and capture driver.
 *
 * Policy and application identity intentionally stay in userspace. The kernel
 * interface exposes generic virtual outputs, fd-scoped ownership and opaque
 * session capabilities for trusted capture handoff.
 *
 * Types and functions shared by the driver's translation units.
 */

#ifndef HERMES_KMS_DRV_H
#define HERMES_KMS_DRV_H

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
#include <linux/poll.h>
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

#include "hermes_kms_damage.h"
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
#include <drm/drm_writeback.h>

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
#define HERMES_KMS_DRIVER_MINOR 5
#define HERMES_KMS_DRIVER_PATCH 0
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
 * on top of the always-present DRM_FORMAT_MOD_LINEAR. Only explicit
 * per-format restrictions in configfs limit the passthrough path.
 */
#define HERMES_KMS_MAX_EXTRA_MODIFIERS 15
#define HERMES_KMS_PLANE_MODIFIER_SLOTS (HERMES_KMS_MAX_EXTRA_MODIFIERS + 2)

struct hermes_kms_device;

struct hermes_kms_display_config {
	u32 min_width, min_height, max_width, max_height, max_refresh_hz;
	u32 initial_width, initial_height, initial_refresh_hz;
	u32 physical_width_mm, physical_height_mm, color_depth;
	struct hermes_kms_hdr_luminance hdr_luminance;
	bool initial_enabled, non_desktop, hdr_enable, writeback;
	u32 serial_base;
	char manufacturer[4];
	char monitor_name[14];
	char output_prefix[21];
	u64 modifiers[HERMES_KMS_PLANE_MODIFIER_SLOTS];
	/* Zero permits every primary format, including for legacy lists. */
	u8 modifier_formats[HERMES_KMS_PLANE_MODIFIER_SLOTS];
	/* Refuse every other layout, and imports that name none. */
	bool strict_modifiers;
};

static inline bool hermes_kms_hdr_range_supported(const struct hermes_kms_display_config *display)
{
	/* The CTA extension advertises baseline 640x480p60. */
	return display->min_width <= 640 && display->min_height <= 480 &&
	       display->max_width >= 640 && display->max_height >= 480 &&
	       display->max_refresh_hz >= 60;
}

static inline bool hermes_kms_color_depth_supported(u32 depth)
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
	/* Lookups, one per plane. Dropping the entries does not reset them. */
	u64 hit_count;
	u64 miss_count;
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

/* Why a held frame stopped being held; names in hermes_kms_trace.h. */
enum hermes_kms_release_reason {
	HERMES_KMS_RELEASED,		/* by its consumer, or by closing or unbinding */
	HERMES_KMS_RELEASE_EXPIRED,	/* the flip would not wait any longer */
	HERMES_KMS_RELEASE_CANCELLED,	/* the session or its access ended */
};

/* Whose access a revocation took away. */
enum hermes_kms_revoke_scope {
	HERMES_KMS_REVOKE_SESSION,	/* the session is over */
	HERMES_KMS_REVOKE_BINDINGS,	/* every consumer of a session that goes on */
	HERMES_KMS_REVOKE_TOKEN,	/* the consumers of one token */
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
	/* What the EDID's HDR extension states. Protected by state_lock. */
	struct hermes_kms_hdr_luminance hdr_luminance;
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
	struct drm_writeback_connector writeback; /* If display.writeback. */
	struct mutex state_lock;
	wait_queue_head_t frame_wait;
	/*
	 * Woken when the output connects or disconnects and when the card
	 * goes, for EVENTS_PUBLIC subscriptions: anyone may make one, so
	 * they stay off frame_wait and out of every frame's wakeup.
	 */
	wait_queue_head_t connection_wait;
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
	/* The mode on screen, all zero while the CRTC is off. */
	u32 active_width;
	u32 active_height;
	u32 active_refresh_hz;
	u32 active_refresh_millihz;
	atomic64_t frame_sequence;
	struct drm_hermes_kms_frame_color frame_color;
	u64 framebuffer_generation;
	u64 last_update_ns;
	u64 last_enable_ns;
	u64 last_disable_ns;
	u32 framebuffer_id;
	u32 framebuffer_width;
	u32 framebuffer_height;
	/* The part of it on screen, in whole pixels. */
	struct drm_rect framebuffer_crop;
	u32 framebuffer_format;
	u32 framebuffer_plane_count;
	u32 framebuffer_pitch[4];
	u32 framebuffer_offset[4];
	u64 framebuffer_modifier;
	bool framebuffer_imported;
	char framebuffer_exporter[HERMES_KMS_EXPORTER_NAME_LEN];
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
	 * Bounding box of the last commit's FB_DAMAGE_CLIPS, latched with the
	 * primary framebuffer at atomic_flush. damage_valid is cleared when the
	 * compositor provides no damage (treat the whole frame as dirty).
	 * damage_history has the regions inside it, and those of the frames
	 * before. Protected by state_lock.
	 */
	bool framebuffer_damage_valid;
	u32 framebuffer_damage_x1;
	u32 framebuffer_damage_y1;
	u32 framebuffer_damage_x2;
	u32 framebuffer_damage_y2;
	struct hermes_kms_damage_history *damage_history;
	u64 color_state_change_count;
	/* CRTC enables and disables, a mode change being both; state_lock. */
	u64 mode_change_count;
	u64 frame_update_count;
	atomic64_t vblank_count;	   /* vblanks the software timer has fired */
	atomic64_t vblank_overrun_count;  /* timer ticks that fell behind */
	/* Protected by drm.event_lock, including in the vblank callback. */
	struct list_head readers;
	struct list_head retiring_readers;
	struct drm_pending_vblank_event *held_event;
	u64 flip_start;
	u64 active_frame_holds;
	u64 expired_hold_count;
	u64 deferred_flip_count;
	/* Nested inside DRM locks. Never call DRM while holding this lock. */
	spinlock_t timer_lock;
	struct hrtimer vblank_timer;
	ktime_t vblank_period;
	ktime_t last_vblank;
	u32 vblank_sequence;
	bool vblank_timer_enabled;
	bool timer_shutdown;
	bool vrr_enabled;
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
};

struct hermes_kms_device {
	struct drm_device drm;
	u64 next_hold_id; /* drm.event_lock */
	struct hermes_kms_display_config display;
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
	/* Set once removal starts, before the outputs are woken; lockless. */
	bool removed;
	struct hermes_kms_output outputs[HERMES_KMS_MAX_OUTPUTS];
};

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

/* The counters an EVENTS subscription compares to tell what changed. */
struct hermes_kms_event_state {
	u64 frame_sequence;
	u64 cursor_sequence;
	u64 enable_count;
	u64 disable_count;
	u64 mode_count;
	u64 color_count;
};

/*
 * A descriptor's EVENTS subscription, under its context->lock. output is NULL
 * while there is none. Otherwise link sits on queue, the output's frame_wait,
 * or its connection_wait for an EVENTS_PUBLIC one; mask is what it asked for
 * and seen the state its last FETCH reported.
 *
 * The access it was made under is owner and session_id when the descriptor
 * owned the session then, and grant otherwise. The owner needs its own test:
 * REVOKE_BINDINGS moves the authorization generation, but not its access.
 */
struct hermes_kms_subscription {
	struct hermes_kms_output *output;
	wait_queue_head_t *queue;
	struct wait_queue_entry link;
	bool public_only;
	struct drm_file *owner;
	u64 session_id;
	struct hermes_kms_grant grant;
	u64 mask;
	struct hermes_kms_event_state seen;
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
	u64 acquire_generation;
	struct hermes_kms_output *last_acquire_output;
	u64 last_acquire_session_id;
	u64 last_acquire_sequence;
	struct hermes_kms_hold hold;
	/* poll() waits here: it lives as long as the descriptor does. */
	wait_queue_head_t event_wait;
	struct hermes_kms_subscription events;
};

static inline struct hermes_kms_device *to_hermes_kms(struct drm_device *drm)
{
	return container_of(drm, struct hermes_kms_device, drm);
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

static inline struct hermes_kms_output *
crtc_to_hermes_kms_output(struct drm_crtc *crtc)
{
	return container_of(crtc, struct hermes_kms_output, crtc);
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

static inline void hermes_kms_binding_none(struct hermes_kms_binding *binding)
{
	binding->output = NULL;
	binding->session_id = 0;
	binding->authorization_generation = 0;
	binding->slot = 0;
	binding->token_generation = 0;
}

extern bool hermes_kms_hotplug_events;
extern bool hermes_kms_insecure_legacy_unbound_access;
extern unsigned int hermes_kms_session_devices;
extern struct ida hermes_kms_device_ida;
extern struct mutex hermes_kms_session_lock;
extern unsigned long hermes_kms_session_indices;

/* hermes_kms_drv.c */
unsigned int hermes_kms_live_device_count(void);
void hermes_kms_default_display_config(
	struct hermes_kms_display_config *display, bool dynamic);

/* hermes_kms_session.c */
bool hermes_kms_file_may_control(struct hermes_kms_device *hdev,
				 struct drm_file *file);
void hermes_kms_take_binding_locked(struct hermes_kms_file *context,
				    struct hermes_kms_binding *binding);
bool hermes_kms_binding_live_locked(struct hermes_kms_output *output,
				    u64 session_id,
				    u64 authorization_generation,
				    unsigned int slot,
				    u64 token_generation);
void hermes_kms_release_binding(const struct hermes_kms_binding *binding);
void hermes_kms_reset_acquire_history_locked(struct hermes_kms_file *context);
bool hermes_kms_file_has_access_locked(struct hermes_kms_output *output,
				       struct drm_file *file,
				       struct hermes_kms_file *context);
void hermes_kms_grant_locked(struct hermes_kms_output *output,
			     struct drm_file *file,
			     struct hermes_kms_file *context,
			     struct hermes_kms_grant *grant);
bool hermes_kms_grant_current(struct hermes_kms_output *output,
			      const struct hermes_kms_grant *grant);
int hermes_kms_lock_scoped_output(struct hermes_kms_device *hdev,
				  struct drm_file *file,
				  struct hermes_kms_file **context_out,
				  struct hermes_kms_output **output_out);
void hermes_kms_unlock_scoped_output(struct hermes_kms_file *context,
				     struct hermes_kms_output *output);
void hermes_kms_clear_owner_locked(struct hermes_kms_output *output);
void hermes_kms_start_session_locked(struct hermes_kms_output *output,
				     struct drm_file *file);
int hermes_kms_ioctl_session_access(struct drm_device *drm, void *data,
				    struct drm_file *file);
int hermes_kms_open(struct drm_device *drm, struct drm_file *file);
void hermes_kms_postclose(struct drm_device *drm, struct drm_file *file);

/* hermes_kms_connector.c */
bool hermes_kms_build_output_edid(struct hermes_kms_output *output,
				  u32 serial);
bool hermes_kms_hotplug_event(struct hermes_kms_output *output, bool reprobe);
void hermes_kms_reprobe_modes(struct hermes_kms_output *output);
int hermes_kms_prune_modes(struct drm_connector *connector,
			   const struct hermes_kms_display_config *display);
int hermes_kms_connector_init(struct hermes_kms_output *output);

/* hermes_kms_frame.c */
void hermes_kms_clear_frame_locked(struct hermes_kms_output *output);
void hermes_kms_track_frame(struct hermes_kms_output *output,
			    const struct drm_plane_state *state,
			    const struct drm_hermes_kms_frame_color *color,
			    const struct hermes_kms_damage *damage,
			    bool notify);

/* hermes_kms_cursor.c */
void hermes_kms_clear_cursor_metadata_locked(
	struct hermes_kms_output *output);
void hermes_kms_track_cursor(struct hermes_kms_output *output,
			     const struct drm_plane_state *state,
			     bool notify);

/* hermes_kms_vblank.c */
void hermes_kms_flip_tick(struct hermes_kms_output *output, bool force);
void hermes_kms_vblank_shutdown(struct hermes_kms_output *output);
void hermes_kms_vblank_reset(struct hermes_kms_output *output, bool vrr);
void hermes_kms_vblank_commit(struct hermes_kms_output *output, bool vrr);
u32 hermes_kms_vblank_counter(struct drm_crtc *crtc);
bool hermes_kms_vblank_timestamp(struct drm_crtc *crtc, int *max_error,
				 ktime_t *time, bool in_vblank_irq);
enum hrtimer_restart hermes_kms_vblank_timer(struct hrtimer *timer);
int hermes_kms_enable_vblank(struct drm_crtc *crtc);
void hermes_kms_disable_vblank(struct drm_crtc *crtc);

/* hermes_kms_crtc.c */
int hermes_kms_crtc_init(struct hermes_kms_output *output);

/* hermes_kms_writeback.c: the optional writeback connector. */
int hermes_kms_writeback_init(struct hermes_kms_output *output);

/* hermes_kms_plane.c */
bool hermes_kms_format_mod_supported(const struct hermes_kms_display_config *display,
				     u32 format, u64 modifier);
enum drm_mode_status
hermes_kms_plane_mode_valid(const struct hermes_kms_display_config *display,
			    const struct drm_display_mode *mode);
int hermes_kms_planes_init(struct hermes_kms_output *output);

/* hermes_kms_modeset.c */
int hermes_kms_modeset_init(struct hermes_kms_device *hdev);

/* hermes_kms_output.c */
int hermes_kms_ioctl_get_version(struct drm_device *drm, void *data,
				 struct drm_file *file);
int hermes_kms_ioctl_get_caps(struct drm_device *drm, void *data,
			      struct drm_file *file);
int hermes_kms_ioctl_select_output(struct drm_device *drm, void *data,
				   struct drm_file *file);
int hermes_kms_ioctl_get_status(struct drm_device *drm, void *data,
				struct drm_file *file);
int hermes_kms_ioctl_get_metrics(struct drm_device *drm, void *data,
				 struct drm_file *file);
int hermes_kms_ioctl_get_identity(struct drm_device *drm, void *data,
				  struct drm_file *file);
u32 hermes_kms_mode_millihz(const struct drm_display_mode *mode);
bool hermes_kms_valid_requested_mode(
	const struct hermes_kms_display_config *display,
	u32 width, u32 height, u64 refresh_millihz);
void hermes_kms_init_output_state(struct hermes_kms_output *output);
int hermes_kms_ioctl_set_output(struct drm_device *drm, void *data,
				struct drm_file *file);

/* hermes_kms_events.c */
void hermes_kms_events_init(struct hermes_kms_file *context);
void hermes_kms_events_end(struct hermes_kms_file *context);
__poll_t hermes_kms_poll(struct file *filp, struct poll_table_struct *wait);
int hermes_kms_ioctl_events(struct drm_device *drm, void *data,
			    struct drm_file *file);

/* hermes_kms_damage.c */
void hermes_kms_collect_damage(const struct drm_plane_state *old_state,
			       struct drm_plane_state *new_state,
			       struct hermes_kms_damage *damage);
int hermes_kms_ioctl_get_damage(struct drm_device *drm, void *data,
				struct drm_file *file);

/* hermes_kms_capture.c */
u64 hermes_kms_status_flags_locked(struct hermes_kms_output *output);
bool hermes_kms_drop_hold(struct hermes_kms_file *context);
void hermes_kms_expire_readers(struct hermes_kms_output *output);
void hermes_kms_cancel_holds(struct hermes_kms_output *output,
			     bool include_owner, int slot);
void hermes_kms_retire_readers(struct hermes_kms_output *output,
			       struct drm_framebuffer *old_fb,
			       struct drm_framebuffer *fb);
void hermes_kms_drop_export_cache_locked(struct hermes_kms_export_cache *cache);
void hermes_kms_drop_export_caches(struct hermes_kms_output *output);
int hermes_kms_ioctl_wait_frame(struct drm_device *drm, void *data,
				struct drm_file *file);
int hermes_kms_ioctl_wait_update(struct drm_device *drm, void *data,
				 struct drm_file *file);
int hermes_kms_ioctl_release_frame(struct drm_device *drm, void *data,
				   struct drm_file *file);

/* Only exact native commands and the translated packed frame reach acquire. */
struct hermes_kms_acquire_call {
	void __user *arg;
	unsigned int cmd;
	union {
		struct drm_hermes_kms_acquire_frame2 frame2;
		struct drm_hermes_kms_acquire_cursor cursor;
	} request;
#ifdef CONFIG_COMPAT
	bool compat_v10;
#endif
};

long hermes_kms_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
int hermes_kms_ioctl_acquire(struct drm_device *drm, void *data, struct drm_file *file);
#ifdef CONFIG_COMPAT
int hermes_kms_compat_put_frame(const struct hermes_kms_acquire_call *call);
long hermes_kms_compat_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg);
#else
#define hermes_kms_compat_ioctl NULL
#endif

#ifdef CONFIG_DEBUG_FS
void hermes_kms_debugfs_init(struct drm_minor *minor);
#endif

#if IS_ENABLED(CONFIG_CONFIGFS_FS)
void hermes_kms_configfs_register(void);
void hermes_kms_configfs_unregister(void);
bool hermes_kms_dynamic_devices_available(void);
#else
static inline void hermes_kms_configfs_register(void) { }
static inline void hermes_kms_configfs_unregister(void) { }
static inline bool hermes_kms_dynamic_devices_available(void) { return false; }
#endif

/*
 * Functions of one source file that hermes_kms_kunit.c also calls. They are
 * static unless the module is built with the unit tests (HERMES_KMS_KUNIT=1).
 */
#ifdef HERMES_KMS_KUNIT
#define VISIBLE_IF_TESTED
struct drm_display_mode *
hermes_kms_exact_cvt_mode(struct drm_device *drm, u32 width, u32 height,
			  u32 refresh_millihz);
u32 hermes_kms_serial_from_name(const char *name);
void hermes_kms_new_token_value(u64 value[2]);
int hermes_kms_match_token_locked(struct hermes_kms_output *output,
				  const u64 value[2]);
int hermes_kms_token_slot_locked(struct hermes_kms_output *output, u64 token_id);
u32 hermes_kms_revoke_slot_locked(struct hermes_kms_output *output,
				  unsigned int slot);
struct dma_buf *
hermes_kms_get_plane_dmabuf_locked(struct hermes_kms_output *output,
				   struct hermes_kms_export_cache *cache,
				   struct drm_framebuffer *fb,
				   unsigned int index);
#else
#define VISIBLE_IF_TESTED static
#endif

#endif /* HERMES_KMS_DRV_H */
