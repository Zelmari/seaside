// Headless benchmark for fullscreen transitions and layer changes on a
// fullscreen output. It drives a real Desktop with real Wayland clients and
// prints one JSON object per metric on stdout. Counts are deterministic;
// CPU times are medians of the compositor's synchronous work.

#include "desktop.hpp"
#include "part3_bridge.hpp"
#include "scene.hpp"
#include "server.hpp"
#include "wlr_layer_shell_client_compat.hpp"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>
#include <wayland-server-core.h>

namespace {

using seaside::Action;
using seaside::ActionKind;
using seaside::WindowId;
using seaside::WindowRect;

// The headless outputs from part3_bridge are 160x90.
constexpr WindowRect left_bounds{0, 0, 160, 90};
constexpr WindowRect right_bounds{160, 0, 160, 90};
constexpr int panel_height = 12;
constexpr int windows_per_workspace = 4;
constexpr int fullscreen_cycles = 40;
constexpr int layer_cycles = 40;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "fullscreen-transition bench failed at %s:%d: %s\n", __FILE__,    \
                         __LINE__, #condition);                                                    \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

struct Window {
    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_toplevel *toplevel = nullptr;
    int pending_width = 0, pending_height = 0;
    int width = 0, height = 0;
    int committed_width = 0, committed_height = 0;
    std::uint32_t serial = 0, acked = 0;
    unsigned size_configures = 0;
    bool configured = false;
};

struct Layer {
    wl_surface *surface = nullptr;
    zwlr_layer_surface_v1 *role = nullptr;
    int width = 0, height = 0;
    std::uint32_t serial = 0, acked = 0;
};

struct Client {
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    zwlr_layer_shell_v1 *layers = nullptr;
    std::array<wl_output *, 2> outputs{};
};

void ping(void *, xdg_wm_base *shell, std::uint32_t serial) {
    xdg_wm_base_pong(shell, serial);
}
const xdg_wm_base_listener shell_listener{.ping = ping};

void global(void *data, wl_registry *registry, std::uint32_t name, const char *interface,
            std::uint32_t version) {
    auto &client = *static_cast<Client *>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0 && version >= 4) {
        client.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        client.shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0 && version >= 6) {
        client.shell =
            static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 6));
        xdg_wm_base_add_listener(client.shell, &shell_listener, nullptr);
    } else if (std::strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        client.layers = static_cast<zwlr_layer_shell_v1 *>(wl_registry_bind(
            registry, name, &zwlr_layer_shell_v1_interface, std::min(version, 4u)));
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        const auto free = std::ranges::find(client.outputs, nullptr);
        if (free != client.outputs.end()) {
            *free =
                static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 1));
        }
    }
}
void global_remove(void *, wl_registry *, std::uint32_t) {}
const wl_registry_listener registry_listener{.global = global, .global_remove = global_remove};

void surface_configure(void *data, xdg_surface *, std::uint32_t serial) {
    auto &window = *static_cast<Window *>(data);
    if (window.configured &&
        (window.pending_width != window.width || window.pending_height != window.height)) {
        ++window.size_configures;
    }
    window.configured = true;
    window.width = window.pending_width;
    window.height = window.pending_height;
    window.serial = serial;
}
const xdg_surface_listener surface_listener{.configure = surface_configure};

void toplevel_configure(void *data, xdg_toplevel *, std::int32_t width, std::int32_t height,
                        wl_array *) {
    auto &window = *static_cast<Window *>(data);
    window.pending_width = width;
    window.pending_height = height;
}
void toplevel_close(void *, xdg_toplevel *) {}
void toplevel_bounds(void *, xdg_toplevel *, std::int32_t, std::int32_t) {}
void toplevel_capabilities(void *, xdg_toplevel *, wl_array *) {}
const xdg_toplevel_listener toplevel_listener{.configure = toplevel_configure,
                                              .close = toplevel_close,
                                              .configure_bounds = toplevel_bounds,
                                              .wm_capabilities = toplevel_capabilities};

