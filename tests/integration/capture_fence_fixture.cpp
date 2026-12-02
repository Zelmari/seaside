// Let a Pixman capture pass complete at a point explicitly chosen by the test.
#include "capture_fence_fixture.hpp"

#include "wlr_compat.hpp"

#include <cstdlib>
extern "C" {
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
}

static struct wlr_drm_syncobj_timeline fence;
static constinit wlr_linux_drm_syncobj_surface_v1_state surface_state = [] {
    wlr_linux_drm_syncobj_surface_v1_state value{};
    value.acquire_timeline = &fence;
    return value;
}();
static struct wlr_drm_syncobj_timeline_waiter *pending;
static wlr_drm_syncobj_timeline_ready_callback completed;
static bool enabled, signalled;
static bool hold_dma, fail_dma;
static struct wlr_drm_syncobj_timeline_waiter *held_dma;
static wlr_drm_syncobj_timeline_ready_callback dma_callback;

void capture_test_hold_dma_completion() {
    hold_dma = true;
}

void capture_test_fail_dma_pass() {
    fail_dma = true;
}

static void hold_dma_completion(struct wlr_drm_syncobj_timeline_waiter *waiter) noexcept {
    held_dma = waiter;
}

bool capture_test_dma_completed() {
    return held_dma != nullptr;
}

void capture_test_deliver_dma_completion() {
    auto *waiter = held_dma;
    held_dma = nullptr;
    dma_callback(waiter);
}

static void require(bool condition) noexcept {
    if (!condition) {
        std::abort();
    }
}

void capture_test_enable_fences(struct wlr_renderer *renderer) {
    enabled = renderer->features.timeline = true;
}

void capture_test_disable_fences(struct wlr_renderer *renderer) {
    require(!pending);
    enabled = renderer->features.timeline = false;
}

bool capture_test_fence_pending(void) {
    return pending != nullptr;
}

void capture_test_complete_fence(void) {
    require(pending);
    signalled = true;
    completed(pending);
}

extern "C" {
struct wlr_linux_drm_syncobj_surface_v1_state *
__real_wlr_linux_drm_syncobj_v1_get_surface_state(struct wlr_surface *surface);
struct wlr_linux_drm_syncobj_surface_v1_state *
__wrap_wlr_linux_drm_syncobj_v1_get_surface_state(struct wlr_surface *surface) {
    return enabled ? &surface_state : __real_wlr_linux_drm_syncobj_v1_get_surface_state(surface);
}

bool __wrap_wlr_linux_drm_syncobj_v1_state_add_release_point(
    struct wlr_linux_drm_syncobj_surface_v1_state *state, struct wlr_drm_syncobj_timeline *timeline,
    uint64_t point, struct wl_event_loop *loop) {
    return enabled && state == &surface_state && timeline == &fence && point > 0 && loop;
}

struct wlr_drm_syncobj_timeline *__real_wlr_drm_syncobj_timeline_create(int fd);
struct wlr_drm_syncobj_timeline *__wrap_wlr_drm_syncobj_timeline_create(int fd) {
    if (enabled) {
        require(fd == -1);
        return &fence;
    }
    return __real_wlr_drm_syncobj_timeline_create(fd);
}

void __real_wlr_drm_syncobj_timeline_unref(struct wlr_drm_syncobj_timeline *timeline);
void __wrap_wlr_drm_syncobj_timeline_unref(struct wlr_drm_syncobj_timeline *timeline) {
    if (timeline != &fence) {
        __real_wlr_drm_syncobj_timeline_unref(timeline);
    }
}

bool __real_wlr_drm_syncobj_timeline_waiter_init(struct wlr_drm_syncobj_timeline_waiter *waiter,
                                                 struct wlr_drm_syncobj_timeline *timeline,
                                                 uint64_t point, uint32_t flags,
                                                 struct wl_event_loop *loop,
                                                 wlr_drm_syncobj_timeline_ready_callback callback);
bool __wrap_wlr_drm_syncobj_timeline_waiter_init(struct wlr_drm_syncobj_timeline_waiter *waiter,
                                                 struct wlr_drm_syncobj_timeline *timeline,
                                                 uint64_t point, uint32_t flags,
                                                 struct wl_event_loop *loop,
                                                 wlr_drm_syncobj_timeline_ready_callback callback) {
    if (timeline != &fence) {
        if (hold_dma) {
            hold_dma = false;
            dma_callback = callback;
            callback = hold_dma_completion;
        }
        return __real_wlr_drm_syncobj_timeline_waiter_init(waiter, timeline, point, flags, loop,
                                                           callback);
    }
    require(enabled && point && flags == 0 && loop && !pending);
    signalled = false;
    completed = callback;
    pending = waiter;
    return true;
}

void __real_wlr_drm_syncobj_timeline_waiter_finish(struct wlr_drm_syncobj_timeline_waiter *waiter);
void __wrap_wlr_drm_syncobj_timeline_waiter_finish(struct wlr_drm_syncobj_timeline_waiter *waiter) {
    if (waiter == pending) {
        pending = nullptr;
    } else {
        __real_wlr_drm_syncobj_timeline_waiter_finish(waiter);
    }
}

bool __real_wlr_drm_syncobj_timeline_check(struct wlr_drm_syncobj_timeline *timeline,
                                           uint64_t point, uint32_t flags, bool *result);
bool __wrap_wlr_drm_syncobj_timeline_check(struct wlr_drm_syncobj_timeline *timeline,
                                           uint64_t point, uint32_t flags, bool *result) {
    if (timeline != &fence) {
        return __real_wlr_drm_syncobj_timeline_check(timeline, point, flags, result);
    }
    require(point && flags);
    *result = signalled;
    return true;
}

struct wlr_render_pass *
__real_wlr_renderer_begin_buffer_pass(struct wlr_renderer *renderer, struct wlr_buffer *buffer,
                                      const struct wlr_buffer_pass_options *options);
struct wlr_render_pass *
__wrap_wlr_renderer_begin_buffer_pass(struct wlr_renderer *renderer, struct wlr_buffer *buffer,
                                      const struct wlr_buffer_pass_options *options) {
    if (fail_dma && options && options->signal_timeline) {
        fail_dma = false;
        return nullptr;
    }
    if (options && options->signal_timeline == &fence) {
        struct wlr_buffer_pass_options copy = *options;
        copy.signal_timeline = nullptr;
        return __real_wlr_renderer_begin_buffer_pass(renderer, buffer, &copy);
    }
    return __real_wlr_renderer_begin_buffer_pass(renderer, buffer, options);
}

void __real_wlr_render_pass_add_texture(struct wlr_render_pass *pass,
                                        const struct wlr_render_texture_options *options);
void __wrap_wlr_render_pass_add_texture(struct wlr_render_pass *pass,
                                        const struct wlr_render_texture_options *options) {
    if (options->wait_timeline == &fence) {
        struct wlr_render_texture_options copy = *options;
        copy.wait_timeline = nullptr;
        __real_wlr_render_pass_add_texture(pass, &copy);
        return;
    }
    __real_wlr_render_pass_add_texture(pass, options);
}
}
