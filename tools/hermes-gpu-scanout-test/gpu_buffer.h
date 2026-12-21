/* SPDX-License-Identifier: GPL-2.0 */
#ifndef HERMES_GPU_BUFFER_H
#define HERMES_GPU_BUFFER_H

#include <inttypes.h>
#include <limits.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include "modifiers.h"

struct modifier_list {
	uint64_t *mods;
	size_t count;
};

static inline void modifier_list_free(struct modifier_list *list)
{
	free(list->mods);
	list->mods = NULL;
	list->count = 0;
}

/*
 * The GPU's modifiers for `format`, split the way compositors use them:
 * renderable layouts can be EGL render targets, external-only ones can only
 * be sampled through GL_TEXTURE_EXTERNAL_OES. INVALID is never listed.
 */
static inline int query_render_modifiers(EGLDisplay display, uint32_t format,
	struct modifier_list *renderable, struct modifier_list *external_only)
{
	PFNEGLQUERYDMABUFMODIFIERSEXTPROC query =
		(PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
	EGLint count = 0, returned = 0;
	int result = -1;

	renderable->mods = NULL; renderable->count = 0;
	if (external_only) { external_only->mods = NULL; external_only->count = 0; }
	if (!query || !query(display, (EGLint)format, 0, NULL, NULL, &count) ||
	    count < 1 || count > 4096) return -1;
	EGLuint64KHR *mods = calloc((size_t)count, sizeof(*mods));
	EGLBoolean *external = calloc((size_t)count, sizeof(*external));
	renderable->mods = calloc((size_t)count, sizeof(*renderable->mods));
	if (external_only) external_only->mods = calloc((size_t)count, sizeof(*external_only->mods));
	if (mods && external && renderable->mods && (!external_only || external_only->mods) &&
	    query(display, (EGLint)format, count, mods, external, &returned) &&
	    returned > 0 && returned <= count) {
		for (int i = 0; i < returned; i++) {
			if (mods[i] == HERMES_MOD_INVALID) continue;
			if (!external[i]) renderable->mods[renderable->count++] = mods[i];
			else if (external_only) external_only->mods[external_only->count++] = mods[i];
		}
		result = 0;
	}
	free(mods); free(external);
	if (result) {
		modifier_list_free(renderable);
		if (external_only) modifier_list_free(external_only);
	}
	return result;
}

/* Implicit allocations need no explicit candidate list. A named modifier
 * must be renderable for this fourcc, even if GBM can allocate it. */
static inline int render_candidates(EGLDisplay display, uint32_t format,
			     struct modifier_request request, struct modifier_list *list)
{
	*list = (struct modifier_list){0};
	if (request.source == MODIFIERS_IMPLICIT)
		return 0;
	if (query_render_modifiers(display, format, list, NULL) || !list->count) {
		fprintf(stderr, "FAIL: no renderable EGL layouts for format 0x%08x\n", format);
		modifier_list_free(list);
		return -1;
	}
	if (request.source == MODIFIERS_EXACT) {
		if (!hermes_mod_contains(list->mods, list->count, request.value)) {
			fprintf(stderr, "FAIL: GPU does not advertise renderable 0x%016" PRIx64
				" for format 0x%08x\n", request.value, format);
			modifier_list_free(list);
			return -1;
		}
		list->mods[0] = request.value;
		list->count = 1;
	}
	return 0;
}

/* Implicit exchange starts at allocation. Never discard an explicit layout
 * to make a failed import pass. A queried GBM hint is diagnostic only. */
static inline struct gbm_bo *allocate_render_bo(struct gbm_device *gbm, uint32_t w, uint32_t h,
					uint32_t format, const struct modifier_list *list,
					bool implicit, uint64_t *modifier)
{
	struct gbm_bo *bo;

	if (implicit) {
		bo = gbm_bo_create(gbm, w, h, format, GBM_BO_USE_RENDERING);
		if (!bo)
			return NULL;
		printf("implicit GBM allocation, queried modifier=0x%016" PRIx64 "\n",
		       gbm_bo_get_modifier(bo));
		/* Packed ARGB8888 with an unknown layout cannot describe aux planes. */
		if (gbm_bo_get_plane_count(bo) != 1) {
			fprintf(stderr, "FAIL: implicit ARGB8888 needs one memory plane\n");
			gbm_bo_destroy(bo);
			return NULL;
		}
		*modifier = HERMES_MOD_INVALID;
		return bo;
	}

	if (!list->count)
		return NULL;
	bo = gbm_bo_create_with_modifiers2(gbm, w, h, format, list->mods,
					    (unsigned int)list->count, GBM_BO_USE_RENDERING);
	if (!bo)
		return NULL;
	*modifier = gbm_bo_get_modifier(bo);
	if (*modifier == HERMES_MOD_INVALID ||
	    !hermes_mod_contains(list->mods, list->count, *modifier)) {
		fprintf(stderr, "FAIL: GBM chose 0x%016" PRIx64 " outside the candidates\n", *modifier);
		gbm_bo_destroy(bo);
		return NULL;
	}
	return bo;
}

/* Six image attributes, up to ten words per plane and the terminator. */
#define HERMES_EGL_ATTRS (6 + 4 * 10 + 1)

static inline bool dma_buf_attributes(EGLint a[HERMES_EGL_ATTRS], uint32_t w, uint32_t h,
			       uint32_t format, const int *fd, const uint32_t *pitch,
			       const uint32_t *offset, unsigned int planes, uint64_t modifier)
{
	static const EGLint keys[4][5] = {
		{EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
		 EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
		{EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
		 EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
		{EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
		 EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
		{EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
		 EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}
	};
	const EGLint image[] = {EGL_WIDTH, (EGLint)w, EGL_HEIGHT, (EGLint)h,
		EGL_LINUX_DRM_FOURCC_EXT, (EGLint)format};
	const unsigned int fields = modifier == HERMES_MOD_INVALID ? 3 : 5;
	size_t n = sizeof(image) / sizeof(*image);

	if (!planes || planes > 4 || (fields == 3 && planes != 1))
		return false;
	memcpy(a, image, sizeof(image));
	for (unsigned int i = 0; i < planes; i++) {
		if (fd[i] < 0 || !pitch[i] || pitch[i] > INT_MAX || offset[i] > INT_MAX)
			return false;
		const EGLint values[] = {fd[i], (EGLint)offset[i], (EGLint)pitch[i],
			(EGLint)(uint32_t)modifier, (EGLint)(uint32_t)(modifier >> 32)};
		for (unsigned int k = 0; k < fields; k++) {
			a[n++] = keys[i][k];
			a[n++] = values[k];
		}
	}
	a[n] = EGL_NONE;
	return true;
}

#endif
