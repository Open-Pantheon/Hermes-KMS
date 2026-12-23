// SPDX-License-Identifier: GPL-2.0
/*
 * Capture: frame waits, DMA-BUF and sync_file export, held frames and
 * RELEASE_FRAME, ACQUIRE_FRAME and ACQUIRE_CURSOR.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_trace.h"

/*
 * One hold per DRM file. context->lock serializes receipts, including the
 * output pointer. Only the list link is touched by the timer. event_lock
 * protects both lists and the deferred event. Never acquire a mutex under
 * it. Limit the total per output so expiry in interrupt context is bounded.
 */
static void hermes_kms_unlink_hold(struct hermes_kms_hold *hold,
				   enum hermes_kms_release_reason reason)
{
	trace_buffer_release(hold->output, hold->sequence, hold->id, reason);
	list_del_init(&hold->link);
	hold->output->active_frame_holds--;
}

/* Caller holds context->lock, or is closing the file. */
bool hermes_kms_drop_hold(struct hermes_kms_file *context)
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
		hermes_kms_unlink_hold(hold, HERMES_KMS_RELEASED);
	hold->id = 0;
	spin_unlock_irq(&drm->event_lock);
	return active;
}

/* Under event_lock. Never touch a reader again after unlinking it. */
void hermes_kms_expire_readers(struct hermes_kms_output *output)
{
	struct hermes_kms_hold *hold, *next;

	list_for_each_entry_safe(hold, next, &output->retiring_readers, link) {
		hermes_kms_unlink_hold(hold, HERMES_KMS_RELEASE_EXPIRED);
		output->expired_hold_count++;
	}
}

/* Under state_lock. Cancel all readers, all bindings, or one token slot. */
void hermes_kms_cancel_holds(struct hermes_kms_output *output,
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
				hermes_kms_unlink_hold(hold,
						       HERMES_KMS_RELEASE_CANCELLED);
		}
	}
	spin_unlock_irq(&drm->event_lock);
}

/* Under state_lock, before exposing the next sequence to ACQUIRE_FRAME. */
void hermes_kms_retire_readers(struct hermes_kms_output *output,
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
void
hermes_kms_drop_export_cache_locked(struct hermes_kms_export_cache *cache)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cache->entry); i++)
		hermes_kms_export_entry_drop(&cache->entry[i]);
}

/* Drop every export of the output's frames and cursor. */
void hermes_kms_drop_export_caches(struct hermes_kms_output *output)
{
	mutex_lock(&output->export_lock);
	hermes_kms_drop_export_cache_locked(&output->frame_export_cache);
	hermes_kms_drop_export_cache_locked(&output->cursor_export_cache);
	mutex_unlock(&output->export_lock);
}

