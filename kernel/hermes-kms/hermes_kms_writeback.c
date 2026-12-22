// SPDX-License-Identifier: GPL-2.0
/*
 * Optional writeback connector (writeback=1): the CPU composes the primary and
 * cursor planes into a framebuffer that the DRM master provides, through the
 * standard KMS interface. Capture neither uses it nor depends on it.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_trace.h"

/* Where a 32-bit pixel keeps each colour channel, and how wide they are. */
struct hermes_kms_packing {
	u32 format;
	u8 shift[3];
	u8 depth;
};

/*
 * The primary plane's integer formats. A job is refused while a half-float
 * buffer is on screen. Alpha, where there is any, is ignored: premultiplied
 * pixels over black keep their colour values.
 */
static const struct hermes_kms_packing hermes_kms_packings[] = {
	{ DRM_FORMAT_XRGB8888, { 16, 8, 0 }, 8 },
	{ DRM_FORMAT_ARGB8888, { 16, 8, 0 }, 8 },
	{ DRM_FORMAT_XRGB2101010, { 20, 10, 0 }, 10 },
	{ DRM_FORMAT_ARGB2101010, { 20, 10, 0 }, 10 },
	{ DRM_FORMAT_XBGR2101010, { 0, 10, 20 }, 10 },
	{ DRM_FORMAT_ABGR2101010, { 0, 10, 20 }, 10 },
};

static const u32 hermes_kms_writeback_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_XBGR2101010,
};

/* One framebuffer, mapped for the CPU. */
struct hermes_kms_mapped_fb {
	struct drm_framebuffer *fb;
	struct iosys_map map[DRM_FORMAT_MAX_PLANES];
	struct iosys_map data[DRM_FORMAT_MAX_PLANES];
};

/* Everything the copy needs, collected before the commit can no longer fail. */
struct hermes_kms_writeback_job {
	struct hermes_kms_mapped_fb target;
	struct hermes_kms_mapped_fb primary;
	struct hermes_kms_mapped_fb cursor;
	/* The parts of the planes that show, and where the cursor does. */
	struct drm_rect primary_src;
	struct drm_rect cursor_src;
	struct drm_rect cursor_dst;
	/* The primary's and the target's packing, and a channel's way between. */
	const struct hermes_kms_packing *from;
	const struct hermes_kms_packing *to;
	u16 rescale[1024];
	__le32 *line;
	__le32 *cursor_line;
};

static const struct hermes_kms_packing *hermes_kms_find_packing(u32 format)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hermes_kms_packings); i++)
		if (hermes_kms_packings[i].format == format)
			return &hermes_kms_packings[i];
	return NULL;
}

static bool hermes_kms_same_packing(const struct hermes_kms_packing *a,
				    const struct hermes_kms_packing *b)
{
	return a->depth == b->depth &&
	       !memcmp(a->shift, b->shift, sizeof(a->shift));
}

/* Blend premultiplied ARGB8888 cursor pixels over a line. */
static void hermes_kms_blend_line(__le32 *line, const __le32 *cursor,
				  unsigned int width,
				  const struct hermes_kms_packing *packing)
{
	const u32 max = BIT(packing->depth) - 1;
	unsigned int x, i;

	for (x = 0; x < width; x++) {
		u32 over = le32_to_cpu(cursor[x]);
		u32 under = le32_to_cpu(line[x]);
		u32 transparency = 255 - (over >> 24);
		u32 out = 0;

		for (i = 0; i < 3; i++) {
			u32 colour = (over >> (16 - 8 * i)) & 0xff;
			u32 value = (under >> packing->shift[i]) & max;

			value = DIV_ROUND_CLOSEST(colour * max + value * transparency,
						  255);
			/* Colour above its alpha is not premultiplied; saturate. */
			out |= min(value, max) << packing->shift[i];
		}
		line[x] = cpu_to_le32(out);
	}
}

/* Fill @rescale with the nearest target value for each value of a channel. */
static void hermes_kms_fill_rescale(struct hermes_kms_writeback_job *wb)
{
	const u32 from_max = BIT(wb->from->depth) - 1;
	const u32 to_max = BIT(wb->to->depth) - 1;
	u32 value;

	for (value = 0; value <= from_max; value++)
		wb->rescale[value] = DIV_ROUND_CLOSEST(value * to_max, from_max);
}