void layer_configure(void *data, zwlr_layer_surface_v1 *, std::uint32_t serial, std::uint32_t width,
                     std::uint32_t height) {
    auto &layer = *static_cast<Layer *>(data);
    layer.serial = serial;
    layer.width = static_cast<int>(width);
    layer.height = static_cast<int>(height);
}
void layer_closed(void *, zwlr_layer_surface_v1 *) {}
const zwlr_layer_surface_v1_listener layer_listener{.configure = layer_configure,
                                                    .closed = layer_closed};

void sync_done(void *data, wl_callback *, std::uint32_t) {
    *static_cast<bool *>(data) = true;
}
const wl_callback_listener sync_listener{.done = sync_done};

std::uint64_t thread_cpu_ns() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000000u +
           static_cast<std::uint64_t>(now.tv_nsec);
}

class Harness {
  public:
    Harness(wl_display *server, seaside::Scene &scene, seaside::Desktop &desktop)
        : server_(server), scene_(scene), desktop_(desktop) {}
    Harness(const Harness &) = delete;
    Harness &operator=(const Harness &) = delete;

    ~Harness() {
        for (auto &layer : layers_) {
            destroy(*layer);
        }
        for (auto &window : windows_) {
            xdg_toplevel_destroy(window->toplevel);
            xdg_surface_destroy(window->xdg);
            wl_surface_destroy(window->surface);
        }
        if (client_.display) {
            wl_display_flush(client_.display);
            wl_display_disconnect(client_.display);
        }
    }

    bool connect() {
        int sockets[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
        CHECK(wl_client_create(server_, sockets[0]));
        client_.display = wl_display_connect_to_fd(sockets[1]);
        CHECK(client_.display);
        client_.registry = wl_display_get_registry(client_.display);
        wl_registry_add_listener(client_.registry, &registry_listener, &client_);
        CHECK(roundtrip());
        CHECK(client_.compositor && client_.shm && client_.shell && client_.layers);
        CHECK(client_.outputs[0] && client_.outputs[1]);
        return true;
    }

    bool pump() {
        auto *display = client_.display;
        if (wl_display_dispatch_pending(display) < 0 ||
            (wl_display_flush(display) < 0 && errno != EAGAIN) ||
            wl_event_loop_dispatch(wl_display_get_event_loop(server_), 1) < 0) {
            return false;
        }
        wl_display_flush_clients(server_);
        if (wl_display_prepare_read(display) != 0) {
            return wl_display_dispatch_pending(display) >= 0;
        }
        pollfd descriptor{.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0};
        const int status = poll(&descriptor, 1, 0);
        if (status <= 0 || !(descriptor.revents & POLLIN)) {
            wl_display_cancel_read(display);
            return status == 0 || (status < 0 && errno == EINTR);
        }
        return wl_display_read_events(display) >= 0 && wl_display_dispatch_pending(display) >= 0;
    }

    bool roundtrip() {
        bool done = false;
        auto *callback = wl_display_sync(client_.display);
        wl_callback_add_listener(callback, &sync_listener, &done);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            if (!pump()) {
                break;
            }
        }
        wl_callback_destroy(callback);
        return done;
    }

