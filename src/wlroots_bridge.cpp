#include "wlroots_bridge.hpp"

#include "wlr_compat.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <type_traits>

extern "C" {
#include <wlr/backend.h>
#include <wlr/config.h>
#if WLR_HAS_GLES2_RENDERER
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#endif
#if WLR_HAS_VULKAN_RENDERER && __has_include(<vulkan/vulkan_core.h>)
#include <wlr/render/vulkan.h>
#endif
#include <wlr/render/allocator.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/util/transform.h>

// Exported by the pinned wlroots 0.20 ABI (render/drm_syncobj_merger.h).
// Share its merger with capture and native scene consumers, including after
// the client's syncobj surface has been destroyed.
struct wlr_drm_syncobj_merger *wlr_drm_syncobj_merger_ref(struct wlr_drm_syncobj_merger *);
void wlr_drm_syncobj_merger_unref(struct wlr_drm_syncobj_merger *);
struct wlr_drm_syncobj_merger *wlr_drm_syncobj_merger_create(struct wlr_drm_syncobj_timeline *,
                                                             uint64_t);
}

struct surface_sync_tracking {
    struct wlr_addon addon;
    struct wlr_surface *surface;
    struct wl_listener client_commit, commit;
    struct wlr_surface_synced synced;
    struct wlr_linux_drm_syncobj_surface_v1_state pending, current;
};

struct compositor_sync_tracking {
    struct wl_listener new_surface, destroy;
};

static_assert(std::is_standard_layout_v<surface_sync_tracking>);
static_assert(std::is_standard_layout_v<compositor_sync_tracking>);

static void destroy_surface_sync(struct wlr_addon *addon) noexcept {
    struct surface_sync_tracking *tracking = wl_container_of(addon, tracking, addon);
    wl_list_remove(&tracking->commit.link);
    wl_list_remove(&tracking->client_commit.link);
    if (tracking->synced.surface) {
        wlr_surface_synced_finish(&tracking->synced);
    }
    wlr_addon_finish(addon);
    delete tracking;
}

static const struct wlr_addon_interface surface_sync_tracking_impl = {
    .name = "seaside-surface-sync-tracking", .destroy = destroy_surface_sync};

using SyncState = struct wlr_linux_drm_syncobj_surface_v1_state;
static thread_local size_t explicit_attachments;

bool seaside_wlr_has_explicit_attachments() {
    return explicit_attachments != 0;
}

static void unref_attachment(const SyncState &state) {
    wlr_drm_syncobj_timeline_unref(state.acquire_timeline);
    wlr_drm_syncobj_timeline_unref(state.WLR_PRIVATE.release_timeline);
    wlr_drm_syncobj_merger_unref(state.WLR_PRIVATE.release_merger);
}

static void finish_attachment(void *data) noexcept {
    auto *state = static_cast<SyncState *>(data);
    if (state->acquire_timeline) {
        --explicit_attachments;
        if (state->WLR_PRIVATE.committed && !state->WLR_PRIVATE.release_merger) {
            // A cached attachment was discarded (e.g. surface destruction)
            // without ever being applied or sampled.
            wlr_drm_syncobj_timeline_signal(state->WLR_PRIVATE.release_timeline,
                                            state->WLR_PRIVATE.release_point);
        }
    }
    unref_attachment(*state);
}

static void move_attachment(void *destination, void *source) noexcept {
    auto *src = static_cast<SyncState *>(source);
    if (src->WLR_PRIVATE.committed) {
        finish_attachment(destination);
        *static_cast<SyncState *>(destination) = *src;
        *src = {};
    }
}

static const wlr_surface_synced_impl attachment_impl{.state_size = sizeof(SyncState),
                                                     .init_state = nullptr,
                                                     .finish_state = finish_attachment,
                                                     .move_state = move_attachment,
                                                     .commit = nullptr};

static bool fractional_box(const struct wlr_fbox &box) {
    return box.x != std::floor(box.x) || box.y != std::floor(box.y) ||
           box.width != std::floor(box.width) || box.height != std::floor(box.height);
}

