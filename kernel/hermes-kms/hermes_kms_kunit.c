// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests: the parts that need the kernel's own code around them, such as
 * its CVT generator, EDID parser, damage iterator and DMA-BUF export, or that a
 * guest test cannot reach through the UAPI.
 *
 * Built into the module only with HERMES_KMS_KUNIT=1, and run when it loads.
 * scripts/vm-kunit-test.sh does both. What compiles on the host is tested there
 * instead: tests/edid.c, tests/damage-regions.c, tests/mode-parser.c.
 */

#include <kunit/test.h>

#include "hermes_kms_drv.h"
#include "hermes_kms_formats.h"

struct hermes_kms_test_card {
	struct platform_device *pdev;
	int id;
};

static void hermes_kms_test_unplug(void *data)
{
	struct hermes_kms_test_card *card = data;

	platform_device_unregister(card->pdev);
	ida_free(&hermes_kms_device_ida, card->id);
}

/* A connected one-output card with this configuration, gone after the test. */
static struct hermes_kms_device *
hermes_kms_test_plug(struct kunit *test,
		     const struct hermes_kms_display_config *display)
{
	struct hermes_kms_device_config config = {
		.outputs = 1,
		.role = HERMES_KMS_DEVICE_ROLE_GENERAL,
		.display = *display,
	};
	struct hermes_kms_test_card *card;

	config.display.initial_enabled = true;
	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, card);
	card->id = ida_alloc_max(&hermes_kms_device_ida, 255, GFP_KERNEL);
	KUNIT_ASSERT_GE(test, card->id, 0);
	card->pdev = platform_device_register_data(NULL, HERMES_KMS_DRIVER_NAME,
						   card->id, &config,
						   sizeof(config));
	if (IS_ERR(card->pdev))
		ida_free(&hermes_kms_device_ida, card->id);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card->pdev);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, hermes_kms_test_unplug,
						  card));
	KUNIT_ASSERT_NOT_NULL(test, card->pdev->dev.driver);

	return platform_get_drvdata(card->pdev);
}

static struct hermes_kms_device *hermes_kms_test_plug_default(struct kunit *test)
{
	struct hermes_kms_display_config display;

	hermes_kms_default_display_config(&display, true);
	return hermes_kms_test_plug(test, &display);
}

/* ------------------------------------------------------------------------- */
/* Modes                                                                       */
/* ------------------------------------------------------------------------- */

struct hermes_kms_test_mode {
	u32 width, height, millihz;
};

static const struct hermes_kms_test_mode hermes_kms_test_modes[] = {
	{ 1920, 1080, 60000 },
	{ 1920, 1080, 59940 },
	{ 1920, 1080, 23976 },
	{ 1920, 1080, 144000 },
	{ 2560, 1440, 165000 },
	{ 3840, 2160, 119880 },
	{ 7680, 4320, 60000 },
	{ 640, 480, 240000 },
	/* Widths CVT rounds down to a multiple of eight. */
	{ 854, 480, 60000 },
	{ 1366, 768, 60000 },
	{ 2772, 1280, 120000 },
	{ 641, 481, 59940 },
};

static void hermes_kms_test_mode_desc(const struct hermes_kms_test_mode *mode,
				      char *desc)
{
	snprintf(desc, KUNIT_PARAM_DESC_SIZE, "%ux%u@%u mHz", mode->width,
		 mode->height, mode->millihz);
}

KUNIT_ARRAY_PARAM(hermes_kms_test_mode, hermes_kms_test_modes,
		  hermes_kms_test_mode_desc);

/* The size is exact, and the refresh as near as a clock in kHz can get. */
static void hermes_kms_test_exact_mode(struct kunit *test)
{
	const struct hermes_kms_test_mode *want = test->param_value;
	struct hermes_kms_device *hdev = hermes_kms_test_plug_default(test);
	struct drm_display_mode *mode;
	u32 got, error;

	mode = hermes_kms_exact_cvt_mode(&hdev->drm, want->width, want->height,
					 want->millihz);
	KUNIT_ASSERT_NOT_NULL(test, mode);
	got = hermes_kms_mode_millihz(mode);
	/* Half a kHz spread over a frame's pixels, and rounding to 1 mHz. */
	error = DIV_ROUND_UP(500000, (u32)mode->htotal * mode->vtotal) + 1;

	KUNIT_EXPECT_EQ(test, mode->hdisplay, want->width);
	KUNIT_EXPECT_EQ(test, mode->vdisplay, want->height);
	KUNIT_EXPECT_LE(test, abs_diff(got, want->millihz), error);
	KUNIT_EXPECT_LT(test, mode->hdisplay, mode->hsync_start);
	KUNIT_EXPECT_LT(test, mode->hsync_start, mode->hsync_end);
	KUNIT_EXPECT_LT(test, mode->hsync_end, mode->htotal);
	KUNIT_EXPECT_LT(test, mode->vdisplay, mode->vsync_start);
	KUNIT_EXPECT_LT(test, mode->vsync_start, mode->vsync_end);
	KUNIT_EXPECT_LT(test, mode->vsync_end, mode->vtotal);
	drm_mode_destroy(&hdev->drm, mode);
}

