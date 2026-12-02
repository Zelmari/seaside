#include "commit-timing-v1-client-protocol.h"
#include "commit_timing.hpp"
#include "fifo-v1-client-protocol.h"
#include "surface_fifo.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <utility>
#include <vector>
#include <wayland-client.h>

extern "C" {
#include <wlr/types/wlr_subcompositor.h>
}

namespace {
#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

struct Fixture {
    wl_display *server = wl_display_create(), *client = nullptr;
    wl_event_loop *loop = wl_display_get_event_loop(server);
    wl_client *peer = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wp_fifo_manager_v1 *manager = nullptr;
    wp_commit_timing_manager_v1 *timing = nullptr;

    Fixture() {
        CHECK(wlr_compositor_create(server, 6, nullptr) && wlr_subcompositor_create(server) &&
              seaside::create_fifo_manager(server) &&
              seaside::create_commit_timing_manager(server));
        int ends[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0);
        peer = wl_client_create(server, ends[0]);
        client = wl_display_connect_to_fd(ends[1]);
        CHECK(peer && client);
        registry = wl_display_get_registry(client);
        static const wl_registry_listener globals{
            .global =
                [](void *data, wl_registry *reg, uint32_t name, const char *interface, uint32_t) {
                    auto *f = static_cast<Fixture *>(data);
                    if (!std::strcmp(interface, "wl_compositor")) {
                        f->compositor = static_cast<wl_compositor *>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, 4));
                    } else if (!std::strcmp(interface, "wl_subcompositor")) {
                        f->subcompositor = static_cast<wl_subcompositor *>(
                            wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
                    } else if (!std::strcmp(interface, "wp_fifo_manager_v1")) {
                        f->manager = static_cast<wp_fifo_manager_v1 *>(
                            wl_registry_bind(reg, name, &wp_fifo_manager_v1_interface, 1));
                    } else if (!std::strcmp(interface, "wp_commit_timing_manager_v1")) {
                        f->timing = static_cast<wp_commit_timing_manager_v1 *>(
                            wl_registry_bind(reg, name, &wp_commit_timing_manager_v1_interface, 1));
                    }
                },
            .global_remove = [](void *, wl_registry *, uint32_t) {},
        };
        wl_registry_add_listener(registry, &globals, this);
        dispatch();
        CHECK(wl_display_dispatch(client) >= 0 && compositor && subcompositor && manager && timing);
    }
    ~Fixture() {
        wp_fifo_manager_v1_destroy(manager);
        wp_commit_timing_manager_v1_destroy(timing);
        wl_subcompositor_destroy(subcompositor);
        wl_compositor_destroy(compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(client);
        wl_display_destroy_clients(server);
        wl_display_destroy(server);
    }
    void dispatch() {
        CHECK(wl_display_flush(client) >= 0);
        CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
        wl_display_flush_clients(server);
    }
    wlr_surface *lookup(wl_surface *surface) {
        auto *resource =
            wl_client_get_object(peer, wl_proxy_get_id(reinterpret_cast<wl_proxy *>(surface)));
        CHECK(resource);
        return wlr_surface_from_resource(resource);
    }
};

uint64_t monotonic_ns() {
    timespec now{};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return static_cast<uint64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

struct Applied {
    wl_listener listener;
    wlr_surface *child;
    std::vector<std::pair<int, int>> snapshots;
    uint64_t not_before = 0;
    static void record(wl_listener *listener, void *data) {
        Applied *self = wl_container_of(listener, self, listener);
        CHECK(monotonic_ns() >= self->not_before);
        self->snapshots.emplace_back(static_cast<wlr_surface *>(data)->current.scale,
                                     self->child->current.scale);
    }
};

void set_deadline(wp_commit_timer_v1 *timer, uint64_t ns) {
    const auto seconds = ns / 1'000'000'000;
    wp_commit_timer_v1_set_timestamp(timer, seconds >> 32, seconds, ns % 1'000'000'000);
}

void commit_scale(wl_surface *surface, int scale) {
    wl_surface_set_buffer_scale(surface, scale);
    wl_surface_commit(surface);
}

struct NestedTree {
    Fixture &fixture;
    wl_surface *root = wl_compositor_create_surface(fixture.compositor);
    wl_surface *middle = wl_compositor_create_surface(fixture.compositor);
    wl_surface *leaf = wl_compositor_create_surface(fixture.compositor);
    wl_subsurface *outer = wl_subcompositor_get_subsurface(fixture.subcompositor, middle, root);
    wl_subsurface *inner = wl_subcompositor_get_subsurface(fixture.subcompositor, leaf, middle);
    Applied applied;

    explicit NestedTree(Fixture &f) : fixture(f), applied{} {
        wl_subsurface_set_desync(inner);
        f.dispatch();
        applied.child = f.lookup(leaf);
        applied.listener.notify = Applied::record;
        wl_signal_add(&f.lookup(root)->events.commit, &applied.listener);
    }
    ~NestedTree() {
        wl_list_remove(&applied.listener.link);
        if (inner) {
            wl_subsurface_destroy(inner);
        }
        if (outer) {
            wl_subsurface_destroy(outer);
        }
        wl_surface_destroy(leaf);
        wl_surface_destroy(middle);
        wl_surface_destroy(root);
        fixture.dispatch();
    }
    void reach(size_t count) {
        const auto limit = monotonic_ns() + 1'000'000'000;
        while (monotonic_ns() < limit && applied.snapshots.size() < count) {
            CHECK(wl_event_loop_dispatch(fixture.loop, 100) == 0);
        }
        CHECK(applied.snapshots.size() == count);
    }
};

// Bind the root timer *after* the ordinary middle request. The only
// difference between the two histories is on which side of that request the
// leaf committed. A root cannot claim a future leaf through a cached middle.
bool timed_root_snapshot(Fixture &f, bool late_leaf, bool fence) {
    NestedTree tree(f);
    const auto acquire = fence ? wlr_surface_lock_pending(tree.applied.child) : 0;
    if (!late_leaf) {
        commit_scale(tree.leaf, 2);
    }
    wl_surface_commit(tree.middle);
    if (late_leaf) {
        commit_scale(tree.leaf, 2);
    }
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.root);
    tree.applied.not_before = monotonic_ns() + 50'000'000;
    set_deadline(timer, tree.applied.not_before);
    commit_scale(tree.root, 2);
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 3);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    CHECK(tree.applied.snapshots.empty());
    if (fence) {
        while (monotonic_ns() <= tree.applied.not_before + 15'000'000) {
            CHECK(wl_event_loop_dispatch(f.loop, 10) == 0);
        }
        CHECK(tree.applied.snapshots.size() == (late_leaf ? 1U : 0U));
        wlr_surface_unlock_cached(tree.applied.child, acquire);
    }
    tree.reach(2);
    const int first = late_leaf ? 1 : 2;
    const bool correct =
        tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, first}, {3, 2}};
    if (!correct) {
        std::fprintf(stderr, "%s leaf: expected 2/%d 3/2; observed 2/%d 3/%d\n",
                     late_leaf ? "late" : "early", first, tree.applied.snapshots[0].second,
                     tree.applied.snapshots[1].second);
    }
    return correct;
}

