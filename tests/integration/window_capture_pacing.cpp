// Window capture paces itself from the output that shows the captured window.
// The timer delays are observed through linker wraps, so the checks do not
// depend on scheduling noise.

#include "window_capture.hpp"
#include "wlr_compat.hpp"
#include "xdg-shell-client-protocol.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_xdg_shell.h>
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "Window capture pacing at line %d: %s\n", __LINE__, #condition);  \
            std::exit(EXIT_FAILURE);                                                               \
        }                                                                                          \
    } while (0)

namespace {

std::map<wl_event_source *, void *> timer_data;
std::map<wl_event_source *, int> timer_delay;

} // namespace

extern "C" wl_event_source *
__real_wl_event_loop_add_timer(wl_event_loop *loop, wl_event_loop_timer_func_t func, void *data);
extern "C" wl_event_source *
__wrap_wl_event_loop_add_timer(wl_event_loop *loop, wl_event_loop_timer_func_t func, void *data) {
    wl_event_source *source = __real_wl_event_loop_add_timer(loop, func, data);
    timer_data[source] = data;
    return source;
}

extern "C" int __real_wl_event_source_timer_update(wl_event_source *source, int ms_delay);
extern "C" int __wrap_wl_event_source_timer_update(wl_event_source *source, int ms_delay) {
    if (ms_delay > 0) {
        timer_delay[source] = ms_delay;
    }
    return __real_wl_event_source_timer_update(source, ms_delay);
}

namespace {

struct Client {
    wl_display *display = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_toplevel *toplevel = nullptr;
    wl_buffer *buffer = nullptr;
    std::uint32_t serial = 0;
    bool configured = false;
    unsigned callbacks = 0;
};

struct Server {
    wl_display *display = nullptr;
    wl_event_loop *loop = nullptr;
    wlr_backend *backend = nullptr;
    wlr_renderer *renderer = nullptr;
    wlr_allocator *allocator = nullptr;
    wlr_output *fast = nullptr;
    wlr_output *slow = nullptr;
    seaside_window_capture *capture = nullptr;
    seaside_window_source *target = nullptr;
    wlr_ext_image_capture_source_v1 *source = nullptr;
    wlr_surface *surface = nullptr;
    wl_listener new_toplevel{}, map{}, commit{}, frame{};
    unsigned frames = 0;
};

void global(void *data, wl_registry *registry, std::uint32_t name, const char *interface,
            std::uint32_t) noexcept {
    auto &client = *static_cast<Client *>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        client.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        client.shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        client.shell =
            static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
    }
}

void global_remove(void *, wl_registry *, std::uint32_t) noexcept {}
const wl_registry_listener registry_listener{global, global_remove};

void ping(void *, xdg_wm_base *shell, std::uint32_t serial) noexcept {
    xdg_wm_base_pong(shell, serial);
}
const xdg_wm_base_listener shell_listener{ping};

void configure(void *data, xdg_surface *, std::uint32_t serial) noexcept {
    auto &client = *static_cast<Client *>(data);
    client.serial = serial;
    client.configured = true;
}
const xdg_surface_listener surface_listener{configure};

void top_configure(void *, xdg_toplevel *, std::int32_t, std::int32_t, wl_array *) noexcept {}
void top_close(void *, xdg_toplevel *) noexcept {}
void top_bounds(void *, xdg_toplevel *, std::int32_t, std::int32_t) noexcept {}
void top_capabilities(void *, xdg_toplevel *, wl_array *) noexcept {}
const xdg_toplevel_listener toplevel_listener{top_configure, top_close, top_bounds,
                                              top_capabilities};

void callback_done(void *data, wl_callback *callback, std::uint32_t) noexcept {
    ++static_cast<Client *>(data)->callbacks;
    wl_callback_destroy(callback);
}
const wl_callback_listener callback_listener{callback_done};

void request_callback(Client &client) {
    wl_callback *callback = wl_surface_frame(client.surface);
    wl_callback_add_listener(callback, &callback_listener, &client);
    wl_surface_commit(client.surface);
}