static void hermes_kms_test_mode_millihz(struct kunit *test)
{
	struct drm_display_mode mode = {
		.clock = 148500, .htotal = 2200, .vtotal = 1125,
	};

	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 60000);
	mode.flags = DRM_MODE_FLAG_INTERLACE;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 120000);
	mode.flags = DRM_MODE_FLAG_DBLSCAN;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 30000);
	mode.flags = 0;
	mode.vscan = 3;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 20000);
	mode.vscan = 0;
	mode.clock = 148352;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 59940);
	mode.clock = 0;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 0);
	mode.clock = 148500;
	mode.vtotal = 0;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), 0);
	/* The highest clock over the fewest pixels is more than 32 bits hold. */
	mode.clock = INT_MAX;
	mode.htotal = mode.vtotal = 1;
	KUNIT_EXPECT_EQ(test, hermes_kms_mode_millihz(&mode), U32_MAX);
}

/* Timings that DRM's own arithmetic overflows on, or that nothing asks for. */
static void hermes_kms_test_mode_overflow(struct kunit *test)
{
	static const struct {
		const char *name;
		int clock;
		u16 htotal, vtotal, vscan;
		u32 flags;
		enum drm_mode_status status;
	} modes[] = {
		{ "60 Hz", 148500, 2200, 1125, 0, 0, MODE_OK },
		{ "one scan", 148500, 2200, 1125, 1, 0, MODE_OK },
		{ "0.5 Hz", 1238, 2200, 1125, 0, 0, MODE_OK },
		{ "0.4 Hz", 990, 2200, 1125, 0, 0, MODE_CLOCK_LOW },
		{ "highest clock", INT_MAX, 2200, 1125, 0, 0, MODE_CLOCK_HIGH },
		/* drm_mode_vrefresh() says 0, and the 16-bit line count is 1. */
		{ "line count", INT_MAX, 2200, 1125, 3437, 0, MODE_NO_VSCAN },
		{ "pixel count", 257000000, 65535, 65535, 0, 0, MODE_BAD },
		{ "interlaced", 74250, 2200, 1125, 0, DRM_MODE_FLAG_INTERLACE,
		  MODE_NO_INTERLACE },
		{ "double-scanned", 297000, 2200, 1125, 0, DRM_MODE_FLAG_DBLSCAN,
		  MODE_NO_DBLESCAN },
	};
	const struct hermes_kms_display_config display = {
		.min_width = 640, .min_height = 480,
		.max_width = 2560, .max_height = 1440, .max_refresh_hz = 144,
	};
	unsigned int i;

	KUNIT_EXPECT_EQ(test, (u16)(1125 * 3437), 1);
	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		struct drm_display_mode mode = {
			.hdisplay = 1920, .vdisplay = 1080, .clock = modes[i].clock,
			.htotal = modes[i].htotal, .vtotal = modes[i].vtotal,
			.vscan = modes[i].vscan, .flags = modes[i].flags,
		};

		KUNIT_EXPECT_EQ_MSG(test, hermes_kms_plane_mode_valid(&display, &mode),
				    modes[i].status, "%s", modes[i].name);
	}
}

/* SET_OUTPUT and the atomic check agree on every edge of the range. */
static void hermes_kms_test_mode_range(struct kunit *test)
{
	static const struct {
		u32 width, height, hz;
		enum drm_mode_status status;
	} edges[] = {
		{ 640, 480, 60, MODE_OK },
		{ 2560, 1440, 144, MODE_OK },
		{ 639, 480, 60, MODE_BAD },
		{ 640, 479, 60, MODE_BAD },
		{ 2561, 1440, 60, MODE_VIRTUAL_X },
		{ 2560, 1441, 60, MODE_VIRTUAL_X },
		{ 2560, 1440, 145, MODE_CLOCK_HIGH },
	};
	const struct hermes_kms_display_config display = {
		.min_width = 640, .min_height = 480,
		.max_width = 2560, .max_height = 1440, .max_refresh_hz = 144,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(edges); i++) {
		/* 1000 pixels a line and 1000 lines: the clock is the rate. */
		struct drm_display_mode mode = {
			.hdisplay = edges[i].width, .vdisplay = edges[i].height,
			.htotal = 1000, .vtotal = 1000,
			.clock = edges[i].hz * 1000,
		};

		KUNIT_EXPECT_EQ_MSG(test, hermes_kms_plane_mode_valid(&display, &mode),
				    edges[i].status, "%ux%u@%u", edges[i].width,
				    edges[i].height, edges[i].hz);
		KUNIT_EXPECT_EQ_MSG(test,
				    hermes_kms_valid_requested_mode(&display,
								    edges[i].width,
								    edges[i].height,
								    edges[i].hz * 1000),
				    edges[i].status == MODE_OK, "%ux%u@%u",
				    edges[i].width, edges[i].height, edges[i].hz);
	}
	KUNIT_EXPECT_FALSE(test, hermes_kms_valid_requested_mode(&display, 640, 480, 999));
	KUNIT_EXPECT_TRUE(test, hermes_kms_valid_requested_mode(&display, 640, 480, 1000));
	KUNIT_EXPECT_FALSE(test, hermes_kms_valid_requested_mode(&display, 640, 480, 144001));
	KUNIT_EXPECT_FALSE(test, hermes_kms_valid_requested_mode(&display, 640, 480, U64_MAX));
}

