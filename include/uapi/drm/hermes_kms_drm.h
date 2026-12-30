/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Userspace API for Hermes-KMS.
 *
 * This header is consumed by capture clients and debugging tools. Keep structs
 * fixed-size and append-only.
 */

#ifndef HERMES_KMS_DRM_H
#define HERMES_KMS_DRM_H

#include <drm/drm.h>
#include <drm/drm_mode.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define HERMES_KMS_UAPI_VERSION 20

#define HERMES_KMS_NAME_LEN 32
#define HERMES_KMS_EXPORTER_NAME_LEN 16

#define HERMES_KMS_CAP_VIRTUAL_OUTPUT		(1ULL << 0)
#define HERMES_KMS_CAP_OUTPUT_CONTROL		(1ULL << 1)
#define HERMES_KMS_CAP_DUMB_BUFFERS		(1ULL << 2)
#define HERMES_KMS_CAP_PRIME_IMPORT		(1ULL << 3)
#define HERMES_KMS_CAP_FRAME_METADATA		(1ULL << 4)
#define HERMES_KMS_CAP_FRAME_ACQUIRE		(1ULL << 5)
#define HERMES_KMS_CAP_DMABUF_EXPORT		(1ULL << 6)
#define HERMES_KMS_CAP_OUTPUT_IDENTITY		(1ULL << 7)
#define HERMES_KMS_CAP_SESSION_OWNER		(1ULL << 8)
#define HERMES_KMS_CAP_FRAME_WAIT		(1ULL << 9)
#define HERMES_KMS_CAP_METRICS			(1ULL << 10)
#define HERMES_KMS_CAP_MULTI_OUTPUT		(1ULL << 11)
#define HERMES_KMS_CAP_MULTI_DEVICE		(1ULL << 12)
#define HERMES_KMS_CAP_SESSION_DEVICE_POOL	(1ULL << 13)
#define HERMES_KMS_CAP_SESSION_TOKEN		(1ULL << 14)
#define HERMES_KMS_CAP_CURSOR_CAPTURE		(1ULL << 15)
/*
 * Cards can be created and removed at runtime through configfs
 * (/sys/kernel/config/hermes-kms/). When this is set, GET_IDENTITY's
 * device_count is the number of cards that exist right now and device_index
 * values are neither dense nor stable across a card being removed and
 * recreated. Identify a card by its role and session_index, or by the device
 * node the creating controller recorded, rather than by walking indices.
 */
#define HERMES_KMS_CAP_DYNAMIC_DEVICES		(1ULL << 16)
/*
 * SESSION_ACCESS accepts ROTATE_TOKEN and REVOKE_BINDINGS, GET_STATUS reports
 * bound_fd_count, and GET_METRICS reports the bind/revoke counters.
 */
#define HERMES_KMS_CAP_SESSION_LIFECYCLE	(1ULL << 17)
/* ACQUIRE_FRAME2 returns colour state atomically with the captured buffer. */
#define HERMES_KMS_CAP_FRAME_COLOR		(1ULL << 18)
/* SET_OUTPUT accepts HERMES_KMS_SET_OUTPUT_SDR_ONLY (uapi >= 15). */
#define HERMES_KMS_CAP_SDR_ONLY_OUTPUT		(1ULL << 19)
/*
 * SESSION_ACCESS accepts ISSUE_TOKEN, QUERY_TOKEN and REVOKE_TOKEN, so an
 * owner can give each consumer its own token and revoke one consumer alone
 * (uapi >= 16).
 */
#define HERMES_KMS_CAP_CONSUMER_TOKENS		(1ULL << 20)
/* SET_OUTPUT and GET_STATUS support millihertz rates (uapi >= 17). */
#define HERMES_KMS_CAP_REFRESH_MILLIHZ		(1ULL << 21)
/* Optional bounded primary-buffer retention (uapi >= 18). */
#define HERMES_KMS_CAP_RELEASE_FRAME		(1ULL << 22)
/* EVENTS subscriptions and EPOLLPRI readiness for event loops (uapi >= 19). */
#define HERMES_KMS_CAP_EVENTS			(1ULL << 23)
/* GET_DAMAGE returns the regions changed since a frame. */
#define HERMES_KMS_CAP_DAMAGE_REGIONS		(1ULL << 24)
/*
 * UAPI 20. GET_STATUS and both ACQUIRE_FRAME ioctls report a PRIME import
 * of plane zero and its DMA-BUF exporter. This identifies neither the GPU
 * instance nor memory residency. An implicit imported layout is reported
 * as DRM_FORMAT_MOD_INVALID. Never assume it is CPU-readable linear data.
 */
#define HERMES_KMS_CAP_FRAME_ORIGIN		(1ULL << 25)
/* Both ACQUIRE_FRAME ioctls say which part of the framebuffer is on screen. */
#define HERMES_KMS_CAP_FRAME_CROP		(1ULL << 26)
/* SET_OUTPUT accepts HERMES_KMS_SET_OUTPUT_HDR_LUMINANCE. */
#define HERMES_KMS_CAP_HDR_LUMINANCE		(1ULL << 27)
#define HERMES_KMS_CAP_DMABUF_EXPORT_PLANNED	(1ULL << 32)
#define HERMES_KMS_CAP_ZERO_COPY_TARGET		(1ULL << 33)
/* The card has DRM writeback connectors (writeback=1); plain KMS from there. */
#define HERMES_KMS_CAP_WRITEBACK_CONNECTOR	(1ULL << 34)
#define HERMES_KMS_CAP_SYNC_FILE		(1ULL << 35)

