#include "capture_fence_fixture.hpp"
#include "wlr_compat.hpp"
extern "C" {
#include <wlr/config.h>
#include <wlr/render/drm_syncobj.h>
}
#if WLR_HAS_GLES2_RENDERER
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#endif
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>

namespace {
DmaFault fault;
bool hold_next, drawing;
int completion = -1;
int failed_acquire = -1;
std::atomic_uint drains;
unsigned submissions;
int gate = -1;
wl_event_source *held_watch;

bool inject(DmaFault desired) {
    if (fault != desired) {
        return false;
    }
    fault = DmaFault::none;
    return true;
}

#if WLR_HAS_GLES2_RENDERER
PFNEGLDUPNATIVEFENCEFDANDROIDPROC real_export;
EGLint export_completion(EGLDisplay display, EGLSyncKHR sync) {
    drawing = true;
    completion = inject(DmaFault::missing_fence) ? -1 : real_export(display, sync);
    return completion;
}
#endif
} // namespace

void capture_test_hold_dma_completion() {
    completion = -1;
    hold_next = true;
}
bool capture_test_dma_completed() {
    return held_watch != nullptr;
}
void capture_test_deliver_dma_completion() {
    wl_event_source_fd_update(held_watch, WL_EVENT_READABLE);
    held_watch = nullptr;
}
void capture_test_dma_fault(DmaFault desired) {
    completion = -1;
    fault = desired;
}
unsigned capture_test_dma_drains() {
    return drains;
}
unsigned capture_test_dma_submissions() {
    return submissions;
}
bool capture_test_fail_begin(int width, int height) {
    return width == 8 && height == 8 && inject(DmaFault::begin);
}
bool capture_test_last_draw_pending() {
    sync_file_info info{};
    return completion >= 0 && drmIoctl(completion, SYNC_IOC_FILE_INFO, &info) == 0 &&
           info.status == 0;
}
void capture_test_block_next_draw(int fd) {
    gate = fcntl(fd, F_DUPFD_CLOEXEC, 0);
}
void capture_test_wait_before_texture() {
#if WLR_HAS_GLES2_RENDERER
    if (gate < 0) {
        return;
    }
    auto create = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
    auto wait = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(eglGetProcAddress("eglWaitSyncKHR"));
    auto destroy =
        reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
    EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, gate, EGL_NONE};
    auto display = eglGetCurrentDisplay();
    auto sync = create(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
    if (sync == EGL_NO_SYNC_KHR || !wait(display, sync, 0)) {
        std::abort();
    }
    destroy(display, sync);
    gate = -1;
#endif
}

extern "C" {
#if WLR_HAS_GLES2_RENDERER
__eglMustCastToProperFunctionPointerType __real_eglGetProcAddress(const char *);
__eglMustCastToProperFunctionPointerType __wrap_eglGetProcAddress(const char *name) {
    auto proc = __real_eglGetProcAddress(name);
    if (proc && strcmp(name, "eglDupNativeFenceFDANDROID") == 0) {
        real_export = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(proc);
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(export_completion);
    }
    return proc;
}
void __real_glFinish();
void __wrap_glFinish() {
    ++drains;
    __real_glFinish();
}
#endif
int __real_wlr_drm_syncobj_timeline_export_sync_file(wlr_drm_syncobj_timeline *, uint64_t);
int __wrap_wlr_drm_syncobj_timeline_export_sync_file(wlr_drm_syncobj_timeline *timeline,
                                                     uint64_t point) {
    const int fd = __real_wlr_drm_syncobj_timeline_export_sync_file(timeline, point);
    if (inject(DmaFault::explicit_acquire)) {
        failed_acquire = fd;
    }
    return fd;
}
struct wlr_render_pass;
bool __real_wlr_render_pass_submit(wlr_render_pass *);
bool __wrap_wlr_render_pass_submit(wlr_render_pass *pass) {
    const bool ok = __real_wlr_render_pass_submit(pass);
    submissions += drawing;
    const bool failed = drawing && inject(DmaFault::submit);
    drawing = false;
    return ok && !failed;
}
wl_event_source *__real_wl_event_loop_add_fd(wl_event_loop *, int, uint32_t,
                                             wl_event_loop_fd_func_t, void *);
wl_event_source *__wrap_wl_event_loop_add_fd(wl_event_loop *loop, int fd, uint32_t mask,
                                             wl_event_loop_fd_func_t func, void *data) {
    if (fd == completion && hold_next) {
        hold_next = false;
        held_watch = __real_wl_event_loop_add_fd(loop, fd, 0, func, data);
        return held_watch;
    }
    return __real_wl_event_loop_add_fd(loop, fd, mask, func, data);
}
int __real_drmIoctl(int, unsigned long, void *);
int __wrap_drmIoctl(int fd, unsigned long request, void *arg) {
    if (request == DMA_BUF_IOCTL_IMPORT_SYNC_FILE && inject(DmaFault::publish)) {
        errno = EIO;
        return -1;
    }
    const int ret = __real_drmIoctl(fd, request, arg);
    if (ret == 0 && request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE) {
        auto *sync = static_cast<dma_buf_export_sync_file *>(arg);
        if (inject(sync->flags == DMA_BUF_SYNC_WRITE ? DmaFault::target_acquire
                                                     : DmaFault::source_acquire)) {
            failed_acquire = sync->fd;
        }
    }
    if (ret == 0 && request == SYNC_IOC_FILE_INFO) {
        if (fd == failed_acquire ||
            (!drawing && fd == completion && inject(DmaFault::completion))) {
            static_cast<sync_file_info *>(arg)->status = -EIO;
            failed_acquire = -1;
        }
    }
    return ret;
}
}