void cached_root_predecessor(Fixture &f) {
    NestedTree tree(f);
    auto *root = f.lookup(tree.root);
    const auto fence = wlr_surface_lock_pending(root);
    wl_surface_commit(tree.middle); // no leaf in this generation
    commit_scale(tree.root, 2);
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.root);
    set_deadline(timer, monotonic_ns() + 50'000'000);
    commit_scale(tree.root, 3);
    // Two generations share the same first excluded leaf.
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 4);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    CHECK(tree.applied.snapshots.empty());
    wlr_surface_unlock_cached(root, fence);
    tree.reach(3);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 1}, {3, 2}, {4, 2}}));
}

void separately_fenced_successor(Fixture &f) {
    NestedTree tree(f);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.root);
    tree.applied.not_before = monotonic_ns() + 65'000'000;
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    set_deadline(timer, tree.applied.not_before);
    commit_scale(tree.root, 2);
    f.dispatch();
    auto *root = f.lookup(tree.root);
    const auto second_root = wlr_surface_lock_pending(root);
    const auto second_leaf = wlr_surface_lock_pending(tree.applied.child);
    commit_scale(tree.leaf, 3);
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 3);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    // An independent parent fence can disappear while P1 still holds the queue.
    // Releasing P1 must not drain P2 with an unready second leaf.
    wlr_surface_unlock_cached(root, second_root);
    while (monotonic_ns() < tree.applied.not_before + 15'000'000) {
        CHECK(wl_event_loop_dispatch(f.loop, 10) == 0);
    }
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}}));
    wlr_surface_unlock_cached(tree.applied.child, second_leaf);
    tree.reach(2);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}, {3, 3}}));
}