#define HERMES_KMS_STATUS_OUTPUT_ENABLED	(1ULL << 0)
#define HERMES_KMS_STATUS_CONNECTED		(1ULL << 1)
#define HERMES_KMS_STATUS_SCANOUT_ACTIVE	(1ULL << 2)
#define HERMES_KMS_STATUS_FRAME_VALID		(1ULL << 3)
#define HERMES_KMS_STATUS_DMABUF_EXPORT_READY	(1ULL << 4)
#define HERMES_KMS_STATUS_SESSION_OWNED		(1ULL << 5)
#define HERMES_KMS_STATUS_HOTPLUG_EVENTS_ENABLED (1ULL << 6)
#define HERMES_KMS_STATUS_FRAMEBUFFER_IMPORTED	(1ULL << 7)

#define HERMES_KMS_FRAME_REQUEST_DMABUF		(1ULL << 0)
#define HERMES_KMS_FRAME_METADATA_VALID		(1ULL << 1)
#define HERMES_KMS_FRAME_DMABUF_VALID		(1ULL << 2)
#define HERMES_KMS_FRAME_SYNC_FILE_VALID	(1ULL << 3)
#define HERMES_KMS_FRAME_COPY_FALLBACK_REQUIRED	(1ULL << 4)
/* The producer sync_file covers the captured framebuffer's write fences. */
#define HERMES_KMS_FRAME_REQUEST_SYNC_FILE	(1ULL << 5)
/*
 * Set when damage_x1/y1/x2/y2 describe the region changed since the previous
 * frame (from the compositor's FB_DAMAGE_CLIPS). When DAMAGE_VALID is clear the
 * consumer must treat the whole frame as dirty. This includes the first
 * ACQUIRE_FRAME on an fd and any acquire that skipped one or more sequences;
 * per-frame damage cannot safely describe such a gap. Damage is a half-open
 * rect: [x1,x2) x [y1,y2); an empty rect means "no change".
 */
#define HERMES_KMS_FRAME_DAMAGE_VALID		(1ULL << 6)

/*
 * ACQUIRE_FRAME and ACQUIRE_FRAME2, with REQUEST_DMABUF only. On success
 * return FRAME_HELD and a nonzero hold_id. A reader may hold one frame at
 * a time (-EBUSY), up to MAX_FRAME_HOLDS per output (-ENOSPC). The flip
 * replacing this buffer may wait one additional vblank for all its readers.
 * In-place writers and buffers in use elsewhere are outside this contract.
 */
#define HERMES_KMS_FRAME_REQUEST_HOLD		(1ULL << 7)
#define HERMES_KMS_FRAME_HELD			(1ULL << 8)
/* Output only, valid with CAP_FRAME_ORIGIN. */
#define HERMES_KMS_FRAME_IMPORTED		(1ULL << 9)
#define HERMES_KMS_MAX_FRAME_HOLDS		32U
#define HERMES_KMS_RELEASE_FRAME_EXPIRED	(1U << 0)

#define HERMES_KMS_WAIT_FRAME_READY		(1ULL << 0)

#define HERMES_KMS_WAIT_UPDATE_FRAME_READY	(1ULL << 0)
#define HERMES_KMS_WAIT_UPDATE_CURSOR_READY	(1ULL << 1)

#define HERMES_KMS_CURSOR_REQUEST_DMABUF	(1ULL << 0)
#define HERMES_KMS_CURSOR_REQUEST_SYNC_FILE	(1ULL << 1)
#define HERMES_KMS_CURSOR_METADATA_VALID	(1ULL << 2)
#define HERMES_KMS_CURSOR_VISIBLE		(1ULL << 3)
#define HERMES_KMS_CURSOR_POSITION_VALID	(1ULL << 4)
#define HERMES_KMS_CURSOR_HOTSPOT_VALID		(1ULL << 5)
#define HERMES_KMS_CURSOR_BUFFER_VALID		(1ULL << 6)
#define HERMES_KMS_CURSOR_DMABUF_VALID		(1ULL << 7)
#define HERMES_KMS_CURSOR_SYNC_FILE_VALID	(1ULL << 8)
#define HERMES_KMS_CURSOR_GEOMETRY_VALID	(1ULL << 9)

/*
 * SET_OUTPUT checks the opener's credentials when claiming an idle output
 * or disconnecting an unowned active output. If hermes_kms_control_uid or,
 * as a fallback, configfs access_uid names a controller, other openers get
 * -EACCES unless they had CAP_SYS_ADMIN in the initial user namespace.
 * An existing owner retains control. Another descriptor cannot take over
 * a live session (-EBUSY on enable, -EACCES on disable). Disconnecting an
 * already disconnected output succeeds. Capture authorization is unchanged.
 *
 * SET_OUTPUT request flags (uapi >= 15; older drivers reject any flag with
 * -EINVAL).
 *
 * SDR_ONLY: on a card loaded with hdr_enable, connect this output as an SDR
 * monitor: its EDID drops the HDR extension block and commits that set HDR
 * metadata or a BT2020 colorspace are refused. It lets a client that asked
 * for SDR get SDR from a compositor that turns HDR on whenever the monitor
 * offers it. The flag is applied on every enabling SET_OUTPUT; changing it
 * on a connected output re-probes the connector and sends a hotplug. HDR that
 * is on by then stays on until the compositor has turned it off, and the color
 * of each frame says so.
 *
 * REFRESH_MILLIHZ (uapi >= 17): on enable, refresh_hz is in millihertz
 * on both input and return, from 1000 through max_refresh_hz * 1000.
 * Without this flag the unit remains Hz and zero selects the default.
 *
 * HDR_LUMINANCE (HERMES_KMS_CAP_HDR_LUMINANCE): the monitor's EDID states
 * hdr_max_luminance, hdr_max_frame_average_luminance and hdr_min_luminance, so
 * a compositor can fit HDR to the screen the picture ends up on. The units are
 * those of struct hdr_output_metadata: 1 cd/m² for the first two and
 * 0.0001 cd/m² for the minimum. Zero leaves a value out. The peak is 100-10000,
 * the average 52 up to the peak and the minimum at most a hundredth of the
 * peak; without a peak the others must be zero too (-EINVAL). An EDID states
 * the first two in steps of about 2%, rounded down, and the minimum rounded up.
 * Without the flag the EDID states the card's own values and the fields are
 * ignored. Like SDR_ONLY, the flag is applied on every enabling SET_OUTPUT, and
 * a change on a connected output re-probes the connector and sends a hotplug.
 * It changes no captured pixel. RESULT_HDR_LUMINANCE says that the EDID has the
 * values; a card without HDR has no place for them. Not valid with SDR_ONLY.
 *
 * No flag is valid on disable.
 */