/* Change a line in place from the primary plane's packing to the target's. */
static void hermes_kms_repack_line(const struct hermes_kms_writeback_job *wb,
				   unsigned int width)
{
	const struct hermes_kms_packing from = *wb->from, to = *wb->to;
	const u32 max = BIT(from.depth) - 1;
	__le32 *line = wb->line;
	unsigned int x;

	for (x = 0; x < width; x++) {
		u32 in = le32_to_cpu(line[x]);

		line[x] = cpu_to_le32(wb->rescale[(in >> from.shift[0]) & max] << to.shift[0] |
				      wb->rescale[(in >> from.shift[1]) & max] << to.shift[1] |
				      wb->rescale[(in >> from.shift[2]) & max] << to.shift[2]);
	}
}

/*
 * Turn a line of the primary plane into a line of the target, in place, with
 * @cursor_width pixels of the cursor's line over it. They are blended at the
 * deeper of the two depths, to lose the least to rounding.
 */
static void hermes_kms_compose_line(struct hermes_kms_writeback_job *wb,
				    unsigned int width, unsigned int cursor_width)
{
	const bool blend_first = wb->from->depth >= wb->to->depth;
	__le32 *under = wb->line + wb->cursor_dst.x1;

	if (cursor_width && blend_first)
		hermes_kms_blend_line(under, wb->cursor_line, cursor_width, wb->from);
	if (!hermes_kms_same_packing(wb->from, wb->to))
		hermes_kms_repack_line(wb, width);
	if (cursor_width && !blend_first)
		hermes_kms_blend_line(under, wb->cursor_line, cursor_width, wb->to);
}

static void hermes_kms_unmap_fb(struct hermes_kms_mapped_fb *mapped)
{
	if (!mapped->fb)
		return;
	drm_gem_fb_vunmap(mapped->fb, mapped->map);
	drm_framebuffer_put(mapped->fb);
	mapped->fb = NULL;
}

static int hermes_kms_map_fb(struct hermes_kms_mapped_fb *mapped,
			     struct drm_framebuffer *fb)
{
	int ret = drm_gem_fb_vmap(fb, mapped->map, mapped->data);

	if (ret)
		return ret;
	drm_framebuffer_get(fb);
	mapped->fb = fb;
	return 0;
}

static void hermes_kms_free_writeback_job(struct hermes_kms_writeback_job *wb)
{
	hermes_kms_unmap_fb(&wb->cursor);
	hermes_kms_unmap_fb(&wb->primary);
	hermes_kms_unmap_fb(&wb->target);
	kvfree(wb->cursor_line);
	kvfree(wb->line);
	kfree(wb);
}

/*
 * Whether the CPU can address this framebuffer's pixels by line and column. An
 * imported buffer without an explicit modifier has a layout only its exporter
 * knows; this driver's own buffers are always linear.
 */
static bool hermes_kms_fb_is_linear(const struct drm_framebuffer *fb)
{
	return fb->modifier == DRM_FORMAT_MOD_LINEAR &&
	       ((fb->flags & DRM_MODE_FB_MODIFIERS) ||
		!fb->obj[0]->import_attach);
}

static int hermes_kms_writeback_atomic_check(struct drm_connector *connector,
					     struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct drm_writeback_job *job = conn_state->writeback_job;
	const struct drm_plane_state *plane_state;
	const struct drm_crtc_state *crtc_state;
	struct hermes_kms_output *output;
	struct drm_framebuffer *fb;
	unsigned int i;

	if (!job || !job->fb || !conn_state->crtc)
		return 0;

	output = crtc_to_hermes_kms_output(conn_state->crtc);
	crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
	fb = job->fb;
	if (fb->width != crtc_state->mode.hdisplay ||
	    fb->height != crtc_state->mode.vdisplay) {
		drm_dbg_kms(connector->dev,
			    "writeback: target is %ux%u, the mode is %ux%u\n",
			    fb->width, fb->height, crtc_state->mode.hdisplay,
			    crtc_state->mode.vdisplay);
		return -EINVAL;
	}

	for (i = 0; i < ARRAY_SIZE(hermes_kms_writeback_formats); i++)
		if (hermes_kms_writeback_formats[i] == fb->format->format)
			break;
	if (i == ARRAY_SIZE(hermes_kms_writeback_formats) ||
	    !hermes_kms_fb_is_linear(fb)) {
		drm_dbg_kms(connector->dev,
			    "writeback: unsupported target %p4cc modifier 0x%llx\n",
			    &fb->format->format, fb->modifier);
		return -EINVAL;
	}

	/* The planes belong to this CRTC alone, whose lock the state holds. */
	plane_state = __drm_atomic_get_current_plane_state(state, &output->primary);
	if (!plane_state || !plane_state->fb ||
	    !hermes_kms_find_packing(plane_state->fb->format->format) ||
	    !hermes_kms_fb_is_linear(plane_state->fb)) {
		drm_dbg_kms(connector->dev,
			    "writeback: the CPU cannot read the primary framebuffer\n");
		return -EINVAL;
	}
	plane_state = __drm_atomic_get_current_plane_state(state, &output->cursor);
	if (plane_state && plane_state->fb &&
	    !hermes_kms_fb_is_linear(plane_state->fb))
		return -EINVAL;

	/* The job belongs to this state, which prepare needs and is not given. */
	job->priv = state;
	return 0;
}