void unpaced_tree(Fixture &f) {
    NestedTree tree(f);
    wl_subsurface_set_sync(tree.inner);
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    f.dispatch();
    auto *middle = f.lookup(tree.middle);
    for (auto *surface : {middle, tree.applied.child}) {
        CHECK(wl_list_length(&surface->cached) == 1 && !surface->pending.cached_state_locks);
        wlr_surface_state *head = wl_container_of(surface->cached.next, head, cached_state_link);
        CHECK(head->cached_state_locks == 1);
    }
    commit_scale(tree.root, 2);
    f.dispatch();
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}}));
    CHECK(wl_list_empty(&middle->cached) && wl_list_empty(&tree.applied.child->cached));
}

void past_timestamp(Fixture &f) {
    NestedTree tree(f);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.leaf);
    set_deadline(timer, 0);
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 2);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    tree.reach(1);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}}));
}

void captured_mode_change(Fixture &f, bool local_sync) {
    NestedTree tree(f);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.leaf);
    tree.applied.not_before = monotonic_ns() + 50'000'000;
    set_deadline(timer, tree.applied.not_before);
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 2);
    if (local_sync) {
        wl_subsurface_set_sync(tree.inner); // stock parent apply owns this release
    } else {
        wl_subsurface_set_desync(tree.outer); // already claimed by the root
    }
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    CHECK(tree.applied.snapshots.empty());
    tree.reach(1);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}}));
    CHECK(wl_list_empty(&tree.applied.child->cached));
}

void unclaimed_mode_change(Fixture &f) {
    NestedTree tree(f);
    auto *leaf_timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.leaf);
    auto *root_timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.root);
    const auto leaf_time = monotonic_ns() + 70'000'000;
    const auto acquire = wlr_surface_lock_pending(tree.applied.child);
    set_deadline(leaf_timer, leaf_time);
    commit_scale(tree.leaf, 2);
    // No middle request claimed this update. Losing effective sync makes it
    // independent even if the client immediately restores the ancestor mode.
    wl_subsurface_set_desync(tree.outer);
    wl_subsurface_set_sync(tree.outer);
    wl_surface_commit(tree.middle);
    set_deadline(root_timer, monotonic_ns() + 15'000'000);
    commit_scale(tree.root, 2);
    wp_commit_timer_v1_destroy(leaf_timer);
    wp_commit_timer_v1_destroy(root_timer);
    f.dispatch();
    tree.reach(1);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 1}}));
    while (monotonic_ns() <= leaf_time + 10'000'000) {
        CHECK(wl_event_loop_dispatch(f.loop, 15) == 0);
    }
    CHECK(tree.applied.child->current.scale == 1);
    wlr_surface_unlock_cached(tree.applied.child, acquire);
    f.dispatch();
    CHECK(tree.applied.child->current.scale == 2 && wl_list_empty(&tree.applied.child->cached));
}