#define HERMES_KMS_SET_OUTPUT_SDR_ONLY			(1U << 0)
#define HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ		(1U << 1)
#define HERMES_KMS_SET_OUTPUT_HDR_LUMINANCE		(1U << 2)

#define HERMES_KMS_SET_OUTPUT_RESULT_CONNECTED		(1U << 0)
#define HERMES_KMS_SET_OUTPUT_RESULT_OWNER_ASSIGNED	(1U << 1)
#define HERMES_KMS_SET_OUTPUT_RESULT_HOTPLUG_SENT	(1U << 2)
#define HERMES_KMS_SET_OUTPUT_RESULT_HDR_LUMINANCE	(1U << 3)

/*
 * Device roles reported by GET_IDENTITY (uapi >= 10).
 *
 * GENERAL preserves the v9 devices=N layout. HOST is the seat0-compatible
 * card in the packaged session pool. SESSION cards are reserved for private
 * compositors and carry a stable 1-based session_index.
 */
#define HERMES_KMS_DEVICE_ROLE_GENERAL	0U
#define HERMES_KMS_DEVICE_ROLE_HOST	1U
#define HERMES_KMS_DEVICE_ROLE_SESSION	2U

struct drm_hermes_kms_version {
	__u32 uapi_version;
	__u32 driver_major;
	__u32 driver_minor;
	__u32 driver_patch;
	char driver_name[HERMES_KMS_NAME_LEN];
};

struct drm_hermes_kms_caps {
	__aligned_u64 flags;
	__u32 min_width;
	__u32 min_height;
	__u32 max_width;
	__u32 max_height;
	__u32 preferred_width;
	__u32 preferred_height;
	__u32 max_refresh_hz;
	/* Number of independently selectable outputs on this DRM device. */
	__u32 output_count;
};

struct drm_hermes_kms_status {
	__aligned_u64 flags;
	__aligned_u64 frame_sequence;
	__aligned_u64 last_update_ns;
	__aligned_u64 last_enable_ns;
	__aligned_u64 last_disable_ns;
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
	/* Explicitly replace LP64's implicit pad so ILP32 has the same ABI. */
	__u32 reserved_alignment;
	__aligned_u64 framebuffer_modifier;
	__aligned_u64 session_id;
	/* Diagnostic only; authorization is fd/token based, never PID based. */
	__s32 owner_pid;
	__u32 reserved0;
	/*
	 * File descriptors currently bound to this output's live session, not
	 * counting the owner itself (uapi >= 13). Revocation and a new session
	 * both reset it to zero, so it always describes the session reported in
	 * session_id. An owner that handed its capability to one worker and
	 * sees two is looking at a leak.
	 */
	__aligned_u64 bound_fd_count;
	/* Uapi >= 17. The original Hz fields remain rounded to whole Hz. */
	__u32 requested_refresh_millihz;
	/* From the programmed mode clock and totals, zero without scanout. */
	__u32 active_refresh_millihz;
	/* NUL-terminated exporting module or exporter name, empty if unknown. */
	char framebuffer_exporter[HERMES_KMS_EXPORTER_NAME_LEN];
	__aligned_u64 reserved[2];
};

struct drm_hermes_kms_identity {
	char driver_name[HERMES_KMS_NAME_LEN];
	char output_name[HERMES_KMS_NAME_LEN];
	char connector_name[HERMES_KMS_NAME_LEN];
	__u32 connector_id;
	__u32 crtc_id;
	__u32 plane_id;
	__u32 encoder_id;
	/* 0-based selected output and total outputs (uapi >= 8). */
	__u32 output_index;
	__u32 output_count;
	/*
	 * 0-based DRM device index and total devices created by this module
	 * (uapi >= 9). Each device has an independent DRM-master domain, which
	 * lets a separate compositor own each streaming session.
	 */
	__u32 device_index;
	__u32 device_count;
	/* Role and stable private-seat identity (uapi >= 10). */
	__u32 device_role;
	__u32 session_index;
	__u32 session_device_count;
	/* Cursor plane object used by the separate cursor-capture stream. */
	__u32 cursor_plane_id;
};

/*
 * Bind this DRM file descriptor to one virtual output. All output-scoped
 * ioctls on the descriptor (status, control, capture, wait and metrics) then
 * operate on that output. A newly opened descriptor is bound to output 0 for
 * compatibility with uapi <= 7 clients.
 *
 * Rebinding an fd that currently owns an enabled output is rejected with
 * -EBUSY. Use a separate fd for each concurrent output/session.
 */
struct drm_hermes_kms_select_output {
	__u32 output_index;
	__u32 flags;
	__u32 selected_output_index;
	__u32 output_count;
	char output_name[HERMES_KMS_NAME_LEN];
	__u32 reserved[8];
};

