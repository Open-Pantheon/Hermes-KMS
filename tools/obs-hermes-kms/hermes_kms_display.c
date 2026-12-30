/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OBS Studio source for a Hermes-KMS display.
 *
 * The source either connects a virtual display of its own, which the desktop
 * then uses like any monitor, or joins the session of one that another program
 * owns. It captures through libhermeskms and imports each frame's DMA-BUF into
 * OBS's own GPU context. docs/obs.md is the manual.
 *
 * A new frame is copied at once to a texture of the source's own, because the
 * compositor may draw into the buffer again. That happens in the tick and not
 * in a render: OBS asks for the source's size and colour space before it
 * renders, and does not render a source without a size at all.
 */
#include <errno.h>
#include <glob.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <graphics/vec4.h>
#include <obs-module.h>
#include <util/dstr.h>

#include <drm/drm_fourcc.h>

#include "../../lib/hermeskms.h"
#include "../hermes_session.h"

#define LOG(level, format, ...) \
	blog(level, "[hermes-kms: '%s'] " format, obs_source_get_name(s->source), ##__VA_ARGS__)

#define RETRY_SECONDS 1.0f
#define PQ_PEAK_NITS 10000.0f

enum mode { MODE_CONNECT, MODE_JOIN };

struct settings {
	enum mode mode;
	char *device; /* empty: the first that works */
	char *session_file;
	uint32_t width, height, refresh_millihz;
	bool hdr;
	bool cursor;
};

struct picture {
	bool pq;
	bool ten_bit;
};

struct hermes_source {
	obs_source_t *source;
	struct settings settings;

	struct hermeskms_device *device;
	float retry_in;
	char *last_error;

	/* Acquired, and still being drawn by the compositor. */
	struct hermeskms_frame *frame;
	uint64_t frame_sequence;
	bool import_failed;

	struct drm_hermes_kms_acquire_cursor cursor;
	uint64_t cursor_image_sequence;
	gs_texture_t *cursor_texture;

	/* The last frame, and the same with the cursor over it. */
	struct picture picture;
	uint32_t width, height;
	gs_texrender_t *screen;
	gs_texrender_t *composed;
	bool screen_valid;
	bool composed_valid;
};

/* ---- the connection ------------------------------------------------------ */

static void drop_frame(struct hermes_source *s)
{
	if (s->frame)
		hermeskms_frame_release(s->frame);
	s->frame = NULL;
}

static void stop(struct hermes_source *s)
{
	drop_frame(s);
	if (s->device)
		hermeskms_close(s->device);
	s->device = NULL;
	s->frame_sequence = 0;
	s->screen_valid = false;
	s->composed_valid = false;
	memset(&s->cursor, 0, sizeof(s->cursor));
	s->cursor_image_sequence = 0;
	s->retry_in = 0;
}

/* Say why there is no picture, once per reason. */
static void report(struct hermes_source *s, const char *what, int error)
{
	struct dstr message = {0};

	dstr_printf(&message, "%s: %s", what, strerror(-error));
	if (!s->last_error || strcmp(s->last_error, message.array) != 0)
		LOG(LOG_WARNING, "%s", message.array);
	bfree(s->last_error);
	s->last_error = message.array;
}

/* Connect a free output of this card, with this source as its owner. */
static int claim_output(struct hermes_source *s, struct hermeskms_device *device)
{
	const uint32_t outputs = hermeskms_caps(device)->output_count;
	int ret = -ENODEV;

	for (uint32_t i = 0; i < outputs; i++) {
		struct drm_hermes_kms_set_output output = {
			.enabled = 1,
			.width = s->settings.width,
			.height = s->settings.height,
			.refresh_hz = (s->settings.refresh_millihz + 500) / 1000,
		};

		ret = hermeskms_select_output(device, i);
		if (ret)
			continue;
		if (hermeskms_has_cap(device, HERMES_KMS_CAP_REFRESH_MILLIHZ)) {
			output.refresh_hz = s->settings.refresh_millihz;
			output.flags |= HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ;
		}
		if (!s->settings.hdr && hermeskms_has_cap(device, HERMES_KMS_CAP_SDR_ONLY_OUTPUT))
			output.flags |= HERMES_KMS_SET_OUTPUT_SDR_ONLY;
		if (ioctl(hermeskms_fd(device), DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &output) == 0)
			return 0;
		ret = -errno;
	}
	return ret;
}

/* A card of the private-session pool shows on no desktop this source could mean. */
static bool is_session_card(struct hermeskms_device *device)
{
	struct drm_hermes_kms_identity identity = {0};

	return ioctl(hermeskms_fd(device), DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity) == 0 &&
	       identity.device_role == HERMES_KMS_DEVICE_ROLE_SESSION;
}

static int connect_to(struct hermes_source *s, const char *path, bool chosen)
{
	struct hermeskms_device *device;
	int ret = hermeskms_open(path, &device);

	if (ret)
		return ret;
	if (s->settings.mode == MODE_JOIN)
		ret = hermes_session_bind_file(hermeskms_fd(device), s->settings.session_file,
					       NULL) == 0 ? 0 : -errno;
	else if (!chosen && is_session_card(device))
		ret = -ENODEV;
	else
		ret = claim_output(s, device);
	if (ret) {
		hermeskms_close(device);
		return ret;
	}
	s->device = device;
	bfree(s->last_error);
	s->last_error = NULL;
	LOG(LOG_INFO, "capturing from %s", path);
	return 0;
}

static void start(struct hermes_source *s)
{
	const char *what = s->settings.mode == MODE_JOIN ? "cannot join the session"
							  : "cannot connect a display";
	glob_t nodes = {0};
	int ret = -ENODEV;

	if (s->settings.mode == MODE_JOIN && !*s->settings.session_file)
		return;
	if (*s->settings.device) {
		ret = connect_to(s, s->settings.device, true);
	} else if (glob("/dev/dri/renderD*", 0, NULL, &nodes) == 0) {
		/* Other GPUs' nodes answer -ENODEV; keep a more telling error. */
		for (size_t i = 0; i < nodes.gl_pathc && ret; i++) {
			int error = connect_to(s, nodes.gl_pathv[i], false);

			if (!error || error != -ENODEV)
				ret = error;
		}
		globfree(&nodes);
	}
	if (ret)
		report(s, what, ret);
}

/* ---- the source's own copy ------------------------------------------------ */

static bool is_ten_bit(uint32_t format)
{
	return format == DRM_FORMAT_XRGB2101010 || format == DRM_FORMAT_ARGB2101010 ||
	       format == DRM_FORMAT_XBGR2101010 || format == DRM_FORMAT_ABGR2101010;
}

/* Half floats are left out: nothing says whether they hold scRGB. */
static bool is_supported(uint32_t format)
{
	return is_ten_bit(format) || format == DRM_FORMAT_XRGB8888 ||
	       format == DRM_FORMAT_ARGB8888;
}

/* Begin drawing code values, unconverted, into a texture of the source's own. */
static bool begin_picture(gs_texrender_t **target, bool ten_bit, uint32_t width, uint32_t height)
{
	const enum gs_color_format format = ten_bit ? GS_R10G10B10A2 : GS_BGRA;
	struct vec4 black;

	if (*target && gs_texrender_get_format(*target) != format) {
		gs_texrender_destroy(*target);
		*target = NULL;
	}
	if (!*target)
		*target = gs_texrender_create(format, GS_ZS_NONE);
	gs_texrender_reset(*target);
	if (!gs_texrender_begin(*target, width, height))
		return false;
	vec4_zero(&black);
	gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);
	gs_ortho(0.0f, (float)width, 0.0f, (float)height, -100.0f, 100.0f);
	return true;
}

