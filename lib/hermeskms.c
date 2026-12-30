// SPDX-License-Identifier: MIT
/* Copyright (c) 2026 Hermes-KMS contributors */
#define _GNU_SOURCE
#include "hermeskms.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <linux/sync_file.h>

/* The character-device major of every DRM node. */
#define DRM_MAJOR 226

/* An acquire whose frame moves on under it this many times gives up. */
#define ACQUIRE_ATTEMPTS 8

#define ACQUIRE_FLAGS (HERMESKMS_ACQUIRE_DMABUF | HERMESKMS_ACQUIRE_SYNC_FILE | \
		       HERMESKMS_ACQUIRE_HOLD)

struct hermeskms_device {
	/* The caller's reference until hermeskms_close(), plus one per frame. */
	atomic_uint refs;
	int fd;
	struct drm_hermes_kms_version version;
	struct drm_hermes_kms_caps caps;
};

struct hermeskms_frame {
	struct hermeskms_device *device;
	/* Only .frame is filled on drivers without HERMES_KMS_CAP_FRAME_COLOR. */
	struct drm_hermes_kms_acquire_frame2 data;
	bool color;
};

/* Restart an ioctl a signal interrupted; return 0 or a negative errno. */
static int xioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, request, arg);
	} while (ret < 0 && errno == EINTR);
	return ret < 0 ? -errno : 0;
}

static void wipe(void *memory, size_t length)
{
	volatile unsigned char *byte = memory;

	while (length--)
		*byte++ = 0;
}

/*
 * Driver-private ioctl numbers mean something else to every other DRM
 * driver, so the device must prove what it is with the core DRM_IOCTL_VERSION
 * first.
 */
static int check_driver(int fd)
{
	char name[sizeof("hermes-kms")] = { 0 };
	struct drm_version version = { 0 };
	struct stat st;
	int ret;

	if (fstat(fd, &st))
		return -errno;
	if (!S_ISCHR(st.st_mode) || major(st.st_rdev) != DRM_MAJOR)
		return -ENODEV;
	version.name = name;
	version.name_len = sizeof(name);
	ret = xioctl(fd, DRM_IOCTL_VERSION, &version);
	if (ret)
		return ret;
	if (version.name_len != sizeof(name) - 1 ||
	    memcmp(name, "hermes-kms", sizeof(name) - 1))
		return -ENODEV;
	return 0;
}

int hermeskms_adopt_fd(int fd, struct hermeskms_device **device)
{
	struct hermeskms_device *dev;
	int ret;

	if (!device)
		return -EINVAL;
	*device = NULL;
	if (fd < 0)
		return -EBADF;
	ret = check_driver(fd);
	if (ret)
		return ret;
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return -ENOMEM;
	ret = xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_VERSION, &dev->version);
	if (!ret)
		ret = xioctl(fd, DRM_IOCTL_HERMES_KMS_GET_CAPS, &dev->caps);
	if (ret) {
		free(dev);
		return ret;
	}
	dev->version.driver_name[sizeof(dev->version.driver_name) - 1] = '\0';
	atomic_init(&dev->refs, 1);
	dev->fd = fd;
	*device = dev;
	return 0;
}

int hermeskms_open(const char *path, struct hermeskms_device **device)
{
	int fd, ret;

	if (!device)
		return -EINVAL;
	*device = NULL;
	if (!path)
		return -EINVAL;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
	if (fd < 0)
		return -errno;
	ret = hermeskms_adopt_fd(fd, device);
	if (ret)
		close(fd);
	return ret;
}

static void device_put(struct hermeskms_device *dev)
{
	if (atomic_fetch_sub_explicit(&dev->refs, 1, memory_order_acq_rel) != 1)
		return;
	close(dev->fd);
	free(dev);
}

void hermeskms_close(struct hermeskms_device *device)
{
	if (device)
		device_put(device);
}

int hermeskms_fd(const struct hermeskms_device *device)
{
	return device ? device->fd : -EINVAL;
}

const struct drm_hermes_kms_version *
hermeskms_version(const struct hermeskms_device *device)
{
	return device ? &device->version : NULL;
}

const struct drm_hermes_kms_caps *
hermeskms_caps(const struct hermeskms_device *device)
{
	return device ? &device->caps : NULL;
}

bool hermeskms_has_cap(const struct hermeskms_device *device, uint64_t cap)
{
	return device && cap && (device->caps.flags & cap) == cap;
}

int hermeskms_select_output(struct hermeskms_device *device,
			    uint32_t output_index)
{
	struct drm_hermes_kms_select_output request = {
		.output_index = output_index,
	};

	if (!device)
		return -EINVAL;
	if (!hermeskms_has_cap(device, HERMES_KMS_CAP_MULTI_OUTPUT))
		return output_index ? -EOPNOTSUPP : 0;
	return xioctl(device->fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &request);
}