void sync_after_parent_request(Fixture &f) {
    NestedTree tree(f);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.root);
    wl_subsurface_set_desync(tree.outer);
    tree.applied.child = f.lookup(tree.middle);
    tree.applied.not_before = monotonic_ns() + 50'000'000;
    set_deadline(timer, tree.applied.not_before);
    commit_scale(tree.root, 2);
    commit_scale(tree.middle, 2); // independent; can apply before the timed root
    wl_subsurface_set_sync(tree.outer);
    commit_scale(tree.middle, 3); // must wait for a subsequent root request
    f.dispatch();
    CHECK(tree.applied.child->current.scale == 2);
    tree.reach(1);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}}));
    commit_scale(tree.root, 3);
    f.dispatch();
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}, {3, 3}}));
    wp_commit_timer_v1_destroy(timer);
}

void recreate_captured_role(Fixture &f) {
    NestedTree tree(f);
    auto *other = wl_compositor_create_surface(f.compositor);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.leaf);
    const auto leaf_time = monotonic_ns() + 50'000'000;
    const auto acquire = wlr_surface_lock_pending(tree.applied.child);
    set_deadline(timer, leaf_time);
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 2);
    wl_subsurface_destroy(tree.inner);
    tree.inner = wl_subcompositor_get_subsurface(f.subcompositor, tree.leaf, other);
    commit_scale(tree.leaf, 3);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    tree.reach(1);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 1}}));
    CHECK(!wl_list_empty(&tree.applied.child->cached));
    while (monotonic_ns() <= leaf_time + 10'000'000) {
        CHECK(wl_event_loop_dispatch(f.loop, 15) == 0);
    }
    wlr_surface_unlock_cached(tree.applied.child, acquire);
    CHECK(tree.applied.child->current.scale == 2);
    wl_surface_commit(other);
    f.dispatch();
    CHECK(tree.applied.child->current.scale == 3 && wl_list_empty(&tree.applied.child->cached));
    wl_surface_destroy(other);
}

void retire_timed_role(Fixture &f, bool remove_ancestor) {
    NestedTree tree(f);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, tree.leaf);
    wp_commit_timer_v1_set_timestamp(timer, UINT32_MAX, UINT32_MAX, 999'999'999);
    commit_scale(tree.leaf, 2);
    wl_surface_commit(tree.middle);
    commit_scale(tree.root, 2);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    CHECK(tree.applied.snapshots.empty());
    auto &removed = remove_ancestor ? tree.outer : tree.inner;
    wl_subsurface_destroy(std::exchange(removed, nullptr));
    f.dispatch();
    tree.reach(1);
    CHECK((tree.applied.snapshots == std::vector<std::pair<int, int>>{{2, 1}}));
}

void parent_snapshots(Fixture &f) {
    auto *parent = wl_compositor_create_surface(f.compositor);
    auto *child = wl_compositor_create_surface(f.compositor);
    auto *sub = wl_subcompositor_get_subsurface(f.subcompositor, child, parent);
    auto *fifo = wp_fifo_manager_v1_get_fifo(f.manager, parent);
    auto *child_fifo = wp_fifo_manager_v1_get_fifo(f.manager, child);
    f.dispatch();
    auto *surface = f.lookup(parent);
    Applied applied{{}, f.lookup(child), {}};
    applied.listener.notify = Applied::record;
    wl_signal_add(&surface->events.commit, &applied.listener);
    const auto acquire = wlr_surface_lock_pending(surface);
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_commit(parent);
    for (int i : {2, 3}) {
        wp_fifo_v1_wait_barrier(child_fifo);
        wp_fifo_v1_set_barrier(child_fifo);
        wl_surface_set_buffer_scale(child, i);
        wl_surface_commit(child);
        wp_fifo_v1_wait_barrier(fifo);
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_set_buffer_scale(parent, i);
        wl_surface_commit(parent);
    }
    wp_fifo_v1_destroy(fifo);
    f.dispatch();
    CHECK(applied.snapshots.empty());
    wlr_surface_unlock_cached(surface, acquire);
    f.dispatch();
    // The initial setter was behind an independent lock. Neither subsequent
    // parent may expose a newer child, even when hidden with zero outputs.
    CHECK((applied.snapshots == std::vector<std::pair<int, int>>{{1, 1}, {2, 2}, {3, 3}}));
    wl_list_remove(&applied.listener.link);
    wp_fifo_v1_destroy(child_fifo);
    wl_subsurface_destroy(sub);
    wl_surface_destroy(child);
    wl_surface_destroy(parent);
    f.dispatch();
}

