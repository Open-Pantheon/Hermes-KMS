// SPDX-License-Identifier: GPL-2.0
/*
 * Colour from the framebuffer to the encoded picture. The two halves run on
 * either side of an encoder; scripts/vm-color-pipeline-test.sh is the middle.
 *
 *   color-pipeline capture CARD DIR
 *     Commits a known picture in every colour state the driver accepts and
 *     captures it as a consumer would, with libhermeskms. Every captured pixel
 *     must be the one that was drawn. Writes, for each state,
 *       NAME.rgb     the captured pixels, rows packed
 *       NAME.env     how to encode them, worked out from the captured colour
 *                    state alone, as a streaming host has to
 *       NAME.expect  what a decoder must report, worked out from the state
 *                    that was committed
 *
 *   color-pipeline check NAME PICTURE
 *     Compares the decoded picture (P010, 1280x720) with the YCbCr values the
 *     BT.709 or BT.2020 equations give for the colours that were drawn.
 *
 * Disposable guest only: capture takes over the card.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <drm/hermes_kms_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "hermeskms.h"

#define WIDTH 1280
#define HEIGHT 720
#define PIXELS ((size_t)WIDTH * HEIGHT)
#define COLORSPACE_BT2020_RGB 9

#define CHECK(x)                                                               \
	do {                                                                   \
		if (!(x)) {                                                    \
			fprintf(stderr, "FAIL line %d: %s (errno=%d)\n",       \
				__LINE__, #x, errno);                          \
			exit(1);                                               \
		}                                                              \
	} while (0)

struct mastering {
	/* Red, green, blue, white in 1/50000, as the property has them. */
	uint16_t x[4], y[4];
	uint16_t max_nits, min_tenth_millinits, max_cll, max_fall;
};

static const struct mastering p3_display = {
	.x = { 34000, 13250, 7500, 15635 }, .y = { 16000, 34500, 3000, 16450 },
	.max_nits = 1000, .min_tenth_millinits = 50, .max_cll = 900, .max_fall = 400,
};
static const struct mastering bt2020_display = {
	.x = { 35400, 8500, 6550, 15635 }, .y = { 14600, 39850, 2300, 16450 },
	/* No content light level: it must stay unspecified. */
	.max_nits = 4000, .min_tenth_millinits = 1,
};

/* Each state follows the one before in a single session. */
static const struct state {
	const char *name;
	uint32_t format;
	const struct mastering *hdr;
	bool same_picture; /* only the colour properties change */
} states[] = {
	{ "sdr-8bit", DRM_FORMAT_XRGB8888, NULL, false },
	{ "sdr-10bit", DRM_FORMAT_XRGB2101010, NULL, false },
	{ "pq-10bit", DRM_FORMAT_XRGB2101010, &p3_display, false },
	{ "pq-other-metadata", DRM_FORMAT_XRGB2101010, &bt2020_display, true },
	{ "pq-10bit-bgr", DRM_FORMAT_XBGR2101010, &bt2020_display, false },
	{ "pq-8bit", DRM_FORMAT_XRGB8888, &p3_display, false },
	{ "sdr-again", DRM_FORMAT_XBGR2101010, NULL, false },
};
#define STATES (sizeof(states) / sizeof(states[0]))

/*
 * The picture, in ten-bit codes: two rows of eight flat patches, a grey ramp
 * with every code in it, and noise.
 */
#define PATCH_WIDTH (WIDTH / 8)
#define PATCH_HEIGHT 240
#define RAMP_TOP (2 * PATCH_HEIGHT)
#define NOISE_TOP (RAMP_TOP + 80)

static const uint16_t patches[2][8][3] = {
	{ { 1023, 1023, 1023 }, { 1023, 1023, 0 }, { 0, 1023, 1023 }, { 0, 1023, 0 },
	  { 1023, 0, 1023 }, { 1023, 0, 0 }, { 0, 0, 1023 }, { 0, 0, 0 } },
	{ { 520, 520, 520 }, { 520, 300, 100 }, { 100, 520, 940 }, { 4, 4, 4 },
	  { 64, 0, 0 }, { 0, 0, 64 }, { 769, 650, 580 }, { 1, 1023, 512 } },
};

static uint32_t noise(uint32_t x, uint32_t y)
{
	uint32_t h = x * 374761393u + y * 668265263u;

	h = (h ^ (h >> 13)) * 1274126177u;
	return h ^ (h >> 16);
}