static void draw_opaque(gs_texture_t *texture, uint32_t x, uint32_t y, uint32_t width,
			uint32_t height)
{
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_OPAQUE);

	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), texture);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite_subregion(texture, 0, x, y, width, height);
}

/* Copy the frame that is waiting, and give it back. */
static void take_frame(struct hermes_source *s)
{
	const struct drm_hermes_kms_acquire_frame *info = hermeskms_frame_info(s->frame);
	const struct drm_hermes_kms_frame_color *color = hermeskms_frame_color(s->frame);
	const struct picture picture = {
		.pq = color && color->flags & HERMES_KMS_COLOR_HDR_VALID &&
		      color->hdr.hdmi_metadata_type1.eotf == HERMES_KMS_EOTF_PQ,
		.ten_bit = is_ten_bit(info->format),
	};
	/* The display's part of the framebuffer; older drivers don't say. */
	const uint32_t width = info->crop_width ? info->crop_width : info->width;
	const uint32_t height = info->crop_height ? info->crop_height : info->height;
	uint64_t modifiers[4];
	gs_texture_t *imported;

	if (!is_supported(info->format)) {
		if (!s->import_failed)
			LOG(LOG_ERROR, "cannot show a frame in format %.4s",
			    (const char *)&info->format);
		s->import_failed = true;
		drop_frame(s);
		return;
	}
	for (size_t i = 0; i < 4; i++)
		modifiers[i] = info->modifier;
	imported = gs_texture_create_from_dmabuf(info->width, info->height, info->format,
						 picture.ten_bit ? GS_R10G10B10A2 : GS_BGRX,
						 info->plane_count, info->dma_buf_fd, info->pitch,
						 info->offset, modifiers);
	if (!imported && !s->import_failed)
		LOG(LOG_ERROR,
		    "cannot import a %ux%u %.4s frame with modifier 0x%" PRIx64
		    "; does OBS run on the GPU that the compositor renders with?",
		    info->width, info->height, (const char *)&info->format,
		    (uint64_t)info->modifier);
	s->import_failed = !imported;
	if (imported && begin_picture(&s->screen, picture.ten_bit, width, height)) {
		draw_opaque(imported, info->crop_x, info->crop_y, width, height);
		gs_texrender_end(s->screen);
		s->picture = picture;
		s->width = width;
		s->height = height;
		s->screen_valid = true;
		s->composed_valid = false;
	}
	/* Start the copy before the compositor can have the buffer back. */
	gs_flush();
	gs_texture_destroy(imported);
	drop_frame(s);
}

