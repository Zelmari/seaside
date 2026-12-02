#include "commit_timing.hpp"

#include "commit-timing-v1-server-protocol.h"
#include "subsurface_snapshot.hpp"

#include <algorithm>
#include <climits>
#include <compare>
#include <map>
#include <new>
#include <optional>
#include <utility>

extern "C" {
#include <wlr/types/wlr_subcompositor.h>
}

namespace seaside {
namespace {
struct Timestamp {
    uint64_t seconds;
    uint32_t nanoseconds;
    auto operator<=>(const Timestamp &) const = default;
};

Timestamp now() {
    // wlroots 0.20 advertises CLOCK_MONOTONIC via wp_presentation.clock_id.
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return {static_cast<uint64_t>(ts.tv_sec), static_cast<uint32_t>(ts.tv_nsec)};
}

struct Lock;
using Queue = std::multimap<Timestamp, Lock *>;
struct Clock {
    Queue deadlines;
    wl_event_source *timer;
    wl_listener destroy;
};
struct Lock {
    wlr_surface *surface;
    uint32_t seq;
    wl_list link;
    Queue::iterator entry;
};
struct SurfaceTimer {
    Clock *clock;
    wlr_surface *surface;
    wl_resource *controller;
    wl_listener request, destroy, sub_destroy;
    std::optional<Timestamp> pending, unclaimed;
    wl_list locks;
};

void arm(Clock *clock) {
    if (clock->deadlines.empty()) {
        wl_event_source_timer_update(clock->timer, 0);
        return;
    }
    const auto target = clock->deadlines.begin()->first;
    const auto current = now();
    int delay = 1;
    if (target > current) {
        // Accept the entire unsigned 64-bit seconds domain, without ever
        // converting a remote timestamp to a potentially overflowing time_t.
        const auto seconds = target.seconds - current.seconds;
        if (seconds > INT_MAX / 1000) {
            delay = INT_MAX;
        } else {
            const int64_t ns = static_cast<int64_t>(seconds) * 1'000'000'000 + target.nanoseconds -
                               current.nanoseconds;
            delay = static_cast<int>(std::min<int64_t>(INT_MAX, (ns + 999'999) / 1'000'000));
        }
    }
    wl_event_source_timer_update(clock->timer, delay);
}

void erase(Clock *clock, Lock *lock) {
    clock->deadlines.erase(lock->entry);
    wl_list_remove(&lock->link);
    delete lock;
}

int elapsed(void *data) {
    auto *clock = static_cast<Clock *>(data);
    const auto current = now();
    while (!clock->deadlines.empty() && clock->deadlines.begin()->first <= current) {
        auto *lock = clock->deadlines.begin()->second;
        auto *surface = lock->surface;
        const uint32_t seq = lock->seq;
        erase(clock, lock);
        // Equal deadlines retain request order: all children's time locks
        // are released before that of the parent that adopted their deadline.
        unlock_paced_commit(surface, seq);
    }
    arm(clock);
    return 0;
}

bool hold(SurfaceTimer *timer, Timestamp target) {
    auto *lock = new (std::nothrow) Lock{};
    if (!lock) {
        return false;
    }
    try {
        lock->entry = timer->clock->deadlines.emplace(target, lock);
    } catch (const std::bad_alloc &) {
        delete lock;
        return false;
    }
    lock->surface = timer->surface;
    lock->seq = wlr_surface_lock_pending(lock->surface);
    wl_list_insert(&timer->locks, &lock->link);
    if (lock->entry == timer->clock->deadlines.begin()) {
        arm(timer->clock);
    }
    return true;
}

void on_request(wl_listener *, void *);

SurfaceTimer *lookup(wlr_surface *surface) {
    auto *listener = wl_signal_get(&surface->events.client_commit, on_request);
    SurfaceTimer *timer;
    return listener ? wl_container_of(listener, timer, request) : nullptr;
}

SurfaceTimer *get_timer(Clock *clock, wlr_surface *surface) {
    if (auto *existing = lookup(surface)) {
        return existing;
    }
    auto *timer = new (std::nothrow) SurfaceTimer{};
    if (!timer) {
        wl_resource_post_no_memory(surface->resource);
        return nullptr;
    }
    timer->clock = clock;
    timer->surface = surface;
    wl_list_init(&timer->locks);
    wl_list_init(&timer->sub_destroy.link);
    timer->request.notify = on_request;
    wl_signal_add(&surface->events.client_commit, &timer->request);
    timer->destroy.notify = [](wl_listener *listener, void *) {
        SurfaceTimer *state = wl_container_of(listener, state, destroy);
        if (state->controller) {
            wl_resource_set_user_data(state->controller, nullptr);
        }
        if (!wl_list_empty(&state->locks)) {
            Lock *lock, *next;
            wl_list_for_each_safe(lock, next, &state->locks, link) {
                erase(state->clock, lock);
            }
            arm(state->clock);
        }
        wl_list_remove(&state->sub_destroy.link);
        wl_list_remove(&state->request.link);
        wl_list_remove(&state->destroy.link);
        delete state;
    };
    wl_signal_add(&surface->events.destroy, &timer->destroy);
    return timer;
}

void inherit(std::optional<Timestamp> &inherited, wlr_subsurface *sub) {
    if (auto *child = lookup(sub->surface); child && child->unclaimed) {
        // An earlier parent can already have consumed wlroots' single native
        // sync lock. Our next-generation boundary still holds this child.
        if (effectively_synchronized(sub->surface)) {
            inherited = std::max(inherited, child->unclaimed);
        }
        child->unclaimed.reset();
    }
}

void on_request(wl_listener *listener, void *) {
    SurfaceTimer *timer = wl_container_of(listener, timer, request);
    auto *surface = timer->surface;
    auto target = std::exchange(timer->pending, {});
    std::optional<Timestamp> inherited;
    // Claim exactly the synchronized child generations that exist at this
    // parent request. A later child commit belongs to a later parent.
    wlr_subsurface *child;
    wl_list_for_each(child, &surface->pending.subsurfaces_below, pending.link) {
        inherit(inherited, child);
    }
    wl_list_for_each(child, &surface->pending.subsurfaces_above, pending.link) {
        inherit(inherited, child);
    }
    if (!inherited && (!target || *target <= now())) {
        return;
    }
    // A child's deadline can have passed between the two requests without
    // its timer having dispatched. Preserve the child-before-parent wakeup.
    target = std::max(target, inherited);
    if (!hold(timer, *target)) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    seal_subsurface_snapshot(surface);
    if (effectively_synchronized(surface)) {
        auto *sub = wlr_subsurface_try_from_wlr_surface(surface);
        guard_synchronized_commit(sub);
        if (get_timer(timer->clock, sub->parent)) {
            timer->unclaimed = std::max(timer->unclaimed, target);
            if (wl_list_empty(&timer->sub_destroy.link)) {
                timer->sub_destroy.notify = [](wl_listener *watch, void *) {
                    SurfaceTimer *state = wl_container_of(watch, state, sub_destroy);
                    state->unclaimed.reset();
                    wl_list_remove(&state->sub_destroy.link);
                    wl_list_init(&state->sub_destroy.link);
                };
                wl_signal_add(&sub->events.destroy, &timer->sub_destroy);
            }
        }
    }
}

void destroy_resource(wl_client *, wl_resource *resource) {
    wl_resource_destroy(resource);
}

constexpr struct wp_commit_timer_v1_interface timer_impl{
    .set_timestamp =
        [](wl_client *, wl_resource *resource, uint32_t high, uint32_t low, uint32_t nsec) {
            auto *state = static_cast<SurfaceTimer *>(wl_resource_get_user_data(resource));
            if (!state) {
                wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                                       "surface destroyed");
            } else if (nsec >= 1'000'000'000) {
                wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                                       "invalid nanoseconds");
            } else if (state->pending) {
                wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                                       "timestamp already pending");
            } else {
                state->pending = Timestamp{(static_cast<uint64_t>(high) << 32) | low, nsec};
            }
        },
    .destroy = destroy_resource,
};

constexpr struct wp_commit_timing_manager_v1_interface manager_impl{
    .destroy = destroy_resource,
    .get_timer =
        [](wl_client *client, wl_resource *manager, uint32_t id, wl_resource *surface) {
            auto *clock = static_cast<Clock *>(wl_resource_get_user_data(manager));
            auto *timer = get_timer(clock, wlr_surface_from_resource(surface));
            if (!timer) {
                return;
            }
            if (timer->controller) {
                wl_resource_post_error(manager,
                                       WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
                                       "timer already exists");
                return;
            }
            timer->controller = wl_resource_create(client, &wp_commit_timer_v1_interface, 1, id);
            if (!timer->controller) {
                wl_client_post_no_memory(client);
                return;
            }
            wl_resource_set_implementation(
                timer->controller, &timer_impl, timer, [](wl_resource *resource) {
                    if (auto *state =
                            static_cast<SurfaceTimer *>(wl_resource_get_user_data(resource))) {
                        state->controller = nullptr;
                    }
                });
        },
};
} // namespace

bool create_commit_timing_manager(wl_display *display) {
    auto *clock = new (std::nothrow) Clock{};
    if (!clock) {
        return false;
    }
    clock->timer = wl_event_loop_add_timer(wl_display_get_event_loop(display), elapsed, clock);
    if (!clock->timer ||
        !wl_global_create(display, &wp_commit_timing_manager_v1_interface, 1, clock,
                          [](wl_client *client, void *data, uint32_t version, uint32_t id) {
                              auto *resource =
                                  wl_resource_create(client, &wp_commit_timing_manager_v1_interface,
                                                     static_cast<int>(version), id);
                              if (resource) {
                                  wl_resource_set_implementation(resource, &manager_impl, data,
                                                                 nullptr);
                              } else {
                                  wl_client_post_no_memory(client);
                              }
                          })) {
        if (clock->timer) {
            wl_event_source_remove(clock->timer);
        }
        delete clock;
        return false;
    }
    clock->destroy.notify = [](wl_listener *listener, void *) {
        Clock *state = wl_container_of(listener, state, destroy);
        wl_list_remove(&state->destroy.link);
        wl_event_source_remove(state->timer);
        delete state;
    };
    wl_display_add_destroy_listener(display, &clock->destroy);
    return true;
}
} // namespace seaside