bool timed_subsurface(Fixture &f, bool fence, bool nested = false, bool inherited_sync = false) {
    auto *parent = wl_compositor_create_surface(f.compositor);
    auto *child = wl_compositor_create_surface(f.compositor);
    auto *middle = nested ? wl_compositor_create_surface(f.compositor) : nullptr;
    auto *middle_role =
        middle ? wl_subcompositor_get_subsurface(f.subcompositor, middle, parent) : nullptr;
    auto *sub = wl_subcompositor_get_subsurface(f.subcompositor, child, middle ? middle : parent);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, child);
    f.dispatch();
    auto *surface = f.lookup(parent);
    if (inherited_sync) {
        CHECK(middle);
        wl_surface_commit(child);
        wl_surface_commit(middle);
        wl_surface_commit(parent);
        f.dispatch();
        // This changes the local mode, not the effective synchronization.
        wl_subsurface_set_desync(sub);
    }
    Applied applied{{}, f.lookup(child), {}, monotonic_ns() + 80'000'000};
    applied.listener.notify = Applied::record;
    wl_signal_add(&surface->events.commit, &applied.listener);
    const auto seconds = applied.not_before / 1'000'000'000;
    const auto acquire = fence ? wlr_surface_lock_pending(applied.child) : 0;
    wp_commit_timer_v1_set_timestamp(timer, seconds >> 32, seconds,
                                     applied.not_before % 1'000'000'000);
    // Both destruction before commit and subsequent recreation preserve the
    // constraint. The untimed newer child must not leak into the first parent.
    wp_commit_timer_v1_destroy(timer);
    for (int scale : {2, 3}) {
        wl_surface_set_buffer_scale(child, scale);
        wl_surface_commit(child);
        if (middle) {
            wl_surface_commit(middle);
        }
        wl_surface_set_buffer_scale(parent, scale);
        wl_surface_commit(parent);
    }
    f.dispatch();
    CHECK(applied.snapshots.empty());
    if (fence) {
        while (monotonic_ns() <= applied.not_before + 10'000'000) {
            CHECK(wl_event_loop_dispatch(f.loop, 15) == 0);
        }
        CHECK(applied.snapshots.empty());
        wlr_surface_unlock_cached(applied.child, acquire);
    }
    const auto limit = applied.not_before + 900'000'000;
    while (monotonic_ns() < limit && applied.snapshots.size() < 2) {
        CHECK(wl_event_loop_dispatch(f.loop, 100) == 0);
    }
    const bool qualified = applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}, {3, 3}};
    if (!qualified) {
        std::fprintf(stderr, "Expected root/leaf generations 2/2 3/3; observed:");
        for (auto [root, leaf] : applied.snapshots) {
            std::fprintf(stderr, " %d/%d", root, leaf);
        }
        std::fputc('\n', stderr);
    }
    timer = wp_commit_timing_manager_v1_get_timer(f.timing, child);
    wp_commit_timer_v1_set_timestamp(timer, UINT32_MAX, UINT32_MAX, 999'999'999);
    wl_surface_set_buffer_scale(child, 4);
    wl_surface_commit(child);
    if (middle) {
        wl_surface_commit(middle);
    }
    wl_surface_commit(parent);
    f.dispatch();
    if (qualified) {
        CHECK(applied.snapshots.size() == 2);
    }
    wl_list_remove(&applied.listener.link);
    wl_subsurface_destroy(sub);
    wl_surface_destroy(child);
    if (middle) {
        wl_subsurface_destroy(middle_role);
        wl_surface_destroy(middle);
    }
    wl_surface_destroy(parent);
    wp_commit_timer_v1_destroy(timer);
    f.dispatch();
    return qualified;
}

