#include "surface_fifo.hpp"

#include "fifo-v1-server-protocol.h"
#include "subsurface_snapshot.hpp"
#include "wlr_compat.hpp"
#include "wlr_scene_compat.hpp"

#include <algorithm>
#include <new>
#include <utility>

extern "C" {
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_subcompositor.h>
}

namespace seaside {
namespace {

struct FifoCommit {
    bool set, wait, locked;
};

struct SurfaceFifo {
    wlr_surface_synced synced;
    FifoCommit current, pending;
    wl_listener client_commit, destroy;
    wl_listener output_change, buffer_destroy;
    wlr_scene_buffer *buffer;
    wl_resource *controller;
    wl_event_source *idle, *watchdog;
    size_t locks;
    bool barrier, submitted;
    uint32_t output_seq;
    wl_list output_link;
};

void defer(SurfaceFifo *fifo);

void clear_barrier(SurfaceFifo *fifo) {
    wl_list_remove(&fifo->output_link);
    wl_list_init(&fifo->output_link);
    fifo->barrier = fifo->submitted = false;
    wl_event_source_timer_update(fifo->watchdog, 0);
    if (fifo->locks) {
        defer(fifo);
    }
}

void output_gone(wlr_addon *addon) {
    FifoOutput *output = wl_container_of(addon, output, addon);
    output->finish();
}

constexpr wlr_addon_interface output_impl{.name = "seaside-fifo-output", .destroy = output_gone};

void reselect(SurfaceFifo *fifo) {
    if (fifo->barrier) {
        wl_list_remove(&fifo->output_link);
        wl_list_init(&fifo->output_link);
        fifo->submitted = false;
        wl_event_source_timer_update(fifo->watchdog, 0);
        defer(fifo);
    }
}

void forget_buffer(SurfaceFifo *fifo) {
    if (fifo->buffer) {
        wl_list_remove(&fifo->output_change.link);
        wl_list_remove(&fifo->buffer_destroy.link);
        fifo->buffer = nullptr;
    }
}

void find_buffer(SurfaceFifo *fifo) {
    wlr_surface_output *entry;
    wl_list_for_each(entry, &fifo->synced.surface->current_outputs, link) {
        auto *addon = wlr_addon_find(&entry->output->addons, nullptr, &output_impl);
        if (!addon) {
            continue;
        }
        FifoOutput *output = wl_container_of(addon, output, addon);
        wlr_scene_output_for_each_buffer(
            output->viewport,
            [](wlr_scene_buffer *buffer, int, int, void *data) {
                auto *state = static_cast<SurfaceFifo *>(data);
                auto *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
                if (scene_surface && scene_surface->surface == state->synced.surface) {
                    state->buffer = buffer;
                }
            },
            fifo);
        if (fifo->buffer) {
            fifo->output_change.notify = [](wl_listener *listener, void *) {
                SurfaceFifo *state = wl_container_of(listener, state, output_change);
                reselect(state);
            };
            wl_signal_add(&fifo->buffer->events.outputs_update, &fifo->output_change);
            fifo->buffer_destroy.notify = [](wl_listener *listener, void *) {
                SurfaceFifo *state = wl_container_of(listener, state, buffer_destroy);
                forget_buffer(state);
                reselect(state);
            };
            wl_signal_add(&fifo->buffer->node.events.destroy, &fifo->buffer_destroy);
            return;
        }
    }
}

void arm_barrier(SurfaceFifo *fifo) {
    auto *primary = fifo->buffer ? fifo->buffer->primary_output : nullptr;
    auto *addon =
        primary ? wlr_addon_find(&primary->output->addons, nullptr, &output_impl) : nullptr;
    if (!addon || !primary->output->enabled) {
        clear_barrier(fifo);
        return;
    }
    auto *clock = primary->output;
    FifoOutput *target = wl_container_of(addon, target, addon);
    wl_list_insert(&target->barriers, &fifo->output_link);
    // Same-buffer and damage-free commits may not otherwise request a frame.
    wlr_output_schedule_frame(clock);
    // A backend can stop delivering flips (e.g. session deactivation or
    // modeset failure). Don't strand a client's buffer pool in that case.
    const int timeout = std::max(250, 4'000'000 / std::max(clock->refresh, 1));
    wl_event_source_timer_update(fifo->watchdog, clock->refresh > 0 ? timeout : 250);
}

void dispatch(void *data) {
    auto *fifo = static_cast<SurfaceFifo *>(data);
    fifo->idle = nullptr;
    auto *surface = fifo->synced.surface;
    if (fifo->barrier && wl_list_empty(&fifo->output_link)) {
        // Scene map/visibility listeners have now seen the entire commit.
        if (!fifo->buffer) {
            find_buffer(fifo);
        }
        arm_barrier(fifo);
    }
    while (fifo->locks && (!fifo->barrier || effectively_synchronized(surface)) &&
           !wl_list_empty(&surface->cached)) {
        wlr_surface_state *head = wl_container_of(surface->cached.next, head, cached_state_link);
        auto *state = static_cast<FifoCommit *>(wlr_surface_synced_get_state(&fifo->synced, head));
        if (!state->locked) {
            // Another readiness constraint owns the head. The apply hook
            // wakes us when it clears; a later set_barrier may still arm.
            break;
        }
        state->locked = false;
        --fifo->locks;
        unlock_paced_commit(surface, head->seq);
    }
}

void defer(SurfaceFifo *fifo) {
    if (!fifo->idle) {
        auto *client = wl_resource_get_client(fifo->synced.surface->resource);
        auto *loop = wl_display_get_event_loop(wl_client_get_display(client));
        fifo->idle = wl_event_loop_add_idle(loop, dispatch, fifo);
        if (!fifo->idle) {
            wl_client_post_no_memory(client);
        }
    }
}

void on_client_commit(wl_listener *listener, void *) {
    SurfaceFifo *fifo = wl_container_of(listener, fifo, client_commit);
    auto *surface = fifo->synced.surface;
    const bool synced =
        (fifo->pending.wait || fifo->pending.set) && effectively_synchronized(surface);
    if (synced) {
        // A WAIT-only update in an effectively synchronized subtree adds
        // no pacing or generation locks, even behind a cached ancestor.
        if (!fifo->pending.set) {
            return;
        }
        guard_synchronized_commit(wlr_subsurface_try_from_wlr_surface(surface));
    }
    if (!synced && fifo->pending.wait && (fifo->barrier || !wl_list_empty(&surface->cached))) {
        wlr_surface_lock_pending(surface);
        fifo->pending.locked = true;
        ++fifo->locks;
        defer(fifo);
    }
    // A different client_commit listener (e.g. explicit sync) may cache a
    // setter too, even if it takes its lock after our listener.
    if (fifo->pending.locked || fifo->pending.set || !wl_list_empty(&surface->cached)) {
        seal_subsurface_snapshot(surface, fifo->pending.locked);
    }
}

void on_apply(wlr_surface_synced *synced) {
    SurfaceFifo *fifo = wl_container_of(synced, fifo, synced);
    if (fifo->current.set) {
        // An unconstrained commit may replace an earlier unlatched setter.
        wl_list_remove(&fifo->output_link);
        wl_list_init(&fifo->output_link);
        fifo->submitted = false;
        fifo->barrier = true;
        if (fifo->buffer && fifo->buffer->primary_output) {
            arm_barrier(fifo);
        }
    }
    if ((fifo->barrier && wl_list_empty(&fifo->output_link)) || fifo->locks) {
        // Never unlock recursively from inside wlroots' cached-state walk.
        defer(fifo);
    }
}

constexpr wlr_surface_synced_impl synced_impl{
    .state_size = sizeof(FifoCommit),
    .init_state = nullptr,
    .finish_state = nullptr,
    .move_state =
        [](void *dst, void *src) {
            *static_cast<FifoCommit *>(dst) = std::exchange(*static_cast<FifoCommit *>(src), {});
        },
    .commit = on_apply,
};

void surface_gone(wl_listener *listener, void *) {
    SurfaceFifo *fifo = wl_container_of(listener, fifo, destroy);
    if (fifo->controller) {
        wl_resource_set_user_data(fifo->controller, nullptr);
    }
    if (fifo->idle) {
        wl_event_source_remove(fifo->idle);
    }
    wl_event_source_remove(fifo->watchdog);
    forget_buffer(fifo);
    wl_list_remove(&fifo->output_link);
    wl_list_remove(&fifo->destroy.link);
    wl_list_remove(&fifo->client_commit.link);
    // wlroots discards all cached states on surface destruction.
    wlr_surface_synced_finish(&fifo->synced);
    delete fifo;
}

SurfaceFifo *get_state(wlr_surface *surface, wl_client *client) {
    SurfaceFifo *fifo;
    if (auto *listener = wl_signal_get(&surface->events.client_commit, on_client_commit)) {
        return wl_container_of(listener, fifo, client_commit);
    }
    fifo = new (std::nothrow) SurfaceFifo{};
    if (!fifo) {
        return nullptr;
    }
    auto *loop = wl_display_get_event_loop(wl_client_get_display(client));
    fifo->watchdog = wl_event_loop_add_timer(
        loop,
        [](void *data) {
            clear_barrier(static_cast<SurfaceFifo *>(data));
            return 0;
        },
        fifo);
    if (!fifo->watchdog || !wlr_surface_synced_init(&fifo->synced, surface, &synced_impl,
                                                    &fifo->pending, &fifo->current)) {
        if (fifo->watchdog) {
            wl_event_source_remove(fifo->watchdog);
        }
        delete fifo;
        return nullptr;
    }
    wl_list_init(&fifo->output_link);
    fifo->client_commit.notify = on_client_commit;
    wl_signal_add(&surface->events.client_commit, &fifo->client_commit);
    fifo->destroy.notify = surface_gone;
    wl_signal_add(&surface->events.destroy, &fifo->destroy);
    return fifo;
}

SurfaceFifo *from_resource(wl_resource *resource) {
    auto *fifo = static_cast<SurfaceFifo *>(wl_resource_get_user_data(resource));
    if (!fifo) {
        wl_resource_post_error(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED, "surface destroyed");
    }
    return fifo;
}

void destroy_resource(wl_client *, wl_resource *resource) {
    wl_resource_destroy(resource);
}

constexpr struct wp_fifo_v1_interface fifo_impl{
    .set_barrier =
        [](wl_client *, wl_resource *resource) {
            if (auto *fifo = from_resource(resource)) {
                fifo->pending.set = true;
            }
        },
    .wait_barrier =
        [](wl_client *, wl_resource *resource) {
            if (auto *fifo = from_resource(resource)) {
                fifo->pending.wait = true;
            }
        },
    .destroy = destroy_resource,
};

void get_fifo(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *surface) {
    auto *fifo = get_state(wlr_surface_from_resource(surface), client);
    if (!fifo) {
        wl_client_post_no_memory(client);
        return;
    }
    if (fifo->controller) {
        wl_resource_post_error(manager, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                               "FIFO already exists");
        return;
    }
    fifo->controller = wl_resource_create(client, &wp_fifo_v1_interface, 1, id);
    if (!fifo->controller) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fifo->controller, &fifo_impl, fifo, [](wl_resource *resource) {
        if (auto *state = static_cast<SurfaceFifo *>(wl_resource_get_user_data(resource))) {
            state->controller = nullptr;
        }
    });
}

constexpr struct wp_fifo_manager_v1_interface manager_impl{.destroy = destroy_resource,
                                                           .get_fifo = get_fifo};
} // namespace