static void preserve_viewport_damage(struct wlr_surface_state &pending) {
    if (!pixman_region32_not_empty(&pending.surface_damage) || !pending.viewport.has_src ||
        !fractional_box(pending.viewport.src) || !pending.width || !pending.height) {
        return;
    }
    const auto &src = pending.viewport.src;
    int width = pending.buffer_width, height = pending.buffer_height;
    wlr_output_transform_coords(pending.transform, &width, &height);
    const auto inverse = wlr_output_transform_invert(pending.transform);
    // client_commit runs after wlroots clips surface_damage to the pending
    // destination. Map each edge before rounding, allowing one texel for
    // filtering at a fractional boundary. Clamp before integer conversion
    // since the viewport protocol validates the source later in this signal.
    const auto edge = [](int pos, double origin, double extent, int dst, int scale, int limit,
                         bool upper) {
        const double pixel = (origin + extent * pos / dst) * scale;
        return static_cast<int>(std::clamp(upper ? std::ceil(pixel) + 1 : std::floor(pixel) - 1,
                                           0.0, static_cast<double>(limit)));
    };
    int count;
    const auto *rects = pixman_region32_rectangles(&pending.surface_damage, &count);
    for (int i = 0; i < count; ++i) {
        const auto &r = rects[i];
        int x1 = edge(r.x1, src.x, src.width, pending.width, pending.scale, width, false);
        int x2 = edge(r.x2, src.x, src.width, pending.width, pending.scale, width, true);
        int y1 = edge(r.y1, src.y, src.height, pending.height, pending.scale, height, false);
        int y2 = edge(r.y2, src.y, src.height, pending.height, pending.scale, height, true);
        wlr_box box{x1, y1, x2 - x1, y2 - y1};
        wlr_box_transform(&box, &box, inverse, width, height);
        pixman_region32_union_rect(&pending.buffer_damage, &pending.buffer_damage, box.x, box.y,
                                   box.width, box.height);
    }
    pending.committed |= WLR_SURFACE_STATE_BUFFER_DAMAGE;
    // wlroots 0.20 unions these two regions after an integer-source
    // conversion. The buffer region now contains the entire contribution;
    // converting it twice could add a whole buffer-scale block.
    pixman_region32_clear(&pending.surface_damage);
}

struct upload_wait {
    struct wlr_drm_syncobj_timeline_waiter waiter;
    struct wl_listener destroy;
    struct wlr_surface *surface;
    uint32_t seq;
};

static void finish_upload_wait(upload_wait *wait) {
    wl_list_remove(&wait->destroy.link);
    wlr_drm_syncobj_timeline_waiter_finish(&wait->waiter);
    delete wait;
}

static void upload_ready(struct wlr_drm_syncobj_timeline_waiter *waiter) noexcept {
    upload_wait *wait = wl_container_of(waiter, wait, waiter);
    auto *surface = wait->surface;
    auto seq = wait->seq;
    finish_upload_wait(wait);
    wlr_surface_unlock_cached(surface, seq);
}

static void cancel_upload_wait(struct wl_listener *listener, void *) noexcept {
    upload_wait *wait = wl_container_of(listener, wait, destroy);
    finish_upload_wait(wait);
}

static bool prepare_cpu_upload(struct wlr_surface *surface, const SyncState &sync) {
    // DMA-BUF import doesn't read pixels. SHM upload can read immediately in
    // wlroots' commit handler, before a scene node or render pass even exists.
    wlr_dmabuf_attributes dmabuf{};
    if (wlr_buffer_get_dmabuf(surface->pending.buffer, &dmabuf)) {
        return true;
    }
    bool ready = false;
    // A zero-time TIMELINE_WAIT needs WAIT_FOR_SUBMIT to probe a point
    // which hasn't materialized yet. EVENTFD instead takes flags=0 to
    // notify on signal, including for a future point.
    if (!wlr_drm_syncobj_timeline_check(sync.acquire_timeline, sync.acquire_point,
                                        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &ready)) {
        return false;
    }
    if (ready) {
        return true;
    }
    auto *wait = new (std::nothrow) upload_wait{};
    auto *display = wl_client_get_display(wl_resource_get_client(surface->resource));
    if (!wait || !wlr_drm_syncobj_timeline_waiter_init(
                     &wait->waiter, sync.acquire_timeline, sync.acquire_point, 0,
                     wl_display_get_event_loop(display), upload_ready)) {
        delete wait;
        return false;
    }
    wait->surface = surface;
    wait->seq = wlr_surface_lock_pending(surface);
    wait->destroy.notify = cancel_upload_wait;
    wl_signal_add(&surface->events.destroy, &wait->destroy);
    return true;
}

