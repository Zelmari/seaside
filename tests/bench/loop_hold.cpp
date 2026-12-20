// Main-loop hold benchmark. Headless, no GPU. Prints one JSON object per line:
// {"bench":"loop-hold","metric":...,"value":...,"unit":...,"better":...}
//
// (a) One IPC peer floods requests. Report the longest and median continuous
//     time the loop spends serving that peer in one turn, and the throughput.
// (b) Window capture of a surface entered on a 500 Hz output (2 ms period, a
//     whole number of milliseconds for the headless timer). Report the interval
//     between capture frames and the frame callbacks the capture sends early to
//     the visible surface.
// (c) The scanout-format feedback debounce on a single-candidate scene. Report
//     the wall time it takes to settle at 60 Hz and at 500 Hz.
//
// The per-turn IPC hold is measured in thread CPU time from the first to the
// last request served in one loop turn; it, the throughput and the capture
// interval are timing measurements and vary with load. Prefer the median and
// p99 turn over the maximum, which catches rare outliers. The callback count is deterministic once
// the capture skips visible surfaces (zero) and load-dependent before. The debounce settle time
// follows the headless frame timer and is deterministic to about one frame.

#include "ipc.hpp"
#include "ipc_protocol.hpp"
#include "scene_bridge.hpp"
#include "window_capture.hpp"
#include "wlr_scene_compat.hpp"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_xdg_shell.h>
}

namespace {

using Clock = std::chrono::steady_clock;

// Thread CPU time leaves out preemption by other load on the machine, which
// would otherwise dominate the longest turn.
double cpu_us() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<double>(now.tv_sec) * 1e6 + static_cast<double>(now.tv_nsec) / 1e3;
}

