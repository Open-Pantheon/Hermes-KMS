/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Hermes-KMS contributors */
#ifndef HERMESKMS_H
#define HERMESKMS_H

/*
 * libhermeskms: frame capture from a Hermes-KMS output.
 *
 * The library opens a Hermes-KMS DRM node, reads its capabilities once and
 * runs the capture cycle on it: wait for a frame, acquire it, read it, and
 * release it. A frame owns the descriptors the driver returned for it, and
 * releasing the frame closes all of them, whatever the outcome. Releasing
 * also tells the caller whether what it read can be used.
 *
 * Ordinary capture is the default. HERMESKMS_ACQUIRE_HOLD asks the driver
 * to keep the compositor off the buffer until the frame is released, on
 * drivers that support it (HERMES_KMS_CAP_RELEASE_FRAME, UAPI 18). On other
 * drivers the same call returns an ordinary frame, so one code path serves
 * both. See docs/libhermeskms.md.
 *
 * Every function that can fail returns 0 or a positive result on success
 * and a negative errno value on failure; none of them sets errno for the
 * caller. A device is used by one thread at a time. A frame may be released
 * from any thread, and after hermeskms_close() as well.
 */

#include <stdbool.h>
#include <stdint.h>

#include <drm/hermes_kms_drm.h>

