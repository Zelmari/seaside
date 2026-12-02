#include "subsurface_snapshot.hpp"

#include <new>
#include <optional>
#include <utility>
#include <vector>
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
    wl_event_source *recheck;
    std::vector<uint32_t> waiting;
};

struct Boundary {
    wlr_subsurface *sub;
    wl_list link;
    wl_listener child_request, role_destroy;
    uint32_t parent_seq, child_seq;
    std::optional<uint32_t> captured;
};

void release_captured(Boundary *boundary) {
    if (auto seq = std::exchange(boundary->captured, {})) {
        wlr_surface_unlock_cached(boundary->sub->surface, *seq);
    }
}

void release(Boundary *boundary) {
    auto *child = boundary->sub->surface;
    uint32_t seq = boundary->child_seq;
    wl_list_remove(&boundary->link);
    wl_list_remove(&boundary->child_request.link);
    wl_list_remove(&boundary->role_destroy.link);
    release_captured(boundary);
    delete boundary;
    wlr_surface_unlock_cached(child, seq);
}

// No wlroots 0.20 signal exists for set_desync. Only an already submitted,
// still-unclaimed child generation needs this check: the parent that sealed
// it has applied but no following parent request has claimed it yet.
void check_unclaimed(Snapshots *state) {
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
        wl_event_source_timer_update(state->recheck, state->waiting.empty() ? 100 : 8);
    }
}

// A child may still be waiting for e.g. an acquire point to materialize.
// wlroots does not signal lock-count changes while its own sync lock is
// held. Only retry a due parent if such an independent lock actually exists.
bool children_ready(Snapshots *state, uint32_t parent_seq) {
    Boundary *bound;
    wl_list_for_each(bound, &state->boundaries, link) {
        if (bound->parent_seq != parent_seq) {
            continue;
        }
        const auto *sub = bound->sub;
        wlr_surface_state *child;
        wl_list_for_each(child, &sub->surface->cached, cached_state_link) {
            if (child->seq == bound->child_seq) {
                break; // first state *outside* this parent snapshot
            }
            size_t owned = sub->has_cache && sub->cached_seq == child->seq ? 1 : 0;
            if (child->cached_state_locks > owned) {
                Boundary *gate;
                wl_list_for_each(gate, &state->boundaries, link) {
                    owned += gate->sub == sub && gate->child_seq == child->seq;
                    owned += gate->sub == sub && gate->captured == child->seq;
                }
                if (child->cached_state_locks > owned) {
                    return false;
                }
            }
        }
    }
    return true;
}

void on_apply(wlr_surface_synced *synced) {
    Snapshots *state = wl_container_of(synced, state, synced);
    const auto seq = synced->surface->current.seq;
    Boundary *boundary, *next;
    wl_list_for_each_safe(boundary, next, &state->boundaries, link) {
        if (seq == boundary->parent_seq) {
            release_captured(boundary);
        }
        if (seq == boundary->parent_seq + 1 ||
            (seq == boundary->parent_seq &&
             boundary->child_seq == boundary->sub->surface->pending.seq)) {
            release(boundary);
        }
    }
    if (!wl_list_empty(&state->boundaries) || !state->waiting.empty()) {
        // The queued successor can now be at the head. Recheck outside the
        // wlroots apply stack, after it removes the current cached state.
        wl_event_source_timer_update(state->recheck, 1);
    }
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
    state->recheck = wl_event_loop_add_timer(
        wl_display_get_event_loop(display),
        [](void *data) {
            auto *owner = static_cast<Snapshots *>(data);
            check_unclaimed(owner);
            for (uint32_t seq : std::exchange(owner->waiting, {})) {
                unlock_paced_commit(owner->synced.surface, seq);
            }
            return 0;
        },
        state);
    if (!state->recheck ||
        !wlr_surface_synced_init(&state->synced, parent, &impl, &state->pending, &state->current)) {
        if (state->recheck) {
            wl_event_source_remove(state->recheck);
        }
        delete state;
        return nullptr;
    }
    wl_list_init(&state->boundaries);
    state->request.notify = parent_request;
    wl_signal_add(&parent->events.client_commit, &state->request);
    state->destroy.notify = [](wl_listener *listener, void *) {
        Snapshots *owner = wl_container_of(listener, owner, destroy);
        Boundary *boundary, *next;
        wl_list_for_each_safe(boundary, next, &owner->boundaries, link) {
            release(boundary);
        }
        wl_list_remove(&owner->request.link);
        wl_list_remove(&owner->destroy.link);
        wl_event_source_remove(owner->recheck);
        wlr_surface_synced_finish(&owner->synced);
        delete owner;
    };
    wl_signal_add(&parent->events.destroy, &state->destroy);
    return state;
}

