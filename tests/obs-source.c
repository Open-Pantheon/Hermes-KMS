// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The OBS Studio source, in a real libobs.
 *
 *   obs-source TEST PLUGIN DATA CARD RENDER_NODE FILE
 *
 * TEST is one of:
 *   connect   the source connects its own display, in SDR
 *   hdr       the same with HDR10, on an HDR canvas
 *   join      the source joins a session through FILE, loses it and rejoins
 *   removal   the card goes away while the source captures from it
 *
 * This program is also the compositor: it draws a known picture on the display
 * and compares the frames that OBS outputs with it. OBS gets its GPU context
 * from the Wayland compositor in WAYLAND_DISPLAY and shows no window.
 * scripts/vm-obs-source-test.sh runs it in a guest.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <obs-nix-platform.h>
#include <obs.h>
#include <wayland-client.h>

#include <drm/drm_fourcc.h>
#include <drm/hermes_kms_drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../tools/hermes_session.h"

#define CURSOR 64
#define COLORSPACE_BT2020_RGB 9

#define CHECK(x)                                                               \
	do {                                                                   \
		if (!(x)) {                                                    \
			fprintf(stderr, "FAIL line %d: %s: %s\n", __LINE__, #x, \
				strerror(errno));                              \
			/* OBS's threads are running: skip the exit handlers. */ \
			fflush(NULL);                                          \
			_exit(1);                                              \
		}                                                              \
	} while (0)

/* ---- the picture --------------------------------------------------------- */

static uint32_t noise(uint32_t x, uint32_t y, uint32_t seed)
{
	uint32_t n = x * 374761393u + y * 668265263u + seed * 2246822519u;

	n = (n ^ (n >> 13)) * 1274126177u;
	return n ^ (n >> 16);
}

/*
 * 80x90 patches of one colour, which chroma subsampling leaves alone: greys
 * from 0 to 10000 nits, then colours. OBS mixes HDR as BT.709 half floats, which
 * cannot resolve a channel far below the others, so the colours are moderate.
 */
static uint32_t patches(uint32_t x, uint32_t y, uint32_t seed)
{
	uint32_t patch = y / 90 * 16 + x / 80, grey = patch * 1023 / 15;
	uint32_t n = noise(patch, 0, seed), base = 300 + (n & 0x1ff);

	if (patch < 16)
		return grey * 0x00100401u;
	return (base + ((n >> 9) & 0x7f)) << 20 | (base + ((n >> 16) & 0x7f)) << 10 |
	       (base + ((n >> 23) & 0x7f));
}

static uint32_t cursor_pixel(uint32_t x, uint32_t y, uint32_t seed)
{
	uint32_t alpha = x * 255 / (CURSOR - 1), n = noise(x, y, seed), pixel = alpha << 24;

	for (unsigned int i = 0; i < 3; i++)
		pixel |= ((n >> (8 * i)) & 0xff) * alpha / 255 << (8 * i);
	return pixel;
}

/* ---- the compositor ------------------------------------------------------ */

typedef uint32_t (*painter)(uint32_t x, uint32_t y, uint32_t seed);

struct compositor {
	int fd;
	struct drm_hermes_kms_identity id;
	uint32_t width, height;
	uint32_t format;
	painter paint;
	uint32_t seed;
	bool cursor;
	int cursor_x, cursor_y;
};

static uint32_t paint_buffer(int fd, painter paint, uint32_t seed, uint32_t width,
			     uint32_t height, uint32_t *pitch)
{
	struct drm_mode_create_dumb dumb = { .width = width, .height = height, .bpp = 32 };
	struct drm_mode_map_dumb map = { 0 };
	uint32_t *pixels;

	CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0);
	map.handle = dumb.handle;
	CHECK(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0);
	pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(pixels != MAP_FAILED);
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++)
			pixels[(size_t)y * (dumb.pitch / 4) + x] = paint(x, y, seed);
	CHECK(munmap(pixels, dumb.size) == 0);
	*pitch = dumb.pitch;
	return dumb.handle;
}

static void compositor_open(struct compositor *c, const char *card)
{
	c->fd = open(card, O_RDWR | O_CLOEXEC);
	CHECK(c->fd >= 0);
	CHECK(ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &c->id) == 0);
}

