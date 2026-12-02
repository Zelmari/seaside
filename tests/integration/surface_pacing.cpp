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

    Fixture() {
        CHECK(wlr_compositor_create(server, 6, nullptr) && wlr_subcompositor_create(server) &&
              seaside::create_fifo_manager(server));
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
                    }
                },
            .global_remove = [](void *, wl_registry *, uint32_t) {},
        };
        wl_registry_add_listener(registry, &globals, this);
        dispatch();
        CHECK(wl_display_dispatch(client) >= 0 && compositor && subcompositor && manager);
    }
    ~Fixture() {
        wp_fifo_manager_v1_destroy(manager);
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

struct Applied {
    wl_listener listener;
    wlr_surface *child;
    std::vector<std::pair<int, int>> snapshots;
    static void record(wl_listener *listener, void *data) {
        Applied *self = wl_container_of(listener, self, listener);
        self->snapshots.emplace_back(static_cast<wlr_surface *>(data)->current.scale,
                                     self->child->current.scale);
    }
};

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
} // namespace

int main() {
    Fixture f;
    parent_snapshots(f);
}