struct drm_hermes_kms_set_output {
	__u32 enabled;
	__u32 width;
	__u32 height;
	__u32 refresh_hz;
	__u32 flags;
	__u32 result_flags;
	__aligned_u64 session_id;
	/*
	 * With HERMES_KMS_CAP_HDR_LUMINANCE. A caller built with the 32-byte
	 * structure keeps working: DRM reads these as zero for it.
	 */
	__u32 hdr_max_luminance;
	__u32 hdr_max_frame_average_luminance;
	__u32 hdr_min_luminance;
	__u32 reserved; /* Must be zero. */
};

struct drm_hermes_kms_acquire_frame {
	__aligned_u64 flags;
	__aligned_u64 sequence;
	__aligned_u64 timestamp_ns;
	__aligned_u64 modifier;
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
	/*
	 * Damage rectangle for this frame, valid only when
	 * HERMES_KMS_FRAME_DAMAGE_VALID is set in flags (half-open:
	 * [damage_x1, damage_x2) x [damage_y1, damage_y2), in pixels).
	 */
	__u32 damage_x1;
	__u32 damage_y1;
	__u32 damage_x2;
	__u32 damage_y2;
	__aligned_u64 hold_id; /* zero on input and unless FRAME_HELD */
	/* Same as framebuffer_exporter for this snapshot. Must be zero on input. */
	char exporter[HERMES_KMS_EXPORTER_NAME_LEN];
	/*
	 * CAP_FRAME_CROP: the part of the framebuffer that is on screen, in whole
	 * pixels. A compositor may draw several outputs into one framebuffer,
	 * which then is larger than any of them. width, height and the damage
	 * describe the framebuffer; cursor positions are relative to this
	 * rectangle, whose size is that of the active mode. Must be zero on
	 * input, and is zero on drivers without the capability.
	 */
	__u32 crop_x;
	__u32 crop_y;
	__u32 crop_width;
	__u32 crop_height;
	__aligned_u64 reserved[1];
};

/*
 * After the read finishes, return the acquired sequence and hold_id on
 * the same DRM file. Zero all other fields. EXPIRED means the compositor
 * may already have reused the frame. Drop it on EXPIRED or any error.
 * An expired receipt is replaced by the next successful held acquire.
 * Rebinding, revocation, disconnect and close cancel outstanding holds.
 */
struct drm_hermes_kms_release_frame {
	__aligned_u64 sequence;
	__aligned_u64 hold_id;
	__u32 flags;
	__u32 result_flags;
	__aligned_u64 reserved[1];
};

/*
 * Colour of the captured RGB samples, not the remote display or the encoder's
 * YUV output. RGB samples are full range. colorspace uses DRM_MODE_COLORIMETRY_*
 * values (Default means the synthetic EDID's sRGB primaries). A missing HDR
 * blob means SDR; ten-bit storage alone does not imply HDR or BT.2020.
 * HDR_VALID means hdr contains the committed type-1 static metadata; eotf=2
 * denotes PQ. All luminance/chromaticity units are those of drm_mode.h.
 * Zero mastering values mean unspecified, never invented display measurements.
 * No dynamic HDR metadata, tone mapping, or pixel conversion is performed.
 */
#define HERMES_KMS_COLORSPACE_DEFAULT 0U
#define HERMES_KMS_COLORSPACE_BT2020_RGB 9U
#define HERMES_KMS_EOTF_SDR 0U
#define HERMES_KMS_EOTF_PQ 2U
#define HERMES_KMS_COLOR_VALID (1U << 0)
#define HERMES_KMS_COLOR_HDR_VALID (1U << 1)
#define HERMES_KMS_COLOR_RGB_FULL_RANGE (1U << 2)
struct drm_hermes_kms_frame_color {
	__u32 flags;
	__u32 colorspace;
	struct hdr_output_metadata hdr;
	__u32 reserved[2];
};

/*
 * Requires CAP_FRAME_COLOR. Input: zero the entire structure and set only
 * frame.flags to the ACQUIRE_FRAME request flags. Frame, colour, sequence and
 * fds describe one snapshot. Same authorization, fences, damage and ESTALE
 * retry contract as ACQUIRE_FRAME. Colour-only changes wake WAIT_FRAME and
 * invalidate damage. Old ACQUIRE_FRAME remains binary-compatible, but cannot
 * safely interpret HDR. Never query connector properties separately to infer
 * the colour of a captured frame.
 */
struct drm_hermes_kms_acquire_frame2 {
	struct drm_hermes_kms_acquire_frame frame;
	struct drm_hermes_kms_frame_color color;
};

/*
 * Wait until the primary-frame sequence passes after_sequence. The request
 * supplies after_sequence and timeout_ms, with every other field zero. A
 * successful response returns the current sequence, its timestamp and the
 * output status. Session revocation wakes the wait and fails it with EACCES.
 *
 * The wait returns as soon as there is a newer frame; timeout_ms only limits
 * how long it sleeps. With a timeout_ms of 0 it never sleeps, and fails with
 * EAGAIN when there is nothing new. Any other timeout fails with ETIMEDOUT,
 * never early but often late: the kernel rounds it up to whole timer ticks (1
 * to 10 ms, by CONFIG_HZ), and long timeouts more coarsely, by up to about an
 * eighth of their length. Do not use the timeout to pace frames.
 */
struct drm_hermes_kms_wait_frame {
	__aligned_u64 flags;
	__aligned_u64 after_sequence;
	__aligned_u64 sequence;
	__aligned_u64 timestamp_ns;
	__aligned_u64 status_flags;
	__u32 timeout_ms;
	__u32 reserved0;
	__aligned_u64 reserved[6];
};

