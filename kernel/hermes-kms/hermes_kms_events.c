// SPDX-License-Identifier: GPL-2.0
/*
 * Event notifications: EVENTS subscriptions, and the EPOLLPRI readiness that
 * lets one event loop watch every output instead of blocking on each.
 *
 * A subscription keeps no queue. It remembers the counters its last FETCH
 * reported and compares them with the output's, so coalescing is the
 * comparison itself and there is nothing to overflow. Revocation is the
 * subscription's grant going stale, which nothing but a FETCH reporting it
 * can undo, and removal a flag on the card that never clears.
 */

#include "hermes_kms_drv.h"

/*
 * The subscription's link sits on its output's frame_wait, which every change
 * worth reporting already wakes, or on connection_wait for a public one, and
 * passes each wake on to the descriptor's event_wait. poll() waits there
 * rather than on the output's queue: epoll registers its wait queue once, when
 * the descriptor is added, so the queue has to outlive every subscription the
 * descriptor may make.
 */
static int hermes_kms_event_wake(struct wait_queue_entry *link,
				 unsigned int mode, int sync, void *key)
{
	struct hermes_kms_file *context =
		container_of(link, struct hermes_kms_file, events.link);

	wake_up_interruptible_poll(&context->event_wait, EPOLLPRI);
	return 0;
}

void hermes_kms_events_init(struct hermes_kms_file *context)
{
	init_waitqueue_head(&context->event_wait);
	init_waitqueue_func_entry(&context->events.link,
				  hermes_kms_event_wake);
	context->events.output = NULL;
	context->events.queue = NULL;
}

/*
 * Caller holds context->lock, or is the context's last user. Ends the
 * subscription, if there is one, and whatever it had pending.
 */
void hermes_kms_events_end(struct hermes_kms_file *context)
{
	struct hermes_kms_subscription *sub = &context->events;

	if (!sub->output)
		return;
	remove_wait_queue(sub->queue, &sub->link);
	WRITE_ONCE(sub->output, NULL);
	sub->queue = NULL;
}

/* Caller holds output->state_lock. */
static void hermes_kms_event_state_locked(struct hermes_kms_output *output,
					  struct hermes_kms_event_state *state)
{
	state->frame_sequence = atomic64_read(&output->frame_sequence);
	state->cursor_sequence = atomic64_read(&output->cursor_sequence);
	state->enable_count = output->output_enable_count;
	state->disable_count = output->output_disable_count;
	state->mode_count = output->mode_change_count;
	state->color_count = output->color_state_change_count;
}

/* Caller holds the output's state_lock. Is the subscription's access intact? */
static bool
hermes_kms_subscription_current_locked(const struct hermes_kms_subscription *sub)
{
	struct hermes_kms_output *output = sub->output;

	if (sub->owner)
		return output->owner_file == sub->owner &&
		       output->session_id == sub->session_id;
	return hermes_kms_grant_current(output, &sub->grant);
}

/*
 * Caller holds context->lock and the subscribed output's state_lock. What
 * changed between what the subscription last reported and @now.
 */
static u64
hermes_kms_events_pending_locked(const struct hermes_kms_subscription *sub,
				 const struct hermes_kms_event_state *now)
{
	const struct hermes_kms_event_state *seen = &sub->seen;
	struct hermes_kms_output *output = sub->output;
	u64 events = 0;

	if (READ_ONCE(output->hdev->removed))
		events |= HERMES_KMS_EVENT_DEVICE_REMOVED;
	/* Connection is public: any client of the card can read the connector. */
	if (now->enable_count != seen->enable_count)
		events |= HERMES_KMS_EVENT_OUTPUT_CONNECTED;
	if (now->disable_count != seen->disable_count)
		events |= HERMES_KMS_EVENT_OUTPUT_DISCONNECTED;
	if (sub->public_only)
		return events & sub->mask;
	if (!hermes_kms_subscription_current_locked(sub))
		return events | HERMES_KMS_EVENT_SESSION_REVOKED;

	if (now->frame_sequence > seen->frame_sequence)
		events |= HERMES_KMS_EVENT_FRAME_READY;
	if (now->cursor_sequence > seen->cursor_sequence)
		events |= HERMES_KMS_EVENT_CURSOR_UPDATED;
	if (now->mode_count != seen->mode_count)
		events |= HERMES_KMS_EVENT_MODE_CHANGED;
	if (now->color_count != seen->color_count)
		events |= HERMES_KMS_EVENT_COLOR_CHANGED;
	return events & sub->mask;
}