int hermeskms_bind(struct hermeskms_device *device,
		   const struct hermeskms_credentials *credentials)
{
	struct drm_hermes_kms_session_access request = {
		.operation = HERMES_KMS_SESSION_ACCESS_BIND,
	};
	int ret;

	if (!device || !credentials)
		return -EINVAL;
	if (!hermeskms_has_cap(device, HERMES_KMS_CAP_SESSION_TOKEN))
		return -EOPNOTSUPP;
	request.token[0] = credentials->token[0];
	request.token[1] = credentials->token[1];
	request.session_id = credentials->session_id;
	request.output_index = credentials->output_index;
	ret = xioctl(device->fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request);
	if (!ret && !(request.result_flags & HERMES_KMS_SESSION_ACCESS_RESULT_BOUND))
		ret = -EPROTO;
	wipe(&request, sizeof(request));
	return ret;
}

int hermeskms_unbind(struct hermeskms_device *device)
{
	struct drm_hermes_kms_session_access request = {
		.operation = HERMES_KMS_SESSION_ACCESS_UNBIND,
	};

	if (!device)
		return -EINVAL;
	if (!hermeskms_has_cap(device, HERMES_KMS_CAP_SESSION_TOKEN))
		return -EOPNOTSUPP;
	return xioctl(device->fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request);
}

static int events(struct hermeskms_device *device,
		  struct drm_hermes_kms_events *request)
{
	if (!device)
		return -EINVAL;
	if (!hermeskms_has_cap(device, HERMES_KMS_CAP_EVENTS))
		return -EOPNOTSUPP;
	return xioctl(device->fd, DRM_IOCTL_HERMES_KMS_EVENTS, request);
}

int hermeskms_subscribe(struct hermeskms_device *device, uint64_t mask,
			uint64_t after_frame, uint64_t after_cursor)
{
	struct drm_hermes_kms_events request = {
		.operation = HERMES_KMS_EVENTS_SUBSCRIBE,
		.mask = mask,
		.after_frame_sequence = after_frame,
		.after_cursor_sequence = after_cursor,
	};

	return events(device, &request);
}

int hermeskms_watch_connection(struct hermeskms_device *device, uint64_t mask)
{
	struct drm_hermes_kms_events request = {
		.operation = HERMES_KMS_EVENTS_SUBSCRIBE,
		.flags = HERMES_KMS_EVENTS_PUBLIC,
		.mask = mask,
	};

	return events(device, &request);
}

int hermeskms_fetch_events(struct hermeskms_device *device,
			   struct drm_hermes_kms_events *reply)
{
	int ret;

	if (!reply)
		return -EINVAL;
	memset(reply, 0, sizeof(*reply));
	reply->operation = HERMES_KMS_EVENTS_FETCH;
	ret = events(device, reply);
	/* Past the unplug the DRM core refuses every ioctl with ENODEV. */
	if (ret == -ENODEV) {
		memset(reply, 0, sizeof(*reply));
		reply->operation = HERMES_KMS_EVENTS_FETCH;
		reply->events = HERMES_KMS_EVENT_DEVICE_REMOVED;
		ret = 0;
	}
	return ret;
}

int hermeskms_unsubscribe(struct hermeskms_device *device)
{
	struct drm_hermes_kms_events request = {
		.operation = HERMES_KMS_EVENTS_UNSUBSCRIBE,
	};

	return events(device, &request);
}

int hermeskms_wait_frame(struct hermeskms_device *device,
			 uint64_t after_sequence, uint32_t timeout_ms,
			 uint64_t *sequence)
{
	struct drm_hermes_kms_wait_frame wait = {
		.after_sequence = after_sequence,
		.timeout_ms = timeout_ms,
	};

	if (!device)
		return -EINVAL;
	if (!hermeskms_has_cap(device, HERMES_KMS_CAP_FRAME_WAIT))
		return -EOPNOTSUPP;
	/* Not restarted: a restart would wait the whole timeout again. */
	if (ioctl(device->fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait) < 0)
		return -errno;
	if (sequence)
		*sequence = wait.sequence;
	return 0;
}

/* Close what the driver handed out for @frame, each descriptor once. */
static void close_frame_fds(struct drm_hermes_kms_acquire_frame *frame)
{
	unsigned int planes = frame->plane_count;
	unsigned int i, j;

	if (planes > 4)
		planes = 4;
	if (frame->flags & HERMES_KMS_FRAME_DMABUF_VALID) {
		for (i = 0; i < planes; i++) {
			int fd = frame->dma_buf_fd[i];
			bool seen = false;

			for (j = 0; j < i; j++)
				seen |= frame->dma_buf_fd[j] == fd;
			if (fd >= 0 && !seen)
				close(fd);
		}
	}
	if ((frame->flags & HERMES_KMS_FRAME_SYNC_FILE_VALID) &&
	    frame->sync_file_fd >= 0)
		close(frame->sync_file_fd);
	for (i = 0; i < 4; i++)
		frame->dma_buf_fd[i] = -1;
	frame->sync_file_fd = -1;
	frame->flags &= ~(uint64_t)(HERMES_KMS_FRAME_DMABUF_VALID |
				    HERMES_KMS_FRAME_SYNC_FILE_VALID);
}

