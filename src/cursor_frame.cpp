#include "cursor_frame.hpp"
#include "wlr_compat.hpp"

#include <cmath>
#include <wayland-server-protocol.h>

extern "C" {
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_output.h>
}

namespace seaside {

void CursorFrame::callback_destroy(wl_listener *listener, void *) noexcept {
    Callback *watch = wl_container_of(listener, watch, destroy);
    wl_list_remove(&watch->destroy.link);
    watch->resource = nullptr;
}

void CursorFrame::surface_destroy(wl_listener *listener, void *) noexcept {
    CursorFrame *frame = wl_container_of(listener, frame, destroy_);
    frame->discard();
}

void CursorFrame::discard() noexcept {
    if (surface_) {
        wl_list_remove(&destroy_.link);
        surface_ = nullptr;
    }
    for (auto &watch : callbacks_) {
        if (watch.resource) {
            wl_list_remove(&watch.destroy.link);
        }
    }
    callbacks_.clear();
}

void CursorFrame::submit(const wlr_output_cursor &cursor, bool showing,
                         wlr_surface *surface) noexcept {
    discard();
    submitted_ = {static_cast<int>(cursor.x), static_cast<int>(cursor.y),
                  showing && cursor.visible};
    if (!submitted_.visible || !surface) {
        return;
    }
    auto *list = &surface->current.frame_callback_list;
    try {
        // Size the array before linking listeners: their addresses must stay
        // stable until delivery, supersession, client teardown or discard.
        callbacks_.resize(wl_list_length(list));
    } catch (...) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    surface_ = surface;
    destroy_.notify = surface_destroy;
    wl_signal_add(&surface->events.destroy, &destroy_);
    auto watch = callbacks_.begin();
    wl_resource *resource;
    wl_resource_for_each(resource, list) {
        watch->destroy.notify = callback_destroy;
        watch->resource = resource;
        wl_resource_add_destroy_listener(resource, &watch->destroy);
        ++watch;
    }
}

bool CursorFrame::visible_motion() const noexcept {
    return submitted_.visible && presented_.visible &&
           (submitted_.x != presented_.x || submitted_.y != presented_.y);
}

void CursorFrame::present(wlr_output *output, wlr_surface *current_surface,
                          const timespec &when) noexcept {
    presented_ = submitted_;
    if (output && surface_ && surface_ == current_surface) {
        wlr_surface_output *entry, *next;
        wl_list_for_each_safe(entry, next, &surface_->current_outputs, link) {
            if (entry->output != output) {
                wlr_surface_send_leave(surface_, entry->output);
            }
        }
        wlr_surface_send_enter(surface_, output);
        wlr_fractional_scale_v1_notify_scale(surface_, output->scale);
        wlr_surface_set_preferred_buffer_scale(surface_,
                                               static_cast<int32_t>(std::ceil(output->scale)));
    }
    const uint32_t msec =
        static_cast<uint32_t>(static_cast<uint64_t>(when.tv_sec) * 1000 + when.tv_nsec / 1'000'000);
    for (auto &watch : callbacks_) {
        if (watch.resource) {
            // Destroying the resource also retires it from any other output's
            // in-flight snapshot of this surface.
            wl_callback_send_done(watch.resource, msec);
            wl_resource_destroy(watch.resource);
        }
    }
    discard();
}

} // namespace seaside