static bool cursor_shows(const struct hermes_source *s)
{
	return s->settings.cursor && s->cursor_texture &&
	       s->cursor.flags & HERMES_KMS_CURSOR_VISIBLE &&
	       s->cursor.flags & HERMES_KMS_CURSOR_GEOMETRY_VALID;
}

/*
 * Lay the cursor over a second copy, as the display's cursor plane would: in
 * the frame's own encoding, and with a premultiplied image.
 */
static void compose(struct hermes_source *s)
{
	const struct drm_hermes_kms_acquire_cursor *cursor = &s->cursor;
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);

	if (!begin_picture(&s->composed, s->picture.ten_bit, s->width, s->height))
		return;
	draw_opaque(gs_texrender_get_texture(s->screen), 0, 0, s->width, s->height);
	gs_enable_blending(true);
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_matrix_push();
	gs_matrix_translate3f((float)cursor->crtc_x, (float)cursor->crtc_y, 0.0f);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), s->cursor_texture);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite_subregion(s->cursor_texture, 0, cursor->src_x >> 16,
					 cursor->src_y >> 16, cursor->src_w >> 16,
					 cursor->src_h >> 16);
	gs_matrix_pop();
	gs_texrender_end(s->composed);
	s->composed_valid = true;
}

/* ---- polling, once per OBS frame ----------------------------------------- */