struct RequestLocks {
    wl_listener listener;
    wlr_surface *surface;
    std::vector<size_t> counts;
};

std::vector<size_t> inherited_wait_locks(Fixture &f, bool wait, bool set) {
    auto *root = wl_compositor_create_surface(f.compositor);
    auto *middle = wl_compositor_create_surface(f.compositor);
    auto *leaf = wl_compositor_create_surface(f.compositor);
    auto *outer = wl_subcompositor_get_subsurface(f.subcompositor, middle, root);
    auto *inner = wl_subcompositor_get_subsurface(f.subcompositor, leaf, middle);
    auto *fifo = wait || set ? wp_fifo_manager_v1_get_fifo(f.manager, leaf) : nullptr;
    f.dispatch();
    RequestLocks locks{{}, f.lookup(leaf), {}};
    locks.listener.notify = [](wl_listener *listener, void *) {
        RequestLocks *watch = wl_container_of(listener, watch, listener);
        if (watch->surface->pending.scale >= 2) {
            watch->counts.push_back(watch->surface->pending.cached_state_locks);
        }
    };
    wl_signal_add(&locks.surface->events.client_commit, &locks.listener);
    if (fifo) {
        wp_fifo_v1_set_barrier(fifo);
    }
    wl_surface_commit(leaf);
    wl_surface_commit(middle);
    wl_surface_commit(root);
    wl_subsurface_set_desync(inner);
    // One flush: the setter has applied and no output deadline or idle
    // callback has passed. At the second WAIT the middle is already cached.
    for (int scale : {2, 3}) {
        if (wait) {
            wp_fifo_v1_wait_barrier(fifo);
        }
        if (set) {
            wp_fifo_v1_set_barrier(fifo);
        }
        wl_surface_set_buffer_scale(leaf, scale);
        wl_surface_commit(leaf);
        wl_surface_commit(middle);
    }
    wl_surface_commit(root);
    f.dispatch();
    wl_list_remove(&locks.listener.link);
    if (fifo) {
        wp_fifo_v1_destroy(fifo);
    }
    wl_subsurface_destroy(inner);
    wl_surface_destroy(leaf);
    wl_subsurface_destroy(outer);
    wl_surface_destroy(middle);
    wl_surface_destroy(root);
    f.dispatch();
    return locks.counts;
}

void timestamp_error(uint32_t expected) {
    Fixture f;
    auto *surface = wl_compositor_create_surface(f.compositor);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, surface);
    if (expected == WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED) {
        wl_surface_destroy(surface);
        surface = nullptr;
    } else if (expected == WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS) {
        wp_commit_timer_v1_set_timestamp(timer, UINT32_MAX, UINT32_MAX, 0);
        wp_commit_timer_v1_destroy(timer);
        timer = wp_commit_timing_manager_v1_get_timer(f.timing, surface);
    }
    const uint32_t nanos =
        expected == WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP ? 1'000'000'000 : 0;
    wp_commit_timer_v1_set_timestamp(timer, 0, 0, nanos);
    f.dispatch();
    CHECK(wl_display_dispatch(f.client) < 0);
    const wl_interface *interface = nullptr;
    CHECK(wl_display_get_protocol_error(f.client, &interface, nullptr) == expected &&
          interface == &wp_commit_timer_v1_interface);
    wp_commit_timer_v1_destroy(timer);
    if (surface) {
        wl_surface_destroy(surface);
    }
}