double since_us(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

void emit(const char *metric, double value, const char *unit, const char *better) {
    std::printf(R"({"bench":"loop-hold","metric":"%s","value":%.3f,"unit":"%s","better":"%s"})"
                "\n",
                metric, value, unit, better);
    std::fflush(stdout);
}

[[noreturn]] void fail(const char *what) {
    std::fprintf(stderr, "seaside-bench-loop-hold: %s\n", what);
    std::exit(EXIT_FAILURE);
}

double median(std::vector<double> values) {
    if (values.empty()) {
        return 0;
    }
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

// ---------------------------------------------------------------- (a) IPC

struct IpcRun {
    double max_turn_us = 0;
    double median_turn_us = 0;
    double p99_turn_us = 0;
    double requests_per_second = 0;
};

IpcRun run_ipc(std::chrono::microseconds handler_cost, std::chrono::milliseconds duration) {
    wl_event_loop *loop = wl_event_loop_create();
    if (!loop) {
        fail("create IPC loop");
    }
    struct Turn {
        bool active = false;
        double first = 0, last = 0;
    } turn;
    auto created = seaside::IpcServer::create(
        loop, "bench-loop-hold",
        [&](std::string_view, const seaside::IpcJson &) -> seaside::IpcResult {
            const double start = cpu_us();
            if (!turn.active) {
                turn.active = true;
                turn.first = start;
            }
            const double cost = static_cast<double>(handler_cost.count());
            while (cpu_us() - start < cost) {
            }
            turn.last = cpu_us();
            return seaside::IpcJson{{"ok", true}};
        },
        [] {});
    if (!created) {
        fail(created.error().c_str());
    }
    auto server = std::move(*created);
    const auto address = seaside::ipc::address(server->path());
    if (!address) {
        fail("resolve IPC address");
    }

    std::atomic<bool> stop = false;
    std::atomic<std::uint64_t> answered = 0;
    std::jthread client([&] {
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 ||
            connect(fd, reinterpret_cast<const sockaddr *>(&*address), sizeof(*address)) != 0) {
            fail("connect IPC client");
        }
        constexpr int window = 16;
        std::uint64_t next_id = 1;
        int in_flight = 0;
        std::string unread;
        char bytes[8192];
        while (!stop) {
            std::string burst;
            for (; in_flight < window; ++in_flight) {
                burst += R"({"v":1,"id":)" + std::to_string(next_id++) +
                         R"(,"method":"query.status","params":{}})" + "\n";
            }
            for (std::size_t sent = 0; sent < burst.size();) {
                const auto written =
                    send(fd, burst.data() + sent, burst.size() - sent, MSG_NOSIGNAL);
                if (written <= 0) {
                    return;
                }
                sent += static_cast<std::size_t>(written);
            }
            pollfd ready{fd, POLLIN, 0};
            if (poll(&ready, 1, 50) <= 0) {
                continue;
            }
            const auto received = recv(fd, bytes, sizeof(bytes), 0);
            if (received <= 0) {
                break;
            }
            unread.append(bytes, static_cast<std::size_t>(received));
            for (auto newline = unread.find('\n'); newline != std::string::npos;
                 newline = unread.find('\n')) {
                unread.erase(0, newline + 1);
                --in_flight;
                ++answered;
            }
        }
        close(fd);
    });

    std::vector<double> turns;
    const auto start = Clock::now();
    std::uint64_t answered_at_start = 0;
    bool warmed = false;
    while (Clock::now() - start < duration) {
        if (!warmed && Clock::now() - start > std::chrono::milliseconds(100)) {
            warmed = true;
            answered_at_start = answered;
            turns.clear();
        }
        turn.active = false;
        if (wl_event_loop_dispatch(loop, 5) < 0) {
            fail("dispatch IPC loop");
        }
        if (turn.active) {
            turns.push_back(turn.last - turn.first);
        }
    }
    const double measured_us = since_us(start) - 100'000;
    const auto total = answered - answered_at_start;
    stop = true;
    // Let the client finish its last poll while the server still answers.
    for (int i = 0; i < 20; ++i) {
        wl_event_loop_dispatch(loop, 5);
    }
    client.join();
    server.reset();
    wl_event_loop_destroy(loop);

    IpcRun run;
    run.max_turn_us = turns.empty() ? 0 : *std::ranges::max_element(turns);
    run.median_turn_us = median(turns);
    if (!turns.empty()) {
        std::ranges::sort(turns);
        run.p99_turn_us = turns[std::min(turns.size() - 1, turns.size() * 99 / 100)];
    }
    run.requests_per_second = static_cast<double>(total) * 1e6 / measured_us;
    return run;
}

// ------------------------------------------------------ (b) window capture

struct CaptureClient {
    wl_display *display = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_toplevel *toplevel = nullptr;
    wl_buffer *buffer = nullptr;
    std::uint32_t configure_serial = 0;
    bool configured = false;
    unsigned callbacks = 0;
    bool counting = false;
};

void registry_global(void *data, wl_registry *registry, std::uint32_t name, const char *interface,
                     std::uint32_t) noexcept {
    auto &client = *static_cast<CaptureClient *>(data);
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

void registry_remove(void *, wl_registry *, std::uint32_t) noexcept {}

const wl_registry_listener registry_listener{registry_global, registry_remove};

void shell_ping(void *, xdg_wm_base *shell, std::uint32_t serial) noexcept {
    xdg_wm_base_pong(shell, serial);
}

const xdg_wm_base_listener shell_listener{shell_ping};

void surface_configure(void *data, xdg_surface *, std::uint32_t serial) noexcept {
    auto &client = *static_cast<CaptureClient *>(data);
    client.configure_serial = serial;
    client.configured = true;
}

const xdg_surface_listener xdg_listener{surface_configure};

void toplevel_configure(void *, xdg_toplevel *, std::int32_t, std::int32_t, wl_array *) noexcept {}
void toplevel_close(void *, xdg_toplevel *) noexcept {}
void toplevel_bounds(void *, xdg_toplevel *, std::int32_t, std::int32_t) noexcept {}
void toplevel_capabilities(void *, xdg_toplevel *, wl_array *) noexcept {}

const xdg_toplevel_listener toplevel_listener{toplevel_configure, toplevel_close, toplevel_bounds,
                                              toplevel_capabilities};

void request_callback(CaptureClient &client);

void callback_done(void *data, wl_callback *callback, std::uint32_t) noexcept {
    auto &client = *static_cast<CaptureClient *>(data);
    wl_callback_destroy(callback);
    if (client.counting) {
        ++client.callbacks;
    }
    request_callback(client);
}

const wl_callback_listener callback_listener{callback_done};

void request_callback(CaptureClient &client) {
    wl_callback *callback = wl_surface_frame(client.surface);
    wl_callback_add_listener(callback, &callback_listener, &client);
    wl_surface_commit(client.surface);
}

wl_buffer *create_buffer(wl_shm *shm, int width, int height) {
    const int stride = width * 4;
    const int size = stride * height;
    const int fd = memfd_create("seaside-bench", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) {
        fail("create client buffer");
    }
    void *pixels = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        fail("map client buffer");
    }
    std::memset(pixels, 0x80, size);
    munmap(pixels, size);
    wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buffer;
}

struct CaptureServer {
    wl_display *display = nullptr;
    wl_event_loop *loop = nullptr;
    wlr_output *output = nullptr;
    seaside_window_capture *capture = nullptr;
    seaside_window_source *target = nullptr;
    wlr_ext_image_capture_source_v1 *source = nullptr;
    wlr_surface *surface = nullptr;
    wl_listener new_toplevel{};
    wl_listener map{};
    wl_listener commit{};
    wl_listener frame{};
    std::vector<Clock::time_point> frames;
    bool counting = false;
};

bool no_cursor(void *, double, double, wlr_render_texture_options *) {
    return false;
}

void pump(CaptureServer &server, CaptureClient &client, int timeout_ms) {
    if (wl_display_flush(client.display) < 0 && errno != EAGAIN) {
        fail("flush capture client");
    }
    if (wl_event_loop_dispatch(server.loop, timeout_ms) < 0) {
        fail("dispatch capture server");
    }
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

template <typename Done> void pump_until(CaptureServer &server, CaptureClient &client, Done done) {
    const auto start = Clock::now();
    while (!done()) {
        if (Clock::now() - start > std::chrono::seconds(3)) {
            fail("capture setup timed out");
        }
        pump(server, client, 1);
    }
}

struct CaptureRun {
    double median_interval_ms = 0;
    unsigned early_callbacks = 0;
};

CaptureRun run_capture(std::chrono::milliseconds duration) {
    CaptureServer server;
    server.display = wl_display_create();
    server.loop = wl_display_get_event_loop(server.display);
    wlr_backend *backend = wlr_headless_backend_create(server.loop);
    wlr_renderer *renderer = wlr_pixman_renderer_create();
    wlr_allocator *allocator =
        backend && renderer ? wlr_allocator_autocreate(backend, renderer) : nullptr;
    if (!allocator || !wlr_renderer_init_wl_shm(renderer, server.display) ||
        !wlr_compositor_create(server.display, 6, renderer) || !wlr_backend_start(backend)) {
        fail("create capture server");
    }
    wlr_xdg_shell *shell = wlr_xdg_shell_create(server.display, 6);
    auto *copy = wlr_ext_image_copy_capture_manager_v1_create(server.display, 1);
    server.capture = seaside_window_capture_create(server.display, allocator, renderer, copy);
    server.output = wlr_headless_add_output(backend, 64, 64);
    if (!shell || !copy || !server.capture || !server.output ||
        !wlr_output_init_render(server.output, allocator, renderer)) {
        fail("create capture output");
    }
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, 64, 64, 500000);
    if (!wlr_output_commit_state(server.output, &state) || server.output->refresh != 500000) {
        fail("set the 500 Hz output mode");
    }
    wlr_output_state_finish(&state);

    server.new_toplevel.notify = [](wl_listener *listener, void *data) noexcept {
        CaptureServer *owner = wl_container_of(listener, owner, new_toplevel);
        auto *toplevel = static_cast<wlr_xdg_toplevel *>(data);
        owner->surface = toplevel->base->surface;
        owner->map.notify = [](wl_listener *listener, void *) noexcept {
            CaptureServer *owner = wl_container_of(listener, owner, map);
            auto *xdg = wlr_xdg_surface_try_from_wlr_surface(owner->surface);
            owner->target =
                seaside_window_capture_map(owner->capture, xdg->toplevel, true, no_cursor, nullptr);
            // The surface is shown on the output; a scene would send enter.
            wlr_surface_send_enter(owner->surface, owner->output);
        };
        wl_signal_add(&owner->surface->events.map, &owner->map);
        owner->commit.notify = [](wl_listener *listener, void *) noexcept {
            CaptureServer *owner = wl_container_of(listener, owner, commit);
            auto *xdg = wlr_xdg_surface_try_from_wlr_surface(owner->surface);
            if (xdg && xdg->initial_commit) {
                wlr_xdg_surface_schedule_configure(xdg);
            }
        };
        wl_signal_add(&owner->surface->events.commit, &owner->commit);
    };
    wl_signal_add(&shell->events.new_toplevel, &server.new_toplevel);

    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0 ||
        !wl_client_create(server.display, sockets[0])) {
        fail("connect capture client");
    }
    CaptureClient client;
    client.display = wl_display_connect_to_fd(sockets[1]);
    if (!client.display) {
        fail("open capture client display");
    }
    wl_registry *registry = wl_display_get_registry(client.display);
    wl_registry_add_listener(registry, &registry_listener, &client);
    pump_until(server, client, [&] { return client.compositor && client.shm && client.shell; });
    xdg_wm_base_add_listener(client.shell, &shell_listener, nullptr);
    client.surface = wl_compositor_create_surface(client.compositor);
    client.xdg = xdg_wm_base_get_xdg_surface(client.shell, client.surface);
    xdg_surface_add_listener(client.xdg, &xdg_listener, &client);
    client.toplevel = xdg_surface_get_toplevel(client.xdg);
    xdg_toplevel_add_listener(client.toplevel, &toplevel_listener, &client);
    wl_surface_commit(client.surface);
    pump_until(server, client, [&] { return client.configured; });
    xdg_surface_ack_configure(client.xdg, client.configure_serial);
    client.buffer = create_buffer(client.shm, 32, 32);
    wl_surface_attach(client.surface, client.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 32, 32);
    wl_surface_commit(client.surface);
    pump_until(server, client, [&] { return server.target != nullptr; });

    server.source = seaside_window_capture_source(server.target);
    server.frame.notify = [](wl_listener *listener, void *) noexcept {
        CaptureServer *owner = wl_container_of(listener, owner, frame);
        if (owner->counting) {
            owner->frames.push_back(Clock::now());
        }
        // A consumer asks for the next frame once this one is delivered.
        wl_event_loop_add_idle(
            owner->loop,
            [](void *data) noexcept {
                auto *owner = static_cast<CaptureServer *>(data);
                if (owner->source) {
                    owner->source->impl->request_frame(owner->source, true);
                }
            },
            owner);
    };
    wl_signal_add(&server.source->events.frame, &server.frame);
    server.source->impl->start(server.source, false);
    server.source->impl->request_frame(server.source, true);
    request_callback(client);

    // Warm up, then measure.
    const auto warm = Clock::now();
    while (Clock::now() - warm < std::chrono::milliseconds(100)) {
        pump(server, client, 1);
    }
    server.counting = client.counting = true;
    const auto start = Clock::now();
    while (Clock::now() - start < duration) {
        pump(server, client, 1);
    }
    server.counting = client.counting = false;

    CaptureRun run;
    std::vector<double> intervals;
    for (std::size_t i = 1; i < server.frames.size(); ++i) {
        intervals.push_back(
            std::chrono::duration<double, std::milli>(server.frames[i] - server.frames[i - 1])
                .count());
    }
    run.median_interval_ms = median(intervals);
    run.early_callbacks = client.callbacks;

    server.source->impl->stop(server.source);
    wl_list_remove(&server.frame.link);
    server.source = nullptr;
    seaside_window_capture_unmap(server.target);
    wl_list_remove(&server.map.link);
    wl_list_remove(&server.commit.link);
    wl_list_remove(&server.new_toplevel.link);
    xdg_toplevel_destroy(client.toplevel);
    xdg_surface_destroy(client.xdg);
    wl_surface_destroy(client.surface);
    wl_buffer_destroy(client.buffer);
    wl_display_flush(client.display);
    wl_display_disconnect(client.display);
    wl_display_destroy_clients(server.display);
    seaside_window_capture_destroy(server.capture);
    wlr_allocator_destroy(allocator);
    wlr_renderer_destroy(renderer);
    wlr_backend_destroy(backend);
    wl_display_destroy(server.display);
    return run;
}