/* ------------------------------------------------------------------------- */
/* What the kernel's EDID parser and mode probe make of a card                 */
/* ------------------------------------------------------------------------- */

struct hermes_kms_test_display {
	const char *name;
	u32 width, height, hz;
	u32 min_width, min_height, max_width, max_height, max_hz;
	u32 width_mm, height_mm;
	bool hdr;
	/* What the monitor should look like. */
	u32 blocks, bpc;
};

static const struct hermes_kms_test_display hermes_kms_test_displays[] = {
	{ "1080p HDR", 1920, 1080, 60, 640, 480, 7680, 4320, 240, 0, 0, true, 2, 10 },
	{ "1080p SDR", 1920, 1080, 60, 640, 480, 7680, 4320, 240, 0, 0, false, 1, 8 },
	{ "1440p144", 2560, 1440, 144, 640, 480, 2560, 1440, 144, 600, 340, true, 2, 10 },
	{ "phone", 2772, 1280, 120, 640, 480, 4096, 2160, 120, 150, 70, true, 2, 10 },
	{ "720p only", 1280, 720, 60, 1280, 720, 1280, 720, 60, 0, 0, false, 1, 8 },
	/* HDR needs 640x480 in the range, so these become SDR monitors. */
	{ "no baseline", 1280, 720, 60, 1280, 720, 1920, 1080, 60, 0, 0, true, 1, 8 },
	{ "slow", 1920, 1080, 50, 640, 480, 1920, 1080, 50, 0, 0, true, 1, 8 },
};