int hermeskms_acquire(struct hermeskms_device *device, uint32_t flags,
		      struct hermeskms_frame **frame)
{
	struct hermeskms_frame *result;
	uint64_t request = 0;
	unsigned long ioctl_nr;
	void *arg;
	int ret = -ESTALE;
	int attempt;

	if (!frame)
		return -EINVAL;
	*frame = NULL;
	if (!device || (flags & ~ACQUIRE_FLAGS))
		return -EINVAL;
	if (!hermeskms_has_cap(device, HERMES_KMS_CAP_FRAME_ACQUIRE))
		return -EOPNOTSUPP;
	if (flags & HERMESKMS_ACQUIRE_HOLD)
		flags |= HERMESKMS_ACQUIRE_DMABUF;
	if (flags & HERMESKMS_ACQUIRE_DMABUF) {
		if (!hermeskms_has_cap(device, HERMES_KMS_CAP_DMABUF_EXPORT))
			return -EOPNOTSUPP;
		request |= HERMES_KMS_FRAME_REQUEST_DMABUF;
	}
	if (flags & HERMESKMS_ACQUIRE_SYNC_FILE) {
		if (!hermeskms_has_cap(device, HERMES_KMS_CAP_SYNC_FILE))
			return -EOPNOTSUPP;
		request |= HERMES_KMS_FRAME_REQUEST_SYNC_FILE;
	}
	/* A driver that cannot hold gets an ordinary acquire. */
	if ((flags & HERMESKMS_ACQUIRE_HOLD) &&
	    hermeskms_has_cap(device, HERMES_KMS_CAP_RELEASE_FRAME))
		request |= HERMES_KMS_FRAME_REQUEST_HOLD;

	/* Allocate first: no descriptor may arrive without an owner. */
	result = calloc(1, sizeof(*result));
	if (!result)
		return -ENOMEM;
	result->color = hermeskms_has_cap(device, HERMES_KMS_CAP_FRAME_COLOR);
	if (result->color) {
		ioctl_nr = DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2;
		arg = &result->data;
	} else {
		ioctl_nr = DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME;
		arg = &result->data.frame;
	}

	/*
	 * ESTALE means a flip replaced the frame while its descriptors were
	 * being made, and the driver kept none of them. The newest frame is
	 * what the caller wants anyway, so ask again.
	 */
	for (attempt = 0; attempt < ACQUIRE_ATTEMPTS && ret == -ESTALE; attempt++) {
		memset(&result->data, 0, sizeof(result->data));
		result->data.frame.flags = request;
		ret = xioctl(device->fd, ioctl_nr, arg);
	}
	if (ret) {
		free(result);
		return ret;
	}

	/* A hold must come with its receipt; anything else is not a hold. */
	if ((request & HERMES_KMS_FRAME_REQUEST_HOLD) &&
	    (!(result->data.frame.flags & HERMES_KMS_FRAME_HELD) ||
	     !result->data.frame.hold_id)) {
		close_frame_fds(&result->data.frame);
		free(result);
		return -EPROTO;
	}
	if (!(request & HERMES_KMS_FRAME_REQUEST_HOLD)) {
		result->data.frame.flags &= ~(uint64_t)HERMES_KMS_FRAME_HELD;
		result->data.frame.hold_id = 0;
	}

	atomic_fetch_add_explicit(&device->refs, 1, memory_order_relaxed);
	result->device = device;
	*frame = result;
	return 0;
}

const struct drm_hermes_kms_acquire_frame *
hermeskms_frame_info(const struct hermeskms_frame *frame)
{
	return frame ? &frame->data.frame : NULL;
}

const struct drm_hermes_kms_frame_color *
hermeskms_frame_color(const struct hermeskms_frame *frame)
{
	return frame && frame->color ? &frame->data.color : NULL;
}

bool hermeskms_frame_held(const struct hermeskms_frame *frame)
{
	return frame && (frame->data.frame.flags & HERMES_KMS_FRAME_HELD);
}

