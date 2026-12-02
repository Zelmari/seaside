#include "commit_timing.hpp"

#include "commit-timing-v1-server-protocol.h"
#include "subsurface_snapshot.hpp"

#include <algorithm>
#include <climits>
#include <compare>
#include <cstring>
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
    wl_event_source *timer, *mode_idle;
    wl_protocol_logger *requests;
    wl_list unclaimed;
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
    std::optional<Timestamp> pending;
    bool unclaimed;
    wl_list locks, unclaimed_link;
};

void forget_unclaimed(SurfaceTimer *timer) {
    timer->unclaimed = false;
    wl_list_remove(&timer->unclaimed_link);
    wl_list_init(&timer->unclaimed_link);
}

void check_modes(Clock *clock) {
    SurfaceTimer *timer, *next;
    wl_list_for_each_safe(timer, next, &clock->unclaimed, unclaimed_link) {
        if (!effectively_synchronized(timer->surface)) {
            forget_unclaimed(timer);
            if (auto *sub = wlr_subsurface_try_from_wlr_surface(timer->surface)) {
                release_detached_cache(sub);
            }
        }
    }
}

void request(void *data, wl_protocol_logger_type type, const wl_protocol_logger_message *msg) {
    if (type != WL_PROTOCOL_LOGGER_REQUEST) {
        return;
    }
    auto *clock = static_cast<Clock *>(data);
    if (clock->mode_idle) {
        // Observe the previous request's effective mode, even if set_sync
        // follows set_desync in the same batch.
        wl_event_source_remove(clock->mode_idle);
        clock->mode_idle = nullptr;
        check_modes(clock);
    }
    if (msg->arguments_count == 3 && !std::strcmp(msg->message->name, "get_subsurface") &&
        !std::strcmp(wl_resource_get_class(msg->resource), "wl_subcompositor")) {
        // wlroots' new_subsurface event is too late: the first parent
        // generation may already have been cached before the client bound us.
        record_subsurface_generations(
            wlr_surface_from_resource(reinterpret_cast<wl_resource *>(msg->arguments[2].o)));
    }
    if (wl_list_empty(&clock->unclaimed) || msg->arguments_count != 0) {
        return;
    }
    const char *name = msg->message->name;
    const auto *interface = wl_resource_get_class(msg->resource);
    if ((std::strcmp(name, "set_desync") == 0 && !std::strcmp(interface, "wl_subsurface")) ||
        (std::strcmp(name, "destroy") == 0 &&
         (!std::strcmp(interface, "wl_subsurface") || !std::strcmp(interface, "wl_surface")))) {
        auto *client = wl_resource_get_client(msg->resource);
        clock->mode_idle = wl_event_loop_add_idle(
            wl_display_get_event_loop(wl_client_get_display(client)),
            [](void *data) {
                auto *owner = static_cast<Clock *>(data);
                owner->mode_idle = nullptr;
                check_modes(owner);
            },
            clock);
        if (!clock->mode_idle) {
            wl_client_post_no_memory(client);
        }
    }
}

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
    wl_list_init(&timer->unclaimed_link);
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
        wl_list_remove(&state->unclaimed_link);
        wl_list_remove(&state->request.link);
        wl_list_remove(&state->destroy.link);
        delete state;
    };
    wl_signal_add(&surface->events.destroy, &timer->destroy);
    return timer;
}

bool claim(wlr_subsurface *sub) {
    if (auto *child = lookup(sub->surface); child && child->unclaimed) {
        // An earlier parent can already have consumed wlroots' single native
        // sync lock. Our next-generation boundary still holds this child.
        forget_unclaimed(child);
        return effectively_synchronized(sub->surface);
    }
    return false;
}

void on_request(wl_listener *listener, void *) {
    SurfaceTimer *timer = wl_container_of(listener, timer, request);
    auto *surface = timer->surface;
    auto target = std::exchange(timer->pending, {});
    bool inherited = false;
    // Claim exactly the synchronized child generations that exist at this
    // parent request. A later child commit belongs to a later parent.
    wlr_subsurface *child;
    wl_list_for_each(child, &surface->pending.subsurfaces_below, pending.link) {
        inherited |= claim(child);
    }
    wl_list_for_each(child, &surface->pending.subsurfaces_above, pending.link) {
        inherited |= claim(child);
    }
    if (!inherited && !target) {
        return;
    }
    // Keep the actual time constraint on its own generation. Parents check
    // readiness through their live captured children: destroying one role
    // must not leave a far-future deadline behind on its former ancestors.
    const bool needs_timer = target && *target > now();
    if (needs_timer && !hold(timer, *target)) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    // A timestamp already in the past is ready, but its synchronized state
    // must still advance with the parent that claims this generation.
    seal_subsurface_snapshot(surface, needs_timer);
    if (effectively_synchronized(surface)) {
        auto *sub = wlr_subsurface_try_from_wlr_surface(surface);
        guard_synchronized_commit(sub);
        if (get_timer(timer->clock, sub->parent)) {
            if (!timer->unclaimed) {
                wl_list_insert(&timer->clock->unclaimed, &timer->unclaimed_link);
            }
            timer->unclaimed = true;
            if (wl_list_empty(&timer->sub_destroy.link)) {
                timer->sub_destroy.notify = [](wl_listener *watch, void *) {
                    SurfaceTimer *state = wl_container_of(watch, state, sub_destroy);
                    forget_unclaimed(state);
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

bool has_commit_time_lock(wlr_surface *surface, uint32_t seq) {
    if (auto *timer = lookup(surface)) {
        Lock *lock;
        wl_list_for_each(lock, &timer->locks, link) {
            if (lock->seq == seq) {
                return true;
            }
        }
    }
    return false;
}

bool create_commit_timing_manager(wl_display *display) {
    auto *clock = new (std::nothrow) Clock{};
    if (!clock) {
        return false;
    }
    clock->timer = wl_event_loop_add_timer(wl_display_get_event_loop(display), elapsed, clock);
    wl_list_init(&clock->unclaimed);
    clock->requests = wl_display_add_protocol_logger(display, request, clock);
    if (!clock->timer || !clock->requests ||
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
        if (clock->requests) {
            wl_protocol_logger_destroy(clock->requests);
        }
        delete clock;
        return false;
    }
    clock->destroy.notify = [](wl_listener *listener, void *) {
        Clock *state = wl_container_of(listener, state, destroy);
        wl_list_remove(&state->destroy.link);
        wl_event_source_remove(state->timer);
        wl_protocol_logger_destroy(state->requests);
        if (state->mode_idle) {
            wl_event_source_remove(state->mode_idle);
        }
        delete state;
    };
    wl_display_add_destroy_listener(display, &clock->destroy);
    return true;
}
} // namespace seaside