/*
 * Map the target and what is on screen in this commit. Doing it here, before
 * the state is swapped in, lets the commit fail cleanly, and leaves nothing to
 * allocate once userspace holds a fence that waits for the copy.
 */
static int hermes_kms_writeback_prepare(struct drm_writeback_connector *connector,
					struct drm_writeback_job *job)
{
	struct hermes_kms_output *output =
		container_of(connector, struct hermes_kms_output, writeback);
	const struct drm_atomic_commit *state = job->priv;
	const struct drm_plane_state *plane_state;
	struct hermes_kms_writeback_job *wb;
	int ret;

	job->priv = NULL;
	if (!job->fb)
		return 0;
	if (WARN_ON(!state))
		return -EINVAL;

	wb = kzalloc(sizeof(*wb), GFP_KERNEL);
	if (!wb)
		return -ENOMEM;

	ret = -ENOMEM;
	wb->line = kvmalloc_array(job->fb->width, sizeof(*wb->line), GFP_KERNEL);
	if (!wb->line)
		goto err_free;
	ret = hermes_kms_map_fb(&wb->target, job->fb);
	if (ret)
		goto err_free;

	plane_state = __drm_atomic_get_current_plane_state(state, &output->primary);
	ret = hermes_kms_map_fb(&wb->primary, plane_state->fb);
	if (ret)
		goto err_free;
	drm_rect_fp_to_int(&wb->primary_src, &plane_state->src);
	wb->from = hermes_kms_find_packing(plane_state->fb->format->format);
	wb->to = hermes_kms_find_packing(job->fb->format->format);
	hermes_kms_fill_rescale(wb);

	plane_state = __drm_atomic_get_current_plane_state(state, &output->cursor);
	if (plane_state && plane_state->fb && plane_state->visible) {
		ret = hermes_kms_map_fb(&wb->cursor, plane_state->fb);
		if (ret)
			goto err_free;
		drm_rect_fp_to_int(&wb->cursor_src, &plane_state->src);
		wb->cursor_dst = plane_state->dst;
		ret = -ENOMEM;
		wb->cursor_line = kvmalloc_array(drm_rect_width(&wb->cursor_dst),
						 sizeof(*wb->cursor_line),
						 GFP_KERNEL);
		if (!wb->cursor_line)
			goto err_free;
	}

	job->priv = wb;
	return 0;

err_free:
	hermes_kms_free_writeback_job(wb);
	return ret;
}

static void hermes_kms_writeback_cleanup(struct drm_writeback_connector *connector,
					 struct drm_writeback_job *job)
{
	if (job->priv)
		hermes_kms_free_writeback_job(job->priv);
	job->priv = NULL;
}

static size_t hermes_kms_pixel_offset(const struct hermes_kms_mapped_fb *mapped,
				      unsigned int x, unsigned int y)
{
	return (size_t)y * mapped->fb->pitches[0] + (size_t)x * sizeof(__le32);
}

static void hermes_kms_compose(struct hermes_kms_writeback_job *wb)
{
	const struct hermes_kms_mapped_fb *primary = &wb->primary;
	const struct hermes_kms_mapped_fb *cursor = &wb->cursor;
	const struct hermes_kms_mapped_fb *target = &wb->target;
	const struct drm_rect *shown = &wb->cursor_dst;
	const unsigned int width = target->fb->width;
	unsigned int y;

	for (y = 0; y < target->fb->height; y++) {
		unsigned int cursor_width = 0;

		iosys_map_memcpy_from(wb->line, &primary->data[0],
				      hermes_kms_pixel_offset(primary,
							      wb->primary_src.x1,
							      wb->primary_src.y1 + y),
				      width * sizeof(*wb->line));
		if (cursor->fb && (int)y >= shown->y1 && (int)y < shown->y2) {
			cursor_width = drm_rect_width(shown);
			iosys_map_memcpy_from(wb->cursor_line, &cursor->data[0],
					      hermes_kms_pixel_offset(cursor,
								      wb->cursor_src.x1,
								      wb->cursor_src.y1 +
								      y - shown->y1),
					      cursor_width * sizeof(*wb->cursor_line));
		}
		hermes_kms_compose_line(wb, width, cursor_width);
		iosys_map_memcpy_to(&wb->target.data[0],
				    hermes_kms_pixel_offset(target, 0, y),
				    wb->line, width * sizeof(*wb->line));
		cond_resched();
	}
}

