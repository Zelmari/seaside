#include "cursor_frame.hpp"
#include "wlr_compat.hpp"

#include <cmath>
#include <cstring>
#include <new>
#include <wayland-server-protocol.h>

extern "C" {
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_output.h>
}

namespace seaside {

namespace {
struct CallbackBatch {
    wl_listener destroy;
    int size;
};

void destroy_batch(wl_listener *listener, void *) noexcept {
    CallbackBatch *batch = wl_container_of(listener, batch, destroy);
    wl_list_remove(&batch->destroy.link);
    delete batch;
}
} // namespace

void CursorFrame::record_callback_batch(wlr_surface *surface) noexcept {
    auto *list = &surface->pending.frame_callback_list;
    if (list->next == list->prev ||
        (surface->role && std::strcmp(surface->role->name, "wl_pointer-cursor") != 0)) {
        return;
    }
    // wlroots prepends whole batches on commit, including cached commits. Tag
    // multi-request batches before that boundary disappears. Roleless surfaces
    // can already have callbacks when first selected as the cursor.
    auto *first = wl_resource_from_link(list->next);
    if (wl_resource_get_destroy_listener(first, destroy_batch)) {
        return;
    }
    auto *batch = new (std::nothrow) CallbackBatch{{}, wl_list_length(list)};
    if (!batch) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    batch->destroy.notify = destroy_batch;
    wl_resource_add_destroy_listener(first, &batch->destroy);
}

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
    // Place newest batches at the end, preserving request order inside each.
    // Submissions include complete commits, so competing flips can retire a
    // whole batch, never only part of one.
    auto end = callbacks_.end();
    for (auto *link = list->next; link != list;) {
        auto *tag = wl_resource_get_destroy_listener(wl_resource_from_link(link), destroy_batch);
        CallbackBatch *batch = tag ? wl_container_of(tag, batch, destroy) : nullptr;
        auto begin = end - (batch ? batch->size : 1);
        for (auto watch = begin; watch != end; ++watch) {
            watch->destroy.notify = callback_destroy;
            watch->resource = wl_resource_from_link(link);
            wl_resource_add_destroy_listener(watch->resource, &watch->destroy);
            link = link->next;
        }
        end = begin;
    }
}

bool CursorFrame::visible_motion() const noexcept {
    return submitted_.visible && presented_.visible &&
           (submitted_.x != presented_.x || submitted_.y != presented_.y);
}

void CursorFrame::present(wlr_output *output, CursorSelection selected, bool cursor_target,
                          const timespec &when) noexcept {
    presented_ = submitted_;
    if (output && selected.surface) {
        // A transparent old output can retire only its own membership. A
        // flip on the pointer target also retires the previous output, even
        // when the hotspot puts the submitted sprite entirely off the target.
        const bool enter = cursor_target && surface_ && surface_ == selected.ready_surface();
        wlr_surface_output *entry, *next;
        wl_list_for_each_safe(entry, next, &selected.surface->current_outputs, link) {
            if (entry->output == output ? !enter : cursor_target) {
                wlr_surface_send_leave(selected.surface, entry->output);
            }
        }
        if (enter) {
            wlr_surface_send_enter(surface_, output);
            wlr_fractional_scale_v1_notify_scale(surface_, output->scale);
            wlr_surface_set_preferred_buffer_scale(surface_,
                                                   static_cast<int32_t>(std::ceil(output->scale)));
        }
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