static void hermes_kms_test_display_desc(const struct hermes_kms_test_display *display,
					 char *desc)
{
	strscpy(desc, display->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(hermes_kms_test_display, hermes_kms_test_displays,
		  hermes_kms_test_display_desc);

static void hermes_kms_test_probe(struct hermes_kms_output *output)
{
	hermes_kms_reprobe_modes(output);
}

/* Exactly one preferred mode, and none outside the card's range. */
static void hermes_kms_test_expect_modes(struct kunit *test,
					 struct hermes_kms_output *output,
					 u32 width, u32 height, u32 hz)
{
	const struct hermes_kms_display_config *display = &output->hdev->display;
	struct drm_device *drm = &output->hdev->drm;
	struct drm_display_mode *mode;
	unsigned int preferred = 0, count = 0;

	mutex_lock(&drm->mode_config.mutex);
	list_for_each_entry(mode, &output->connector.modes, head) {
		count++;
		KUNIT_EXPECT_EQ_MSG(test, hermes_kms_plane_mode_valid(display, mode),
				    MODE_OK, DRM_MODE_FMT, DRM_MODE_ARG(mode));
		if (!(mode->type & DRM_MODE_TYPE_PREFERRED))
			continue;
		preferred++;
		KUNIT_EXPECT_EQ(test, mode->hdisplay, width);
		KUNIT_EXPECT_EQ(test, mode->vdisplay, height);
		KUNIT_EXPECT_EQ(test, drm_mode_vrefresh(mode), hz);
	}
	mutex_unlock(&drm->mode_config.mutex);
	KUNIT_EXPECT_GT(test, count, 0);
	KUNIT_EXPECT_EQ(test, preferred, 1);
}

static void hermes_kms_test_monitor(struct kunit *test)
{
	const struct hermes_kms_test_display *want = test->param_value;
	struct hermes_kms_display_config display;
	const struct drm_property_blob *blob;
	struct hermes_kms_output *output;
	struct drm_connector *connector;

	hermes_kms_default_display_config(&display, true);
	display.initial_width = want->width;
	display.initial_height = want->height;
	display.initial_refresh_hz = want->hz;
	display.min_width = want->min_width;
	display.min_height = want->min_height;
	display.max_width = want->max_width;
	display.max_height = want->max_height;
	display.max_refresh_hz = want->max_hz;
	display.physical_width_mm = want->width_mm;
	display.physical_height_mm = want->height_mm;
	display.color_depth = 0;
	display.hdr_enable = want->hdr;

	output = &hermes_kms_test_plug(test, &display)->outputs[0];
	connector = &output->connector;
	hermes_kms_test_probe(output);

	hermes_kms_test_expect_modes(test, output, want->width, want->height,
				     want->hz);
	KUNIT_EXPECT_EQ(test, connector->status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, connector->display_info.bpc, want->bpc);
	KUNIT_EXPECT_EQ(test, connector->display_info.width_mm, want->width_mm);
	KUNIT_EXPECT_EQ(test, connector->display_info.height_mm, want->height_mm);

	/* What userspace reads is what the driver built. */
	blob = connector->edid_blob_ptr;
	KUNIT_ASSERT_NOT_NULL(test, blob);
	KUNIT_ASSERT_EQ(test, blob->length, want->blocks * HERMES_KMS_EDID_SIZE);
	KUNIT_EXPECT_MEMEQ(test, blob->data, output->edid, blob->length);

	/* Connected SDR-only, the same card is an SDR monitor. */
	WRITE_ONCE(output->sdr_only, true);
	hermes_kms_test_probe(output);
	blob = connector->edid_blob_ptr;
	KUNIT_ASSERT_NOT_NULL(test, blob);
	KUNIT_EXPECT_EQ(test, blob->length, HERMES_KMS_EDID_SIZE);
	hermes_kms_test_expect_modes(test, output, want->width, want->height,
				     want->hz);
}

/* A mode asked for with SET_OUTPUT takes over as the only preferred one. */
static void hermes_kms_test_requested_mode(struct kunit *test)
{
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];

	mutex_lock(&output->state_lock);
	output->requested_width = 854;
	output->requested_height = 480;
	output->requested_refresh_millihz = 59940;
	mutex_unlock(&output->state_lock);
	hermes_kms_test_probe(output);
	hermes_kms_test_expect_modes(test, output, 854, 480, 60);
}

/* The connector's EDID says what the output's luminance is, and only that changes. */
static void hermes_kms_test_luminance(struct kunit *test)
{
	static const struct hermes_kms_hdr_luminance phone = { 1000, 500, 5 };
	static const u8 codes[] = { 138, 106, 2 };
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct drm_connector *connector = &output->connector;
	const u8 *cta;
	u8 before[sizeof(output->edid)];

	memcpy(before, output->edid, sizeof(before));
	mutex_lock(&output->state_lock);
	output->hdr_luminance = phone;
	mutex_unlock(&output->state_lock);
	hermes_kms_test_probe(output);

	KUNIT_ASSERT_NOT_NULL(test, connector->edid_blob_ptr);
	KUNIT_ASSERT_EQ(test, connector->edid_blob_ptr->length, sizeof(output->edid));
	cta = (const u8 *)connector->edid_blob_ptr->data + HERMES_KMS_EDID_SIZE;
	KUNIT_EXPECT_MEMEQ(test, connector->edid_blob_ptr->data, before,
			   HERMES_KMS_EDID_SIZE);
	KUNIT_EXPECT_EQ(test, cta[10], 0xe6);
	KUNIT_EXPECT_MEMEQ(test, &cta[14], codes, sizeof(codes));
	/* The card's own EDID is left for the next session. */
	KUNIT_EXPECT_MEMEQ(test, output->edid, before, sizeof(before));
}

#if IS_ENABLED(CONFIG_CONFIGFS_FS)
/*
 * A configfs card's EDID serial comes from its name. Compositors remember
 * monitors by it, so these values may never change.
 */
static void hermes_kms_test_serial(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, hermes_kms_serial_from_name(""), 18652623);
	KUNIT_EXPECT_EQ(test, hermes_kms_serial_from_name("a"), 1678518582);
	KUNIT_EXPECT_EQ(test, hermes_kms_serial_from_name("gaming"), 2070437105);
	KUNIT_EXPECT_EQ(test, hermes_kms_serial_from_name("recorder-1"), 1490598826);
}
#endif

static struct kunit_case hermes_kms_mode_cases[] = {
	KUNIT_CASE_PARAM(hermes_kms_test_exact_mode, hermes_kms_test_mode_gen_params),
	KUNIT_CASE(hermes_kms_test_mode_millihz),
	KUNIT_CASE(hermes_kms_test_mode_overflow),
	KUNIT_CASE(hermes_kms_test_mode_range),
	KUNIT_CASE_PARAM(hermes_kms_test_monitor, hermes_kms_test_display_gen_params),
	KUNIT_CASE(hermes_kms_test_requested_mode),
	KUNIT_CASE(hermes_kms_test_luminance),
#if IS_ENABLED(CONFIG_CONFIGFS_FS)
	KUNIT_CASE(hermes_kms_test_serial),
#endif
	{ }
};

static struct kunit_suite hermes_kms_mode_suite = {
	.name = "hermes_kms_mode",
	.test_cases = hermes_kms_mode_cases,
};

/* ------------------------------------------------------------------------- */
/* Damage, as read from a commit's plane states                                */
/* ------------------------------------------------------------------------- */

struct hermes_kms_test_planes {
	struct drm_framebuffer fb;
	struct drm_plane_state old, new;
};

static void hermes_kms_test_put_blob(void *blob)
{
	drm_property_blob_put(blob);
}