/* Returns 0, or the error that ended the session. */
static int poll_frame(struct hermes_source *s)
{
	int ret;

	if (!s->frame) {
		uint64_t sequence;

		ret = hermeskms_wait_frame(s->device, s->frame_sequence, 0, &sequence);
		if (ret == -EAGAIN || ret == -EINTR)
			return 0;
		if (ret)
			return ret;
		ret = hermeskms_acquire(s->device,
					HERMESKMS_ACQUIRE_DMABUF | HERMESKMS_ACQUIRE_SYNC_FILE,
					&s->frame);
		if (ret == -ENODATA) {
			/* Consume the blanking update once. A wake has a new sequence. */
			s->frame_sequence = sequence;
			s->screen_valid = false;
			s->composed_valid = false;
			return 0;
		}
		if (ret == -ESTALE || ret == -EINTR)
			return 0;
		if (ret)
			return ret;
		s->frame_sequence = hermeskms_frame_info(s->frame)->sequence;
	}

	/* A frame still being drawn is taken up next time; OBS must not wait. */
	ret = hermeskms_frame_wait(s->frame, 0);
	if (ret == 0)
		take_frame(s);
	else if (ret != -ETIMEDOUT)
		drop_frame(s);
	return 0;
}

static void close_cursor_fds(struct drm_hermes_kms_acquire_cursor *cursor)
{
	for (size_t i = 0; i < 4; i++)
		if (cursor->flags & HERMES_KMS_CURSOR_DMABUF_VALID && cursor->dma_buf_fd[i] >= 0)
			close(cursor->dma_buf_fd[i]);
}

static bool acquire_cursor(struct hermes_source *s, uint64_t flags,
			   struct drm_hermes_kms_acquire_cursor *cursor)
{
	*cursor = (struct drm_hermes_kms_acquire_cursor){
		.flags = flags,
		.dma_buf_fd = {-1, -1, -1, -1},
		.sync_file_fd = -1,
	};
	return ioctl(hermeskms_fd(s->device), DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, cursor) == 0;
}

/* The cursor's place each time, and its image only when that may have changed. */
static void poll_cursor(struct hermes_source *s)
{
	struct drm_hermes_kms_acquire_cursor cursor;

	if (!acquire_cursor(s, 0, &cursor) || cursor.sequence == s->cursor.sequence)
		return;
	if (cursor.flags & HERMES_KMS_CURSOR_VISIBLE &&
	    cursor.image_sequence != s->cursor_image_sequence &&
	    acquire_cursor(s, HERMES_KMS_CURSOR_REQUEST_DMABUF, &cursor) &&
	    cursor.flags & HERMES_KMS_CURSOR_DMABUF_VALID) {
		uint64_t modifier = cursor.modifier;

		gs_texture_destroy(s->cursor_texture);
		s->cursor_texture = gs_texture_create_from_dmabuf(cursor.width, cursor.height,
								  cursor.format, GS_BGRA, 1,
								  cursor.dma_buf_fd, cursor.pitch,
								  cursor.offset, &modifier);
		s->cursor_image_sequence = cursor.image_sequence;
	}
	close_cursor_fds(&cursor);
	s->cursor = cursor;
	s->composed_valid = false;
}

static void tick(void *data, float seconds)
{
	struct hermes_source *s = data;
	bool srgb;
	int ret;

	if (!s->device) {
		s->retry_in -= seconds;
		if (s->retry_in > 0)
			return;
		s->retry_in = RETRY_SECONDS;
		start(s);
		if (!s->device)
			return;
	}

	if (!obs_source_showing(s->source)) {
		/* The display stays connected; only the capture rests. */
		drop_frame(s);
		return;
	}
	/* The copies keep the frame's code values: no blending, no conversion. */
	obs_enter_graphics();
	srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);
	ret = poll_frame(s);
	if (!ret && s->screen_valid && s->settings.cursor)
		poll_cursor(s);
	if (s->screen_valid && !s->composed_valid && cursor_shows(s))
		compose(s);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(srgb);
	obs_leave_graphics();
	if (ret) {
		/* Revoked, or the card is gone: start over. */
		stop(s);
		report(s, "the capture ended", ret);
		s->retry_in = RETRY_SECONDS;
	}
}

/* ---- rendering ------------------------------------------------------------ */