    // Let the event loop run for a while, for example to expire opening timers.
    bool idle_for(std::chrono::milliseconds duration) {
        const auto deadline = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < deadline) {
            CHECK(pump());
        }
        return roundtrip();
    }

    // Answer every outstanding configure with a buffer of the configured size,
    // as a client that redraws on each configure would.
    bool settle() {
        for (int round = 0; round < 32; ++round) {
            CHECK(roundtrip());
            bool answered = false;
            for (auto &window : windows_) {
                if (window->serial != window->acked) {
                    answered = true;
                    CHECK(commit_window(*window));
                }
            }
            for (auto &layer : layers_) {
                if (layer->serial != layer->acked) {
                    answered = true;
                    zwlr_layer_surface_v1_ack_configure(layer->role, layer->serial);
                    layer->acked = layer->serial;
                    CHECK(attach(layer->surface, layer->width, layer->height));
                }
            }
            if (!answered) {
                return true;
            }
        }
        return false;
    }

    Window *open_window() {
        auto window = std::make_unique<Window>();
        window->surface = wl_compositor_create_surface(client_.compositor);
        window->xdg = xdg_wm_base_get_xdg_surface(client_.shell, window->surface);
        xdg_surface_add_listener(window->xdg, &surface_listener, window.get());
        window->toplevel = xdg_surface_get_toplevel(window->xdg);
        xdg_toplevel_add_listener(window->toplevel, &toplevel_listener, window.get());
        wl_surface_commit(window->surface);
        windows_.push_back(std::move(window));
        auto *opened = windows_.back().get();
        if (!roundtrip() || !opened->configured) {
            return nullptr;
        }
        if (opened->width <= 0 || opened->height <= 0) {
            opened->width = 64;
            opened->height = 48;
        }
        return commit_window(*opened) && settle() ? opened : nullptr;
    }

    Layer *open_layer(wl_output *output, std::uint32_t level, std::uint32_t anchor, int width,
                      int height, int zone) {
        auto layer = std::make_unique<Layer>();
        layer->surface = wl_compositor_create_surface(client_.compositor);
        layer->role = zwlr_layer_shell_v1_get_layer_surface(client_.layers, layer->surface, output,
                                                            level, "seaside-bench");
        zwlr_layer_surface_v1_add_listener(layer->role, &layer_listener, layer.get());
        zwlr_layer_surface_v1_set_anchor(layer->role, anchor);
        zwlr_layer_surface_v1_set_size(layer->role, width, height);
        zwlr_layer_surface_v1_set_exclusive_zone(layer->role, zone);
        wl_surface_commit(layer->surface);
        layers_.push_back(std::move(layer));
        auto *opened = layers_.back().get();
        if (!roundtrip() || !opened->serial) {
            return nullptr;
        }
        return settle() ? opened : nullptr;
    }

    bool close_layer(Layer *layer) {
        const auto found =
            std::ranges::find_if(layers_, [&](const auto &entry) { return entry.get() == layer; });
        CHECK(found != layers_.end());
        destroy(**found);
        layers_.erase(found);
        return roundtrip();
    }

    unsigned size_configures(const std::vector<Window *> &windows) const {
        unsigned total = 0;
        for (const auto *window : windows) {
            total += window->size_configures;
        }
        return total;
    }

    seaside::Scene &scene() { return scene_; }
    seaside::Desktop &desktop() { return desktop_; }
    wl_display *server() { return server_; }
    const Client &client() const { return client_; }

  private:
    bool commit_window(Window &window) {
        xdg_surface_ack_configure(window.xdg, window.serial);
        window.acked = window.serial;
        // A zero dimension lets the client choose. Keep its last size.
        const int width = window.width > 0 ? window.width : std::max(window.committed_width, 64);
        const int height =
            window.height > 0 ? window.height : std::max(window.committed_height, 48);
        if (width == window.committed_width && height == window.committed_height) {
            wl_surface_commit(window.surface);
            return true;
        }
        window.committed_width = width;
        window.committed_height = height;
        return attach(window.surface, width, height);
    }

    bool attach(wl_surface *surface, int width, int height) {
        CHECK(width > 0 && height > 0 && width <= 4096 && height <= 4096);
        const int stride = width * 4;
        const int length = stride * height;
        const int fd = memfd_create("seaside-bench-buffer", MFD_CLOEXEC);
        CHECK(fd >= 0);
        if (ftruncate(fd, length) < 0) {
            close(fd);
            return false;
        }
        auto *pool = wl_shm_create_pool(client_.shm, fd, length);
        auto *buffer =
            wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, height);
        wl_surface_commit(surface);
        wl_buffer_destroy(buffer);
        return true;
    }

    static void destroy(Layer &layer) {
        if (layer.role) {
            zwlr_layer_surface_v1_destroy(layer.role);
            layer.role = nullptr;
        }
        if (layer.surface) {
            wl_surface_destroy(layer.surface);
            layer.surface = nullptr;
        }
    }

    wl_display *server_;
    seaside::Scene &scene_;
    seaside::Desktop &desktop_;
    Client client_;
    std::vector<std::unique_ptr<Window>> windows_;
    std::vector<std::unique_ptr<Layer>> layers_;
};