/* A visible 1920x1080 plane before and after a commit with these clips. */
static struct hermes_kms_test_planes *
hermes_kms_test_planes(struct kunit *test, struct hermes_kms_output *output,
		       const struct drm_mode_rect *clips, unsigned int count)
{
	struct hermes_kms_test_planes *planes;
	struct drm_property_blob *blob;
	struct drm_plane_state *state;

	planes = kunit_kzalloc(test, sizeof(*planes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, planes);
	planes->fb.width = 1920;
	planes->fb.height = 1080;
	state = &planes->new;
	state->plane = &output->primary;
	state->crtc = &output->crtc;
	state->fb = &planes->fb;
	state->visible = true;
	state->src_w = 1920 << 16;
	state->src_h = 1080 << 16;
	drm_rect_init(&state->src, 0, 0, 1920 << 16, 1080 << 16);
	drm_rect_init(&state->dst, 0, 0, 1920, 1080);
	planes->old = *state;
	if (!count)
		return planes;

	blob = drm_property_create_blob(&output->hdev->drm,
					count * sizeof(*clips), clips);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, blob);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, hermes_kms_test_put_blob,
						  blob));
	state->fb_damage_clips = blob;
	return planes;
}

static void hermes_kms_test_expect_rect(struct kunit *test,
					const struct hermes_kms_damage_rect *rect,
					u16 x1, u16 y1, u16 x2, u16 y2)
{
	KUNIT_EXPECT_EQ(test, rect->x1, x1);
	KUNIT_EXPECT_EQ(test, rect->y1, y1);
	KUNIT_EXPECT_EQ(test, rect->x2, x2);
	KUNIT_EXPECT_EQ(test, rect->y2, y2);
}

static void hermes_kms_test_clips(struct kunit *test)
{
	static const struct drm_mode_rect clips[] = {
		{ 0, 0, 100, 20 },
		{ 1800, 1000, 2500, 1200 },	/* runs off the plane */
		{ 3000, 0, 3100, 10 },		/* is not on it */
		{ 500, 500, 600, 510 },
	};
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct hermes_kms_test_planes *planes;
	struct hermes_kms_damage damage;

	planes = hermes_kms_test_planes(test, output, clips, ARRAY_SIZE(clips));
	hermes_kms_collect_damage(&planes->old, &planes->new, &damage);
	KUNIT_EXPECT_TRUE(test, damage.valid);
	KUNIT_ASSERT_EQ(test, damage.count, 3);
	hermes_kms_test_expect_rect(test, &damage.rect[0], 0, 0, 100, 20);
	hermes_kms_test_expect_rect(test, &damage.rect[1], 1800, 1000, 1920, 1080);
	hermes_kms_test_expect_rect(test, &damage.rect[2], 500, 500, 600, 510);

	/* Clips that miss the plane say nothing about what changed on it. */
	planes = hermes_kms_test_planes(test, output, &clips[2], 1);
	hermes_kms_collect_damage(&planes->old, &planes->new, &damage);
	KUNIT_EXPECT_FALSE(test, damage.valid);
}

/* No clips, or a plane that moved: everything changed. */
static void hermes_kms_test_whole_plane(struct kunit *test)
{
	static const struct drm_mode_rect clip = { 0, 0, 10, 10 };
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct hermes_kms_test_planes *planes;
	struct hermes_kms_damage damage;

	planes = hermes_kms_test_planes(test, output, NULL, 0);
	hermes_kms_collect_damage(&planes->old, &planes->new, &damage);
	KUNIT_ASSERT_EQ(test, damage.count, 1);
	hermes_kms_test_expect_rect(test, &damage.rect[0], 0, 0, 1920, 1080);

	planes = hermes_kms_test_planes(test, output, &clip, 1);
	planes->old.src_x = 1 << 16;
	drm_rect_translate(&planes->old.src, 1 << 16, 0);
	hermes_kms_collect_damage(&planes->old, &planes->new, &damage);
	KUNIT_ASSERT_EQ(test, damage.count, 1);
	hermes_kms_test_expect_rect(test, &damage.rect[0], 0, 0, 1920, 1080);
}

/* Past 256 clips the bounding box is cheaper than merging them. */
static void hermes_kms_test_many_clips(struct kunit *test)
{
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct hermes_kms_test_planes *planes;
	struct hermes_kms_damage damage;
	struct drm_mode_rect *clips;
	unsigned int count, i;

	clips = kunit_kcalloc(test, 257, sizeof(*clips), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clips);
	for (i = 0; i < 257; i++) {
		clips[i].x1 = 10 + (i % 16) * 100;
		clips[i].y1 = 20 + (i / 16) * 50;
		clips[i].x2 = clips[i].x1 + 4;
		clips[i].y2 = clips[i].y1 + 4;
	}
	for (count = 256; count <= 257; count++) {
		planes = hermes_kms_test_planes(test, output, clips, count);
		hermes_kms_collect_damage(&planes->old, &planes->new, &damage);
		KUNIT_EXPECT_TRUE(test, damage.valid);
		if (count == 256) {
			KUNIT_EXPECT_GT(test, damage.count, 1);
			KUNIT_EXPECT_LE(test, damage.count, HERMES_KMS_DAMAGE_RECTS);
			continue;
		}
		KUNIT_ASSERT_EQ(test, damage.count, 1);
		hermes_kms_test_expect_rect(test, &damage.rect[0], 10, 20,
					    1514, 824);
	}
}

