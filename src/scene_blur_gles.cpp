#include "scene_blur_gles.hpp"
#include "wlr_compat.hpp"

#include <GLES3/gl31.h>
#include <limits>
#include <new>
#include <stdio.h>
#include <string.h>

extern "C" {
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
}

namespace {

// Run between wlroots passes on the renderer's own context. This orders the
// draw into the compositor-owned target and its subsequent texture fetches.
struct CurrentContext {
    EGLDisplay display, previous_display = eglGetCurrentDisplay();
    EGLContext previous = eglGetCurrentContext();
    EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
    bool current, switched;

    explicit CurrentContext(wlr_renderer *renderer) {
        auto *egl = wlr_gles2_renderer_get_egl(renderer);
        display = wlr_egl_get_display(egl);
        EGLContext context = wlr_egl_get_context(egl);
        current = eglQueryAPI() == EGL_OPENGL_ES_API;
        switched = current && previous != context &&
                   eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
        current = current && (previous == context || switched);
    }
    ~CurrentContext() {
        if (switched) {
            eglMakeCurrent(previous == EGL_NO_CONTEXT ? display : previous_display, draw, read,
                           previous);
        }
    }
};

constexpr const char shader_source[] = R"(#version 310 es
precision highp float;
precision highp int;
layout(local_size_x=8, local_size_y=8) in;
layout(binding=0) uniform highp sampler2D backdrop;
layout(std430, binding=0) readonly buffer Input { uint src[]; };
layout(std430, binding=1) writeonly buffer Output { uint dst[]; };
layout(location=0) uniform ivec2 size;
layout(location=1) uniform int radius;
layout(location=2) uniform int axis_pass;
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, size))) return;
    ivec2 step_by = (axis_pass % 2 == 0) ? ivec2(1, 0) : ivec2(0, 1);
    uvec3 sum = uvec3(0);
    for (int i = -radius; i <= radius; ++i) {
        ivec2 q = clamp(p + i * step_by, ivec2(0), size - 1);
        if (axis_pass == 0) {
            sum += uvec3(round(texelFetch(backdrop, q, 0).rgb * 255.0));
        } else {
            uint rgb = src[q.y * size.x + q.x];
            sum += (uvec3(rgb >> 16, rgb >> 8, rgb) & 255u);
        }
    }
    uvec3 color = sum / uint(2 * radius + 1);
    dst[p.y * size.x + p.x] = 0xff000000u | (color.r << 16) | (color.g << 8) | color.b;
}
)";

static GLuint compile_filter() {
    int major = 0, minor = 0;
    auto *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    if (!version || sscanf(version, "OpenGL ES %d.%d", &major, &minor) != 2 || major < 3 ||
        (major == 3 && minor < 1)) {
        return 0;
    }
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    const char *source = shader_source;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    glDeleteShader(shader);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

struct Filter {
    wl_listener destroy;
    GLuint program, buffers[2], sampler;
    GLsizeiptr capacity;
};

static void destroy_filter(wl_listener *listener, void *data) noexcept {
    Filter *filter = wl_container_of(listener, filter, destroy);
    wl_list_remove(&listener->link);
    CurrentContext context(static_cast<wlr_renderer *>(data));
    if (context.current && filter->program) {
        glDeleteProgram(filter->program);
        glDeleteBuffers(2, filter->buffers);
        glDeleteSamplers(1, &filter->sampler);
    }
    delete filter;
}

static Filter *get_filter(wlr_renderer *renderer) {
    Filter *filter = nullptr;
    if (auto *listener = wl_signal_get(&renderer->events.destroy, destroy_filter)) {
        return wl_container_of(listener, filter, destroy);
    }
    filter = new (std::nothrow) Filter{};
    if (filter) {
        filter->destroy.notify = destroy_filter;
        wl_signal_add(&renderer->events.destroy, &filter->destroy);
        filter->program = compile_filter();
        if (filter->program) {
            glGenBuffers(2, filter->buffers);
            glGenSamplers(1, &filter->sampler);
            glSamplerParameteri(filter->sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glSamplerParameteri(filter->sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
    }
    return filter;
}

// A compute pass only touches these bindings; no framebuffer, viewport,
// texture parameters, blending, pack/unpack or raster state is modified.
struct ComputeBindings {
    GLint program, unit, texture, sampler, storage;
    GLint indexed[2];

    ComputeBindings() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage);
        for (GLuint i = 0; i < 2; ++i) {
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, i, &indexed[i]);
        }
    }
    ~ComputeBindings() {
        if (!indexed[0] && !indexed[1]) {
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage);
        glBindSampler(0, sampler);
        glBindTexture(GL_TEXTURE_2D, texture);
        glActiveTexture(unit);
        glUseProgram(program);
    }
};

} // namespace