/*
 * Wait until either the primary-frame or separately tracked cursor stream
 * advances. Cursor-only commits deliberately do not advance WAIT_FRAME. The
 * request supplies both last-consumed sequences and timeout_ms, with every
 * other field zero. A successful response sets one or both READY flags and
 * returns coherent current sequences, timestamps and output status. Session
 * revocation wakes the wait and fails it with EACCES. timeout_ms works as it
 * does for WAIT_FRAME.
 */
struct drm_hermes_kms_wait_update {
	__aligned_u64 flags;
	__aligned_u64 after_frame_sequence;
	__aligned_u64 after_cursor_sequence;
	__aligned_u64 frame_sequence;
	__aligned_u64 cursor_sequence;
	__aligned_u64 frame_timestamp_ns;
	__aligned_u64 cursor_timestamp_ns;
	__aligned_u64 status_flags;
	__u32 timeout_ms;
	__u32 reserved0;
	__aligned_u64 reserved[5];
};

/*
 * Latest separately scanned-out cursor state. position_x/y are the raw cursor
 * position supplied in CRTC coordinates. crtc_x/y/w/h are the clipped
 * destination rectangle in integer pixels; src_x/y/w/h are the corresponding
 * clipped source rectangle in DRM 16.16 fixed-point pixels. When supplied,
 * the hotspot is relative to the full, uncropped cursor image. Universal KMS
 * cursor planes normally leave HOTSPOT_VALID clear because the compositor has
 * already accounted for its logical hotspot in position_x/y. POSITION_VALID,
 * GEOMETRY_VALID and HOTSPOT_VALID state which groups are meaningful. VISIBLE
 * is independent of BUFFER_VALID so a fully clipped cursor can retain a
 * reusable image. image_sequence advances whenever pixels may need refreshing
 * (conservatively, every committed state carrying a cursor buffer); sequence
 * advances for every cursor state update, including movement and visibility.
 *
 * Metadata-only acquire is the default. REQUEST_DMABUF and REQUEST_SYNC_FILE
 * request ordinary Linux fds for the current cursor buffer and its write
 * fence. As with primary-frame capture, revocation prevents new exports but
 * cannot recall a DMA-BUF fd that was already returned.
 */
struct drm_hermes_kms_acquire_cursor {
	__aligned_u64 flags;
	__aligned_u64 sequence;
	__aligned_u64 image_sequence;
	__aligned_u64 timestamp_ns;
	__aligned_u64 modifier;
	__aligned_u64 session_id;
	__s32 position_x;
	__s32 position_y;
	__s32 crtc_x;
	__s32 crtc_y;
	__u32 crtc_w;
	__u32 crtc_h;
	__u32 src_x;
	__u32 src_y;
	__u32 src_w;
	__u32 src_h;
	__s32 hotspot_x;
	__s32 hotspot_y;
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
	/* Explicitly preserve identical LP64/ILP32 trailing alignment. */
	__u32 reserved_alignment;
	__aligned_u64 reserved[6];
};

struct drm_hermes_kms_metrics {
	__aligned_u64 frame_sequence;
	__aligned_u64 frame_update_count;
	__aligned_u64 acquire_count;
	__aligned_u64 acquire_no_frame_count;
	__aligned_u64 dmabuf_export_count;
	__aligned_u64 dmabuf_export_fail_count;
	__aligned_u64 sync_file_export_count;
	__aligned_u64 sync_file_export_fail_count;
	__aligned_u64 wait_count;
	__aligned_u64 wait_ready_count;
	__aligned_u64 wait_timeout_count;
	__aligned_u64 wait_interrupted_count;
	__aligned_u64 output_enable_count;
	__aligned_u64 output_disable_count;
	__aligned_u64 hotplug_event_count;
	__aligned_u64 owner_close_disconnect_count;
	__aligned_u64 last_update_ns;
	__aligned_u64 last_acquire_ns;
	__aligned_u64 last_wait_start_ns;
	__aligned_u64 last_wait_end_ns;
	__aligned_u64 last_wait_duration_ns;
	__aligned_u64 last_dmabuf_export_ns;
	__aligned_u64 last_sync_file_export_ns;
	/*
	 * Software-vblank timer callbacks and estimated timer periods missed
	 * between callbacks. Added in UAPI 11 by consuming two reserved slots;
	 * the structure size is unchanged.
	 */
	__aligned_u64 vblank_count;
	__aligned_u64 vblank_overrun_count;
	/*
	 * Session-capability lifecycle (uapi >= 13), from further reserved
	 * slots; the structure size is unchanged. bind_reject_count counts
	 * BIND attempts refused for a bad token, wrong session or revoked
	 * authorization, which is what a brute-force attempt would look like.
	 */
	__aligned_u64 bind_count;
	__aligned_u64 bind_reject_count;
	__aligned_u64 unbind_count;
	__aligned_u64 binding_revoke_count;
	/*
	 * Frames exported while the same buffer object was simultaneously the
	 * scanout of another output owned by a different session. A compositor
	 * mirroring one buffer onto two outputs does this legitimately, so it
	 * is not an error -- but the two consumers are then not isolated from
	 * each other, because a DMA-BUF fd cannot be recalled.
	 */
	__aligned_u64 cross_session_buffer_export_count;
	/*
	 * ISSUE_TOKEN and REVOKE_TOKEN calls that succeeded (uapi >= 16). A
	 * REVOKE_TOKEN of the session token counts as well; REVOKE_BINDINGS,
	 * which retires every token at once, counts in binding_revoke_count.
	 */
	__aligned_u64 consumer_token_issue_count;
	__aligned_u64 consumer_token_revoke_count;
	/* Uapi >= 18. Active readers, flips delayed and readers timed out. */
	__aligned_u64 active_frame_holds;
	__aligned_u64 deferred_flip_count;
	__aligned_u64 expired_hold_count;
	__aligned_u64 reserved[4];
};

