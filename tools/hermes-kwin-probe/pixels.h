// SPDX-License-Identifier: GPL-2.0
#pragma once

#include <QScopeGuard>
#include <QtEndian>
#include <core/graphicsbuffer.h>
#include <opengl/eglcontext.h>
#include <opengl/glframebuffer.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <vector>
#include <xf86drm.h>
#include "../hermes-gpu-scanout-test/pattern.h"
#include "../hermes-gpu-scanout-test/pattern_gl.h"

static bool drawPattern(KWin::GLFramebuffer *target, unsigned bits)
{
    const bool desktop = epoxy_is_desktop_gl();
    const GLuint program = hermes_pattern_program(!desktop);
    if (!program)
        return false;
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    KWin::GLFramebuffer::pushFramebuffer(target);
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    if (desktop)
        glDisable(GL_FRAMEBUFFER_SRGB);
    glUseProgram(program);
    glUniform1ui(glGetUniformLocation(program, "seed"), HERMES_GPU_PATTERN_SEED);
    glUniform1ui(glGetUniformLocation(program, "bits"), bits);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteVertexArrays(1, &vao);
    KWin::GLFramebuffer::popFramebuffer();
    if (auto error = glGetError()) {
        printf(" draw-error=0x%x", error);
        return false;
    }
    return true;
}

static bool readPattern(KWin::GLFramebuffer *view, unsigned bits)
{
    KWin::GLFramebuffer::pushFramebuffer(view);
    auto pop = qScopeGuard([] { KWin::GLFramebuffer::popFramebuffer(); });
    const int width = view->size().width(), height = view->size().height();
    constexpr int rows = 128;
    std::vector<uint32_t> pixels(width * rows);
    const GLenum type = bits == 8 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_INT_2_10_10_10_REV;
    for (int base = 0; base < height; base += rows) {
        const int count = std::min(rows, height - base);
        glReadPixels(0, base, width, count, GL_RGBA, type, pixels.data());
        if (auto error = glGetError()) {
            printf(" read-error=0x%x", error);
            return false;
        }
        for (int y = 0; y < count; ++y) {
            for (int x = 0; x < width; ++x) {
                const uint32_t expected = bits == 8
                    ? hermes_gpu_pattern(x, base + y, HERMES_GPU_PATTERN_SEED) | 0xff000000u
                    : hermes_gpu_pattern_rgb10a2(x, base + y, HERMES_GPU_PATTERN_SEED);
                const auto word = pixels[y * width + x];
                const uint32_t actual = bits == 8 ? qFromLittleEndian(word) : word;
                if (actual != expected) {
                    printf(" mismatch=(%d,%d) expected=%08x actual=%08x", x, base + y, expected, actual);
                    return false;
                }
            }
        }
    }
    return true;
}

// Re-export from the probe's own PRIME handle. This never acquires a live frame.
static bool verifyPixels(int fd, uint32_t handle, const KWin::DmaBufAttributes &a,
                         KWin::EglContext *context, KWin::GLFramebuffer *target)
{
    const auto format = KWin::FormatInfo::get(a.format);
    if (a.planeCount != 1 || !format || (format->bitsPerColor != 8 && format->bitsPerColor != 10)) {
        printf(" unsupported-layout");
        return false;
    }
    if (!context->makeCurrent() || !drawPattern(target, format->bitsPerColor))
        return false;
    int exported = -1;
    if (drmPrimeHandleToFD(fd, handle, DRM_CLOEXEC, &exported)) {
        printf(" re-export=%s", strerror(errno));
        return false;
    }
    KWin::DmaBufAttributes returned{};
    returned.fd[0] = KWin::FileDescriptor(exported);
    struct stat before{}, after{};
    if (fstat(a.fd[0].get(), &before) || fstat(exported, &after)
        || before.st_dev != after.st_dev || before.st_ino != after.st_ino) {
        printf(" DMA-BUF-identity=failed");
        return false;
    }
    printf(" DMA-BUF-identity=ok");
    returned.width = a.width;
    returned.height = a.height;
    returned.planeCount = 1;
    returned.format = a.format;
    returned.modifier = a.modifier;
    returned.device = a.device;
    returned.pitch = a.pitch;
    returned.offset = a.offset;
    const auto texture = context->importDmaBufAsTexture(returned);
    if (!texture) {
        printf(" re-import=failed");
        return false;
    }
    KWin::GLFramebuffer view(texture.get());
    return view.valid() && readPattern(&view, format->bitsPerColor);
}