/* Show a new picture, once the display is there with this mode. */
static void compositor_show(struct compositor *c, uint32_t width, uint32_t height,
			    uint32_t format, painter paint, uint32_t seed)
{
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 }, fb;
	drmModeConnector *connector = NULL;
	drmModeModeInfo *mode = NULL;

	for (int i = 0; i < 100 && !mode; i++) {
		if (i)
			usleep(100000);
		drmModeFreeConnector(connector);
		connector = drmModeGetConnector(c->fd, c->id.connector_id);
		CHECK(connector);
		for (int m = 0; connector->connection == DRM_MODE_CONNECTED &&
				m < connector->count_modes && !mode; m++)
			/* The preferred mode is the one that the source asked for. */
			if (connector->modes[m].type & DRM_MODE_TYPE_PREFERRED &&
			    connector->modes[m].hdisplay == width &&
			    connector->modes[m].vdisplay == height)
				mode = &connector->modes[m];
	}
	CHECK(mode);
	handles[0] = paint_buffer(c->fd, paint, seed, width, height, &pitches[0]);
	CHECK(drmModeAddFB2(c->fd, width, height, format, handles, pitches, offsets, &fb, 0) == 0);
	CHECK(drmModeSetCrtc(c->fd, c->id.crtc_id, fb, 0, 0, &c->id.connector_id, 1, mode) == 0);
	drmModeFreeConnector(connector);
	c->width = width;
	c->height = height;
	c->format = format;
	c->paint = paint;
	c->seed = seed;
}

static void compositor_cursor(struct compositor *c, int x, int y)
{
	uint32_t pitch;

	if (!c->cursor)
		CHECK(drmModeSetCursor(c->fd, c->id.crtc_id,
				       paint_buffer(c->fd, cursor_pixel, 5, CURSOR, CURSOR, &pitch),
				       CURSOR, CURSOR) == 0);
	CHECK(drmModeMoveCursor(c->fd, c->id.crtc_id, x, y) == 0);
	c->cursor = true;
	c->cursor_x = x;
	c->cursor_y = y;
}

static void set_connector_property(const struct compositor *c, const char *name, uint64_t value)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(
		c->fd, c->id.connector_id, DRM_MODE_OBJECT_CONNECTOR);
	bool found = false;

	CHECK(props);
	for (uint32_t i = 0; i < props->count_props && !found; i++) {
		drmModePropertyRes *p = drmModeGetProperty(c->fd, props->props[i]);

		CHECK(p);
		found = !strcmp(p->name, name);
		if (found)
			CHECK(drmModeObjectSetProperty(c->fd, c->id.connector_id,
						       DRM_MODE_OBJECT_CONNECTOR, p->prop_id,
						       value) == 0);
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	CHECK(found);
}

static void compositor_pq(const struct compositor *c)
{
	struct hdr_output_metadata hdr = { 0 };
	uint32_t blob;

	hdr.hdmi_metadata_type1.eotf = HERMES_KMS_EOTF_PQ;
	hdr.hdmi_metadata_type1.max_display_mastering_luminance = 1000;
	CHECK(drmModeCreatePropertyBlob(c->fd, &hdr, sizeof(hdr), &blob) == 0);
	set_connector_property(c, "Colorspace", COLORSPACE_BT2020_RGB);
	set_connector_property(c, "HDR_OUTPUT_METADATA", blob);
}

/* ---- OBS ------------------------------------------------------------------ */

static struct output {
	pthread_mutex_t lock;
	uint32_t width, height;
	uint32_t frames;
	bool p010;
	uint8_t *planes[2];
} output = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void on_frame(void *param, struct video_data *frame)
{
	(void)param;
	pthread_mutex_lock(&output.lock);
	for (uint32_t y = 0; y < output.height; y++)
		memcpy(output.planes[0] + (size_t)y * output.width * (output.p010 ? 2 : 4),
		       frame->data[0] + (size_t)y * frame->linesize[0],
		       (size_t)output.width * (output.p010 ? 2 : 4));
	for (uint32_t y = 0; output.p010 && y < output.height / 2; y++)
		memcpy(output.planes[1] + (size_t)y * output.width * 2,
		       frame->data[1] + (size_t)y * frame->linesize[1], (size_t)output.width * 2);
	output.frames++;
	pthread_mutex_unlock(&output.lock);
}

