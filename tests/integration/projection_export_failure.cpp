// Fault injection for the opt-in GLES2 render-node fixture only.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <cstdint>
#include <dlfcn.h>

struct wlr_drm_syncobj_timeline;
namespace {
bool armed, drained, signaled;
EGLContext drawing_context;
wlr_drm_syncobj_timeline *failed_timeline;
uint64_t failed_point;
} // namespace

extern "C" {
void projection_fail_next_export() {
    armed = true;
}

bool wlr_drm_syncobj_timeline_import_sync_file(wlr_drm_syncobj_timeline *timeline, uint64_t point,
                                               int fd) {
    if (armed) {
        armed = false;
        drawing_context = eglGetCurrentContext();
        failed_timeline = timeline;
        failed_point = point;
        return false;
    }
    static auto import = reinterpret_cast<decltype(&wlr_drm_syncobj_timeline_import_sync_file)>(
        dlsym(RTLD_NEXT, "wlr_drm_syncobj_timeline_import_sync_file"));
    return import(timeline, point, fd);
}

void glFinish() {
    static auto finish = reinterpret_cast<decltype(&glFinish)>(dlsym(RTLD_NEXT, "glFinish"));
    finish();
    drained |= drawing_context && drawing_context == eglGetCurrentContext();
}

bool projection_failed_pass_drained() {
    return signaled;
}

bool wlr_drm_syncobj_timeline_signal(wlr_drm_syncobj_timeline *timeline, uint64_t point) {
    static auto signal = reinterpret_cast<decltype(&wlr_drm_syncobj_timeline_signal)>(
        dlsym(RTLD_NEXT, "wlr_drm_syncobj_timeline_signal"));
    const bool ok = signal(timeline, point);
    if (timeline == failed_timeline && point == failed_point)
        signaled = ok && drained;
    return ok;
}
}