wl_buffer *create_buffer(wl_shm *shm) {
    constexpr int width = 16, height = 16, stride = width * 4, size = stride * height;
    const int fd = memfd_create("seaside-capture-pacing", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, size) == 0);
    wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buffer;
}

void pump(Server &server, Client &client) {
    CHECK(wl_display_flush(client.display) >= 0 || errno == EAGAIN);
    CHECK(wl_event_loop_dispatch(server.loop, 1) >= 0);
    wl_display_flush_clients(server.display);
    while (wl_display_prepare_read(client.display) != 0) {
        wl_display_dispatch_pending(client.display);
    }
    pollfd ready{wl_display_get_fd(client.display), POLLIN, 0};
    if (poll(&ready, 1, 0) > 0) {
        wl_display_read_events(client.display);
    } else {
        wl_display_cancel_read(client.display);
    }
    wl_display_dispatch_pending(client.display);
}

template <typename Done> bool pump_until(Server &server, Client &client, Done done) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(3)) {
            return false;
        }
        pump(server, client);
    }
    return true;
}

void pump_for(Server &server, Client &client, std::chrono::milliseconds duration) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < duration) {
        pump(server, client);
    }
}

bool no_cursor(void *, double, double, wlr_render_texture_options *) {
    return false;
}

wlr_output *add_output(Server &server, int refresh) {
    wlr_output *output = wlr_headless_add_output(server.backend, 64, 64);
    CHECK(output && wlr_output_init_render(output, server.allocator, server.renderer));
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, 64, 64, refresh);
    CHECK(wlr_output_commit_state(output, &state) && output->refresh == refresh);
    wlr_output_state_finish(&state);
    return output;
}

wl_event_source *capture_timer(const Server &server) {
    for (const auto &[source, data] : timer_data) {
        if (data == server.target) {
            return source;
        }
    }
    return nullptr;
}

// Ask for one capture frame and return the delay the capture armed for it.
int capture_delay(Server &server, Client &client) {
    wl_event_source *timer = capture_timer(server);
    CHECK(timer);
    timer_delay.erase(timer);
    const unsigned frames = server.frames;
    server.source->impl->request_frame(server.source, true);
    CHECK(pump_until(server, client, [&] { return server.frames > frames; }));
    CHECK(timer_delay.contains(timer));
    return timer_delay[timer];
}

} // namespace

