#include "scene_blur_gles.hpp"
#include "wlr_compat.hpp"

#include <GLES3/gl31.h>
#include <algorithm>
#include <array>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
}

// Straight byte-domain convolution, independent of both production filters.
static std::vector<uint32_t> reference(std::vector<uint32_t> pixels, int w, int h, int radius,
                                       int passes) {
    std::vector<uint32_t> next(pixels.size());
    for (int axis = 0; axis < 2 * passes; ++axis) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint32_t result = 0xff000000;
                for (int shift : {16, 8, 0}) {
                    unsigned sum = 0;
                    for (int i = -radius; i <= radius; ++i) {
                        int sx = std::clamp(x + (axis % 2 ? 0 : i), 0, w - 1);
                        int sy = std::clamp(y + (axis % 2 ? i : 0), 0, h - 1);
                        sum += (pixels[sy * w + sx] >> shift) & 255;
                    }
                    result |= (sum / (2 * radius + 1)) << shift;
                }
                next[y * w + x] = result;
            }
        }
        pixels.swap(next);
    }
    return pixels;
}

static bool check(wlr_renderer *renderer, int w, int h) {
    std::vector<uint32_t> source(w * h), result(w * h);
    uint32_t random = 1;
    for (auto &pixel : source) {
        random = random * 1664525 + 1013904223;
        pixel = (random >> 8) | 0xff000000;
    }
    auto *texture =
        wlr_texture_from_pixels(renderer, DRM_FORMAT_XRGB8888, w * 4, w, h, source.data());
    if (!texture) {
        return false;
    }
    bool ok = true;
    for (int radius = 1; ok && radius <= 6; ++radius) {
        for (int passes = 1; ok && passes <= 4; ++passes) {
            ok = seaside_blur_filter_gles(texture, radius, passes, result.data()) &&
                 result == reference(source, w, h, radius, passes) &&
                 eglGetCurrentContext() == EGL_NO_CONTEXT;
            if (!ok) {
                fprintf(stderr, "GLES blur mismatch at %dx%d radius=%d passes=%d\n", w, h, radius,
                        passes);
            }
        }
    }
    wlr_texture_destroy(texture);
    return ok;
}

static bool check_bindings(wlr_renderer *renderer) {
    auto *egl = wlr_gles2_renderer_get_egl(renderer);
    auto display = wlr_egl_get_display(egl);
    auto context = wlr_egl_get_context(egl);
    uint32_t pixel = 0xff808001, filtered = 0;
    auto *texture = wlr_texture_from_pixels(renderer, DRM_FORMAT_XRGB8888, 4, 1, 1, &pixel);
    if (!texture || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
        wlr_texture_destroy(texture);
        return false;
    }
    GLuint buffer, bound_texture;
    glGenBuffers(1, &buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffer);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 128, nullptr, GL_DYNAMIC_COPY);
    const bool declined = !seaside_blur_filter_gles(texture, 1, 1, &filtered);
    GLint indexed;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 0, &indexed);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    glGenTextures(1, &bound_texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, bound_texture);
    glActiveTexture(GL_TEXTURE1);
    const bool applied = seaside_blur_filter_gles(texture, 1, 1, &filtered);
    GLint unit, bound, storage;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    const bool restored = eglGetCurrentContext() == context && unit == GL_TEXTURE1 &&
                          GLuint(storage) == buffer && GLuint(bound) == bound_texture;
    glDeleteBuffers(1, &buffer);
    glDeleteTextures(1, &bound_texture);
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    wlr_texture_destroy(texture);
    return declined && GLuint(indexed) == buffer && applied && filtered == pixel && restored;
}

int main() {
    const char *device = getenv("SEASIDE_TEST_GLES_RENDER_NODE");
    if (!device) {
        puts("Set SEASIDE_TEST_GLES_RENDER_NODE to an offscreen GLES 3.1 DRM render node");
        return 77;
    }
    const int fd = open(device, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror(device);
        return 1;
    }
    auto *renderer = wlr_gles2_renderer_create_with_drm_fd(fd);
    close(fd);
    if (!renderer) {
        return 1;
    }
    const std::array<int, 2> sizes[] = {{1, 1}, {1, 19}, {23, 1}, {2, 3}, {13, 13}, {73, 39}};
    bool ok = check_bindings(renderer);
    for (auto [w, h] : sizes) {
        ok = ok && check(renderer, w, h);
    }
    wlr_renderer_destroy(renderer);
    return ok ? 0 : 1;
}