Action make_action(ActionKind kind, std::int64_t argument = 0) {
    Action result{};
    result.kind = kind;
    result.argument = argument;
    return result;
}

void report(const char *metric, double value, const char *unit, const char *better) {
    std::printf("{\"bench\":\"fullscreen-transition\",\"metric\":\"%s\",\"value\":%.3f,"
                "\"unit\":\"%s\",\"better\":\"%s\"}\n",
                metric, value, unit, better);
}

double median(std::vector<double> values) {
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

struct Counters {
    unsigned projections = 0;
    std::uint64_t placements = 0;
    std::uint64_t arranges = 0;
};

bool run(Harness &harness) {
    auto &desktop = harness.desktop();
    auto &scene = harness.scene();
    const auto &windows = desktop.windows();
    auto projections = std::make_shared<unsigned>(0);
    desktop.on_projection([projections] { ++*projections; });
    const auto counters = [&] {
        const auto snapshot = scene.snapshot();
        return Counters{*projections, snapshot.window_placements, snapshot.layer_arranges};
    };

    CHECK(harness.connect());
    const auto &client = harness.client();
    constexpr auto top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    constexpr auto left = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    constexpr auto right = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    for (auto *output : client.outputs) {
        CHECK(harness.open_layer(output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, top | left | right, 0,
                                 panel_height, panel_height));
    }

    // Four tiles on the hidden workspace 2, then four on the visible workspace 1.
    std::vector<Window *> hidden, visible;
    CHECK(desktop.action(make_action(ActionKind::workspace, 2)));
    for (int i = 0; i < windows_per_workspace; ++i) {
        auto *window = harness.open_window();
        CHECK(window);
        hidden.push_back(window);
    }
    CHECK(desktop.action(make_action(ActionKind::workspace, 1)));
    for (int i = 0; i < windows_per_workspace; ++i) {
        auto *window = harness.open_window();
        CHECK(window);
        visible.push_back(window);
    }
    // Expire any opening deadline before measuring.
    CHECK(harness.idle_for(std::chrono::milliseconds(150)) && harness.settle());
    const auto game = windows.focused_window();
    CHECK(game && windows.view(*game).visible && windows.view(*game).tile_layout);
    CHECK(windows.state().workspace(2)->windows.size() == windows_per_workspace);
    CHECK(windows.state().workspace(1)->windows.size() == windows_per_workspace);
    auto *game_window = visible.back();
    visible.pop_back();

    // Fullscreen transitions.
    const auto toggle = make_action(ActionKind::toggle_window_fullscreen);
    auto *loop = wl_display_get_event_loop(harness.server());
    const auto visible_before = harness.size_configures(visible);
    const auto hidden_before = harness.size_configures(hidden);
    const auto start = counters();
    std::vector<double> cpu;
    for (int cycle = 0; cycle < fullscreen_cycles; ++cycle) {
        for (const bool entering : {true, false}) {
            const auto begin = thread_cpu_ns();
            const auto toggled = desktop.dispatch(toggle, 0, game);
            wl_event_loop_dispatch_idle(loop);
            wl_display_flush_clients(harness.server());
            const auto end = thread_cpu_ns();
            CHECK(toggled && *toggled);
            cpu.push_back(static_cast<double>(end - begin) / 1000.0);
            CHECK(harness.settle());
            CHECK(windows.view(*game).fullscreen == entering);
            CHECK(entering ? game_window->width == left_bounds.width
                           : game_window->width < left_bounds.width);
        }
    }
    const auto finish = counters();
    const double transitions = 2.0 * fullscreen_cycles;
    report("other_visible_size_configures_per_transition",
           (harness.size_configures(visible) - visible_before) / transitions, "count", "lower");
    report("other_hidden_size_configures_per_transition",
           (harness.size_configures(hidden) - hidden_before) / transitions, "count", "lower");
    report("projections_per_transition", (finish.projections - start.projections) / transitions,
           "count", "lower");
    report("window_placements_per_transition",
           static_cast<double>(finish.placements - start.placements) / transitions, "count",
           "lower");
    report("cpu_per_transition_median_us", median(cpu), "us", "lower");

    // A notification maps and unmaps over the fullscreen window on the left output.
    const auto entered = desktop.dispatch(toggle, 0, game);
    CHECK(entered && *entered && harness.settle());
    CHECK(windows.view(*game).fullscreen);
    Counters mapped{}, unmapped{};
    for (int cycle = 0; cycle < layer_cycles; ++cycle) {
        const auto before_map = counters();
        auto *notification = harness.open_layer(client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                                                top | right, 40, 10, 0);
        CHECK(notification);
        const auto before_unmap = counters();
        mapped.projections += before_unmap.projections - before_map.projections;
        mapped.placements += before_unmap.placements - before_map.placements;
        mapped.arranges += before_unmap.arranges - before_map.arranges;
        CHECK(harness.close_layer(notification) && harness.settle());
        const auto after = counters();
        unmapped.projections += after.projections - before_unmap.projections;
        unmapped.placements += after.placements - before_unmap.placements;
        unmapped.arranges += after.arranges - before_unmap.arranges;
    }
    CHECK(windows.view(*game).fullscreen && game_window->width == left_bounds.width);
    report("hidden_layer_map_projections", mapped.projections / double{layer_cycles}, "count",
           "lower");
    report("hidden_layer_unmap_projections", unmapped.projections / double{layer_cycles}, "count",
           "lower");
    report("hidden_layer_map_window_placements",
           static_cast<double>(mapped.placements) / layer_cycles, "count", "lower");
    report("hidden_layer_unmap_window_placements",
           static_cast<double>(unmapped.placements) / layer_cycles, "count", "lower");
    report("hidden_layer_map_output_arranges", static_cast<double>(mapped.arranges) / layer_cycles,
           "count", "lower");
    report("hidden_layer_unmap_output_arranges",
           static_cast<double>(unmapped.arranges) / layer_cycles, "count", "lower");
    desktop.on_projection({});
    return !desktop.failed() && !scene.snapshot().failed;
}

} // namespace

