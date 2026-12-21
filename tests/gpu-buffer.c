/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <drm_fourcc.h>
#include "../tools/hermes-gpu-scanout-test/gpu_buffer.h"

int main(void)
{
	const uint64_t tiled = UINT64_C(0x03000000006fe014);
	const int fd[] = {5, 6, 7, 8};
	uint32_t pitch[] = {4096, 512, 256, 64};
	const uint32_t offset[] = {32, 64, 96, 128};
	EGLint a[HERMES_EGL_ATTRS];

#define BUILD(n, mod) dma_buf_attributes(a, 1024, 512, DRM_FORMAT_ARGB8888, fd, pitch, offset, n, mod)
	assert(BUILD(1, DRM_FORMAT_MOD_INVALID));
	assert(a[6] == EGL_DMA_BUF_PLANE0_FD_EXT && a[7] == fd[0]);
	assert(a[8] == EGL_DMA_BUF_PLANE0_OFFSET_EXT && a[9] == 32);
	assert(a[10] == EGL_DMA_BUF_PLANE0_PITCH_EXT && a[11] == 4096);
	assert(a[12] == EGL_NONE);

	assert(BUILD(1, DRM_FORMAT_MOD_LINEAR));
	assert(a[12] == EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT && a[13] == 0);
	assert(a[14] == EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT && a[15] == 0);
	assert(a[16] == EGL_NONE);

	assert(BUILD(4, tiled));
	assert(a[42] == EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT && (uint32_t)a[43] == (uint32_t)tiled);
	assert(a[44] == EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT && (uint32_t)a[45] == tiled >> 32);
	assert(a[46] == EGL_NONE);
	assert(!BUILD(2, DRM_FORMAT_MOD_INVALID));
	assert(!BUILD(0, tiled));
	assert(!BUILD(5, tiled));
	pitch[0] = UINT32_MAX;
	assert(!BUILD(1, tiled));
#undef BUILD
	puts("GPU buffer EGL attributes: PASS");
	return 0;
}