// ------------------------------------------------- (c) feedback debounce

wlr_scene_output *observed_viewport;

} // namespace

extern "C" bool
__real_wlr_scene_output_build_state(struct wlr_scene_output *viewport,
                                    struct wlr_output_state *state,
                                    const struct wlr_scene_output_state_options *options);
extern "C" bool
__wrap_wlr_scene_output_build_state(struct wlr_scene_output *viewport,
                                    struct wlr_output_state *state,
                                    const struct wlr_scene_output_state_options *options) {
    observed_viewport = viewport;
    return __real_wlr_scene_output_build_state(viewport, state, options);
}

namespace {

struct DebounceRun {
    double settle_ms = 0;
    unsigned frames = 0;
};

DebounceRun run_debounce(int refresh_mhz) {
    // wlroots' "settled" value for scanout feedback.
    constexpr int settled = 30;
    wl_display *display = wl_display_create();
    wl_event_loop *loop = wl_display_get_event_loop(display);
    wlr_backend *backend = wlr_headless_backend_create(loop);
    wlr_renderer *renderer = wlr_pixman_renderer_create();
    wlr_allocator *allocator =
        backend && renderer ? wlr_allocator_autocreate(backend, renderer) : nullptr;
    if (!allocator || !wlr_backend_start(backend)) {
        fail("create debounce backend");
    }
    seaside_scene_bridge *scene = seaside_scene_create(display);
    // One opaque buffer covering the output: a scanout candidate every frame.
    auto *pixels = static_cast<std::uint8_t *>(std::malloc(64 * 36 * 4));
    if (!pixels) {
        fail("allocate wallpaper");
    }
    std::memset(pixels, 0xff, 64 * 36 * 4);
    wlr_buffer *wallpaper = seaside_scene_create_image(64, 36, pixels, std::free, pixels);
    wlr_output *output = wlr_headless_add_output(backend, 64, 36);
    if (!scene || !wallpaper || !output || !wlr_output_init_render(output, allocator, renderer)) {
        fail("create debounce scene");
    }
    seaside_scene_set_wallpaper(scene, wallpaper);
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, 64, 36, refresh_mhz);
    if (!wlr_output_commit_state(output, &state)) {
        fail("set debounce output mode");
    }
    wlr_output_state_finish(&state);