static void obs_log(int level, const char *format, va_list args, void *param)
{
	(void)param;
	if (level <= LOG_WARNING || strstr(format, "hermes-kms")) {
		vprintf(format, args);
		printf("\n");
	}
}

static void obs_begin(const char *plugin, const char *data, bool hdr)
{
	struct obs_video_info video = {
		.graphics_module = "libobs-opengl",
		.fps_num = 30,
		.fps_den = 1,
		.base_width = 1280,
		.base_height = 720,
		.output_width = 1280,
		.output_height = 720,
		.output_format = hdr ? VIDEO_FORMAT_P010 : VIDEO_FORMAT_BGRA,
		.gpu_conversion = true,
		.colorspace = hdr ? VIDEO_CS_2100_PQ : VIDEO_CS_SRGB,
		.range = hdr ? VIDEO_RANGE_PARTIAL : VIDEO_RANGE_FULL,
		.scale_type = OBS_SCALE_DISABLE,
	};
	struct wl_display *display = wl_display_connect(NULL);
	obs_module_t *module;

	CHECK(display);
	base_set_log_handler(obs_log, NULL);
	obs_set_nix_platform(OBS_NIX_PLATFORM_WAYLAND);
	obs_set_nix_platform_display(display);
	CHECK(obs_startup("en-US", NULL, NULL));
	CHECK(obs_reset_video(&video) == OBS_VIDEO_SUCCESS);
	obs_set_video_levels(300, 1000); /* OBS Studio's defaults */
	CHECK(obs_open_module(&module, plugin, data) == MODULE_SUCCESS);
	CHECK(obs_init_module(module));
	output.width = 1280;
	output.height = 720;
	output.p010 = hdr;
	output.planes[0] = calloc(1280 * 720, 4);
	output.planes[1] = calloc(1280 * 720, 4);
	CHECK(output.planes[0] && output.planes[1]);
	obs_add_raw_video_callback(NULL, on_frame, NULL);
}

static obs_source_t *add_source(obs_data_t *settings)
{
	obs_source_t *source = obs_source_create("hermes_kms_display", "display", settings, NULL);

	CHECK(source);
	CHECK(!strcmp(obs_source_get_display_name("hermes_kms_display"), "Hermes-KMS Display"));
	obs_set_output_source(0, source);
	return source;
}

static void obs_end(obs_source_t *source, obs_data_t *settings)
{
	obs_remove_raw_video_callback(on_frame, NULL);
	obs_set_output_source(0, NULL);
	obs_source_release(source);
	obs_data_release(settings);
	obs_shutdown();
	/* Everything the plugin allocated through OBS is gone. */
	CHECK(bnum_allocs() == 0);
}

/* ---- comparison ----------------------------------------------------------- */

/* The largest difference from the picture, in codes of the output. */
static double worst_error(const struct compositor *c, bool with_cursor)
{
	double worst = 0;

	for (uint32_t y = 0; y < c->height && y < output.height; y++) {
		for (uint32_t x = 0; x < c->width && x < output.width; x++) {
			uint32_t in = c->paint(x, y, c->seed), over = 0;
			const uint8_t *got = output.planes[0] + ((size_t)y * output.width + x) * 4;
			int cx = (int)x - c->cursor_x, cy = (int)y - c->cursor_y;

			if (with_cursor && cx >= 0 && cx < CURSOR && cy >= 0 && cy < CURSOR)
				over = cursor_pixel((uint32_t)cx, (uint32_t)cy, 5);
			for (unsigned int i = 0; i < 3; i++) { /* blue, green, red */
				double want = c->format == DRM_FORMAT_XRGB2101010 ?
					((in >> (10 * i)) & 1023) * 255 / 1023.0 :
					(in >> (8 * i)) & 255;

				want = ((over >> (8 * i)) & 255) + want * (255 - (over >> 24)) / 255;
				worst = fmax(worst, fabs(got[i] - want));
			}
		}
	}
	return worst;
}

/*
 * The same for HDR: the PQ codes as BT.2020 YCbCr in ten narrow-range bits,
 * read in the middle of each patch.
 */