static void picture(int x, int y, uint16_t rgb[3])
{
	if (y < RAMP_TOP) {
		memcpy(rgb, patches[y / PATCH_HEIGHT][x / PATCH_WIDTH], 3 * sizeof(*rgb));
	} else if (y < NOISE_TOP) {
		rgb[0] = rgb[1] = rgb[2] = x * 1023 / (WIDTH - 1);
	} else {
		uint32_t n = noise(x, y);

		rgb[0] = n & 1023;
		rgb[1] = n >> 10 & 1023;
		rgb[2] = n >> 20 & 1023;
	}
}

static uint32_t pack(uint32_t format, const uint16_t rgb[3])
{
	switch (format) {
	case DRM_FORMAT_XRGB2101010:
		return (uint32_t)rgb[0] << 20 | rgb[1] << 10 | rgb[2];
	case DRM_FORMAT_XBGR2101010:
		return (uint32_t)rgb[2] << 20 | rgb[1] << 10 | rgb[0];
	default:
		return (uint32_t)(rgb[0] >> 2) << 16 | (rgb[1] >> 2) << 8 | rgb[2] >> 2;
	}
}

static const char *ffmpeg_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XRGB2101010:
		return "x2rgb10le";
	case DRM_FORMAT_XBGR2101010:
		return "x2bgr10le";
	case DRM_FORMAT_XRGB8888:
		return "bgr0";
	default:
		return "unknown";
	}
}

/* ---- the producer ------------------------------------------------------- */

struct producer {
	int fd;
	struct drm_hermes_kms_identity id;
	uint32_t plane_fb, colorspace, metadata;
};

static uint32_t property(int fd, uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, object, type);
	uint32_t id = 0;

	CHECK(props);
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);

		CHECK(p);
		if (!strcmp(p->name, name))
			id = p->prop_id;
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	CHECK(id);
	return id;
}

static uint32_t draw(int fd, uint32_t format)
{
	struct drm_mode_create_dumb dumb = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_map_dumb map = { 0 };
	uint8_t *pixels;
	uint32_t fb;

	CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0);
	map.handle = dumb.handle;
	CHECK(ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0);
	pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
	CHECK(pixels != MAP_FAILED);
	for (int y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(void *)(pixels + (size_t)y * dumb.pitch);

		for (int x = 0; x < WIDTH; x++) {
			uint16_t rgb[3];

			picture(x, y, rgb);
			row[x] = pack(format, rgb);
		}
	}
	CHECK(munmap(pixels, dumb.size) == 0);
	uint32_t handles[4] = { dumb.handle }, pitches[4] = { dumb.pitch }, offsets[4] = { 0 };

	CHECK(drmModeAddFB2(fd, WIDTH, HEIGHT, format, handles, pitches, offsets, &fb, 0) == 0);
	return fb;
}

