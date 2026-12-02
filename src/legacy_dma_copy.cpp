#include "legacy_dma_copy.hpp"

#include "wlr_compat.hpp"

#include <linux/sync_file.h>
#include <memory>
#include <unistd.h>
extern "C" {
#include <wlr/config.h>
#if WLR_HAS_GLES2_RENDERER
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_texture.h>
#endif
}

namespace seaside {
int capture_sync_file_status(int fd) noexcept {
    sync_file_info info{};
    if (drmIoctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) {
        return -1;
    }
    if (info.status != 1) {
        return info.status;
    }
    // An exported syncobj point can wrap a chain. Check the unwrapped
    // fences as well as the container before accepting success.
    sync_fence_info single{};
    std::unique_ptr<sync_fence_info[]> multiple;
    if (info.num_fences > 1) {
        multiple.reset(new (std::nothrow) sync_fence_info[info.num_fences]);
        if (!multiple) {
            return -1;
        }
    }
    if (!info.num_fences) {
        return -1;
    }
    info.sync_fence_info = reinterpret_cast<uintptr_t>(multiple ? multiple.get() : &single);
    return drmIoctl(fd, SYNC_IOC_FILE_INFO, &info) == 0 ? info.status : -1;
}

#if WLR_HAS_GLES2_RENDERER
namespace {
// wlroots 0.20's GLES2 pass executes draws in add_texture, with the renderer's
// context current until submit. Vulkan records commands and can return success
// after an acquire/release fence failure; it doesn't provide this guarantee.
const auto create_sync =
    reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
const auto destroy_sync =
    reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
const auto export_sync = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
    eglGetProcAddress("eglDupNativeFenceFDANDROID"));
} // namespace

bool legacy_dma_renderer_supported(wlr_renderer *renderer) noexcept {
    return wlr_renderer_is_gles2(renderer) && renderer->features.timeline && create_sync &&
           destroy_sync && export_sync;
}

DmaSubmission submit_legacy_dma(wlr_renderer *renderer, wlr_buffer *source, wlr_buffer *target,
                                const wlr_box &box) noexcept {
    auto *texture = wlr_texture_from_buffer(renderer, source);
    if (!texture) {
        return {};
    }
    auto *pass = wlr_renderer_begin_buffer_pass(renderer, target, nullptr);
    if (!pass) {
        wlr_texture_destroy(texture);
        return {};
    }
    auto *egl = wlr_gles2_renderer_get_egl(renderer);
    if (eglGetCurrentContext() != wlr_egl_get_context(egl)) {
        wlr_render_pass_submit(pass);
        wlr_texture_destroy(texture);
        return {};
    }
    wlr_render_texture_options options{};
    options.texture = texture;
    options.src_box = {double(box.x), double(box.y), double(box.width), double(box.height)};
    options.dst_box = {0, 0, box.width, box.height};
    options.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_texture(pass, &options);

    // Capture a materialized native fence BEFORE submit restores the previous
    // context. This fence still covers the writes if submit itself fails.
    DmaSubmission result;
    const EGLDisplay display = eglGetCurrentDisplay();
    EGLSyncKHR fence = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    if (fence != EGL_NO_SYNC_KHR) {
        glFlush();
        result.fence_fd = export_sync(display, fence);
        destroy_sync(display, fence);
    }
    if (result.fence_fd >= 0 && capture_sync_file_status(result.fence_fd) < 0) {
        close(result.fence_fd);
        result.fence_fd = -1;
    }
    if (result.fence_fd < 0) {
        // Drawing already happened. Never release a buffer on an absent
        // point: finish on the SAME context while the render pass still owns it.
        glFinish();
    }
    const bool drawn = glGetError() == GL_NO_ERROR;
    result.success = wlr_render_pass_submit(pass) && drawn && result.fence_fd >= 0;
    wlr_texture_destroy(texture);
    return result;
}
#else
bool legacy_dma_renderer_supported(wlr_renderer *) noexcept {
    return false;
}
DmaSubmission submit_legacy_dma(wlr_renderer *, wlr_buffer *, wlr_buffer *,
                                const wlr_box &) noexcept {
    return {};
}
#endif
} // namespace seaside