static double worst_hdr_error(const struct compositor *c)
{
	double worst = 0;

	for (uint32_t row = 0; row < 8; row++) {
		for (uint32_t column = 0; column < 16; column++) {
			uint32_t x = column * 80 + 40, y = row * 90 + 45;
			uint32_t in = c->paint(x, y, c->seed);
			double r = ((in >> 20) & 1023) / 1023.0, g = ((in >> 10) & 1023) / 1023.0;
			double b = (in & 1023) / 1023.0;
			double luma = 0.2627 * r + 0.6780 * g + 0.0593 * b;
			double want[3] = {
				64 + 876 * luma,
				512 + 896 * (b - luma) / 1.8814,
				512 + 896 * (r - luma) / 1.4746,
			};
			const uint16_t *luma_row = (const uint16_t *)(void *)output.planes[0];
			const uint16_t *chroma_row = (const uint16_t *)(void *)output.planes[1];
			const uint16_t *chroma = chroma_row + (size_t)(y / 2) * 1280 + (x / 2) * 2;
			double got[3] = { luma_row[(size_t)y * 1280 + x] / 64.0, chroma[0] / 64.0,
					  chroma[1] / 64.0 };

			for (unsigned int i = 0; i < 3; i++)
				worst = fmax(worst, fabs(got[i] - want[i]));
		}
	}
	return worst;
}

/*
 * Wait until OBS outputs the picture, or give up and say how far it was. One
 * code is what OBS's own way through linear light and back may cost.
 */
static void expect(const char *what, const struct compositor *c, bool with_cursor,
		   double tolerance)
{
	uint32_t seen = 0;
	double worst = INFINITY;

	for (int i = 0; i < 300 && worst > tolerance; i++) {
		usleep(20000);
		pthread_mutex_lock(&output.lock);
		if (output.frames != seen) {
			seen = output.frames;
			worst = output.p010 ? worst_hdr_error(c) : worst_error(c, with_cursor);
		}
		pthread_mutex_unlock(&output.lock);
	}
	printf("%s: worst error %.2f codes\n", what, worst);
	CHECK(worst <= tolerance);
}

static void expect_width(obs_source_t *source, uint32_t width)
{
	for (int i = 0; i < 300 && obs_source_get_width(source) != width; i++)
		usleep(20000);
	CHECK(obs_source_get_width(source) == width);
}

/* ---- the tests ------------------------------------------------------------ */

static obs_data_t *display_settings(const char *render_node)
{
	obs_data_t *settings = obs_data_create();

	obs_data_set_string(settings, "device", render_node);
	obs_data_set_int(settings, "width", 1280);
	obs_data_set_int(settings, "height", 720);
	return settings;
}

static void test_connect(struct compositor *c, const char *render_node)
{
	obs_data_t *settings = display_settings(render_node);
	obs_source_t *source = add_source(settings);

	compositor_show(c, 1280, 720, DRM_FORMAT_XRGB8888, noise, 1);
	expect("eight bits", c, false, 1);
	compositor_show(c, 1280, 720, DRM_FORMAT_ARGB8888, noise, 2);
	expect("alpha ignored", c, false, 1);
	compositor_cursor(c, 300, 200);
	expect("cursor", c, true, 1);
	compositor_cursor(c, -20, -10);
	expect("cursor across the corner", c, true, 1);
	obs_data_set_bool(settings, "cursor", false);
	obs_source_update(source, settings);
	expect("cursor turned off", c, false, 1);
	compositor_show(c, 1280, 720, DRM_FORMAT_XRGB2101010, noise, 3);
	expect("ten bits", c, false, 1);

	/* The display changes under the compositor, which follows. */
	obs_data_set_int(settings, "width", 1024);
	obs_data_set_int(settings, "height", 768);
	obs_data_set_double(settings, "refresh", 74.906);
	obs_source_update(source, settings);
	compositor_show(c, 1024, 768, DRM_FORMAT_XRGB8888, noise, 4);
	expect("another mode", c, false, 1);
	expect_width(source, 1024);
	CHECK(obs_source_get_height(source) == 768);

	CHECK(drmModeSetCrtc(c->fd, c->id.crtc_id, 0, 0, 0, NULL, 0, NULL) == 0);
	expect_width(source, 0);
	obs_end(source, settings);
}