int main() {
    Server server;
    server.display = wl_display_create();
    server.loop = wl_display_get_event_loop(server.display);
    server.backend = wlr_headless_backend_create(server.loop);
    server.renderer = wlr_pixman_renderer_create();
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    CHECK(server.allocator && wlr_renderer_init_wl_shm(server.renderer, server.display) &&
          wlr_compositor_create(server.display, 6, server.renderer) &&
          wlr_backend_start(server.backend));
    wlr_xdg_shell *shell = wlr_xdg_shell_create(server.display, 6);
    auto *copy = wlr_ext_image_copy_capture_manager_v1_create(server.display, 1);
    CHECK(shell && copy);
    server.capture =
        seaside_window_capture_create(server.display, server.allocator, server.renderer, copy);
    CHECK(server.capture);
    server.fast = add_output(server, 500000);
    server.slow = add_output(server, 60000);

    server.new_toplevel.notify = [](wl_listener *listener, void *data) noexcept {
        Server *owner = wl_container_of(listener, owner, new_toplevel);
        owner->surface = static_cast<wlr_xdg_toplevel *>(data)->base->surface;
        owner->map.notify = [](wl_listener *listener, void *) noexcept {
            Server *owner = wl_container_of(listener, owner, map);
            auto *xdg = wlr_xdg_surface_try_from_wlr_surface(owner->surface);
            owner->target =
                seaside_window_capture_map(owner->capture, xdg->toplevel, true, no_cursor, nullptr);
        };
        owner->commit.notify = [](wl_listener *listener, void *) noexcept {
            Server *owner = wl_container_of(listener, owner, commit);
            auto *xdg = wlr_xdg_surface_try_from_wlr_surface(owner->surface);
            if (xdg && xdg->initial_commit) {
                wlr_xdg_surface_schedule_configure(xdg);
            }
        };
        wl_signal_add(&owner->surface->events.map, &owner->map);
        wl_signal_add(&owner->surface->events.commit, &owner->commit);
    };
    wl_signal_add(&shell->events.new_toplevel, &server.new_toplevel);

    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    CHECK(wl_client_create(server.display, sockets[0]));
    Client client;
    client.display = wl_display_connect_to_fd(sockets[1]);
    CHECK(client.display);
    wl_registry *registry = wl_display_get_registry(client.display);
    wl_registry_add_listener(registry, &registry_listener, &client);
    CHECK(pump_until(server, client,
                     [&] { return client.compositor && client.shm && client.shell; }));
    xdg_wm_base_add_listener(client.shell, &shell_listener, nullptr);
    client.surface = wl_compositor_create_surface(client.compositor);
    client.xdg = xdg_wm_base_get_xdg_surface(client.shell, client.surface);
    xdg_surface_add_listener(client.xdg, &surface_listener, &client);
    client.toplevel = xdg_surface_get_toplevel(client.xdg);
    xdg_toplevel_add_listener(client.toplevel, &toplevel_listener, &client);
    wl_surface_commit(client.surface);
    CHECK(pump_until(server, client, [&] { return client.configured; }));
    xdg_surface_ack_configure(client.xdg, client.serial);
    client.buffer = create_buffer(client.shm);
    wl_surface_attach(client.surface, client.buffer, 0, 0);
    wl_surface_commit(client.surface);
    CHECK(pump_until(server, client, [&] { return server.target != nullptr; }));

    server.source = seaside_window_capture_source(server.target);
    server.frame.notify = [](wl_listener *listener, void *) noexcept {
        Server *owner = wl_container_of(listener, owner, frame);
        ++owner->frames;
    };
    wl_signal_add(&server.source->events.frame, &server.frame);
    server.source->impl->start(server.source, false);
    // Let the tick that start() arms run before observing new delays.
    pump_for(server, client, std::chrono::milliseconds(40));

    // A hidden window keeps the ordinary pace.
    CHECK(capture_delay(server, client) == 16);
    // A window shown on a 500 Hz output is captured every 2 ms, and the
    // fastest of several outputs that show it sets the pace.
    wlr_surface_send_enter(server.surface, server.slow);
    CHECK(capture_delay(server, client) == 16);
    wlr_surface_send_enter(server.surface, server.fast);
    CHECK(capture_delay(server, client) == 2);

    // The output that shows the window sends its frame callbacks. A capture
    // of that window must not send its own, earlier ones.
    request_callback(client);
    for (int frame = 0; frame < 5; ++frame) {
        capture_delay(server, client);
    }
    CHECK(client.callbacks == 0);

    wlr_surface_send_leave(server.surface, server.fast);
    wlr_surface_send_leave(server.surface, server.slow);
    CHECK(capture_delay(server, client) == 16);
    // A hidden window has no output to pace it; the capture does.
    CHECK(pump_until(server, client, [&] { return client.callbacks == 1; }));

    server.source->impl->stop(server.source);
    wl_list_remove(&server.frame.link);
    seaside_window_capture_unmap(server.target);
    wl_list_remove(&server.map.link);
    wl_list_remove(&server.commit.link);
    wl_list_remove(&server.new_toplevel.link);
    xdg_toplevel_destroy(client.toplevel);
    xdg_surface_destroy(client.xdg);
    wl_surface_destroy(client.surface);
    wl_buffer_destroy(client.buffer);
    wl_registry_destroy(registry);
    wl_display_flush(client.display);
    wl_display_disconnect(client.display);
    wl_display_destroy_clients(server.display);
    seaside_window_capture_destroy(server.capture);
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);
    return EXIT_SUCCESS;
}
