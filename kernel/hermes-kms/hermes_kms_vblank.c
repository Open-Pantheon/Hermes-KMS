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

#if HERMES_KMS_HAVE_DRM_VBLANK_TIMER
/*
 * The DRM core owns and cancels the hrtimer without waiting for its callback
 * under vblank_time_lock. Process retained flips after DRM updates its counter.
 */
bool hermes_kms_handle_vblank_timeout(struct drm_crtc *crtc)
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
		if (periods > 1) {
			atomic64_add(periods - 1,
				     &output->vblank_overrun_count);
			trace_vblank_overrun(output, periods - 1, period_ns);
		}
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
enum hrtimer_restart hermes_kms_vblank_timer(struct hrtimer *timer)
{
	struct hermes_kms_output *output =
		container_of(timer, struct hermes_kms_output, vblank_timer);
	u64 periods;
	bool handled;

	if (!READ_ONCE(output->vblank_timer_enabled))
		return HRTIMER_NORESTART;

	periods = hrtimer_forward_now(timer, output->vblank_period);
	if (periods > 1) {
		atomic64_add(periods - 1, &output->vblank_overrun_count);
		trace_vblank_overrun(output, periods - 1,
				     ktime_to_ns(output->vblank_period));
	}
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

int hermes_kms_enable_vblank(struct drm_crtc *crtc)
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

void hermes_kms_disable_vblank(struct drm_crtc *crtc)
{
	struct hermes_kms_output *output = crtc_to_hermes_kms_output(crtc);

	WRITE_ONCE(output->vblank_timer_enabled, false);
	hrtimer_try_to_cancel(&output->vblank_timer);
}
#endif