static void track_pending_attachment(struct wl_listener *listener, void *) noexcept {
    struct surface_sync_tracking *tracking = wl_container_of(listener, tracking, client_commit);
    auto *surface = tracking->surface;
    preserve_viewport_damage(surface->pending);
    if (!tracking->synced.surface || !(surface->pending.committed & WLR_SURFACE_STATE_BUFFER)) {
        return;
    }
    auto &pending = tracking->pending;
    pending.WLR_PRIVATE.committed = true; // also replaces explicit state on detach/implicit attach
    const auto *current = wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    if (!current || !surface->pending.buffer) {
        return;
    }
    auto *display_resource = wl_client_get_object(wl_resource_get_client(surface->resource), 1);
    // A synchronized child (or a commit waiting for an acquire fence to
    // materialize) may outlive the protocol object before its state is applied.
    wlr_surface_synced *synced;
    wl_list_for_each(synced, &surface->WLR_PRIVATE.synced, link) {
        if (wlr_surface_synced_get_state(synced, &surface->current) == current) {
            const auto *state =
                static_cast<SyncState *>(wlr_surface_synced_get_state(synced, &surface->pending));
            if (!state->acquire_timeline || !state->WLR_PRIVATE.release_timeline) {
                // wlroots rejects incomplete pairs in its client_commit hook.
                return;
            }
            ++explicit_attachments;
            pending.acquire_timeline = wlr_drm_syncobj_timeline_ref(state->acquire_timeline);
            pending.acquire_point = state->acquire_point;
            pending.WLR_PRIVATE.release_timeline =
                wlr_drm_syncobj_timeline_ref(state->WLR_PRIVATE.release_timeline);
            pending.WLR_PRIVATE.release_point = state->WLR_PRIVATE.release_point;
            if (!prepare_cpu_upload(surface, pending)) {
                wlr_surface_reject_pending(surface, display_resource,
                                           WL_DISPLAY_ERROR_IMPLEMENTATION,
                                           "cannot synchronize CPU buffer upload");
            }
            return;
        }
    }
    wlr_surface_reject_pending(surface, display_resource, WL_DISPLAY_ERROR_IMPLEMENTATION,
                               "cannot identify pending syncobj attachment");
}

static void track_surface_commit(struct wl_listener *listener, void *) noexcept {
    struct surface_sync_tracking *tracking = wl_container_of(listener, tracking, commit);
    auto &state = tracking->current;
    if (!(tracking->surface->current.committed & WLR_SURFACE_STATE_BUFFER)) {
        return;
    }
    auto *live = wlr_linux_drm_syncobj_v1_get_surface_state(tracking->surface);
    if (!state.acquire_timeline) {
        if (live && tracking->surface->current.buffer_width == 0) {
            // wlroots 0.20 ignores a sync state with no incoming acquire
            // timeline, including a NULL attach. Retire the live owner's
            // references, leaving the merger's outstanding reads intact.
            unref_attachment(*live);
            *live = {};
        }
        return;
    }
    auto &release = state.WLR_PRIVATE;
    release.committed = false;
    if (live && live->acquire_timeline == state.acquire_timeline &&
        live->acquire_point == state.acquire_point &&
        live->WLR_PRIVATE.release_timeline == release.release_timeline &&
        live->WLR_PRIVATE.release_point == release.release_point &&
        live->WLR_PRIVATE.release_merger) {
        release.release_merger = wlr_drm_syncobj_merger_ref(live->WLR_PRIVATE.release_merger);
    } else {
        release.release_merger =
            wlr_drm_syncobj_merger_create(release.release_timeline, release.release_point);
    }
    if (!release.release_merger) {
        wl_resource_post_no_memory(tracking->surface->resource);
    }
}

static void track_new_surface(struct wl_listener *listener, void *data) noexcept {
    (void)listener;
    auto *surface = static_cast<wlr_surface *>(data);
    auto *tracking = new (std::nothrow) surface_sync_tracking{};
    if (!tracking) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    tracking->surface = surface;
    if (surface->compositor->renderer && surface->compositor->renderer->features.timeline &&
        !wlr_surface_synced_init(&tracking->synced, surface, &attachment_impl, &tracking->pending,
                                 &tracking->current)) {
        delete tracking;
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    tracking->client_commit.notify = track_pending_attachment;
    tracking->commit.notify = track_surface_commit;
    wlr_addon_init(&tracking->addon, &surface->addons, &surface_sync_tracking_impl,
                   &surface_sync_tracking_impl);
    wl_signal_add(&surface->events.commit, &tracking->commit);
    wl_signal_add(&surface->events.client_commit, &tracking->client_commit);
}

static void destroy_compositor_sync(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct compositor_sync_tracking *tracking = wl_container_of(listener, tracking, destroy);
    wl_list_remove(&tracking->new_surface.link);
    wl_list_remove(&tracking->destroy.link);
    delete tracking;
}

SyncState *seaside_wlr_attachment_sync(struct wlr_surface *surface) {
    struct wlr_addon *addon =
        wlr_addon_find(&surface->addons, &surface_sync_tracking_impl, &surface_sync_tracking_impl);
    if (!addon) {
        return nullptr;
    }
    struct surface_sync_tracking *tracking = wl_container_of(addon, tracking, addon);
    return tracking->current.acquire_timeline ? &tracking->current : nullptr;
}

bool seaside_wlr_surface_waits_for_sync_replacement(struct wlr_surface *surface) {
    const auto *attachment = seaside_wlr_attachment_sync(surface);
    const auto *state = wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    // wlroots 0.20 drops the state with the protocol object. Keep capture
    // from resampling that buffer until a replacement supplies fresh state.
    return attachment &&
           (!state || attachment->WLR_PRIVATE.release_merger != state->WLR_PRIVATE.release_merger);
}

struct wlr_allocator *seaside_wlr_allocator_create(struct wlr_backend *backend,
                                                   struct wlr_renderer *renderer) {
    return wlr_allocator_autocreate(backend, renderer);
}

bool seaside_wlr_renderer_init_display(struct wlr_renderer *renderer, struct wl_display *display,
                                       struct wlr_backend *backend,
                                       struct wlr_linux_dmabuf_v1 **dmabuf) {
    if (!wlr_renderer_init_wl_shm(renderer, display) ||
        !wlr_presentation_create(display, backend, 2) ||
        !wlr_fractional_scale_manager_v1_create(display, 1)) {
        return false;
    }
    const int drm_fd = wlr_renderer_get_drm_fd(renderer);
    if (drm_fd >= 0 && wlr_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DMABUF)) {
        *dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(display, 5, renderer);
        if (!*dmabuf) {
            return false;
        }
        if (renderer->features.timeline && backend->features.timeline &&
            !wlr_linux_drm_syncobj_manager_v1_create(display, 1, drm_fd)) {
            return false;
        }
    }
    return true;
}

