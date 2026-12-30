// SPDX-License-Identifier: GPL-2.0
/*
 * Damage regions: reading the compositor's FB_DAMAGE_CLIPS at a commit, and
 * GET_DAMAGE, which tells a consumer what changed since the frame it last
 * read. hermes_kms_damage.h holds the list and history they work on.
 */

#include "hermes_kms_drv.h"

/*
 * Clips a commit is read rectangle by rectangle up to. The property has no
 * limit of its own, and merging costs more per clip than a bounding box does.
 */
#define HERMES_KMS_MAX_DAMAGE_CLIPS 256

static_assert(HERMES_KMS_DAMAGE_RECTS == HERMES_KMS_MAX_DAMAGE_RECTS);
static_assert(HERMES_KMS_DAMAGE_HISTORY == HERMES_KMS_DAMAGE_FRAMES);
static_assert(HERMES_KMS_LIMIT_MAX_DIMENSION <= U16_MAX);

static void hermes_kms_add_clip(struct hermes_kms_damage *damage,
				const struct drm_rect *clip)
{
	struct hermes_kms_damage_rect rect = {
		.x1 = clamp(clip->x1, 0, U16_MAX),
		.y1 = clamp(clip->y1, 0, U16_MAX),
		.x2 = clamp(clip->x2, 0, U16_MAX),
		.y2 = clamp(clip->y2, 0, U16_MAX),
	};

	hermes_kms_damage_add(damage, rect);
}

/*
 * What the commit changed on the primary plane. Left invalid, meaning the
 * whole frame, when the compositor's clips miss the plane altogether.
 */
void hermes_kms_collect_damage(const struct drm_plane_state *old_state,
			       struct drm_plane_state *new_state,
			       struct hermes_kms_damage *damage)
{
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect clip;

	damage->count = 0;
	drm_atomic_helper_damage_iter_init(&iter, old_state, new_state);
	if (iter.num_clips > HERMES_KMS_MAX_DAMAGE_CLIPS) {
		if (drm_atomic_helper_damage_merged(old_state, new_state, &clip))
			hermes_kms_add_clip(damage, &clip);
	} else {
		drm_atomic_for_each_plane_damage(&iter, &clip)
			hermes_kms_add_clip(damage, &clip);
	}
	damage->valid = damage->count > 0;
}

int hermes_kms_ioctl_get_damage(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct drm_hermes_kms_get_damage *request = data;
	struct hermes_kms_file *context;
	struct hermes_kms_output *output;
	struct hermes_kms_damage damage;
	unsigned int i;
	int ret;

	if (request->sequence < request->after_sequence || request->flags ||
	    request->rect_count ||
	    memchr_inv(request->rects, 0, sizeof(request->rects)) ||
	    memchr_inv(request->reserved, 0, sizeof(request->reserved)))
		return -EINVAL;

	ret = hermes_kms_lock_scoped_output(to_hermes_kms(drm), file,
					    &context, &output);
	if (ret)
		return ret;
	if (request->sequence > atomic64_read(&output->frame_sequence))
		ret = -EINVAL;
	else
		hermes_kms_damage_since(output->damage_history,
					request->after_sequence,
					request->sequence, &damage);
	hermes_kms_unlock_scoped_output(context, output);
	if (ret || !damage.valid)
		return ret;

	request->flags = HERMES_KMS_DAMAGE_VALID;
	request->rect_count = damage.count;
	for (i = 0; i < damage.count; i++) {
		request->rects[i].x1 = damage.rect[i].x1;
		request->rects[i].y1 = damage.rect[i].y1;
		request->rects[i].x2 = damage.rect[i].x2;
		request->rects[i].y2 = damage.rect[i].y2;
	}
	return 0;
}