#ifdef __cplusplus
extern "C" {
#endif

struct hermeskms_device;
struct hermeskms_frame;

/*
 * Open the DRM node at @path, read-only and close-on-exec, and check that
 * Hermes-KMS drives it before sending any Hermes-KMS ioctl. Fails with
 * -ENODEV for any other device.
 */
int hermeskms_open(const char *path, struct hermeskms_device **device);

/*
 * The same for a DRM descriptor the caller already has, for example one an
 * output owner passed over a socket. On success the device owns @fd and
 * closes it; on failure @fd is left open and still belongs to the caller.
 */
int hermeskms_adopt_fd(int fd, struct hermeskms_device **device);

/*
 * Give up the caller's use of @device. Frames still outstanding stay valid
 * and keep the descriptor open until the last of them is released.
 */
void hermeskms_close(struct hermeskms_device *device);

/* The DRM descriptor, for ioctls the library does not wrap. */
int hermeskms_fd(const struct hermeskms_device *device);

/* What GET_VERSION and GET_CAPS returned when the device was opened. */
const struct drm_hermes_kms_version *
hermeskms_version(const struct hermeskms_device *device);
const struct drm_hermes_kms_caps *
hermeskms_caps(const struct hermeskms_device *device);
bool hermeskms_has_cap(const struct hermeskms_device *device, uint64_t cap);

/* Point the descriptor at another output (SELECT_OUTPUT). */
int hermeskms_select_output(struct hermeskms_device *device,
			    uint32_t output_index);

/*
 * What an output owner hands a consumer: GET_TOKEN or ISSUE_TOKEN's token,
 * session_id and output_index. The layout matches hermes_session.h's
 * struct hermes_session_credentials.
 */
struct hermeskms_credentials {
	uint64_t token[2];
	uint64_t session_id;
	uint32_t output_index;
};

/*
 * Bind the descriptor to the owner's session (SESSION_ACCESS BIND), which
 * also selects the output, and drop that binding again. The library keeps
 * no copy of the credentials.
 */
int hermeskms_bind(struct hermeskms_device *device,
		   const struct hermeskms_credentials *credentials);
int hermeskms_unbind(struct hermeskms_device *device);

/*
 * Wait up to @timeout_ms for a frame newer than @after_sequence and store
 * its sequence in @sequence, which may be NULL. Returns -EAGAIN when
 * @timeout_ms is 0 and there is none, -ETIMEDOUT when the time ran out,
 * -EACCES when the session was revoked, and -EINTR when a signal arrived.
 */
int hermeskms_wait_frame(struct hermeskms_device *device,
			 uint64_t after_sequence, uint32_t timeout_ms,
			 uint64_t *sequence);

/* Request flags for hermeskms_acquire(). */
/* Export the frame's buffer objects as DMA-BUF descriptors. */
#define HERMESKMS_ACQUIRE_DMABUF	(1u << 0)
/* Export the producer's write fence as a sync_file. */
#define HERMESKMS_ACQUIRE_SYNC_FILE	(1u << 1)
/*
 * Hold the buffer until the frame is released, when the driver supports it.
 * Implies HERMESKMS_ACQUIRE_DMABUF. Check hermeskms_frame_held().
 */
#define HERMESKMS_ACQUIRE_HOLD		(1u << 2)

/*
 * Acquire the latest frame. Without request flags the frame carries only
 * its metadata. Returns -ENODATA when the output shows nothing, -EACCES
 * without capture rights, -EBUSY when this descriptor already holds a
 * frame, -ENOSPC when the output has no hold left, and -EOPNOTSUPP when
 * the driver cannot export what was asked for. A frame that changed while
 * its descriptors were being made is retried a few times, then -ESTALE.
 */
int hermeskms_acquire(struct hermeskms_device *device, uint32_t flags,
		      struct hermeskms_frame **frame);

/*
 * The acquire result: geometry, format, sequence, damage and descriptors.
 * The descriptors belong to the frame and are closed when it is released;
 * dup() one to keep it, for example to cache an import by its inode.
 */
const struct drm_hermes_kms_acquire_frame *
hermeskms_frame_info(const struct hermeskms_frame *frame);

/* Colour of the samples, or NULL on drivers without HERMES_KMS_CAP_FRAME_COLOR. */
const struct drm_hermes_kms_frame_color *
hermeskms_frame_color(const struct hermeskms_frame *frame);

/* Whether the driver holds the buffer for this frame until release. */
bool hermeskms_frame_held(const struct hermeskms_frame *frame);

/*
 * Wait up to @timeout_ms (-1 for no limit) for the producer's write fence.
 * Returns 0 at once for a frame without a sync_file, -ETIMEDOUT when the
 * time ran out, and the fence's error when it completed with one.
 */
int hermeskms_frame_wait(const struct hermeskms_frame *frame, int timeout_ms);

/*
 * Count the frames published on the output since this one, for a caller
 * that checks an unheld read before using it (docs/buffer-lifetime.md).
 */
int hermeskms_frame_superseded(const struct hermeskms_frame *frame,
			       uint64_t *published);

/*
 * Store in @damage what changed between frame @after_sequence, the last one
 * the caller read, and this one: with HERMES_KMS_DAMAGE_VALID in
 * damage->flags, the first damage->rect_count of damage->rects, none meaning
 * nothing. Without it the whole frame must be read again. A driver without
 * HERMES_KMS_CAP_DAMAGE_REGIONS answers with the frame's own rectangle where
 * that covers the step, and with the whole frame otherwise. Fails with
 * -EINVAL when @after_sequence is newer than the frame, and with -EACCES once
 * the descriptor has lost its capture rights.
 */
int hermeskms_frame_damage(const struct hermeskms_frame *frame,
			   uint64_t after_sequence,
			   struct drm_hermes_kms_get_damage *damage);

/* Results of hermeskms_frame_release(). */
enum hermeskms_read {
	/* Not held: the driver cannot say whether the buffer was redrawn. */
	HERMESKMS_READ_UNVERIFIED = 0,
	/* Held until now: the compositor did not get the buffer back. */
	HERMESKMS_READ_INTACT = 1,
	/* The hold ran out or was cancelled: discard what was read. */
	HERMESKMS_READ_EXPIRED = 2,
};

/*
 * Release the frame once every read of it, GPU work included, has finished:
 * return the hold if there is one, close the frame's descriptors and free
 * it. The frame is gone whatever this returns. Returns an enum
 * hermeskms_read value, or a negative errno when the driver refused the
 * release, in which case the read must be discarded as well: -EACCES while
 * the descriptor has no capture rights (unbound, or revoked by the owner),
 * and -ESTALE after it gave up the hold by binding again or selecting
 * another output.
 */
int hermeskms_frame_release(struct hermeskms_frame *frame);

/*
 * Event notifications, for one event loop over several outputs. They need
 * HERMES_KMS_CAP_EVENTS (UAPI 19); on other drivers these calls fail with
 * -EOPNOTSUPP. See docs/events.md.
 *
 * Subscribe to @mask, a set of HERMES_KMS_EVENT_* bits, on the output the
 * descriptor is bound to. SESSION_REVOKED and DEVICE_REMOVED come whatever
 * the mask. @after_frame and @after_cursor are the last frame and cursor
 * sequences the caller consumed, and a later one is reported at once;
 * HERMESKMS_FROM_NOW counts from the call instead. Then add hermeskms_fd()
 * to an epoll set with EPOLLPRI, or poll it for POLLPRI, and call
 * hermeskms_fetch_events() when it is ready. Fails with -EACCES without
 * capture rights. Subscribing again replaces the subscription.
 */
#define HERMESKMS_FROM_NOW UINT64_MAX
int hermeskms_subscribe(struct hermeskms_device *device, uint64_t mask,
			uint64_t after_frame, uint64_t after_cursor);

/*
 * Watch the output in the descriptor's scope connect and disconnect,
 * without a session (EVENTS_PUBLIC): @mask may name only
 * HERMES_KMS_EVENT_OUTPUT_CONNECTED and HERMES_KMS_EVENT_OUTPUT_DISCONNECTED.
 */
int hermeskms_watch_connection(struct hermeskms_device *device, uint64_t mask);

/*
 * Store in @reply what changed since the last fetch, as HERMES_KMS_EVENT_*
 * bits in reply->events, each set once however often it happened, with the
 * output's current sequences and status. A fetch that returns
 * SESSION_REVOKED or DEVICE_REMOVED ends the subscription. A removed card is
 * DEVICE_REMOVED however the driver reports it, and stays so until the
 * device is closed. Fails with -ENOENT without a subscription;
 * hermeskms_bind(), hermeskms_unbind() and hermeskms_select_output() of
 * another output end it.
 */
int hermeskms_fetch_events(struct hermeskms_device *device,
			   struct drm_hermes_kms_events *reply);

/* End the subscription, if there is one. */
int hermeskms_unsubscribe(struct hermeskms_device *device);

#ifdef __cplusplus
}
#endif

#endif /* HERMESKMS_H */