bool seaside_blur_filter_gles(wlr_texture *texture, int radius, int passes, uint32_t *pixels) {
    if (!wlr_texture_is_gles2(texture)) {
        return false;
    }
    wlr_gles2_texture_attribs attribs;
    wlr_gles2_texture_get_attribs(texture, &attribs);
    if (attribs.target != GL_TEXTURE_2D) {
        return false;
    }
    CurrentContext context(texture->renderer);
    if (!context.current) {
        return false;
    }
    Filter *filter = get_filter(texture->renderer);
    if (!filter || !filter->program) {
        return false;
    }
    ComputeBindings saved;
    // Do not disturb an external user's buffer range bindings. wlroots'
    // ordinary GLES scene pass does not bind any shader storage buffers.
    if (saved.indexed[0] || saved.indexed[1]) {
        return false;
    }
    glBindTexture(GL_TEXTURE_2D, attribs.tex);
    glBindSampler(0, filter->sampler);
    glUseProgram(filter->program);
    const uint64_t count = uint64_t{texture->width} * texture->height;
    // The compute shader indexes pixels with signed GLSL ints.
    if (count > std::numeric_limits<GLint>::max() ||
        count > std::numeric_limits<GLsizeiptr>::max() / sizeof(*pixels)) {
        return false;
    }
    const auto width = static_cast<GLint>(texture->width);
    const auto height = static_cast<GLint>(texture->height);
    const auto bytes = static_cast<GLsizeiptr>(count * sizeof(*pixels));
    if (bytes > filter->capacity) {
        for (GLuint buffer : filter->buffers) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
            glBufferData(GL_SHADER_STORAGE_BUFFER, bytes, nullptr, GL_DYNAMIC_COPY);
        }
        if (glGetError() != GL_NO_ERROR) {
            return false;
        }
        filter->capacity = bytes;
    }
    glUniform2i(0, width, height);
    glUniform1i(1, radius);
    for (int i = 0; i < 2 * passes; ++i) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, filter->buffers[i % 2]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, filter->buffers[(i + 1) % 2]);
        glUniform1i(2, i);
        glDispatchCompute((width + 7) / 8, (height + 7) / 8, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    // The final vertical pass writes buffer 0. A synchronized read mapping
    // waits for all of its dependencies, including the original scene reads.
    // Keep the existing immutable patch format and bytewise no-damage check.
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, filter->buffers[0]);
    const void *data = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, bytes, GL_MAP_READ_BIT);
    if (!data) {
        glFinish();
        return false;
    }
    memcpy(pixels, data, bytes);
    const bool valid = glUnmapBuffer(GL_SHADER_STORAGE_BUFFER) && glGetError() == GL_NO_ERROR;
    if (!valid) {
        glFinish();
    }
    return valid;
}

bool seaside_blur_waits_gles(wlr_renderer *renderer) {
    return wlr_renderer_is_gles2(renderer) && renderer->features.timeline;
}

bool seaside_blur_finish_gles(wlr_renderer *renderer) {
    if (!wlr_renderer_is_gles2(renderer)) {
        return true;
    }
    const CurrentContext context(renderer);
    if (context.current) {
        glFinish();
    }
    return context.current;
}

bool seaside_blur_uses_cpu_gles(wlr_renderer *renderer) {
    if (!wlr_renderer_is_gles2(renderer)) {
        return false;
    }
    const CurrentContext context(renderer);
    const auto *name =
        context.current ? reinterpret_cast<const char *>(glGetString(GL_RENDERER)) : nullptr;
    return name && (strstr(name, "llvmpipe") || strstr(name, "softpipe"));
}