/*
 * Generic session capability handoff (UAPI >= 11).
 *
 * GET_TOKEN input is operation=GET_TOKEN with every other field zero; it
 * operates on the fd's selected output and returns token, session_id,
 * output_index and RESULT_TOKEN_VALID. The caller must own that output.
 *
 * ROTATE_TOKEN and REVOKE_BINDINGS take the same input shape as GET_TOKEN and
 * are owner-only. ROTATE_TOKEN replaces the token while leaving the session and
 * every existing binding intact, so a token that may have been exposed stops
 * granting new binds without interrupting the consumers already running.
 * REVOKE_BINDINGS additionally invalidates every binding at once and sets
 * RESULT_REVOKED: bound descriptors immediately fail protected ioctls with
 * EACCES and blocked waits are woken to the same error, while ownership, the
 * session ID and the scanout survive. It rotates the token as part of the same
 * operation, since a revocation that left the old token usable would let the
 * same holder simply bind again. Both return the new token, and both are how an
 * owner cuts off a consumer without tearing down its stream. An owner blocked
 * in its own WAIT_FRAME across a REVOKE_BINDINGS sees that wait fail with
 * EACCES and should reissue it.
 *
 * BIND input is operation=BIND plus token, session_id and output_index, with
 * flags/reserved zero. On success the fd is atomically selected and authorized
 * for that exact output/session; the response returns operation, session_id,
 * output_index and RESULT_BOUND (the token fields are cleared). UNBIND only
 * requires operation=UNBIND with all other input fields zero and clears the
 * fd's capture authorization.
 *
 * Consumer tokens (uapi >= 16, HERMES_KMS_CAP_CONSUMER_TOKENS) let an owner
 * give each consumer its own token, so that it can revoke one consumer and
 * leave the others running. ISSUE_TOKEN takes the same input shape as
 * GET_TOKEN, is owner-only and returns a new token, its token_id (never 0,
 * not reused within the session), session_id, output_index and
 * RESULT_TOKEN_VALID; up to HERMES_KMS_MAX_CONSUMER_TOKENS can be live at
 * once, after which it fails with ENOSPC. BIND accepts a consumer token just
 * like the session token and returns the token_id it bound with, 0 for the
 * session token.
 *
 * QUERY_TOKEN and REVOKE_TOKEN take operation and token_id, with every other
 * field zero, and are owner-only; an unknown or revoked token_id fails with
 * ENOENT. QUERY_TOKEN returns the number of descriptors bound with that token
 * in bound_count: an owner that gave a token to one consumer and sees two
 * bindings knows which token leaked. REVOKE_TOKEN retires the token and drops
 * every binding made with it, exactly as REVOKE_BINDINGS does for all of
 * them: those descriptors fail protected ioctls with EACCES and their blocked
 * waits end with EACCES, while every other binding, the session and the
 * scanout survive. It returns RESULT_REVOKED and, in bound_count, how many
 * bindings it dropped. token_id 0 names the session token: QUERY_TOKEN
 * reports its bindings, and REVOKE_TOKEN drops them and replaces the session
 * token, returning the new one with RESULT_TOKEN_VALID.
 *
 * ROTATE_TOKEN replaces only the session token. REVOKE_BINDINGS retires every
 * consumer token as well, since their holders could otherwise bind again.
 * bound_count and token_id are outputs except where an operation takes
 * token_id as input; reserved must be zero.
 *
 * The output owner passes the opaque token over an application-defined trusted
 * channel. Tokens are invalidated when the owner disables the output or closes
 * its fd. Revocation prevents later protected ioctls and later fd exports; it
 * cannot recall a DMA-BUF fd already returned to userspace. A process holding
 * such an fd retains that buffer capability until it closes the fd, so
 * untrusted consumers require a broker/copy boundary or per-session BO
 * isolation. Tokens are intentionally not tied to a process name, UID or TGID,
 * so brokers and sandboxed capture processes can use the interface without
 * driver-specific policy.
 */
#define HERMES_KMS_SESSION_ACCESS_GET_TOKEN	1U
#define HERMES_KMS_SESSION_ACCESS_BIND		2U
#define HERMES_KMS_SESSION_ACCESS_UNBIND	3U
#define HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN	4U
#define HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS 5U
#define HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN	6U
#define HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN	7U
#define HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN	8U

/* Consumer tokens that can be live at once in one session (uapi >= 16). */
#define HERMES_KMS_MAX_CONSUMER_TOKENS		16

#define HERMES_KMS_SESSION_ACCESS_RESULT_BOUND	(1U << 0)
#define HERMES_KMS_SESSION_ACCESS_RESULT_TOKEN_VALID (1U << 1)
#define HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED (1U << 2)

struct drm_hermes_kms_session_access {
	__aligned_u64 token[2];
	__aligned_u64 session_id;
	__u32 operation;
	__u32 output_index;
	__u32 flags;
	__u32 result_flags;
	/* uapi >= 16, from reserved words; the structure size is unchanged. */
	__aligned_u64 token_id;
	__aligned_u64 bound_count;
	__aligned_u64 reserved[2];
};

