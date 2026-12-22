// SPDX-License-Identifier: GPL-2.0
/*
 * Software vblank: the per-output timer that paces flips, and flip
 * completion, which a held frame can delay by one tick.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_trace.h"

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
		if (READ_ONCE(output->vrr_enabled))
			hermes_kms_vblank_commit(output, true);
		return;
	}
	hermes_kms_expire_readers(output);
	drm_crtc_send_vblank_event(crtc, output->held_event);
	output->held_event = NULL;
	drm_crtc_vblank_put(crtc);
}

void hermes_kms_flip_tick(struct hermes_kms_output *output, bool force)
{
	struct drm_device *drm = &output->hdev->drm;
	unsigned long flags;

	spin_lock_irqsave(&drm->event_lock, flags);
	hermes_kms_finish_flip(output, force);
	spin_unlock_irqrestore(&drm->event_lock, flags);
}

/*
 * Bound idle waits, including DRM sequence events without a page flip.
 * A mode slower than 30 Hz always keeps its own period.
 */
static ktime_t idle_period(const struct hermes_kms_output *output)
{
	return max_t(ktime_t, output->vblank_period, NSEC_PER_SEC / 30);
}

/* Only called with the old timer stopped, before vblank_on or after off. */
void hermes_kms_vblank_reset(struct hermes_kms_output *output, bool vrr)
{
	unsigned long flags;

	spin_lock_irqsave(&output->timer_lock, flags);
	output->last_vblank = ktime_get();
	WRITE_ONCE(output->vrr_enabled, vrr);
	spin_unlock_irqrestore(&output->timer_lock, flags);
}

/*
 * event_lock serializes arming the event and advancing the deadline.
 * Reprogram the same timer, so an idle timeout cannot also complete a flip.
 * A late frame can present now. An early one must wait one full mode period
 * from the last refresh. Returning to fixed pacing starts a new phase here.
 */
void hermes_kms_vblank_commit(struct hermes_kms_output *output, bool vrr)
{
	ktime_t earliest;

	lockdep_assert_held(&output->hdev->drm.event_lock);
	spin_lock(&output->timer_lock);
	if (!vrr && !output->vrr_enabled)
		goto out;
	WRITE_ONCE(output->vrr_enabled, vrr);
	if (output->vblank_timer_enabled) {
		earliest = ktime_add(output->last_vblank, output->vblank_period);
		hrtimer_start(&output->vblank_timer, max(earliest, ktime_get()),
			      HRTIMER_MODE_ABS);
	}
out:
	spin_unlock(&output->timer_lock);
}

/*
 * Supply a counter as well as a timestamp. Inferring the count from the
 * elapsed time and framedur_ns would fabricate ticks during a VRR stretch
 * and could expire a held frame on the very first refresh.
 */
u32 hermes_kms_vblank_counter(struct drm_crtc *crtc)
{
	return READ_ONCE(crtc_to_hermes_kms_output(crtc)->vblank_sequence);
}

bool hermes_kms_vblank_timestamp(struct drm_crtc *crtc, int *max_error,
				 ktime_t *time, bool in_vblank_irq)
{
	struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);
	unsigned long flags;

	spin_lock_irqsave(&output->timer_lock, flags);
	*time = output->last_vblank;
	spin_unlock_irqrestore(&output->timer_lock, flags);
	return true;
}

enum hrtimer_restart hermes_kms_vblank_timer(struct hrtimer *timer)
{
	struct hermes_kms_output *output =
		container_of(timer, struct hermes_kms_output, vblank_timer);
	unsigned long flags;
	ktime_t period, now, next;
	u64 missed = 0;
	bool handled;

	spin_lock_irqsave(&output->timer_lock, flags);
	/* A concurrent commit or re-enable already replaced this expiry. */
	if (!output->vblank_timer_enabled || hrtimer_is_queued(timer)) {
		spin_unlock_irqrestore(&output->timer_lock, flags);
		return HRTIMER_NORESTART;
	}

	now = ktime_get();
	period = output->vblank_period;
	if (output->vrr_enabled) {
		output->last_vblank = now;
		next = ktime_add(now, idle_period(output));
	} else {
		/* Anchor fixed refresh to the previous expiry to avoid drift. */
		ktime_t expiry = hrtimer_get_expires(timer);

		if (ktime_after(now, expiry))
			missed = div64_u64(ktime_sub(now, expiry), period);
		output->last_vblank = ktime_add_ns(expiry, missed * period);
		next = ktime_add(output->last_vblank, period);
	}
	WRITE_ONCE(output->vblank_sequence, output->vblank_sequence + 1 + missed);
	hrtimer_start(timer, next, HRTIMER_MODE_ABS);
	spin_unlock_irqrestore(&output->timer_lock, flags);

	if (missed) {
		atomic64_add(missed, &output->vblank_overrun_count);
		trace_vblank_overrun(output, missed, ktime_to_ns(period));
	}
	atomic64_inc(&output->vblank_count);
	handled = drm_crtc_handle_vblank(&output->crtc);
	if (handled)
		hermes_kms_flip_tick(output, false);

	return HRTIMER_NORESTART;
}

int hermes_kms_enable_vblank(struct drm_crtc *crtc)
{
	struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);
	int period_ns = crtc->dev->vblank[drm_crtc_index(crtc)].framedur_ns;
	unsigned long flags;
	ktime_t delay;

	if (period_ns <= 0)
		return -EINVAL;

	spin_lock_irqsave(&output->timer_lock, flags);
	if (output->timer_shutdown) {
		spin_unlock_irqrestore(&output->timer_lock, flags);
		return -ENODEV;
	}
	output->vblank_period = ns_to_ktime(period_ns);
	output->vblank_timer_enabled = true;
	delay = output->vrr_enabled ? idle_period(output) : output->vblank_period;
	hrtimer_start(&output->vblank_timer, ktime_add(ktime_get(), delay),
		      HRTIMER_MODE_ABS);
	spin_unlock_irqrestore(&output->timer_lock, flags);
	return 0;
}

void hermes_kms_disable_vblank(struct drm_crtc *crtc)
{
	struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);
	unsigned long flags;

	/* DRM holds vblank_time_lock, which a running callback also needs. */
	spin_lock_irqsave(&output->timer_lock, flags);
	output->vblank_timer_enabled = false;
	hrtimer_try_to_cancel(&output->vblank_timer);
	spin_unlock_irqrestore(&output->timer_lock, flags);
}

/*
 * Permanent stop after atomic shutdown. An in-flight ioctl may still try
 * to get a vblank reference, so close the rearm path before draining.
 */
void hermes_kms_vblank_shutdown(struct hermes_kms_output *output)
{
	unsigned long flags;

	spin_lock_irqsave(&output->timer_lock, flags);
	output->timer_shutdown = true;
	output->vblank_timer_enabled = false;
	spin_unlock_irqrestore(&output->timer_lock, flags);
	hrtimer_cancel(&output->vblank_timer);
}
