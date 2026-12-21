/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Damage regions: a bounded list of rectangles per frame, and a bounded
 * history of them by frame sequence.
 *
 * One bounding rectangle covers everything between two small changes in
 * opposite corners of the screen. A short list keeps them apart. The list has
 * a fixed size, so rectangles are merged as they arrive: at no cost while one
 * rectangle covers two in no more area than they have, and at the least cost
 * found once the list is full. Merging only ever adds pixels, so whatever was
 * damaged stays covered.
 *
 * Kept free of kernel-only constructs, like hermes_kms_edid.h, so that a host
 * test (tests/damage-regions.c, wired into "make check") exercises the code
 * the module compiles.
 */

#ifndef HERMES_KMS_DAMAGE_H
#define HERMES_KMS_DAMAGE_H

#ifdef __KERNEL__
#include <linux/minmax.h>
#include <linux/string.h>
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif

/* The UAPI's HERMES_KMS_MAX_DAMAGE_RECTS; the driver asserts they agree. */
#define HERMES_KMS_DAMAGE_RECTS 16
/* How many frames a consumer may fall behind and still get regions. */
#define HERMES_KMS_DAMAGE_HISTORY 16

/* Half-open, in framebuffer pixels, which never exceed 16 bits. */
struct hermes_kms_damage_rect {
	u16 x1, y1, x2, y2;
};

struct hermes_kms_damage {
	/* False when the compositor gave no usable damage: the whole frame. */
	bool valid;
	u32 count;
	struct hermes_kms_damage_rect rect[HERMES_KMS_DAMAGE_RECTS];
};

/*
 * The damage of the last frames, each stored under its sequence. floor is the
 * oldest sequence that may be asked for: it moves past everything published
 * before the output last went dark, so one session never learns what changed
 * in the session before it.
 */
struct hermes_kms_damage_history {
	u64 floor;
	u64 sequence[HERMES_KMS_DAMAGE_HISTORY];
	struct hermes_kms_damage frame[HERMES_KMS_DAMAGE_HISTORY];
};

static inline u64
hermes_kms_damage_area(const struct hermes_kms_damage_rect *rect)
{
	return (u64)(rect->x2 - rect->x1) * (u32)(rect->y2 - rect->y1);
}

static inline struct hermes_kms_damage_rect
hermes_kms_damage_union(const struct hermes_kms_damage_rect *a,
			const struct hermes_kms_damage_rect *b)
{
	struct hermes_kms_damage_rect both = {
		.x1 = min(a->x1, b->x1),
		.y1 = min(a->y1, b->y1),
		.x2 = max(a->x2, b->x2),
		.y2 = max(a->y2, b->y2),
	};

	return both;
}

/*
 * Add @rect to the list. A merged rectangle can in turn absorb others, so it
 * goes back in as the new one. Each round trip takes one rectangle out of the
 * list, which bounds the loop.
 */
static inline void hermes_kms_damage_add(struct hermes_kms_damage *damage,
					 struct hermes_kms_damage_rect rect)
{
	if (rect.x1 >= rect.x2 || rect.y1 >= rect.y2)
		return;

	for (;;) {
		struct hermes_kms_damage_rect both, best_union = rect;
		u64 best_cost = ~0ULL;
		u32 best = 0;
		u32 i;

		for (i = 0; i < damage->count; i++) {
			u64 apart, joined, cost;

			both = hermes_kms_damage_union(&damage->rect[i], &rect);
			apart = hermes_kms_damage_area(&damage->rect[i]) +
				hermes_kms_damage_area(&rect);
			joined = hermes_kms_damage_area(&both);
			cost = joined > apart ? joined - apart : 0;
			if (cost >= best_cost)
				continue;
			best_cost = cost;
			best = i;
			best_union = both;
			if (!cost)
				break;
		}
		if (best_cost && damage->count < HERMES_KMS_DAMAGE_RECTS) {
			damage->rect[damage->count++] = rect;
			return;
		}
		damage->rect[best] = damage->rect[--damage->count];
		rect = best_union;
	}
}

/* Forget every frame before @floor, the next sequence to be published. */
static inline void
hermes_kms_damage_forget(struct hermes_kms_damage_history *history, u64 floor)
{
	memset(history, 0, sizeof(*history));
	history->floor = floor;
}

static inline void
hermes_kms_damage_record(struct hermes_kms_damage_history *history,
			 u64 sequence, const struct hermes_kms_damage *damage)
{
	u32 slot = sequence % HERMES_KMS_DAMAGE_HISTORY;

	history->sequence[slot] = sequence;
	if (damage)
		history->frame[slot] = *damage;
	else
		history->frame[slot].valid = false;
}

/*
 * What changed after frame @after up to and including frame @sequence. The
 * result is invalid, meaning the whole frame, when the history no longer has
 * one of the frames or one of them came without damage.
 */
static inline void
hermes_kms_damage_since(const struct hermes_kms_damage_history *history,
			u64 after, u64 sequence, struct hermes_kms_damage *out)
{
	u64 frame;
	u32 i;

	memset(out, 0, sizeof(*out));
	if (after < history->floor || sequence < after ||
	    sequence - after > HERMES_KMS_DAMAGE_HISTORY)
		return;

	for (frame = after + 1; frame <= sequence; frame++) {
		u32 slot = frame % HERMES_KMS_DAMAGE_HISTORY;
		const struct hermes_kms_damage *damage = &history->frame[slot];

		if (history->sequence[slot] != frame || !damage->valid) {
			memset(out, 0, sizeof(*out));
			return;
		}
		if (frame == after + 1) {
			*out = *damage;
			continue;
		}
		for (i = 0; i < damage->count; i++)
			hermes_kms_damage_add(out, damage->rect[i]);
	}
	out->valid = true;
}

#endif /* HERMES_KMS_DAMAGE_H */