/*
 * EVENTS (uapi >= 19, CAP_EVENTS): tell an event loop what changed on the
 * outputs its descriptors watch, so one thread can serve every monitor
 * instead of blocking in WAIT_FRAME or WAIT_UPDATE per output.
 *
 * SUBSCRIBE watches the output in the descriptor's scope and needs the access
 * WAIT_FRAME needs there (EACCES otherwise). mask names the events wanted;
 * SESSION_REVOKED and DEVICE_REMOVED are always delivered, and the effective
 * mask is returned. after_frame_sequence and after_cursor_sequence are the
 * last sequences the caller consumed, as for WAIT_UPDATE: a later frame or
 * cursor update is reported at once, so nothing slips in between a capture
 * and the subscription. A sequence at or past the current one, ~0 say,
 * counts from the call, as every other change does. Subscribing again
 * replaces the subscription and drops whatever it had pending.
 *
 * SUBSCRIBE with EVENTS_PUBLIC in flags needs no access and watches only the
 * events anyone can see: mask may name OUTPUT_CONNECTED and
 * OUTPUT_DISCONNECTED, and the after_ sequences must be zero. It lets a
 * descriptor wait for an output to come up before it has a token for it.
 * Such a subscription is never revoked, and its FETCH returns zero
 * sequences, session and status.
 *
 * While a subscription has something to report, poll() and epoll report
 * EPOLLPRI on the descriptor. This is level-triggered and leaves EPOLLIN to
 * the DRM event queue. Spurious wakeups are possible; FETCH tells.
 *
 * FETCH returns in events what changed since the last FETCH or SUBSCRIBE and
 * clears it. Each event is a flag, set once however often it happened, so
 * nothing queues and nothing can overflow: the returned frame_sequence and
 * cursor_sequence say how far each stream moved. session_id, status_flags and
 * output_index describe the output as of the call, as GET_STATUS would. FETCH
 * with nothing pending returns events 0, and without a subscription ENOENT.
 *
 * FRAME_READY: frame_sequence moved, by a new frame or by the frame going
 *	away when the output is disabled.
 * CURSOR_UPDATED: cursor_sequence moved.
 * OUTPUT_CONNECTED, OUTPUT_DISCONNECTED: the virtual monitor was plugged in
 *	or unplugged (SET_OUTPUT, the owner closing, the card going away).
 * MODE_CHANGED: the CRTC was enabled, disabled or given another mode;
 *	GET_STATUS reports the active mode.
 * COLOR_CHANGED: a frame arrived with other colour state than the frame
 *	before it; ACQUIRE_FRAME2 returns it.
 * SESSION_REVOKED: the access the subscription was made under is gone:
 *	REVOKE_BINDINGS, REVOKE_TOKEN of the token bound with, or the session
 *	ending, as it does when the owner disconnects the output or closes.
 *	The owner's own subscription lasts as long as its session does.
 *	The FETCH that reports it returns zero sequences, session and status,
 *	and no other event but OUTPUT_CONNECTED, OUTPUT_DISCONNECTED and
 *	DEVICE_REMOVED, which are public anyway.
 * DEVICE_REMOVED: the card is being removed. Once the removal is through,
 *	every ioctl on the card fails with ENODEV, FETCH included, while
 *	EPOLLPRI stays set: take ENODEV from FETCH as DEVICE_REMOVED, and
 *	close the descriptor.
 *
 * Revocation and removal are never coalesced away or lost: they stay pending
 * until a FETCH returns them, and that FETCH ends the subscription. The
 * descriptor's own BIND and UNBIND, and a SELECT_OUTPUT that moves it to
 * another output, end its subscription with whatever it had pending, as
 * closing it does; FETCH then fails with ENOENT. The owner's BIND changes
 * nothing, and ends nothing.
 * UNSUBSCRIBE ends it too, and succeeds when there is none.
 *
 * Input: operation; for SUBSCRIBE also mask, the after_ sequences and flags.
 * Everything else that is not an output must be zero: mask, the after_
 * sequences and flags for the other operations, reserved0 and reserved
 * always. One subscription per descriptor: open one descriptor per output.
 */
#define HERMES_KMS_EVENTS_SUBSCRIBE		1U
#define HERMES_KMS_EVENTS_FETCH			2U
#define HERMES_KMS_EVENTS_UNSUBSCRIBE		3U

#define HERMES_KMS_EVENTS_PUBLIC		(1U << 0)

#define HERMES_KMS_EVENT_FRAME_READY		(1ULL << 0)
#define HERMES_KMS_EVENT_CURSOR_UPDATED		(1ULL << 1)
#define HERMES_KMS_EVENT_OUTPUT_CONNECTED	(1ULL << 2)
#define HERMES_KMS_EVENT_OUTPUT_DISCONNECTED	(1ULL << 3)
#define HERMES_KMS_EVENT_MODE_CHANGED		(1ULL << 4)
#define HERMES_KMS_EVENT_COLOR_CHANGED		(1ULL << 5)
#define HERMES_KMS_EVENT_SESSION_REVOKED	(1ULL << 6)
#define HERMES_KMS_EVENT_DEVICE_REMOVED		(1ULL << 7)
#define HERMES_KMS_EVENT_ALWAYS \
	(HERMES_KMS_EVENT_SESSION_REVOKED | HERMES_KMS_EVENT_DEVICE_REMOVED)
#define HERMES_KMS_EVENT_PUBLIC \
	(HERMES_KMS_EVENT_OUTPUT_CONNECTED | HERMES_KMS_EVENT_OUTPUT_DISCONNECTED)
#define HERMES_KMS_EVENT_ALL			((1ULL << 8) - 1)

struct drm_hermes_kms_events {
	__u32 operation;
	__u32 flags;
	__aligned_u64 mask;
	__aligned_u64 events;
	__aligned_u64 after_frame_sequence;
	__aligned_u64 after_cursor_sequence;
	__aligned_u64 frame_sequence;
	__aligned_u64 cursor_sequence;
	__aligned_u64 session_id;
	__aligned_u64 status_flags;
	__u32 output_index;
	__u32 reserved0;
	__aligned_u64 reserved[4];
};