/* OBS wants linear light here, and converts it from get_color_space()'s. */
static void render(void *data, gs_effect_t *unused)
{
	struct hermes_source *s = data;
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");
	const bool srgb = gs_framebuffer_srgb_enabled();
	const char *technique = "Draw";
	gs_texture_t *shown;

	UNUSED_PARAMETER(unused);
	if (!s->screen_valid)
		return;
	shown = gs_texrender_get_texture(s->composed_valid && cursor_shows(s) ? s->composed
									     : s->screen);
	if (s->picture.pq) {
		technique = "DrawPQ";
		gs_effect_set_texture(image, shown);
		gs_effect_set_float(gs_effect_get_param_by_name(effect, "multiplier"),
				    PQ_PEAK_NITS / obs_get_video_sdr_white_level());
	} else if (s->picture.ten_bit) {
		technique = "DrawSrgbDecompress";
		gs_effect_set_texture(image, shown);
	} else {
		gs_effect_set_texture_srgb(image, shown);
	}
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_enable_blending(false);
	while (gs_effect_loop(effect, technique))
		gs_draw_sprite(shown, 0, s->width, s->height);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(srgb);
}

static enum gs_color_space get_color_space(void *data, size_t count,
					   const enum gs_color_space *preferred)
{
	const struct hermes_source *s = data;

	UNUSED_PARAMETER(count);
	UNUSED_PARAMETER(preferred);
	if (s->picture.pq)
		return GS_CS_709_EXTENDED;
	return s->picture.ten_bit ? GS_CS_SRGB_16F : GS_CS_SRGB;
}

static uint32_t get_width(void *data)
{
	const struct hermes_source *s = data;

	return s->screen_valid ? s->width : 0;
}

static uint32_t get_height(void *data)
{
	const struct hermes_source *s = data;

	return s->screen_valid ? s->height : 0;
}

/* ---- settings -------------------------------------------------------------- */

static struct settings read_settings(obs_data_t *data)
{
	const bool join = strcmp(obs_data_get_string(data, "mode"), "join") == 0;

	return (struct settings){
		.mode = join ? MODE_JOIN : MODE_CONNECT,
		.device = bstrdup(obs_data_get_string(data, "device")),
		.session_file = bstrdup(obs_data_get_string(data, "session_file")),
		.width = (uint32_t)obs_data_get_int(data, "width"),
		.height = (uint32_t)obs_data_get_int(data, "height"),
		.refresh_millihz = (uint32_t)(obs_data_get_double(data, "refresh") * 1000 + 0.5),
		.hdr = obs_data_get_bool(data, "hdr"),
		.cursor = obs_data_get_bool(data, "cursor"),
	};
}

static void free_settings(struct settings *settings)
{
	bfree(settings->device);
	bfree(settings->session_file);
}

/* Whether the display has to be connected again. */
static bool need_reconnect(const struct settings *a, const struct settings *b)
{
	if (a->mode != b->mode || strcmp(a->device, b->device) != 0)
		return true;
	if (a->mode == MODE_JOIN)
		return strcmp(a->session_file, b->session_file) != 0;
	return a->width != b->width || a->height != b->height ||
	       a->refresh_millihz != b->refresh_millihz || a->hdr != b->hdr;
}

static void update(void *data, obs_data_t *new_settings)
{
	struct hermes_source *s = data;
	struct settings settings = read_settings(new_settings);

	if (need_reconnect(&s->settings, &settings))
		stop(s);
	free_settings(&s->settings);
	s->settings = settings;
}

static const char *get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("Source.Name");
}

static void *create(obs_data_t *settings, obs_source_t *source)
{
	struct hermes_source *s = bzalloc(sizeof(*s));

	s->source = source;
	s->settings = read_settings(settings);
	return s;
}

static void destroy(void *data)
{
	struct hermes_source *s = data;

	stop(s);
	obs_enter_graphics();
	gs_texture_destroy(s->cursor_texture);
	gs_texrender_destroy(s->screen);
	gs_texrender_destroy(s->composed);
	obs_leave_graphics();
	free_settings(&s->settings);
	bfree(s->last_error);
	bfree(s);
}

