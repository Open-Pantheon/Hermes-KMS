// SPDX-License-Identifier: GPL-2.0
/*
 * 32-bit compat entry points for the pre-v11 layouts.
 */

#include "hermes_kms_drv.h"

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
	struct hermes_kms_acquire_call call = {
		.arg = compat_ptr(arg),
		.cmd = DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME,
		.compat_v10 = true,
	};

	if (copy_from_user(&frame32, call.arg, sizeof(frame32)))
		return -EFAULT;

	/* The packed pre-v11 ABI has no receipt field. */
	if ((frame32.flags & HERMES_KMS_FRAME_REQUEST_HOLD) ||
	    memchr_inv(frame32.reserved, 0, sizeof(frame32.reserved)))
		return -EINVAL;
	call.request.frame2.frame.flags = frame32.flags;
	call.request.frame2.frame.reserved0 = frame32.reserved0;

	return drm_ioctl_kernel(filp, hermes_kms_ioctl_acquire, &call, DRM_RENDER_ALLOW);
}

int hermes_kms_compat_put_frame(const struct hermes_kms_acquire_call *call)
{
	const struct drm_hermes_kms_acquire_frame *frame = &call->request.frame2.frame;
	struct drm_hermes_kms_acquire_frame_v10_compat frame32;

	/* Include all four damage coordinates, skipping only LP64 padding. */
	memcpy(&frame32, frame,
	       offsetof(struct drm_hermes_kms_acquire_frame_v10_compat, reserved));
	static_assert(sizeof(frame32.reserved) == sizeof(*frame) -
		      offsetof(struct drm_hermes_kms_acquire_frame, hold_id));
	memcpy(frame32.reserved, (const u8 *)frame +
	       offsetof(struct drm_hermes_kms_acquire_frame, hold_id),
	       sizeof(frame32.reserved));
	return copy_to_user(call->arg, &frame32, sizeof(frame32)) ? -EFAULT : 0;
}

long hermes_kms_compat_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg)
{
	if (cmd == DRM_IOCTL_HERMES_KMS_GET_STATUS_V10_COMPAT)
		return hermes_kms_compat_get_status(filp, arg);
	if (cmd == DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME_V10_COMPAT)
		return hermes_kms_compat_acquire_frame(filp, arg);

	if (DRM_IOCTL_NR(cmd) >= DRM_COMMAND_BASE && DRM_IOCTL_NR(cmd) < DRM_COMMAND_END)
		return hermes_kms_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));

	return drm_compat_ioctl(filp, cmd, arg);
}
#endif /* CONFIG_COMPAT */