/* Caller holds context->lock and the subscribed output's state_lock. */
static void
hermes_kms_events_fill_locked(const struct hermes_kms_subscription *sub,
			      const struct hermes_kms_event_state *now,
			      u32 operation, u64 events,
			      struct drm_hermes_kms_events *request)
{
	struct hermes_kms_output *output = sub->output;

	memset(request, 0, sizeof(*request));
	request->operation = operation;
	request->mask = sub->mask;
	request->events = events;
	request->output_index = output->index;
	if (sub->public_only || (events & HERMES_KMS_EVENT_SESSION_REVOKED))
		return;

	request->frame_sequence = now->frame_sequence;
	request->cursor_sequence = now->cursor_sequence;
	request->session_id = output->session_id;
	request->status_flags = hermes_kms_status_flags_locked(output);
}

/*
 * Is there anything for FETCH to report? Readiness is what FETCH would
 * return, worked out the same way under the same locks, so the two cannot
 * disagree. ->poll may sleep, and context -> state_lock is the usual order.
 */
static bool hermes_kms_events_ready(struct hermes_kms_file *context)
{
	struct hermes_kms_subscription *sub = &context->events;
	struct hermes_kms_event_state now;
	struct hermes_kms_output *output;
	bool ready = false;

	mutex_lock(&context->lock);
	output = sub->output;
	if (output) {
		mutex_lock(&output->state_lock);
		hermes_kms_event_state_locked(output, &now);
		ready = hermes_kms_events_pending_locked(sub, &now);
		mutex_unlock(&output->state_lock);
	}
	mutex_unlock(&context->lock);
	return ready;
}

__poll_t hermes_kms_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct drm_file *file = filp->private_data;
	struct hermes_kms_file *context = file->driver_priv;
	__poll_t mask = drm_poll(filp, wait);

	if (!context)
		return mask;

	poll_wait(filp, &context->event_wait, wait);
	/*
	 * Most descriptors, the compositor's among them, never subscribe:
	 * spare them the locks. One that subscribes after this check wakes
	 * event_wait, which this poll is already waiting on.
	 */
	if (READ_ONCE(context->events.output) &&
	    hermes_kms_events_ready(context))
		mask |= EPOLLPRI;
	return mask;
}

static int hermes_kms_events_subscribe(struct hermes_kms_device *hdev,
				       struct drm_file *file,
				       struct drm_hermes_kms_events *request)
{
	bool public_only = request->flags & HERMES_KMS_EVENTS_PUBLIC;
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_subscription *sub;
	struct hermes_kms_event_state now;
	struct hermes_kms_output *output;
	wait_queue_head_t *queue;
	int ret;

	if (public_only) {
		mutex_lock(&context->lock);
		output = hermes_kms_output_for_context(hdev, context);
		mutex_lock(&output->state_lock);
	} else {
		ret = hermes_kms_lock_scoped_output(hdev, file, &context,
						    &output);
		if (ret)
			return ret;
	}
	/* drm_ioctl() refuses every call once the unplug is through. */
	if (READ_ONCE(hdev->removed)) {
		hermes_kms_unlock_scoped_output(context, output);
		return -ENODEV;
	}