static void get_defaults(obs_data_t *settings)
{
	struct obs_video_info video;

	obs_data_set_default_string(settings, "mode", "connect");
	obs_data_set_default_string(settings, "device", "");
	obs_data_set_default_bool(settings, "cursor", true);
	obs_data_set_default_double(settings, "refresh", 60);
	/* A display the size of the canvas needs no scaling. */
	if (!obs_get_video_info(&video)) {
		video.base_width = 1920;
		video.base_height = 1080;
	}
	obs_data_set_default_int(settings, "width", video.base_width);
	obs_data_set_default_int(settings, "height", video.base_height);
}

static bool mode_changed(obs_properties_t *props, obs_property_t *unused, obs_data_t *settings)
{
	static const char *const connect_only[] = {"width", "height", "refresh", "hdr"};
	const bool join = strcmp(obs_data_get_string(settings, "mode"), "join") == 0;

	UNUSED_PARAMETER(unused);
	for (size_t i = 0; i < sizeof(connect_only) / sizeof(connect_only[0]); i++)
		obs_property_set_visible(obs_properties_get(props, connect_only[i]), !join);
	obs_property_set_visible(obs_properties_get(props, "session_file"), join);
	return true;
}

static void add_devices(obs_property_t *list)
{
	glob_t nodes = {0};

	obs_property_list_add_string(list, obs_module_text("Device.Automatic"), "");
	if (glob("/dev/dri/renderD*", 0, NULL, &nodes) != 0)
		return;
	for (size_t i = 0; i < nodes.gl_pathc; i++) {
		struct drm_hermes_kms_identity identity = {0};
		struct hermeskms_device *device;
		struct dstr name = {0};

		if (hermeskms_open(nodes.gl_pathv[i], &device) != 0)
			continue;
		ioctl(hermeskms_fd(device), DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity);
		dstr_printf(&name, "%.*s (%s)", (int)sizeof(identity.output_name),
			    identity.output_name, nodes.gl_pathv[i]);
		obs_property_list_add_string(list, name.array, nodes.gl_pathv[i]);
		dstr_free(&name);
		hermeskms_close(device);
	}
	globfree(&nodes);
}

static obs_properties_t *get_properties(void *unused)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;

	UNUSED_PARAMETER(unused);
	p = obs_properties_add_list(props, "mode", obs_module_text("Mode"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("Mode.Connect"), "connect");
	obs_property_list_add_string(p, obs_module_text("Mode.Join"), "join");
	obs_property_set_modified_callback(p, mode_changed);
	obs_properties_add_path(props, "session_file", obs_module_text("SessionFile"),
				OBS_PATH_FILE, NULL, NULL);
	add_devices(obs_properties_add_list(props, "device", obs_module_text("Device"),
					    OBS_COMBO_TYPE_EDITABLE, OBS_COMBO_FORMAT_STRING));
	obs_properties_add_int(props, "width", obs_module_text("Width"), 320, 16384, 1);
	obs_properties_add_int(props, "height", obs_module_text("Height"), 200, 16384, 1);
	obs_properties_add_float(props, "refresh", obs_module_text("Refresh"), 1, 1000, 0.001);
	p = obs_properties_add_bool(props, "hdr", obs_module_text("Hdr"));
	obs_property_set_long_description(p, obs_module_text("Hdr.Description"));
	obs_properties_add_bool(props, "cursor", obs_module_text("Cursor"));
	return props;
}

/* ---- the module ------------------------------------------------------------ */

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("hermes-kms", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Virtual displays through the Hermes-KMS kernel driver";
}

static struct obs_source_info hermes_kms_display = {
	.id = "hermes_kms_display",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB |
			OBS_SOURCE_DO_NOT_DUPLICATE,
	.icon_type = OBS_ICON_TYPE_DESKTOP_CAPTURE,
	.get_name = get_name,
	.create = create,
	.destroy = destroy,
	.update = update,
	.get_defaults = get_defaults,
	.get_properties = get_properties,
	.video_tick = tick,
	.video_render = render,
	.get_width = get_width,
	.get_height = get_height,
	.video_get_color_space = get_color_space,
};

bool obs_module_load(void)
{
	obs_register_source(&hermes_kms_display);
	return true;
}
