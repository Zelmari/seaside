// Only loaded by the Pixman projection-sync scenario. wlroots owns the real
// protocol objects, cached surface states, merger references and scene build.
// Model kernel handles and record the acquire/release metadata of each pass.
#include "wlr_scene_compat.hpp"

#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <map>
#include <unistd.h>

extern "C" {
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
struct wlr_drm_syncobj_merger *wlr_drm_syncobj_merger_ref(struct wlr_drm_syncobj_merger *);
void wlr_drm_syncobj_merger_unref(struct wlr_drm_syncobj_merger *);
}

namespace {
constexpr uint32_t client_handle = 1;
uint32_t next_handle = client_handle;
unsigned published;
bool has_acquire;
bool upload_ready = true;
bool upload_available = true;
int upload_fd = -1;
int available_fd = -1;
std::map<uint32_t, wlr_drm_syncobj_merger *> consumer_handles;

void check_acquire(wlr_scene_buffer *buffer, int, int, void *) noexcept {
    auto *timeline = buffer->WLR_PRIVATE.wait_timeline;
    has_acquire |=
        timeline && timeline->handle == client_handle && buffer->WLR_PRIVATE.wait_point == 11;
}
} // namespace

extern "C" {
unsigned projection_test_consumers() {
    return consumer_handles.size();
}
unsigned projection_test_releases() {
    return published;
}
void projection_test_reset() {
    if (!consumer_handles.empty() || upload_fd >= 0 || available_fd >= 0)
        std::abort();
    published = 0;
}
void projection_test_complete_consumer() {
    auto it = consumer_handles.begin();
    if (it == consumer_handles.end())
        std::abort();
    wlr_drm_syncobj_merger_unref(it->second);
    consumer_handles.erase(it);
}
void projection_test_block_upload(bool available) {
    upload_ready = false;
    upload_available = available;
}
static void notify_waiter(int &fd) {
    const uint64_t one = 1;
    if (write(fd, &one, sizeof(one)) != sizeof(one))
        std::abort();
    close(fd);
    fd = -1;
}
void projection_test_submit_upload() {
    notify_waiter(available_fd);
    upload_available = true;
}
void projection_test_complete_upload() {
    notify_waiter(upload_fd);
    upload_ready = true;
}
int drmGetCap(int, uint64_t cap, uint64_t *value) {
    *value = cap == DRM_CAP_SYNCOBJ_TIMELINE;
    return 0;
}
int drmIoctl(int, unsigned long request, void *data) {
    if (request == DRM_IOCTL_SYNCOBJ_EVENTFD) {
        auto *event = static_cast<drm_syncobj_eventfd *>(data);
        if (event->flags != 0 && event->flags != DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) {
            errno = EINVAL;
            return -1;
        }
        if (event->handle == client_handle && event->point == 11 && !upload_ready) {
            int &fd = event->flags ? available_fd : upload_fd;
            fd = dup(event->fd);
            return fd >= 0 ? 0 : -1;
        }
    }
    errno = ENOENT; // manager's invalid-handle EVENTFD probe
    return -1;
}
int drmSyncobjCreate(int, uint32_t, uint32_t *handle) {
    *handle = ++next_handle;
    return 0;
}
int drmSyncobjFDToHandle(int, int, uint32_t *handle) {
    *handle = client_handle;
    return 0;
}
int drmSyncobjDestroy(int, uint32_t) {
    return 0;
}
int drmSyncobjTimelineWait(int, uint32_t *handles, uint64_t *, unsigned, int64_t, unsigned flags,
                           uint32_t *) {
    if (*handles != client_handle || upload_ready)
        return 0;
    if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)
        return upload_available ? 0 : -ETIME;
    return upload_available || (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) ? -ETIME : -EINVAL;
}
int drmSyncobjTimelineSignal(int, const uint32_t *handles, uint64_t *points, uint32_t count) {
    if (count == 1 && *handles == client_handle && *points == 19) {
        ++published;
    }
    return 0;
}
bool wlr_scene_output_build_state(wlr_scene_output *output, wlr_output_state *state,
                                  const wlr_scene_output_state_options *options) {
    has_acquire = false;
    wlr_scene_output_for_each_buffer(output, check_acquire, nullptr);
    static auto build = reinterpret_cast<decltype(&wlr_scene_output_build_state)>(
        dlsym(RTLD_NEXT, "wlr_scene_output_build_state"));
    return build(output, state, options);
}
bool wlr_linux_drm_syncobj_v1_state_add_release_point(wlr_linux_drm_syncobj_surface_v1_state *sync,
                                                      wlr_drm_syncobj_timeline *timeline,
                                                      uint64_t point, wl_event_loop *loop) {
    // The native scene helper may consult a newly created protocol object.
    // wlroots ignores this call; it is not a consumer of the retained merger.
    if (!sync->acquire_timeline && !sync->WLR_PRIVATE.release_merger) {
        return true;
    }
    if (!has_acquire || !sync->WLR_PRIVATE.release_merger ||
        sync->WLR_PRIVATE.release_point != 19 || !timeline || !point || !loop || published) {
        std::abort();
    }
    if (!consumer_handles.contains(timeline->handle)) {
        consumer_handles.emplace(timeline->handle,
                                 wlr_drm_syncobj_merger_ref(sync->WLR_PRIVATE.release_merger));
    }
    return true;
}
}