/*
 * GET_DAMAGE (CAP_DAMAGE_REGIONS): what changed on the bound output after
 * frame after_sequence, the last one the caller read, up to and including
 * frame sequence, the one it just acquired. It needs the access ACQUIRE_FRAME
 * needs (EACCES otherwise). The frame's own damage_x1.. fields describe one
 * step with one rectangle around everything; this describes up to
 * HERMES_KMS_DAMAGE_FRAMES steps with several.
 *
 * With DAMAGE_VALID in flags, every pixel that changed lies in one of the
 * first rect_count rects: half-open, in framebuffer pixels, in no particular
 * order, and possibly overlapping. rect_count 0 then means nothing changed.
 * The regions come from the compositor's FB_DAMAGE_CLIPS, merged to fit, so
 * they can include pixels that did not change.
 *
 * Without DAMAGE_VALID the whole frame must be treated as changed. That is so
 * when a frame in between came without damage or with another colour state,
 * when the caller is more than HERMES_KMS_DAMAGE_FRAMES frames behind, and
 * when after_sequence predates the output's current run of frames, so a
 * session never sees what changed in the one before it.
 *
 * The answer for a pair of sequences does not depend on when it is asked for,
 * as long as the frames are remembered: a flip between ACQUIRE_FRAME and
 * GET_DAMAGE does no harm.
 *
 * Input: the two sequences, everything else zero. A sequence that is not
 * published yet, or before after_sequence, fails with EINVAL.
 */
#define HERMES_KMS_MAX_DAMAGE_RECTS	16U
#define HERMES_KMS_DAMAGE_FRAMES	16U
#define HERMES_KMS_DAMAGE_VALID		(1U << 0)

struct drm_hermes_kms_damage_rect {
	__u32 x1;
	__u32 y1;
	__u32 x2;
	__u32 y2;
};

struct drm_hermes_kms_get_damage {
	__aligned_u64 after_sequence;
	__aligned_u64 sequence;
	__u32 flags;
	__u32 rect_count;
	struct drm_hermes_kms_damage_rect rects[HERMES_KMS_MAX_DAMAGE_RECTS];
	__aligned_u64 reserved[4];
};

#define DRM_HERMES_KMS_GET_VERSION	0x00
#define DRM_HERMES_KMS_GET_CAPS		0x01
#define DRM_HERMES_KMS_GET_STATUS	0x02
#define DRM_HERMES_KMS_SET_OUTPUT	0x03
#define DRM_HERMES_KMS_ACQUIRE_FRAME	0x04
#define DRM_HERMES_KMS_GET_IDENTITY	0x05
#define DRM_HERMES_KMS_WAIT_FRAME	0x06
#define DRM_HERMES_KMS_GET_METRICS	0x07
#define DRM_HERMES_KMS_SELECT_OUTPUT	0x08
#define DRM_HERMES_KMS_SESSION_ACCESS	0x09
#define DRM_HERMES_KMS_ACQUIRE_CURSOR	0x0a
#define DRM_HERMES_KMS_WAIT_UPDATE	0x0b
#define DRM_HERMES_KMS_ACQUIRE_FRAME2	0x0c
#define DRM_HERMES_KMS_RELEASE_FRAME	0x0d
#define DRM_HERMES_KMS_EVENTS		0x0e
#define DRM_HERMES_KMS_GET_DAMAGE	0x0f

#define DRM_IOCTL_HERMES_KMS_RELEASE_FRAME \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_RELEASE_FRAME, \
		 struct drm_hermes_kms_release_frame)
#define DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2 \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_ACQUIRE_FRAME2, \
		 struct drm_hermes_kms_acquire_frame2)

#define DRM_IOCTL_HERMES_KMS_GET_VERSION \
	DRM_IOR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_VERSION, struct drm_hermes_kms_version)
#define DRM_IOCTL_HERMES_KMS_GET_CAPS \
	DRM_IOR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_CAPS, struct drm_hermes_kms_caps)
#define DRM_IOCTL_HERMES_KMS_GET_STATUS \
	DRM_IOR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_STATUS, struct drm_hermes_kms_status)
#define DRM_IOCTL_HERMES_KMS_SET_OUTPUT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_SET_OUTPUT, struct drm_hermes_kms_set_output)
#define DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_ACQUIRE_FRAME, struct drm_hermes_kms_acquire_frame)
#define DRM_IOCTL_HERMES_KMS_GET_IDENTITY \
	DRM_IOR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_IDENTITY, struct drm_hermes_kms_identity)
#define DRM_IOCTL_HERMES_KMS_WAIT_FRAME \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_WAIT_FRAME, struct drm_hermes_kms_wait_frame)
#define DRM_IOCTL_HERMES_KMS_GET_METRICS \
	DRM_IOR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_METRICS, struct drm_hermes_kms_metrics)
#define DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_SELECT_OUTPUT, \
		 struct drm_hermes_kms_select_output)
#define DRM_IOCTL_HERMES_KMS_SESSION_ACCESS \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_SESSION_ACCESS, \
		 struct drm_hermes_kms_session_access)
#define DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_ACQUIRE_CURSOR, \
		 struct drm_hermes_kms_acquire_cursor)
#define DRM_IOCTL_HERMES_KMS_WAIT_UPDATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_WAIT_UPDATE, \
		 struct drm_hermes_kms_wait_update)
#define DRM_IOCTL_HERMES_KMS_EVENTS \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_EVENTS, \
		 struct drm_hermes_kms_events)
#define DRM_IOCTL_HERMES_KMS_GET_DAMAGE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_GET_DAMAGE, \
		 struct drm_hermes_kms_get_damage)

#if defined(__cplusplus)
}
#endif

#endif /* HERMES_KMS_DRM_H */