void desync_after_capture(Fixture &f, bool after_parent_apply) {
    auto *parent = wl_compositor_create_surface(f.compositor);
    auto *child = wl_compositor_create_surface(f.compositor);
    auto *sub = wl_subcompositor_get_subsurface(f.subcompositor, child, parent);
    auto *timer = wp_commit_timing_manager_v1_get_timer(f.timing, parent);
    f.dispatch();
    auto *surface = f.lookup(parent);
    Applied applied{{}, f.lookup(child), {}, monotonic_ns() + 80'000'000};
    applied.listener.notify = Applied::record;
    wl_signal_add(&surface->events.commit, &applied.listener);
    const auto seconds = applied.not_before / 1'000'000'000;
    wl_surface_set_buffer_scale(child, 2);
    wl_surface_commit(child);
    wp_commit_timer_v1_set_timestamp(timer, seconds >> 32, seconds,
                                     applied.not_before % 1'000'000'000);
    wl_surface_set_buffer_scale(parent, 2);
    wl_surface_commit(parent);
    if (!after_parent_apply) {
        wl_subsurface_set_desync(sub);
    }
    wl_surface_set_buffer_scale(child, 3);
    wl_surface_commit(child);
    f.dispatch();
    CHECK(applied.snapshots.empty() && applied.child->current.scale == 1);
    if (after_parent_apply) {
        while (monotonic_ns() < applied.not_before + 900'000'000 && applied.snapshots.empty()) {
            CHECK(wl_event_loop_dispatch(f.loop, 100) == 0);
        }
        CHECK(applied.child->current.scale == 2);
        wl_subsurface_set_desync(sub);
        wl_subsurface_set_sync(sub);
        f.dispatch();
        // Restoring sync in the same batch can't reclaim a detached update.
        // No parent commit, output frame or polling timeout is needed.
        CHECK(applied.child->current.scale == 3);
    }
    while (monotonic_ns() < applied.not_before + 900'000'000 && applied.child->current.scale != 3) {
        CHECK(wl_event_loop_dispatch(f.loop, 100) == 0);
    }
    CHECK((applied.snapshots == std::vector<std::pair<int, int>>{{2, 2}}));
    CHECK(applied.child->current.scale == 3);
    wl_list_remove(&applied.listener.link);
    wp_commit_timer_v1_destroy(timer);
    wl_subsurface_destroy(sub);
    wl_surface_destroy(child);
    wl_surface_destroy(parent);
    f.dispatch();
}
} // namespace

int main(int argc, char **argv) {
    Fixture f;
    if (argc == 2 && std::strcmp(argv[1], "--qualify-commit-timing") == 0) {
        CHECK(timed_subsurface(f, false, true, true));
        CHECK(timed_subsurface(f, true, true, true));
        captured_mode_change(f, true);
        captured_mode_change(f, false);
        unclaimed_mode_change(f);
        sync_after_parent_request(f);
        recreate_captured_role(f);
        retire_timed_role(f, false);
        retire_timed_role(f, true);
        cached_root_predecessor(f);
        separately_fenced_successor(f);
        unpaced_tree(f);
        past_timestamp(f);
        for (bool late : {false, true}) {
            for (bool fence : {false, true}) {
                CHECK(timed_root_snapshot(f, late, fence));
            }
        }
        return EXIT_SUCCESS;
    }
    CHECK(argc == 1);
    for (bool set : {false, true}) {
        const auto control = inherited_wait_locks(f, false, set);
        CHECK(control.size() == 2 && inherited_wait_locks(f, true, set) == control);
    }
    parent_snapshots(f);
    CHECK(timed_subsurface(f, false));
    CHECK(timed_subsurface(f, true));
    CHECK(timed_subsurface(f, true, true));
    desync_after_capture(f, false);
    desync_after_capture(f, true);
    timestamp_error(WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP);
    timestamp_error(WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS);
    timestamp_error(WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED);
}