int main() {
    auto server = seaside::Server::create();
    if (!server) {
        std::fprintf(stderr, "fullscreen-transition bench: server creation failed\n");
        return EXIT_FAILURE;
    }
    auto *display = (*server)->display();
    auto *backend = part3_headless_backend_create(display);
    auto *renderer = part3_pixman_renderer_create();
    if (!backend || !renderer || !(*server)->start(backend, renderer)) {
        std::fprintf(stderr, "fullscreen-transition bench: headless start failed\n");
        return EXIT_FAILURE;
    }
    auto scene = seaside::Scene::create(display, (*server)->compositor());
    if (!scene) {
        std::fprintf(stderr, "fullscreen-transition bench: scene creation failed\n");
        return EXIT_FAILURE;
    }
    auto config = seaside::default_config();
    config.window.tiling = true;
    bool passed = false;
    {
        seaside::Desktop desktop(**scene, config);
        using Output = std::unique_ptr<part3_output, decltype(&part3_output_destroy)>;
        const auto create_output = [&] {
            return Output(part3_output_create(display, (*server)->backend(), (*server)->allocator(),
                                              (*server)->renderer()),
                          part3_output_destroy);
        };
        auto left_output = create_output();
        auto right_output = create_output();
        if (left_output && right_output &&
            desktop.add_output(part3_output_handle(left_output.get()), "HEADLESS-1", left_bounds) &&
            desktop.add_output(part3_output_handle(right_output.get()), "HEADLESS-2",
                               right_bounds)) {
            Harness harness(display, **scene, desktop);
            passed = run(harness);
        }
    }
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