static void test_hdr(struct compositor *c, const char *render_node)
{
	obs_data_t *settings = display_settings(render_node);
	obs_source_t *source;

	obs_data_set_bool(settings, "hdr", true);
	source = add_source(settings);
	compositor_show(c, 1280, 720, DRM_FORMAT_XRGB2101010, patches, 1);
	compositor_pq(c);
	expect("PQ", c, false, 1.5);
	obs_end(source, settings);
}

static void publish_session(const struct compositor *owner, uint32_t operation, const char *path)
{
	struct drm_hermes_kms_session_access access = { .operation = operation };
	struct hermes_session_credentials credentials = { 0 };

	CHECK(ioctl(owner->fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &access) == 0);
	credentials.token[0] = access.token[0];
	credentials.token[1] = access.token[1];
	credentials.session_id = access.session_id;
	credentials.output_index = access.output_index;
	CHECK(hermes_session_replace_file(path, &credentials) == 0);
}

static void test_join(struct compositor *c, const char *render_node, const char *path)
{
	struct drm_hermes_kms_metrics before = { 0 }, after = { 0 };
	struct drm_hermes_kms_set_output set = {
		.enabled = 1, .width = 1280, .height = 720, .refresh_hz = 60,
	};
	obs_data_t *settings = obs_data_create();
	obs_source_t *source;

	(void)render_node; /* The credentials say which card and output it is. */
	CHECK(ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set) == 0);
	publish_session(c, HERMES_KMS_SESSION_ACCESS_GET_TOKEN, path);
	compositor_show(c, 1280, 720, DRM_FORMAT_XRGB8888, noise, 1);

	obs_data_set_string(settings, "mode", "join");
	obs_data_set_string(settings, "session_file", path);
	source = add_source(settings);
	expect("joined", c, false, 1);

	set_connector_property(c, "DPMS", DRM_MODE_DPMS_OFF);
	expect_width(source, 0);
	CHECK(ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &before) == 0);
	for (int i = 0; i < 100; i++) {
		usleep(20000);
		CHECK(ioctl(c->fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &after) == 0);
		if (after.wait_count >= before.wait_count + 5)
			break;
	}
	CHECK(after.wait_count >= before.wait_count + 5);
	CHECK(after.acquire_no_frame_count == before.acquire_no_frame_count);
	set_connector_property(c, "DPMS", DRM_MODE_DPMS_ON);
	expect_width(source, c->width);
	expect("wake without reconnecting", c, false, 1);

	/* A revoked source goes dark, and returns with the next credentials. */
	struct drm_hermes_kms_session_access revoke = {
		.operation = HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS,
	};
	CHECK(ioctl(c->fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &revoke) == 0);
	expect_width(source, 0);
	publish_session(c, HERMES_KMS_SESSION_ACCESS_GET_TOKEN, path);
	compositor_show(c, 1280, 720, DRM_FORMAT_XRGB8888, noise, 2);
	expect("joined again", c, false, 1);
	obs_end(source, settings);
}

static void test_removal(struct compositor *c, const char *render_node)
{
	obs_data_t *settings = display_settings(render_node);
	obs_source_t *source = add_source(settings);

	compositor_show(c, 1280, 720, DRM_FORMAT_XRGB8888, noise, 1);
	expect("before the removal", c, false, 1);
	printf("ready\n");
	fflush(stdout);
	expect_width(source, 0);
	usleep(1500000); /* Long enough for a retry on the card that is gone. */
	obs_end(source, settings);
}

int main(int argc, char **argv)
{
	struct compositor compositor = { 0 };

	if (argc != 7) {
		fprintf(stderr, "usage: %s connect|hdr|join|removal PLUGIN DATA CARD RENDER_NODE FILE\n",
			argv[0]);
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	compositor_open(&compositor, argv[4]);
	obs_begin(argv[2], argv[3], !strcmp(argv[1], "hdr"));
	if (!strcmp(argv[1], "connect"))
		test_connect(&compositor, argv[5]);
	else if (!strcmp(argv[1], "hdr"))
		test_hdr(&compositor, argv[5]);
	else if (!strcmp(argv[1], "join"))
		test_join(&compositor, argv[5], argv[6]);
	else if (!strcmp(argv[1], "removal"))
		test_removal(&compositor, argv[5]);
	else
		return 2;
	printf("PASS: %s\n", argv[1]);
	return 0;
}