static struct kunit_case hermes_kms_damage_cases[] = {
	KUNIT_CASE(hermes_kms_test_clips),
	KUNIT_CASE(hermes_kms_test_whole_plane),
	KUNIT_CASE(hermes_kms_test_many_clips),
	{ }
};

static struct kunit_suite hermes_kms_damage_suite = {
	.name = "hermes_kms_damage",
	.test_cases = hermes_kms_damage_cases,
};

/* ------------------------------------------------------------------------- */
/* Session tokens                                                              */
/* ------------------------------------------------------------------------- */

static bool hermes_kms_test_live(struct hermes_kms_output *output,
				 const struct hermes_kms_binding *binding)
{
	return hermes_kms_binding_live_locked(output, binding->session_id,
					      binding->authorization_generation,
					      binding->slot,
					      binding->token_generation);
}

/* Record a binding made now with the token in @slot, as BIND does. */
static struct hermes_kms_binding
hermes_kms_test_bind(struct hermes_kms_output *output, unsigned int slot)
{
	output->bound_count++;
	output->tokens[slot].bound_count++;
	return (struct hermes_kms_binding) {
		.output = output,
		.session_id = output->session_id,
		.authorization_generation =
			atomic64_read(&output->authorization_generation),
		.slot = slot,
		.token_generation = atomic64_read(&output->tokens[slot].generation),
	};
}

static void hermes_kms_test_tokens(struct kunit *test)
{
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct drm_file *owner = kunit_kzalloc(test, sizeof(*owner), GFP_KERNEL);
	static const u64 zero[2];
	struct hermes_kms_binding first, second, session;
	u64 old[2], near[2];
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, owner);
	mutex_lock(&output->state_lock);
	hermes_kms_start_session_locked(output, owner);
	for (i = 1; i < HERMES_KMS_TOKEN_SLOTS; i++) {
		hermes_kms_new_token_value(output->tokens[i].value);
		output->tokens[i].id = output->next_token_id++;
	}
	for (i = 0; i < HERMES_KMS_TOKEN_SLOTS; i++) {
		KUNIT_EXPECT_EQ(test, i,
				hermes_kms_match_token_locked(output, output->tokens[i].value));
		KUNIT_EXPECT_EQ(test, i,
				hermes_kms_token_slot_locked(output, output->tokens[i].id));
		/* One wrong bit, in either half, matches nothing. */
		memcpy(near, output->tokens[i].value, sizeof(near));
		near[i % 2] ^= BIT_ULL(i);
		KUNIT_EXPECT_EQ(test, -1, hermes_kms_match_token_locked(output, near));
	}
	KUNIT_EXPECT_EQ(test, -ENOENT,
			hermes_kms_token_slot_locked(output, output->next_token_id));

	/* Revoking one token leaves the others' consumers alone. */
	session = hermes_kms_test_bind(output, 0);
	first = hermes_kms_test_bind(output, 1);
	second = hermes_kms_test_bind(output, 2);
	hermes_kms_test_bind(output, 2);
	KUNIT_EXPECT_EQ(test, hermes_kms_revoke_slot_locked(output, 2), 2);
	KUNIT_EXPECT_EQ(test, output->bound_count, 2);
	KUNIT_EXPECT_TRUE(test, hermes_kms_test_live(output, &session));
	KUNIT_EXPECT_TRUE(test, hermes_kms_test_live(output, &first));
	KUNIT_EXPECT_FALSE(test, hermes_kms_test_live(output, &second));

	/* The slot's next token starts without them too. */
	memset(output->tokens[2].value, 0, sizeof(output->tokens[2].value));
	output->tokens[2].id = 0;
	KUNIT_EXPECT_EQ(test, -1, hermes_kms_match_token_locked(output, zero));
	hermes_kms_new_token_value(output->tokens[2].value);
	KUNIT_EXPECT_FALSE(test, hermes_kms_test_live(output, &second));

	/* A new session accepts nothing from the one before. */
	memcpy(old, output->tokens[0].value, sizeof(old));
	hermes_kms_clear_owner_locked(output);
	KUNIT_EXPECT_FALSE(test, hermes_kms_test_live(output, &session));
	KUNIT_EXPECT_EQ(test, -1, hermes_kms_match_token_locked(output, old));
	hermes_kms_start_session_locked(output, owner);
	KUNIT_EXPECT_EQ(test, output->bound_count, 0);
	KUNIT_EXPECT_FALSE(test, hermes_kms_test_live(output, &session));
	KUNIT_EXPECT_FALSE(test, hermes_kms_test_live(output, &first));
	KUNIT_EXPECT_EQ(test, -1, hermes_kms_match_token_locked(output, old));
	hermes_kms_clear_owner_locked(output);
	mutex_unlock(&output->state_lock);
}

/* Session 0 means none, so the counter must skip it when it wraps. */
static void hermes_kms_test_session_wrap(struct kunit *test)
{
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct drm_file *owner = kunit_kzalloc(test, sizeof(*owner), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, owner);
	mutex_lock(&output->state_lock);
	output->next_session_id = U64_MAX;
	hermes_kms_start_session_locked(output, owner);
	KUNIT_EXPECT_EQ(test, output->session_id, U64_MAX);
	hermes_kms_clear_owner_locked(output);
	hermes_kms_start_session_locked(output, owner);
	KUNIT_EXPECT_EQ(test, output->session_id, 1);
	hermes_kms_clear_owner_locked(output);
	mutex_unlock(&output->state_lock);
}