struct wlr_compositor *seaside_wlr_compositor_create(struct wl_display *display,
                                                     struct wlr_renderer *renderer) {
    /* These globals are display-owned, including on partial creation failure. */
    struct wlr_compositor *compositor = wlr_compositor_create(display, 6, renderer);
    if (!compositor || !wlr_subcompositor_create(display) || !wlr_viewporter_create(display)) {
        return nullptr;
    }
    auto *tracking = new (std::nothrow) compositor_sync_tracking{};
    if (!tracking) {
        return nullptr;
    }
    tracking->new_surface.notify = track_new_surface;
    tracking->destroy.notify = destroy_compositor_sync;
    wl_signal_add(&compositor->events.new_surface, &tracking->new_surface);
    wl_signal_add(&compositor->events.destroy, &tracking->destroy);
    return compositor;
}

bool seaside_wlr_backend_start(struct wlr_backend *backend) {
    return wlr_backend_start(backend);
}

void seaside_wlr_backend_destroy(struct wlr_backend *backend) {
    wlr_backend_destroy(backend);
}

void seaside_wlr_allocator_destroy(struct wlr_allocator *allocator) {
    wlr_allocator_destroy(allocator);
}

const char *seaside_wlr_renderer_name(struct wlr_renderer *renderer) {
    if (!renderer) {
        return nullptr;
    }
    if (wlr_renderer_is_pixman(renderer)) {
        return "pixman";
    }
#if WLR_HAS_GLES2_RENDERER
    if (wlr_renderer_is_gles2(renderer)) {
        return "gles2";
    }
#endif
#if WLR_HAS_VULKAN_RENDERER && __has_include(<vulkan/vulkan_core.h>)
    if (wlr_renderer_is_vk(renderer)) {
        return "vulkan";
    }
#endif
    return nullptr;
}

void seaside_wlr_renderer_destroy(struct wlr_renderer *renderer) {
    wlr_renderer_destroy(renderer);
}

const char *seaside_wlr_renderer_priority(struct wlr_renderer *renderer) {
#if WLR_HAS_GLES2_RENDERER && defined(EGL_CONTEXT_PRIORITY_LEVEL_IMG)
    if (!renderer || !wlr_renderer_is_gles2(renderer)) {
        return nullptr;
    }
    auto *egl = wlr_gles2_renderer_get_egl(renderer);
    const EGLDisplay display = wlr_egl_get_display(egl);
    const char *extensions = eglQueryString(display, EGL_EXTENSIONS);
    // eglQueryContext needs neither a current context nor the renderer's thread.
    EGLint priority = 0;
    if (!extensions || !std::strstr(extensions, "EGL_IMG_context_priority") ||
        !eglQueryContext(display, wlr_egl_get_context(egl), EGL_CONTEXT_PRIORITY_LEVEL_IMG,
                         &priority)) {
        return nullptr;
    }
    switch (priority) {
    case EGL_CONTEXT_PRIORITY_HIGH_IMG:
        return "high";
    case EGL_CONTEXT_PRIORITY_MEDIUM_IMG:
        return "medium";
    case EGL_CONTEXT_PRIORITY_LOW_IMG:
        return "low";
    default:
        return nullptr;
    }
#else
    (void)renderer;
    return nullptr;
#endif
}