    struct Observer {
        wl_listener commit{};
        wlr_output *output = nullptr;
        Clock::time_point first{};
        bool started = false;
        bool settled = false;
        unsigned frames = 0;
        double settle_ms = 0;
    } observer;
    observer.output = output;
    observer.commit.notify = [](wl_listener *listener, void *data) noexcept {
        Observer *owner = wl_container_of(listener, owner, commit);
        const auto *event = static_cast<wlr_output_event_commit *>(data);
        if (!event->state->buffer || !observed_viewport ||
            observed_viewport->output != owner->output) {
            return;
        }
        if (!owner->started) {
            owner->started = true;
            owner->first = Clock::now();
        }
        ++owner->frames;
        if (!owner->settled && observed_viewport->WLR_PRIVATE.dmabuf_feedback_debounce >= settled) {
            owner->settled = true;
            owner->settle_ms = since_us(owner->first) / 1000;
        }
        // Keep frames coming, as a game presenting every refresh would.
        wlr_output_update_needs_frame(owner->output);
    };
    wl_signal_add(&output->events.commit, &observer.commit);
    if (!seaside_scene_add_output(scene, output) ||
        !seaside_scene_place_output(scene, output, 0, 0)) {
        fail("add debounce output");
    }
    const auto start = Clock::now();
    while (!observer.settled && Clock::now() - start < std::chrono::milliseconds(2000)) {
        if (wl_event_loop_dispatch(loop, 1) < 0) {
            fail("dispatch debounce loop");
        }
    }
    if (!observer.settled) {
        fail("feedback debounce did not settle within 2 s");
    }
    DebounceRun run{observer.settle_ms, observer.frames};
    wl_list_remove(&observer.commit.link);
    observed_viewport = nullptr;
    wlr_output_destroy(output);
    seaside_scene_destroy(scene);
    wlr_allocator_destroy(allocator);
    wlr_renderer_destroy(renderer);
    wlr_backend_destroy(backend);
    wl_display_destroy(display);
    return run;
}

} // namespace