/* Compose with every buffer's cache maintenance around it. */
static int hermes_kms_run_writeback(struct hermes_kms_writeback_job *wb)
{
	int ret;

	ret = drm_gem_fb_begin_cpu_access(wb->target.fb, DMA_TO_DEVICE);
	if (ret)
		return ret;
	ret = drm_gem_fb_begin_cpu_access(wb->primary.fb, DMA_FROM_DEVICE);
	if (ret)
		goto end_target;
	if (wb->cursor.fb) {
		ret = drm_gem_fb_begin_cpu_access(wb->cursor.fb, DMA_FROM_DEVICE);
		if (ret)
			goto end_primary;
	}

	hermes_kms_compose(wb);

	if (wb->cursor.fb)
		drm_gem_fb_end_cpu_access(wb->cursor.fb, DMA_FROM_DEVICE);
end_primary:
	drm_gem_fb_end_cpu_access(wb->primary.fb, DMA_FROM_DEVICE);
end_target:
	drm_gem_fb_end_cpu_access(wb->target.fb, DMA_TO_DEVICE);
	return ret;
}

/*
 * Runs in the commit's tail, after the planes' fences and before the commit is
 * done. The next commit on this CRTC waits for that, so the buffers read here
 * are still the ones on screen.
 *
 * The job ends here as well. drm_writeback_signal_completion() is for
 * completion interrupts: it leaves the cleanup to a worker that nothing waits
 * for when the card or the module goes.
 */
static void hermes_kms_writeback_atomic_commit(struct drm_connector *connector,
					       struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct hermes_kms_output *output =
		container_of(drm_connector_to_writeback(connector),
			     struct hermes_kms_output, writeback);
	struct drm_writeback_job *job = conn_state->writeback_job;
	u64 start = ktime_get_ns();
	int ret;

	conn_state->writeback_job = NULL;
	ret = hermes_kms_run_writeback(job->priv);
	if (ret)
		drm_dbg_kms(connector->dev, "%s writeback failed (%d)\n",
			    output->output_name, ret);
	trace_writeback(output, job->fb, ktime_get_ns() - start, ret);

	if (job->out_fence) {
		if (ret)
			dma_fence_set_error(job->out_fence, ret);
		dma_fence_signal(job->out_fence);
	}
	drm_writeback_cleanup_job(job);
}

static int hermes_kms_writeback_get_modes(struct drm_connector *connector)
{
	const struct hermes_kms_display_config *display =
		&to_hermes_kms(connector->dev)->display;
	int count = drm_add_modes_noedid(connector, display->max_width,
					 display->max_height);

	return count - hermes_kms_prune_modes(connector, display);
}

static const struct drm_connector_helper_funcs hermes_kms_writeback_helper_funcs = {
	.get_modes = hermes_kms_writeback_get_modes,
	.atomic_check = hermes_kms_writeback_atomic_check,
	.atomic_commit = hermes_kms_writeback_atomic_commit,
	.prepare_writeback_job = hermes_kms_writeback_prepare,
	.cleanup_writeback_job = hermes_kms_writeback_cleanup,
};

static const struct drm_connector_funcs hermes_kms_writeback_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/* Create the output's writeback connector, which can share its CRTC. */
int hermes_kms_writeback_init(struct hermes_kms_output *output)
{
	struct drm_writeback_connector *writeback = &output->writeback;
	u32 clones;
	int ret;

	drm_connector_helper_add(&writeback->base,
				 &hermes_kms_writeback_helper_funcs);
	ret = drm_writeback_connector_init(&output->hdev->drm, writeback,
					   &hermes_kms_writeback_funcs, NULL,
					   hermes_kms_writeback_formats,
					   ARRAY_SIZE(hermes_kms_writeback_formats),
					   drm_crtc_mask(&output->crtc));
	if (ret)
		return ret;

	clones = drm_encoder_mask(&output->encoder) |
		 drm_encoder_mask(&writeback->encoder);
	output->encoder.possible_clones = clones;
	writeback->encoder.possible_clones = clones;
	return 0;
}
