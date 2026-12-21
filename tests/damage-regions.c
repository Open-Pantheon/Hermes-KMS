// SPDX-License-Identifier: GPL-2.0
/*
 * Host test for the damage region list and its history, the code the module
 * compiles from kernel/hermes-kms/hermes_kms_damage.h.
 *
 * A small screen is kept as a bitmap next to the list. Whatever goes in must
 * stay covered, nothing outside the bounding box of the input may appear, and
 * a history query must cover exactly the frames it was asked about.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "../kernel/hermes-kms/hermes_kms_damage.h"

#define SCREEN 96

typedef unsigned char bitmap[SCREEN][SCREEN];

/* Deterministic, so a failure can be repeated. */
static u32 seed = 1;

static u32 random_below(u32 limit)
{
	seed = seed * 1103515245u + 12345u;
	return (seed >> 16) % limit;
}

static struct hermes_kms_damage_rect rect(u32 x1, u32 y1, u32 x2, u32 y2)
{
	return (struct hermes_kms_damage_rect){ (u16)x1, (u16)y1, (u16)x2, (u16)y2 };
}

static struct hermes_kms_damage_rect random_rect(u32 largest)
{
	u32 w = 1 + random_below(largest), h = 1 + random_below(largest);
	u32 x = random_below(SCREEN - w + 1), y = random_below(SCREEN - h + 1);

	return rect(x, y, x + w, y + h);
}

static void paint(bitmap map, const struct hermes_kms_damage_rect *r)
{
	for (u32 y = r->y1; y < r->y2; y++)
		for (u32 x = r->x1; x < r->x2; x++)
			map[y][x] = 1;
}

static u32 painted(bitmap map)
{
	u32 n = 0;

	for (u32 y = 0; y < SCREEN; y++)
		for (u32 x = 0; x < SCREEN; x++)
			n += map[y][x];
	return n;
}

/* Paint @damage into @map and check that its rectangles are well formed. */
static void paint_damage(bitmap map, const struct hermes_kms_damage *damage)
{
	assert(damage->count <= HERMES_KMS_DAMAGE_RECTS);
	for (u32 i = 0; i < damage->count; i++) {
		const struct hermes_kms_damage_rect *r = &damage->rect[i];

		assert(r->x1 < r->x2 && r->y1 < r->y2);
		assert(r->x2 <= SCREEN && r->y2 <= SCREEN);
		paint(map, r);
	}
}

static void assert_covers(bitmap have, bitmap want)
{
	for (u32 y = 0; y < SCREEN; y++)
		for (u32 x = 0; x < SCREEN; x++)
			assert(have[y][x] || !want[y][x]);
}

static void test_merging(void)
{
	struct hermes_kms_damage damage = { .valid = true };

	/* An empty rectangle is no damage. */
	hermes_kms_damage_add(&damage, rect(5, 5, 5, 9));
	hermes_kms_damage_add(&damage, rect(5, 9, 9, 9));
	assert(damage.count == 0);

	/* Opposite corners stay apart: this is what the list is for. */
	hermes_kms_damage_add(&damage, rect(0, 0, 10, 10));
	hermes_kms_damage_add(&damage, rect(80, 80, 90, 90));
	assert(damage.count == 2);

	/* A repeat and a contained rectangle add nothing. */
	hermes_kms_damage_add(&damage, rect(0, 0, 10, 10));
	hermes_kms_damage_add(&damage, rect(82, 82, 84, 84));
	assert(damage.count == 2);

	/* Two neighbours sharing an edge are one rectangle. */
	hermes_kms_damage_add(&damage, rect(10, 0, 20, 10));
	assert(damage.count == 2);

	/* A rectangle that closes the gap joins both sides of it. */
	damage.count = 0;
	hermes_kms_damage_add(&damage, rect(0, 0, 10, 10));
	hermes_kms_damage_add(&damage, rect(20, 0, 30, 10));
	assert(damage.count == 2);
	hermes_kms_damage_add(&damage, rect(10, 0, 20, 10));
	assert(damage.count == 1);
	assert(damage.rect[0].x1 == 0 && damage.rect[0].x2 == 30);

	/* The largest framebuffer does not overflow an area. */
	damage.count = 0;
	hermes_kms_damage_add(&damage, rect(0, 0, 65535, 65535));
	hermes_kms_damage_add(&damage, rect(1, 1, 65535, 65535));
	assert(damage.count == 1);
	assert(hermes_kms_damage_area(&damage.rect[0]) == 65535ULL * 65535ULL);
}