u64 hermes_kms_status_flags_locked(struct hermes_kms_output *output)
{
	u64 flags = 0;

	if (output->output_enabled)
		flags |= HERMES_KMS_STATUS_OUTPUT_ENABLED |
			 HERMES_KMS_STATUS_CONNECTED;
	if (hermes_kms_hotplug_events)
		flags |= HERMES_KMS_STATUS_HOTPLUG_EVENTS_ENABLED;
	if (output->owner_file)
		flags |= HERMES_KMS_STATUS_SESSION_OWNED;
	if (output->framebuffer_id)
		flags |= HERMES_KMS_STATUS_FRAME_VALID;
	if (output->framebuffer)
		flags |= HERMES_KMS_STATUS_DMABUF_EXPORT_READY;
	if (output->framebuffer_imported)
		flags |= HERMES_KMS_STATUS_FRAMEBUFFER_IMPORTED;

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

int hermes_kms_ioctl_wait_frame(struct drm_device *drm, void *data,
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

int hermes_kms_ioctl_wait_update(struct drm_device *drm, void *data,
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
	struct hermes_kms_output *output;
	struct hermes_kms_grant grant;
	u64 binding_generation;
	u64 acquire_generation;
	u64 session_id;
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
VISIBLE_IF_TESTED struct dma_buf *
hermes_kms_get_plane_dmabuf_locked(struct hermes_kms_output *output,
				   struct hermes_kms_export_cache *cache,
				   struct drm_framebuffer *fb,
				   unsigned int index)
{
	bool cursor = cache == &output->cursor_export_cache;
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
			trace_buffer_export(output, fb->base.id, index, cursor,
					    true, entry->dmabuf);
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
	trace_buffer_export(output, fb->base.id, index, cursor, false, dmabuf);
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
			output, &output->frame_export_cache, fb, i);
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

int hermes_kms_ioctl_release_frame(struct drm_device *drm, void *data,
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
	    memchr_inv(frame->exporter, 0, sizeof(frame->exporter)) ||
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
	batch->output = output;
	batch->binding_generation = atomic64_read(&context->binding_generation);
	hermes_kms_grant_locked(output, file, context, &batch->grant);
	sequence = atomic64_read(&output->frame_sequence);
	session_id = output->session_id;
	owner_file = output->owner_file;
	if (color)
		*color = output->frame_color;
	frame->flags = HERMES_KMS_FRAME_METADATA_VALID;
	if (output->framebuffer_imported)
		frame->flags |= HERMES_KMS_FRAME_IMPORTED;
	memcpy(frame->exporter, output->framebuffer_exporter, sizeof(frame->exporter));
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
						     &batch->grant,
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
			&batch->grant, false, sequence, 0,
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
		/* An overlapping acquire cannot rely on an undelivered frame. */
		hermes_kms_reset_acquire_history_locked(context);
		batch->acquire_generation = context->acquire_generation;
		batch->session_id = session_id;
	}

out_put_fb:
	drm_framebuffer_put(fb);
	mutex_unlock(&context->lock);
	return ret;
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
			output, &output->cursor_export_cache, fb, i);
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
	batch->output = output;
	batch->binding_generation = atomic64_read(&context->binding_generation);
	hermes_kms_grant_locked(output, file, context, &batch->grant);
	if (output->cursor_framebuffer) {
		fb = output->cursor_framebuffer;
		drm_framebuffer_get(fb);
		cursor_generation = output->cursor_generation;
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
			output, fb, cursor_generation, &batch->grant,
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
			output, fb, cursor_generation, &batch->grant,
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

static int hermes_kms_copy_acquire_result(const struct hermes_kms_acquire_call *call)
{
#ifdef CONFIG_COMPAT
	if (call->compat_v10)
		return hermes_kms_compat_put_frame(call);
#endif
	return copy_to_user(call->arg, &call->request, _IOC_SIZE(call->cmd)) ? -EFAULT : 0;
}

/*
 * Never hold driver locks across a user fault. Recheck the original grant
 * under the session locks before publishing files. A failed copy may have
 * left a partial reply, but no descriptor in it has ever been installed.
 */
static int hermes_kms_finish_acquire(struct hermes_kms_file *context,
				     struct hermes_kms_fd_batch *batch,
				     const struct hermes_kms_acquire_call *call)
{
	const struct drm_hermes_kms_acquire_frame *frame = &call->request.frame2.frame;
	struct hermes_kms_output *output = batch->output;
	bool is_frame = call->cmd != DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR;
	int ret;

	ret = hermes_kms_copy_acquire_result(call);
	mutex_lock(&context->lock);
	mutex_lock(&output->state_lock);
	if (!ret && (atomic64_read(&context->binding_generation) != batch->binding_generation ||
		     !hermes_kms_grant_current(output, &batch->grant)))
		ret = -EACCES;
	if (ret) {
		if (is_frame && frame->hold_id && frame->hold_id == context->hold.id)
			hermes_kms_drop_hold(context);
	} else {
		if (is_frame && context->acquire_generation == batch->acquire_generation) {
			context->last_acquire_output = output;
			context->last_acquire_session_id = batch->session_id;
			context->last_acquire_sequence = frame->sequence;
		}
		hermes_kms_fd_batch_commit(batch);
	}
	hermes_kms_unlock_scoped_output(context, output);
	return ret;
}

int hermes_kms_ioctl_acquire(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct hermes_kms_acquire_call *call = data;
	struct drm_hermes_kms_acquire_frame2 *req = &call->request.frame2;
	struct drm_hermes_kms_acquire_cursor *cursor = &call->request.cursor;
	struct hermes_kms_fd_batch batch = { };
	struct drm_hermes_kms_frame_color *color = NULL;
	bool is_cursor = call->cmd == DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR;
	u64 flags = is_cursor ? cursor->flags : req->frame.flags;
	int ret;

	if (is_cursor) {
		ret = hermes_kms_acquire_cursor_core(drm, cursor, file, &batch);
	} else {
		if (call->cmd == DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2) {
			if (memchr_inv(&req->color, 0, sizeof(req->color)))
				return -EINVAL;
			color = &req->color;
		}
		ret = hermes_kms_acquire_frame_core(drm, &req->frame, file, color, &batch);
	}
	if (!ret)
		ret = hermes_kms_finish_acquire(file->driver_priv, &batch, call);
	if (!is_cursor && batch.output)
		trace_frame_acquire(batch.output, req->frame.sequence,
				    ktime_get_ns() - req->frame.timestamp_ns,
				    flags, req->frame.hold_id, ret);
	if (!ret)
		return 0;

	hermes_kms_fd_batch_abort(&batch);
	if (ret == -EFAULT)
		return ret;

	/* Preserve the invalid-fd reply even for revocation during copy. */
	if (is_cursor) {
		hermes_kms_init_invalid_cursor_fds(cursor);
		cursor->flags &= ~(HERMES_KMS_CURSOR_DMABUF_VALID |
				   HERMES_KMS_CURSOR_SYNC_FILE_VALID);
	} else {
		hermes_kms_init_invalid_frame_fds(&req->frame);
		req->frame.hold_id = 0;
		req->frame.flags &= ~(HERMES_KMS_FRAME_DMABUF_VALID |
				      HERMES_KMS_FRAME_SYNC_FILE_VALID |
				      HERMES_KMS_FRAME_HELD);
	}
	return hermes_kms_copy_acquire_result(call) ?: ret;
}

/*
 * drm_ioctl() copies results after its handler returns. Only these three
 * fixed layouts need an earlier copy. Keep DRM permission and unplug checks.
 */
long hermes_kms_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct hermes_kms_acquire_call call;

	switch (cmd) {
	case DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME:
	case DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2:
	case DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR:
		break;
	default:
		return drm_ioctl(filp, cmd, arg);
	}

	call = (struct hermes_kms_acquire_call) {
		.arg = (void __user *)arg,
		.cmd = cmd,
	};
	if (copy_from_user(&call.request, call.arg, _IOC_SIZE(cmd)))
		return -EFAULT;
	return drm_ioctl_kernel(filp, hermes_kms_ioctl_acquire, &call, DRM_RENDER_ALLOW);
}