static void producer_open(struct producer *p, const char *card)
{
	struct drm_hermes_kms_set_output output = {
		.enabled = 1, .width = WIDTH, .height = HEIGHT, .refresh_hz = 60,
	};
	drmModeConnector *connector;
	drmModeModeInfo *mode = NULL;

	p->fd = open(card, O_RDWR | O_CLOEXEC);
	CHECK(p->fd >= 0);
	CHECK(ioctl(p->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &output) == 0);
	CHECK(ioctl(p->fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &p->id) == 0);
	CHECK(drmSetClientCap(p->fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0);
	connector = drmModeGetConnector(p->fd, p->id.connector_id);
	CHECK(connector);
	for (int i = 0; i < connector->count_modes && !mode; i++)
		if (connector->modes[i].hdisplay == WIDTH && connector->modes[i].vdisplay == HEIGHT)
			mode = &connector->modes[i];
	CHECK(mode);
	CHECK(drmModeSetCrtc(p->fd, p->id.crtc_id, draw(p->fd, DRM_FORMAT_XRGB8888), 0, 0,
			     &p->id.connector_id, 1, mode) == 0);
	drmModeFreeConnector(connector);
	p->plane_fb = property(p->fd, p->id.plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
	p->colorspace = property(p->fd, p->id.connector_id, DRM_MODE_OBJECT_CONNECTOR,
				 "Colorspace");
	p->metadata = property(p->fd, p->id.connector_id, DRM_MODE_OBJECT_CONNECTOR,
			       "HDR_OUTPUT_METADATA");
}

static void producer_commit(struct producer *p, const struct state *state)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	uint32_t blob = 0;

	CHECK(req);
	if (state->hdr) {
		const struct mastering *m = state->hdr;
		struct hdr_output_metadata hdr = { 0 };
		struct hdr_metadata_infoframe *info = &hdr.hdmi_metadata_type1;

		info->eotf = HERMES_KMS_EOTF_PQ;
		for (int i = 0; i < 3; i++) {
			info->display_primaries[i].x = m->x[i];
			info->display_primaries[i].y = m->y[i];
		}
		info->white_point.x = m->x[3];
		info->white_point.y = m->y[3];
		info->max_display_mastering_luminance = m->max_nits;
		info->min_display_mastering_luminance = m->min_tenth_millinits;
		info->max_cll = m->max_cll;
		info->max_fall = m->max_fall;
		CHECK(drmModeCreatePropertyBlob(p->fd, &hdr, sizeof(hdr), &blob) == 0);
	}
	if (!state->same_picture)
		CHECK(drmModeAtomicAddProperty(req, p->id.plane_id, p->plane_fb,
					       draw(p->fd, state->format)) > 0);
	CHECK(drmModeAtomicAddProperty(req, p->id.connector_id, p->colorspace,
				       state->hdr ? COLORSPACE_BT2020_RGB : 0) > 0);
	CHECK(drmModeAtomicAddProperty(req, p->id.connector_id, p->metadata, blob) > 0);
	CHECK(drmModeAtomicCommit(p->fd, req, 0, NULL) == 0);
	drmModeAtomicFree(req);
	if (blob)
		CHECK(drmModeDestroyPropertyBlob(p->fd, blob) == 0);
}

/* ---- the consumer ------------------------------------------------------- */

static struct hermeskms_device *consumer_open(int card)
{
	struct drm_hermes_kms_session_access access = {
		.operation = HERMES_KMS_SESSION_ACCESS_GET_TOKEN,
	};
	struct hermeskms_credentials credentials;
	struct hermeskms_device *device;
	char *path = drmGetRenderDeviceNameFromFd(card);

	CHECK(path);
	CHECK(ioctl(card, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &access) == 0);
	credentials.token[0] = access.token[0];
	credentials.token[1] = access.token[1];
	credentials.session_id = access.session_id;
	credentials.output_index = access.output_index;
	CHECK(hermeskms_open(path, &device) == 0);
	free(path);
	CHECK(hermeskms_bind(device, &credentials) == 0);
	return device;
}

static FILE *create(const char *dir, const char *name, const char *suffix)
{
	char path[4096];
	FILE *file;

	snprintf(path, sizeof(path), "%s/%s.%s", dir, name, suffix);
	file = fopen(path, "w");
	CHECK(file);
	return file;
}

/*
 * The encoder settings for a captured colour state: code points of ITU-T
 * H.273, and the HEVC and AV1 metadata in the units and order x265 takes.
 */
static void describe(FILE *out, uint32_t format, const struct drm_hermes_kms_frame_color *color)
{
	const struct hdr_metadata_infoframe *hdr = &color->hdr.hdmi_metadata_type1;
	bool wide = color->colorspace == HERMES_KMS_COLORSPACE_BT2020_RGB;
	bool pq = (color->flags & HERMES_KMS_COLOR_HDR_VALID) && hdr->eotf == HERMES_KMS_EOTF_PQ;
	unsigned int r = 0, g = 0, b;

	CHECK(color->flags & HERMES_KMS_COLOR_VALID);
	CHECK(color->flags & HERMES_KMS_COLOR_RGB_FULL_RANGE);
	fprintf(out, "pix_fmt=%s\nprimaries=%s\ntransfer=%s\nmatrix=%s\n", ffmpeg_format(format),
		wide ? "bt2020" : "bt709", pq ? "smpte2084" : "iec61966-2-1",
		wide ? "bt2020nc" : "bt709");
	if (!pq)
		return;
	/* CTA-861: red has the largest x, green the largest y, blue is the third. */
	for (unsigned int i = 1; i < 3; i++) {
		if (hdr->display_primaries[i].x > hdr->display_primaries[r].x)
			r = i;
		if (hdr->display_primaries[i].y > hdr->display_primaries[g].y)
			g = i;
	}
	CHECK(r != g);
	b = 3 - r - g;
	/* The bitstream counts both luminances in 1/10000 cd/m2. */
	fprintf(out, "master_display='G(%u,%u)B(%u,%u)R(%u,%u)WP(%u,%u)L(%u,%u)'\n",
		hdr->display_primaries[g].x, hdr->display_primaries[g].y,
		hdr->display_primaries[b].x, hdr->display_primaries[b].y,
		hdr->display_primaries[r].x, hdr->display_primaries[r].y,
		hdr->white_point.x, hdr->white_point.y,
		hdr->max_display_mastering_luminance * 10000u,
		hdr->min_display_mastering_luminance);
	if (hdr->max_cll || hdr->max_fall)
		fprintf(out, "max_cll='%u,%u'\n", hdr->max_cll, hdr->max_fall);
}

/* What ffprobe has to say about the encoded frame. */
static void expect(FILE *out, const struct state *state)
{
	static const char *const names[] = { "red", "green", "blue", "white_point" };
	const struct mastering *m = state->hdr;

	fprintf(out, "color_primaries=%s\n", m ? "bt2020" : "bt709");
	fprintf(out, "color_range=tv\n");
	fprintf(out, "color_space=%s\n", m ? "bt2020nc" : "bt709");
	fprintf(out, "color_transfer=%s\n", m ? "smpte2084" : "iec61966-2-1");
	fprintf(out, "pix_fmt=yuv420p10le\n");
	if (!m)
		return;
	for (int i = 0; i < 4; i++)
		fprintf(out, "%s_x=%u/50000\n%s_y=%u/50000\n", names[i], m->x[i], names[i], m->y[i]);
	fprintf(out, "max_luminance=%u/10000\nmin_luminance=%u/10000\n", m->max_nits * 10000u,
		m->min_tenth_millinits);
	if (m->max_cll)
		fprintf(out, "max_average=%u\nmax_content=%u\n", m->max_fall, m->max_cll);
}

static uint64_t consume(struct hermeskms_device *device, uint64_t after,
			const struct state *state, const char *dir)
{
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
	const struct drm_hermes_kms_acquire_frame *info;
	struct hermeskms_frame *frame;
	size_t length, wrong = 0;
	uint64_t sequence;
	uint8_t *pixels;
	FILE *file;

	CHECK(hermeskms_wait_frame(device, after, 2000, NULL) == 0);
	CHECK(hermeskms_acquire(device, HERMESKMS_ACQUIRE_HOLD | HERMESKMS_ACQUIRE_SYNC_FILE,
				&frame) == 0);
	CHECK(hermeskms_frame_wait(frame, 2000) == 0);
	info = hermeskms_frame_info(frame);
	sequence = info->sequence;
	CHECK(info->width == WIDTH && info->height == HEIGHT && info->plane_count == 1);
	CHECK(info->format == state->format && info->modifier == DRM_FORMAT_MOD_LINEAR);

	length = info->offset[0] + (size_t)info->pitch[0] * HEIGHT;
	pixels = mmap(NULL, length, PROT_READ, MAP_SHARED, info->dma_buf_fd[0], 0);
	CHECK(pixels != MAP_FAILED);
	CHECK(ioctl(info->dma_buf_fd[0], DMA_BUF_IOCTL_SYNC, &sync) == 0);
	file = create(dir, state->name, "rgb");
	for (int y = 0; y < HEIGHT; y++) {
		const uint32_t *row = (const void *)(pixels + info->offset[0] +
						     (size_t)y * info->pitch[0]);

		for (int x = 0; x < WIDTH; x++) {
			uint16_t rgb[3];

			picture(x, y, rgb);
			wrong += row[x] != pack(state->format, rgb);
		}
		CHECK(fwrite(row, sizeof(*row), WIDTH, file) == WIDTH);
	}
	CHECK(fclose(file) == 0);
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	CHECK(ioctl(info->dma_buf_fd[0], DMA_BUF_IOCTL_SYNC, &sync) == 0);
	CHECK(munmap(pixels, length) == 0);

	file = create(dir, state->name, "env");
	describe(file, info->format, hermeskms_frame_color(frame));
	CHECK(fclose(file) == 0);
	file = create(dir, state->name, "expect");
	expect(file, state);
	CHECK(fclose(file) == 0);

	CHECK(hermeskms_frame_release(frame) == HERMESKMS_READ_INTACT);
	printf("%s: sequence %llu, %zu of %zu captured pixels differ\n", state->name,
	       (unsigned long long)sequence, wrong, PIXELS);
	CHECK(wrong == 0);
	return sequence;
}

static int capture(const char *card, const char *dir)
{
	struct producer producer = { 0 };
	struct hermeskms_device *device;
	uint64_t sequence;

	producer_open(&producer, card);
	device = consumer_open(producer.fd);
	CHECK(hermeskms_has_cap(device, HERMES_KMS_CAP_FRAME_COLOR));
	CHECK(hermeskms_wait_frame(device, 0, 2000, &sequence) == 0);
	for (size_t i = 0; i < STATES; i++) {
		producer_commit(&producer, &states[i]);
		sequence = consume(device, sequence, &states[i], dir);
	}
	hermeskms_close(device);
	close(producer.fd);
	return 0;
}

/* ---- after the decoder -------------------------------------------------- */

/* Full-range R'G'B' to narrow-range ten-bit Y'CbCr, ITU-R BT.709 and BT.2020. */
static void to_ycbcr(const struct state *state, const uint16_t rgb[3], double out[3])
{
	double kr = state->hdr ? 0.2627 : 0.2126, kb = state->hdr ? 0.0593 : 0.0722;
	bool eight = state->format == DRM_FORMAT_XRGB8888;
	double r = eight ? (rgb[0] >> 2) / 255.0 : rgb[0] / 1023.0;
	double g = eight ? (rgb[1] >> 2) / 255.0 : rgb[1] / 1023.0;
	double b = eight ? (rgb[2] >> 2) / 255.0 : rgb[2] / 1023.0;
	double y = kr * r + (1 - kr - kb) * g + kb * b;

	out[0] = 64 + 876 * y;
	out[1] = 512 + 896 * (b - y) / (2 * (1 - kb));
	out[2] = 512 + 896 * (r - y) / (2 * (1 - kr));
}

static int check(const char *name, const char *path)
{
	const struct state *state = NULL;
	uint16_t *luma = malloc(PIXELS * 3), *chroma = luma + PIXELS;
	bool level[1024] = { false };
	double worst[3] = { 0, 0, 0 };
	int levels = 0, wanted;
	bool good = true;
	FILE *file = fopen(path, "r");

	for (size_t i = 0; i < STATES; i++)
		if (!strcmp(states[i].name, name))
			state = &states[i];
	CHECK(state && luma && file);
	CHECK(fread(luma, 1, PIXELS * 3, file) == PIXELS * 3);
	CHECK(fgetc(file) == EOF);
	fclose(file);

	for (int y = 0; y < NOISE_TOP; y++) {
		for (int x = 0; x < WIDTH; x++) {
			int edge = x % PATCH_WIDTH, row = y % PATCH_HEIGHT;
			uint16_t rgb[3];
			double want[3], got[3];

			/* Chroma is shared across the seams between patches. */
			if (y < RAMP_TOP ? edge < 8 || edge >= PATCH_WIDTH - 8 || row < 8 ||
					   row >= PATCH_HEIGHT - 8 :
					   y < RAMP_TOP + 8 || y >= NOISE_TOP - 8)
				continue;
			picture(x, y, rgb);
			to_ycbcr(state, rgb, want);
			got[0] = luma[(size_t)y * WIDTH + x] >> 6;
			got[1] = chroma[(size_t)(y / 2) * WIDTH + (x & ~1)] >> 6;
			got[2] = chroma[(size_t)(y / 2) * WIDTH + (x | 1)] >> 6;
			for (int i = 0; i < 3; i++)
				worst[i] = fmax(worst[i], fabs(got[i] - want[i]));
			if (y >= RAMP_TOP && !level[(int)got[0]]) {
				level[(int)got[0]] = true;
				levels++;
			}
		}
	}
	/* Ten-bit grey fills the 877 codes of the narrow range; 8-bit has 256. */
	wanted = state->format == DRM_FORMAT_XRGB8888 ? 250 : 860;
	/* Rounding alone is half a code. */
	good = worst[0] <= 1 && worst[1] <= 1 && worst[2] <= 1 && levels >= wanted;
	printf("%s: worst error Y %.2f Cb %.2f Cr %.2f of 1023, %d grey levels: %s\n", name,
	       worst[0], worst[1], worst[2], levels, good ? "ok" : "WRONG");
	free(luma);
	return good ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "capture"))
		return capture(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "check"))
		return check(argv[2], argv[3]);
	if (argc == 2 && !strcmp(argv[1], "states")) {
		for (size_t i = 0; i < STATES; i++)
			puts(states[i].name);
		return 0;
	}
	fprintf(stderr, "Usage: %s capture CARD DIR | check NAME PICTURE | states\n", argv[0]);
	return 2;
}