static struct kunit_case hermes_kms_session_cases[] = {
	KUNIT_CASE(hermes_kms_test_tokens),
	KUNIT_CASE(hermes_kms_test_session_wrap),
	{ }
};

static struct kunit_suite hermes_kms_session_suite = {
	.name = "hermes_kms_session",
	.test_cases = hermes_kms_session_cases,
};

/* ------------------------------------------------------------------------- */
/* The DMA-BUF export cache                                                    */
/* ------------------------------------------------------------------------- */

struct hermes_kms_test_buffer {
	struct drm_framebuffer fb;
	struct dma_buf *dmabuf;
	bool closed;
};

/* The DMA-BUF a consumer gets for this buffer, without keeping a reference. */
static struct dma_buf *hermes_kms_test_export(struct kunit *test,
					      struct hermes_kms_output *output,
					      struct hermes_kms_test_buffer *buffer)
{
	struct dma_buf *dmabuf;

	mutex_lock(&output->export_lock);
	dmabuf = hermes_kms_get_plane_dmabuf_locked(output, &output->frame_export_cache,
						    &buffer->fb, 0);
	mutex_unlock(&output->export_lock);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, dmabuf);
	if (!IS_ERR_OR_NULL(dmabuf))
		dma_buf_put(dmabuf);
	return dmabuf;
}

static bool hermes_kms_test_cached(struct hermes_kms_output *output,
				   const struct hermes_kms_test_buffer *buffer)
{
	unsigned int i;

	for (i = 0; i < HERMES_KMS_EXPORT_CACHE_SIZE; i++)
		if (output->frame_export_cache.entry[i].obj == buffer->fb.obj[0])
			return true;
	return false;
}

static void hermes_kms_test_export_cache(struct kunit *test)
{
	struct hermes_kms_output *output =
		&hermes_kms_test_plug_default(test)->outputs[0];
	struct drm_device *drm = &output->hdev->drm;
	struct hermes_kms_test_buffer *buffer;
	const unsigned int count = HERMES_KMS_EXPORT_CACHE_SIZE + 2;
	unsigned int i;

	buffer = kunit_kcalloc(test, count, sizeof(*buffer), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buffer);
	for (i = 0; i < count; i++) {
		struct drm_gem_shmem_object *shmem =
			drm_gem_shmem_create(drm, PAGE_SIZE);

		/* The objects of a failed test leak; the failure says why. */
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, shmem);
		buffer[i].fb.dev = drm;
		buffer[i].fb.format = drm_format_info(DRM_FORMAT_XRGB8888);
		buffer[i].fb.obj[0] = &shmem->base;
	}

	/* A compositor's buffers keep their DMA-BUFs while they fit. */
	for (i = 0; i < HERMES_KMS_EXPORT_CACHE_SIZE; i++)
		buffer[i].dmabuf = hermes_kms_test_export(test, output, &buffer[i]);
	for (i = 0; i < HERMES_KMS_EXPORT_CACHE_SIZE; i++)
		KUNIT_EXPECT_PTR_EQ(test, buffer[i].dmabuf,
				    hermes_kms_test_export(test, output, &buffer[i]));
	KUNIT_EXPECT_EQ(test, output->frame_export_cache.miss_count,
			HERMES_KMS_EXPORT_CACHE_SIZE);
	KUNIT_EXPECT_EQ(test, output->frame_export_cache.hit_count,
			HERMES_KMS_EXPORT_CACHE_SIZE);

	/* One more evicts the least recently used, which is now the second. */
	hermes_kms_test_export(test, output, &buffer[0]);
	hermes_kms_test_export(test, output, &buffer[count - 2]);
	KUNIT_EXPECT_TRUE(test, hermes_kms_test_cached(output, &buffer[0]));
	KUNIT_EXPECT_FALSE(test, hermes_kms_test_cached(output, &buffer[1]));

	/* A buffer the compositor has freed goes before any it still uses. */
	drm_gem_object_put(buffer[5].fb.obj[0]);
	buffer[5].closed = true;
	hermes_kms_test_export(test, output, &buffer[count - 1]);
	for (i = 0; i < count; i++)
		if (i != 1)
			KUNIT_EXPECT_EQ_MSG(test, hermes_kms_test_cached(output, &buffer[i]),
					    i != 5, "buffer %u", i);

	/* Dropping the cache leaves each object to its compositor alone. */
	mutex_lock(&output->export_lock);
	hermes_kms_drop_export_cache_locked(&output->frame_export_cache);
	mutex_unlock(&output->export_lock);
	/* The two extra buffers missed, the first one hit once more. */
	KUNIT_EXPECT_EQ(test, output->frame_export_cache.miss_count,
			HERMES_KMS_EXPORT_CACHE_SIZE + 2);
	KUNIT_EXPECT_EQ(test, output->frame_export_cache.hit_count,
			HERMES_KMS_EXPORT_CACHE_SIZE + 1);
	KUNIT_EXPECT_EQ(test, output->cursor_export_cache.miss_count, 0);
	/* A kthread's last fput() is finished by a worker. */
	flush_delayed_fput();
	for (i = 0; i < count; i++) {
		if (buffer[i].closed)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, kref_read(&buffer[i].fb.obj[0]->refcount),
				    1, "buffer %u", i);
		drm_gem_object_put(buffer[i].fb.obj[0]);
	}
}