static void test_random_lists(void)
{
	for (u32 round = 0; round < 5000; round++) {
		struct hermes_kms_damage damage = { .valid = true };
		struct hermes_kms_damage_rect box = rect(SCREEN, SCREEN, 0, 0);
		u32 n = 1 + random_below(60), largest = 1 + random_below(40);
		bitmap want = { { 0 } }, have = { { 0 } };

		for (u32 i = 0; i < n; i++) {
			struct hermes_kms_damage_rect r = random_rect(largest);

			paint(want, &r);
			box = hermes_kms_damage_union(&box, &r);
			hermes_kms_damage_add(&damage, r);
		}
		assert(damage.count);
		paint_damage(have, &damage);
		assert_covers(have, want);
		/* Never worse than the one rectangle it replaces. */
		assert(painted(have) <= hermes_kms_damage_area(&box));
		for (u32 i = 0; i < damage.count; i++) {
			struct hermes_kms_damage_rect in =
				hermes_kms_damage_union(&box, &damage.rect[i]);

			assert(!memcmp(&in, &box, sizeof(in)));
		}
	}
}

static void test_history(void)
{
	static struct hermes_kms_damage_history history;
	enum { FRAMES = 1000, KEPT = HERMES_KMS_DAMAGE_HISTORY };
	static bitmap changed[FRAMES + 1];
	static bool usable[FRAMES + 1];
	struct hermes_kms_damage out;
	u64 floor = 0;

	/* Nothing published yet: only "since now" has an answer. */
	hermes_kms_damage_since(&history, 0, 0, &out);
	assert(out.valid && !out.count);
	hermes_kms_damage_since(&history, 0, 1, &out);
	assert(!out.valid && !out.count);

	for (u64 frame = 1; frame <= FRAMES; frame++) {
		struct hermes_kms_damage damage = { .valid = true };
		u32 n = 1 + random_below(6);

		usable[frame] = random_below(40) != 0;
		for (u32 i = 0; i < n; i++) {
			struct hermes_kms_damage_rect r = random_rect(12);

			paint(changed[frame], &r);
			hermes_kms_damage_add(&damage, r);
		}
		/* The output goes dark now and then, and another session begins. */
		if (!random_below(100)) {
			hermes_kms_damage_forget(&history, frame + 1);
			floor = frame + 1;
			usable[frame] = false;
		} else {
			hermes_kms_damage_record(&history, frame,
						 usable[frame] ? &damage : NULL);
		}

		for (u32 back = 0; back <= KEPT + 2 && back <= frame; back++) {
			bitmap want = { { 0 } }, have = { { 0 } };
			u64 after = frame - back;
			bool expect = after >= floor && back <= KEPT;

			for (u64 f = after + 1; f <= frame; f++) {
				expect = expect && usable[f];
				for (u32 y = 0; y < SCREEN; y++)
					for (u32 x = 0; x < SCREEN; x++)
						want[y][x] |= changed[f][y][x];
			}
			hermes_kms_damage_since(&history, after, frame, &out);
			assert(out.valid == expect);
			if (!expect) {
				assert(!out.count);
				continue;
			}
			assert(!!out.count == !!back);
			paint_damage(have, &out);
			assert_covers(have, want);
		}
		/* A frame that does not exist yet, and a backwards range. */
		hermes_kms_damage_since(&history, frame, frame + 1, &out);
		assert(!out.valid);
		hermes_kms_damage_since(&history, frame, frame - 1, &out);
		assert(!out.valid);
	}
}

int main(void)
{
	test_merging();
	test_random_lists();
	test_history();
	return 0;
}