bool create_fifo_manager(wl_display *display) {
    return wl_global_create(
        display, &wp_fifo_manager_v1_interface, 1, nullptr,
        [](wl_client *client, void *, uint32_t version, uint32_t id) {
            auto *resource = wl_resource_create(client, &wp_fifo_manager_v1_interface,
                                                static_cast<int>(version), id);
            if (resource) {
                wl_resource_set_implementation(resource, &manager_impl, nullptr, nullptr);
            } else {
                wl_client_post_no_memory(client);
            }
        });
}

void FifoOutput::init(wlr_scene_output *scene_output) {
    viewport = scene_output;
    wl_list_init(&barriers);
    wlr_addon_init(&addon, &viewport->output->addons, nullptr, &output_impl);
}

void FifoOutput::unavailable() {
    SurfaceFifo *fifo, *next;
    wl_list_for_each_safe(fifo, next, &barriers, output_link) {
        // Scene visibility is recomputed after output destroy/disable. A
        // surface still visible on another head needs that head's latch.
        reselect(fifo);
    }
}

void FifoOutput::finish() {
    if (!addon.impl) {
        return;
    }
    unavailable();
    wlr_addon_finish(&addon);
    addon.impl = nullptr;
}

void FifoOutput::submitted(uint32_t seq) {
    SurfaceFifo *fifo;
    wl_list_for_each(fifo, &barriers, output_link) {
        fifo->submitted = true;
        fifo->output_seq = seq;
    }
}

void FifoOutput::presented(uint32_t seq, bool success) {
    SurfaceFifo *fifo, *next;
    wl_list_for_each_safe(fifo, next, &barriers, output_link) {
        if (fifo->submitted && fifo->output_seq == seq) {
            if (success) {
                clear_barrier(fifo);
            } else {
                fifo->submitted = false;
                wlr_output_schedule_frame(viewport->output);
            }
        }
    }
}

} // namespace seaside
