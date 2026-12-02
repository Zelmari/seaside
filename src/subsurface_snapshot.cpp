#include "subsurface_snapshot.hpp"

#include <new>
#include <optional>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/types/wlr_subcompositor.h>
}

namespace seaside {
bool effectively_synchronized(wlr_surface *surface) {
    while (auto *sub = wlr_subsurface_try_from_wlr_surface(surface)) {
        if (sub->synchronized) {
            return true;
        }
        surface = sub->parent;
    }
    return false;
}

namespace {
// wlroots 0.20 caches synchronized subsurfaces behind a single native lock.
// Releasing it at parent apply would drain even children submitted *after*
// that parent request. Seal each snapshot by locking the first future child
// state until the following parent generation applies.
struct Snapshots {
    wlr_surface_synced synced;
    char pending, current;
    std::optional<uint32_t> sealed;
    wl_listener request, destroy;
    wl_list boundaries;
    wl_event_source *mode_check;
};

struct Boundary {
    Snapshots *parent;
    wlr_subsurface *sub;
    wl_list link;
    wl_listener child_request, role_destroy;
    uint32_t parent_seq, child_seq;
};

void release(Boundary *boundary) {
    auto *child = boundary->sub->surface;
    uint32_t seq = boundary->child_seq;
    wl_list_remove(&boundary->link);
    wl_list_remove(&boundary->child_request.link);
    wl_list_remove(&boundary->role_destroy.link);
    delete boundary;
    wlr_surface_unlock_cached(child, seq);
}

// No wlroots 0.20 signal exists for set_desync. Only an already submitted,
// still-unclaimed child generation needs this check: the parent that sealed
// it has applied but no following parent request has claimed it yet.
int check_unclaimed(void *data) {
    auto *state = static_cast<Snapshots *>(data);
    bool unclaimed = false;
    Boundary *boundary, *next;
    wl_list_for_each_safe(boundary, next, &state->boundaries, link) {
        auto *parent = state->synced.surface;
        if (parent->current.seq == boundary->parent_seq &&
            parent->pending.seq == boundary->parent_seq + 1) {
            if (!effectively_synchronized(boundary->sub->surface)) {
                release(boundary);
            } else {
                unclaimed = true;
            }
        }
    }
    if (unclaimed) {
        wl_event_source_timer_update(state->mode_check, 100);
    }
    return 0;
}

void on_apply(wlr_surface_synced *synced) {
    Snapshots *state = wl_container_of(synced, state, synced);
    const auto seq = synced->surface->current.seq;
    Boundary *boundary, *next;
    wl_list_for_each_safe(boundary, next, &state->boundaries, link) {
        if (seq == boundary->parent_seq + 1 ||
            (seq == boundary->parent_seq &&
             boundary->child_seq == boundary->sub->surface->pending.seq)) {
            release(boundary);
        }
    }
    check_unclaimed(state);
}

constexpr wlr_surface_synced_impl impl{
    .state_size = sizeof(char),
    .init_state = nullptr,
    .finish_state = nullptr,
    .move_state = nullptr,
    .commit = on_apply,
};

void parent_request(wl_listener *listener, void *) {
    Snapshots *state = wl_container_of(listener, state, request);
    if (!wl_list_empty(&state->synced.surface->cached)) {
        seal_subsurface_snapshot(state->synced.surface);
    }
}

Snapshots *get_snapshots(wlr_surface *parent) {
    Snapshots *state;
    if (auto *request = wl_signal_get(&parent->events.client_commit, parent_request)) {
        return wl_container_of(request, state, request);
    }
    state = new (std::nothrow) Snapshots{};
    if (!state) {
        return nullptr;
    }
    auto *display = wl_client_get_display(wl_resource_get_client(parent->resource));
    state->mode_check =
        wl_event_loop_add_timer(wl_display_get_event_loop(display), check_unclaimed, state);
    if (!state->mode_check ||
        !wlr_surface_synced_init(&state->synced, parent, &impl, &state->pending, &state->current)) {
        if (state->mode_check) {
            wl_event_source_remove(state->mode_check);
        }
        delete state;
        return nullptr;
    }
    wl_list_init(&state->boundaries);
    state->request.notify = parent_request;
    wl_signal_add(&parent->events.client_commit, &state->request);
    state->destroy.notify = [](wl_listener *listener, void *) {
        Snapshots *owner = wl_container_of(listener, owner, destroy);
        while (!wl_list_empty(&owner->boundaries)) {
            Boundary *first = wl_container_of(owner->boundaries.next, first, link);
            release(first);
        }
        wl_list_remove(&owner->request.link);
        wl_list_remove(&owner->destroy.link);
        wl_event_source_remove(owner->mode_check);
        wlr_surface_synced_finish(&owner->synced);
        delete owner;
    };
    wl_signal_add(&parent->events.destroy, &state->destroy);
    return state;
}

void seal(Snapshots *state, wlr_subsurface *sub) {
    if (!effectively_synchronized(sub->surface)) {
        return;
    }
    auto *boundary = new (std::nothrow) Boundary{};
    if (!boundary) {
        wl_resource_post_no_memory(sub->resource);
        return;
    }
    boundary->parent = state;
    boundary->sub = sub;
    boundary->parent_seq = state->synced.surface->pending.seq;
    boundary->child_seq = wlr_surface_lock_pending(sub->surface);
    wl_list_insert(&state->boundaries, &boundary->link);
    boundary->child_request.notify = [](wl_listener *listener, void *) {
        Boundary *gate = wl_container_of(listener, gate, child_request);
        if (gate->child_seq == gate->sub->surface->pending.seq) {
            if (!effectively_synchronized(gate->sub->surface)) {
                release(gate);
            } else {
                seal_subsurface_snapshot(gate->sub->surface);
            }
        }
    };
    wl_signal_add(&sub->surface->events.client_commit, &boundary->child_request);
    boundary->role_destroy.notify = [](wl_listener *listener, void *) {
        Boundary *gate = wl_container_of(listener, gate, role_destroy);
        release(gate);
    };
    wl_signal_add(&sub->events.destroy, &boundary->role_destroy);
}
} // namespace

void seal_subsurface_snapshot(wlr_surface *parent) {
    if (wl_list_empty(&parent->pending.subsurfaces_below) &&
        wl_list_empty(&parent->pending.subsurfaces_above)) {
        return;
    }
    auto *state = get_snapshots(parent);
    if (!state) {
        wl_resource_post_no_memory(parent->resource);
        return;
    }
    if (state->sealed == parent->pending.seq) {
        return;
    }
    state->sealed = parent->pending.seq;
    wlr_subsurface *sub;
    wl_list_for_each(sub, &parent->pending.subsurfaces_below, pending.link) {
        seal(state, sub);
    }
    wl_list_for_each(sub, &parent->pending.subsurfaces_above, pending.link) {
        seal(state, sub);
    }
}
} // namespace seaside