int main() {
    char runtime[] = "/tmp/seaside-bench-XXXXXX";
    if (!mkdtemp(runtime) || setenv("XDG_RUNTIME_DIR", runtime, 1) != 0) {
        fail("create a private runtime directory");
    }

    // A moderately expensive request, such as a window list with icons.
    const auto heavy = run_ipc(std::chrono::microseconds(120), std::chrono::milliseconds(1500));
    emit("ipc_turn_max_us", heavy.max_turn_us, "us", "lower");
    emit("ipc_turn_median_us", heavy.median_turn_us, "us", "lower");
    emit("ipc_turn_p99_us", heavy.p99_turn_us, "us", "lower");
    emit("ipc_requests_per_second", heavy.requests_per_second, "count", "higher");
    const auto cheap = run_ipc(std::chrono::microseconds(0), std::chrono::milliseconds(1000));
    emit("ipc_cheap_turn_max_us", cheap.max_turn_us, "us", "lower");
    emit("ipc_cheap_requests_per_second", cheap.requests_per_second, "count", "higher");

    const auto capture = run_capture(std::chrono::milliseconds(1000));
    emit("capture_tick_interval_500hz_ms", capture.median_interval_ms, "ms", "lower");
    emit("capture_early_frame_callbacks", capture.early_callbacks, "count", "lower");

    const auto slow = run_debounce(60000);
    const auto fast = run_debounce(500000);
    emit("feedback_settle_60hz_ms", slow.settle_ms, "ms", "higher");
    emit("feedback_settle_500hz_ms", fast.settle_ms, "ms", "higher");
    emit("feedback_settle_spread_ms", std::fabs(slow.settle_ms - fast.settle_ms), "ms", "lower");

    rmdir((std::string(runtime) + "/seaside").c_str());
    rmdir(runtime);
    return EXIT_SUCCESS;
}