void seal(Snapshots *state, wlr_subsurface *sub, uint32_t parent_seq, bool capture_existing) {
    if (!effectively_synchronized(sub->surface)) {
        return;
    }
    auto *boundary = new (std::nothrow) Boundary{};
    if (!boundary) {
        wl_resource_post_no_memory(sub->resource);
        return;
    }
    boundary->sub = sub;
    boundary->parent_seq = parent_seq;
    // wl_subsurface.set_desync can release wlroots' native lock before a
    // delayed parent applies. Retain the first *already cached* child in
    // this generation as well. wlroots 0.20 exposes the reference count in
    // wlr_surface_state but provides lock_pending() only for new states.
    // Take exactly one reference here and release it via unlock_cached().
    std::optional<uint32_t> first_seq;
    Boundary *prior;
    wl_list_for_each(prior, &state->boundaries, link) {
        if (prior->sub == sub && prior->parent_seq + 1 == boundary->parent_seq) {
            first_seq = prior->child_seq;
            break;
        }
    }
    if (!first_seq && sub->has_cache) {
        first_seq = sub->cached_seq;
    }
    if (capture_existing && first_seq) {
        wlr_surface_state *cached;
        wl_list_for_each(cached, &sub->surface->cached, cached_state_link) {
            if (*first_seq == cached->seq) {
                ++cached->cached_state_locks;
                boundary->captured = cached->seq;
                break;
            }
        }
    }
    boundary->child_seq = wlr_surface_lock_pending(sub->surface);
    wl_list_insert(&state->boundaries, &boundary->link);
    boundary->child_request.notify = [](wl_listener *listener, void *) {
        Boundary *gate = wl_container_of(listener, gate, child_request);
        if (gate->child_seq == gate->sub->surface->pending.seq &&
            effectively_synchronized(gate->sub->surface)) {
            seal_subsurface_snapshot(gate->sub->surface);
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
        seal(state, sub, parent->pending.seq, true);
    }
    wl_list_for_each(sub, &parent->pending.subsurfaces_above, pending.link) {
        seal(state, sub, parent->pending.seq, true);
    }
    // wlroots also caches *untimed* successors behind a blocked parent.
    // If one captured a not-yet-ready child, prevent the predecessor's
    // unlock from draining that successor before the child.
    if (!parent->pending.cached_state_locks && !children_ready(state, parent->pending.seq)) {
        unlock_paced_commit(parent, wlr_surface_lock_pending(parent));
    }
}

void guard_synchronized_commit(wlr_subsurface *sub) {
    // A parent can already be cached by an independent fence when a child
    // starts using a pacing protocol. The current child request is outside
    // the older parent's snapshot even though wlroots shares its native lock.
    if (wl_list_empty(&sub->parent->cached)) {
        return;
    }
    auto *state = get_snapshots(sub->parent);
    if (!state) {
        wl_resource_post_no_memory(sub->resource);
        return;
    }
    wlr_surface_state *tail = wl_container_of(sub->parent->cached.prev, tail, cached_state_link);
    Boundary *gate;
    wl_list_for_each(gate, &state->boundaries, link) {
        if (gate->parent_seq == tail->seq && gate->sub == sub) {
            return;
        }
    }
    seal(state, sub, tail->seq, false);
}

void unlock_paced_commit(wlr_surface *surface, uint32_t seq) {
    if (auto *listener = wl_signal_get(&surface->events.client_commit, parent_request)) {
        Snapshots *state = wl_container_of(listener, state, request);
        if (!children_ready(state, seq)) {
            try {
                state->waiting.push_back(seq);
            } catch (const std::bad_alloc &) {
                wl_resource_post_no_memory(surface->resource);
                return;
            }
            wlr_surface_state *head = nullptr;
            if (!wl_list_empty(&surface->cached)) {
                head = wl_container_of(surface->cached.next, head, cached_state_link);
            }
            if (!head || seq == head->seq || effectively_synchronized(surface)) {
                wl_event_source_timer_update(state->recheck, 8);
            }
            return;
        }
    }
    wlr_surface_unlock_cached(surface, seq);
}
} // namespace seaside