int hermeskms_frame_wait(const struct hermeskms_frame *frame, int timeout_ms)
{
	struct sync_file_info info = { 0 };
	struct pollfd pfd = { .events = POLLIN };
	struct timespec start = { 0 }, now;
	int remaining_ms = timeout_ms;
	int ret;

	if (!frame || timeout_ms < -1)
		return -EINVAL;
	if (!(frame->data.frame.flags & HERMES_KMS_FRAME_SYNC_FILE_VALID))
		return 0;
	pfd.fd = frame->data.frame.sync_file_fd;
	if (timeout_ms > 0 && clock_gettime(CLOCK_MONOTONIC, &start))
		return -errno;
	for (;;) {
		int64_t elapsed_ns;

		ret = poll(&pfd, 1, remaining_ms);
		if (ret >= 0 || errno != EINTR)
			break;
		if (timeout_ms <= 0)
			continue;

		/* An interrupted poll must not start a fresh timeout. */
		if (clock_gettime(CLOCK_MONOTONIC, &now))
			return -errno;
		elapsed_ns = (int64_t)(now.tv_sec - start.tv_sec) * 1000000000 +
			     now.tv_nsec - start.tv_nsec;
		if (elapsed_ns / 1000000 >= timeout_ms)
			return -ETIMEDOUT;
		remaining_ms = timeout_ms - (int)(elapsed_ns / 1000000);
	}
	if (ret < 0)
		return -errno;
	if (!ret)
		return -ETIMEDOUT;
	if (pfd.revents & POLLNVAL)
		return -EBADF;
	/* A fence that failed signals too; only its status tells them apart. */
	ret = xioctl(pfd.fd, SYNC_IOC_FILE_INFO, &info);
	if (ret)
		return ret;
	if (info.status < 0)
		return info.status >= -4095 ? info.status : -EIO;
	if (info.status != 1)
		return -EIO;
	return 0;
}

int hermeskms_frame_superseded(const struct hermeskms_frame *frame,
			       uint64_t *published)
{
	struct drm_hermes_kms_wait_frame wait = { 0 };
	int ret;

	if (!frame || !published)
		return -EINVAL;
	if (!hermeskms_has_cap(frame->device, HERMES_KMS_CAP_FRAME_WAIT))
		return -EOPNOTSUPP;
	wait.after_sequence = frame->data.frame.sequence;
	ret = xioctl(frame->device->fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait);
	if (ret == -EAGAIN) {
		*published = 0;
		return 0;
	}
	if (ret)
		return ret;
	*published = wait.sequence - frame->data.frame.sequence;
	return 0;
}

int hermeskms_frame_damage(const struct hermeskms_frame *frame,
			   uint64_t after_sequence,
			   struct drm_hermes_kms_get_damage *damage)
{
	const struct drm_hermes_kms_acquire_frame *info;

	if (!frame || !damage)
		return -EINVAL;
	info = &frame->data.frame;
	memset(damage, 0, sizeof(*damage));
	damage->after_sequence = after_sequence;
	damage->sequence = info->sequence;
	if (after_sequence > info->sequence)
		return -EINVAL;
	if (hermeskms_has_cap(frame->device, HERMES_KMS_CAP_DAMAGE_REGIONS))
		return xioctl(frame->device->fd, DRM_IOCTL_HERMES_KMS_GET_DAMAGE,
			      damage);

	/*
	 * The frame's own rectangle describes the step from the frame before
	 * it, and only when that is what the descriptor acquired last. It is
	 * empty when the same frame was acquired again, which says nothing
	 * about the step.
	 */
	if (after_sequence == info->sequence) {
		damage->flags = HERMES_KMS_DAMAGE_VALID;
	} else if (info->sequence - after_sequence == 1 &&
		   (info->flags & HERMES_KMS_FRAME_DAMAGE_VALID) &&
		   info->damage_x1 < info->damage_x2 &&
		   info->damage_y1 < info->damage_y2) {
		damage->flags = HERMES_KMS_DAMAGE_VALID;
		damage->rect_count = 1;
		damage->rects[0].x1 = info->damage_x1;
		damage->rects[0].y1 = info->damage_y1;
		damage->rects[0].x2 = info->damage_x2;
		damage->rects[0].y2 = info->damage_y2;
	}
	return 0;
}

int hermeskms_frame_release(struct hermeskms_frame *frame)
{
	int result = HERMESKMS_READ_UNVERIFIED;

	if (!frame)
		return -EINVAL;
	if (frame->data.frame.flags & HERMES_KMS_FRAME_HELD) {
		struct drm_hermes_kms_release_frame receipt = {
			.sequence = frame->data.frame.sequence,
			.hold_id = frame->data.frame.hold_id,
		};

		result = xioctl(frame->device->fd,
				DRM_IOCTL_HERMES_KMS_RELEASE_FRAME, &receipt);
		if (!result)
			result = receipt.result_flags & HERMES_KMS_RELEASE_FRAME_EXPIRED ?
				 HERMESKMS_READ_EXPIRED : HERMESKMS_READ_INTACT;
	}
	close_frame_fds(&frame->data.frame);
	device_put(frame->device);
	free(frame);
	return result;
}