static struct kunit_case hermes_kms_export_cases[] = {
	KUNIT_CASE(hermes_kms_test_export_cache),
	{ }
};

static struct kunit_suite hermes_kms_export_suite = {
	.name = "hermes_kms_export",
	.test_cases = hermes_kms_export_cases,
};

#define HERMES_KMS_TEST_NVIDIA_TILED \
	DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 3, 0x06, 4)

/* Layouts whose metadata needs planes of its own can't be offered. */
static void hermes_kms_test_aux_planes(struct kunit *test)
{
	/* The tile version, DCC and retile bits are all that is looked at. */
	const u64 dcc = AMD_FMT_MOD_SET(DCC, 1);
	const u64 gfx11 = AMD_FMT_MOD_SET(TILE_VERSION, AMD_FMT_MOD_TILE_VER_GFX11);
	const u64 gfx12 = AMD_FMT_MOD_SET(TILE_VERSION, 5);
	const struct {
		u64 modifier;
		bool listable;
	} layouts[] = {
		{ fourcc_mod_code(AMD, gfx11), true },
		{ fourcc_mod_code(AMD, gfx11 | dcc), false },
		{ fourcc_mod_code(AMD, gfx11 | dcc | AMD_FMT_MOD_SET(DCC_RETILE, 1)), false },
		{ fourcc_mod_code(AMD, gfx12 | dcc), true },
		{ I915_FORMAT_MOD_4_TILED, true },
		{ I915_FORMAT_MOD_Y_TILED_CCS, false },
		{ I915_FORMAT_MOD_4_TILED_DG2_RC_CCS, true },
		{ I915_FORMAT_MOD_4_TILED_DG2_RC_CCS_CC, false },
		{ HERMES_KMS_TEST_NVIDIA_TILED, true },	/* compressed, in one plane */
		{ DRM_FORMAT_MOD_INVALID, false },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(layouts); i++)
		KUNIT_EXPECT_EQ_MSG(test, layouts[i].listable,
				    hermes_kms_modifier_listable(layouts[i].modifier),
				    "0x%llx", layouts[i].modifier);
}

/*
 * Which layouts a card takes: linear always, a listed one for its formats, any
 * other unless the card is strict.
 */
static void hermes_kms_test_strict_modifiers(struct kunit *test)
{
	struct hermes_kms_display_config display = {
		.modifiers = {
			DRM_FORMAT_MOD_LINEAR, HERMES_KMS_TEST_NVIDIA_TILED,
			I915_FORMAT_MOD_4_TILED, DRM_FORMAT_MOD_INVALID,
		},
	};
	const struct {
		u32 format;
		u64 modifier;
		bool usual, strict;
	} cases[] = {
		{ DRM_FORMAT_XRGB2101010, DRM_FORMAT_MOD_LINEAR, true, true },
		{ DRM_FORMAT_XRGB8888, HERMES_KMS_TEST_NVIDIA_TILED, true, true },
		{ DRM_FORMAT_XRGB2101010, HERMES_KMS_TEST_NVIDIA_TILED, false, false },
		{ DRM_FORMAT_XRGB2101010, I915_FORMAT_MOD_4_TILED, true, true },
		{ DRM_FORMAT_XRGB8888, I915_FORMAT_MOD_X_TILED, true, false },
	};
	int i;

	display.modifier_formats[1] = hermes_kms_format_bit(DRM_FORMAT_XRGB8888);
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		display.strict_modifiers = false;
		KUNIT_EXPECT_EQ_MSG(test, cases[i].usual,
				    hermes_kms_format_mod_supported(&display, cases[i].format,
								    cases[i].modifier),
				    "case %d", i);
		display.strict_modifiers = true;
		KUNIT_EXPECT_EQ_MSG(test, cases[i].strict,
				    hermes_kms_format_mod_supported(&display, cases[i].format,
								    cases[i].modifier),
				    "case %d, strict", i);
	}
}

static struct kunit_case hermes_kms_layout_cases[] = {
	KUNIT_CASE(hermes_kms_test_aux_planes),
	KUNIT_CASE(hermes_kms_test_strict_modifiers),
	{ }
};

static struct kunit_suite hermes_kms_layout_suite = {
	.name = "hermes_kms_layout",
	.test_cases = hermes_kms_layout_cases,
};

kunit_test_suites(&hermes_kms_mode_suite, &hermes_kms_damage_suite,
		  &hermes_kms_session_suite, &hermes_kms_export_suite,
		  &hermes_kms_layout_suite);