	/*
	 * Moving the descriptor's scope ends its subscription, so one that
	 * exists is on this output already, and keeps its link if it stays
	 * the same kind.
	 */
	sub = &context->events;
	queue = public_only ? &output->connection_wait : &output->frame_wait;
	if (sub->output != output || sub->queue != queue) {
		hermes_kms_events_end(context);
		WRITE_ONCE(sub->output, output);
		sub->queue = queue;
		add_wait_queue(queue, &sub->link);
	}
	sub->public_only = public_only;
	sub->owner = NULL;
	sub->session_id = 0;
	memset(&sub->grant, 0, sizeof(sub->grant));
	if (!public_only && output->owner_file == file) {
		sub->owner = file;
		sub->session_id = output->session_id;
	} else if (!public_only) {
		hermes_kms_grant_locked(output, file, context, &sub->grant);
	}
	sub->mask = request->mask | (public_only ?
		HERMES_KMS_EVENT_DEVICE_REMOVED : HERMES_KMS_EVENT_ALWAYS);
	hermes_kms_event_state_locked(output, &now);
	sub->seen = now;
	sub->seen.frame_sequence = min(request->after_frame_sequence,
				       now.frame_sequence);
	sub->seen.cursor_sequence = min(request->after_cursor_sequence,
					now.cursor_sequence);
	hermes_kms_events_fill_locked(sub, &now, request->operation, 0,
				      request);
	hermes_kms_unlock_scoped_output(context, output);

	/* An update the caller has not consumed yet is ready at once. */
	wake_up_interruptible_poll(&context->event_wait, EPOLLPRI);
	return 0;
}

static int hermes_kms_events_fetch(struct hermes_kms_file *context,
				   struct drm_hermes_kms_events *request)
{
	struct hermes_kms_subscription *sub = &context->events;
	struct hermes_kms_event_state now;
	struct hermes_kms_output *output;
	u64 events;

	/*
	 * No access check: the subscription's grant is the access, and a
	 * revoked descriptor still has to be able to learn that it is.
	 */
	mutex_lock(&context->lock);
	output = sub->output;
	if (!output) {
		mutex_unlock(&context->lock);
		return -ENOENT;
	}

	mutex_lock(&output->state_lock);
	hermes_kms_event_state_locked(output, &now);
	events = hermes_kms_events_pending_locked(sub, &now);
	hermes_kms_events_fill_locked(sub, &now, request->operation, events,
				      request);
	sub->seen = now;
	mutex_unlock(&output->state_lock);

	/* Nothing the subscription could report would be true any more. */
	if (events & HERMES_KMS_EVENT_ALWAYS)
		hermes_kms_events_end(context);
	mutex_unlock(&context->lock);
	return 0;
}

int hermes_kms_ioctl_events(struct drm_device *drm, void *data,
			    struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct drm_hermes_kms_events *request = data;
	u32 operation = request->operation;

	if (!context)
		return -EINVAL;
	if (request->reserved0 ||
	    memchr_inv(request->reserved, 0, sizeof(request->reserved)))
		return -EINVAL;
	if (operation != HERMES_KMS_EVENTS_SUBSCRIBE &&
	    (request->flags || request->mask ||
	     request->after_frame_sequence || request->after_cursor_sequence))
		return -EINVAL;

	switch (operation) {
	case HERMES_KMS_EVENTS_SUBSCRIBE:
		if ((request->flags & ~HERMES_KMS_EVENTS_PUBLIC) ||
		    (request->mask & ~HERMES_KMS_EVENT_ALL))
			return -EINVAL;
		if ((request->flags & HERMES_KMS_EVENTS_PUBLIC) &&
		    ((request->mask & ~HERMES_KMS_EVENT_PUBLIC) ||
		     request->after_frame_sequence ||
		     request->after_cursor_sequence))
			return -EINVAL;
		return hermes_kms_events_subscribe(hdev, file, request);

	case HERMES_KMS_EVENTS_FETCH:
		return hermes_kms_events_fetch(context, request);

	case HERMES_KMS_EVENTS_UNSUBSCRIBE:
		mutex_lock(&context->lock);
		hermes_kms_events_end(context);
		mutex_unlock(&context->lock);
		memset(request, 0, sizeof(*request));
		request->operation = operation;
		return 0;

	default:
		return -EINVAL;
	}
}
