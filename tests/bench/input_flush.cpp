// Input delivery against frame work in one event-loop iteration.
//
// A headless 1920x1080 pixman output stands in for a display. Its own frame
// timer is parked; a "page flip" eventfd emits the output frame the way the
// DRM backend does from its fd handler. A second eventfd stands in for the
// libinput fd and emits relative pointer motion through TtyInput to an
// in-process client that holds pointer focus. Each iteration makes both fds
// readable before one dispatch, in a fixed order, and then flushes clients
// the way wl_display_run does at the top of its next iteration.
//
// Socket writes are observed by interposing sendmsg, which libwayland uses
// for every client write. Counts are deterministic; times are medians.

#include "scene.hpp"
#include "server.hpp"
#include "tty_input.hpp"
#include "wlr_compat.hpp"

#include <algorithm>
#include <dlfcn.h>
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
}

namespace {

constexpr int OUTPUT_WIDTH = 1920, OUTPUT_HEIGHT = 1080;
constexpr unsigned WARMUP = 20, ITERATIONS = 300;

uint64_t now_ns() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1000000000u + static_cast<uint64_t>(now.tv_nsec);
}

[[noreturn]] void fail(const char *message) {
    fprintf(stderr, "seaside-bench-input-flush: %s\n", message);
    exit(EXIT_FAILURE);
}

void check(bool condition, const char *message) {
    if (!condition) {
        fail(message);
    }
}

// Per-iteration observations. Written from the interposed sendmsg too.
struct Iteration {
    bool active;
    bool frame_dispatched, input_dispatched;
    bool frame_fd_first;
    bool frame_started, frame_before_input;
    bool committed, input_before_commit;
    uint64_t ready_ns, queued_ns, written_ns, frame_start_ns, frame_work_ns;
};

Iteration current;
int watched_fd = -1;

} // namespace

extern "C" __attribute__((used, visibility("default"))) ssize_t
sendmsg(int fd, const struct msghdr *message, int flags) {
    using sendmsg_fn = ssize_t (*)(int, const struct msghdr *, int);
    static auto real = reinterpret_cast<sendmsg_fn>(dlsym(RTLD_NEXT, "sendmsg"));
    if (fd == watched_fd && current.active && current.queued_ns && !current.written_ns) {
        current.written_ns = now_ns();
    }
    return real(fd, message, flags);
}

namespace {

constexpr wlr_keyboard_impl keyboard_impl{.name = "bench", .led_update = nullptr};
constexpr wlr_pointer_impl pointer_impl{.name = "bench"};

struct Observer : seaside::TtyInputObserver {
    wlr_surface *surface = nullptr;
    double x = 10, y = 10;

    void motion(seaside_pointer_motion, double dx, double dy) noexcept override {
        x += dx;
        y += dy;
    }

    bool pointer_target(seaside::TtyPointerTarget &target) noexcept override {
        if (!surface || (target.surface && target.surface != surface)) {
            return false;
        }
        target.surface = surface;
        target.window_id = 1;
        target.sx = x;
        target.sy = y;
        return true;
    }
};

struct Bench {
    wl_event_loop *loop;
    wlr_output *output;
    wlr_pointer *pointer;
    int frame_fd, input_fd;
    double direction = 1;
};

void drain(int fd) {
    uint64_t value;
    check(read(fd, &value, sizeof(value)) == sizeof(value), "eventfd read failed");
}

void signal_fd(int fd) {
    const uint64_t one = 1;
    check(write(fd, &one, sizeof(one)) == sizeof(one), "eventfd write failed");
}

int on_flip(int fd, uint32_t, void *data) noexcept {
    auto &bench = *static_cast<Bench *>(data);
    drain(fd);
    if (!current.input_dispatched) {
        current.frame_fd_first = true;
    }
    current.frame_dispatched = true;
    // Damage the whole output so the frame renders, as a full-screen client would.
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, 0, 0, OUTPUT_WIDTH, OUTPUT_HEIGHT);
    wlr_output_event_damage event{bench.output, &damage};
    wl_signal_emit_mutable(&bench.output->events.damage, &event);
    pixman_region32_fini(&damage);
    // The DRM backend emits the frame from its page-flip handler.
    wlr_output_send_frame(bench.output);
    return 0;
}

int on_input(int fd, uint32_t, void *data) noexcept {
    auto &bench = *static_cast<Bench *>(data);
    drain(fd);
    current.input_dispatched = true;
    bench.direction = -bench.direction;
    wlr_pointer_motion_event motion{};
    motion.pointer = bench.pointer;
    motion.time_msec = static_cast<uint32_t>(now_ns() / 1000000u);
    motion.delta_x = motion.unaccel_dx = bench.direction;
    wl_signal_emit_mutable(&bench.pointer->events.motion, &motion);
    wl_signal_emit_mutable(&bench.pointer->events.frame, bench.pointer);
    current.queued_ns = now_ns();
    return 0;
}

void before_frame(void *, wlr_output *) noexcept {
    if (!current.active || current.frame_started) {
        return;
    }
    current.frame_started = true;
    current.frame_start_ns = now_ns();
    current.frame_before_input = !current.input_dispatched;
}

void frame_observed(void *, wlr_output *, const seaside_scene_frame_observation *frame) noexcept {
    if (!current.active || strcmp(frame->event, "commit") != 0 || !frame->succeeded) {
        return;
    }
    current.committed = true;
    current.input_before_commit = current.written_ns != 0;
    // With the flip first, a write before before_frame is the repaint's own
    // flush of pending input, which is part of the frame's critical path.
    const bool repaint_flushed =
        current.frame_fd_first && current.written_ns && current.written_ns < current.frame_start_ns;
    current.frame_work_ns =
        now_ns() - (repaint_flushed ? current.written_ns : current.frame_start_ns);
}

void release_wallpaper(void *) noexcept {}

void read_client(wl_display *client) {
    while (wl_display_prepare_read(client) != 0) {
        wl_display_dispatch_pending(client);
    }
    wl_display_read_events(client);
    wl_display_dispatch_pending(client);
}

struct ClientState {
    wl_compositor *compositor = nullptr;
    wl_seat *seat = nullptr;
    wl_pointer *pointer = nullptr;
    unsigned motions = 0;
};

void global(void *data, wl_registry *registry, uint32_t name, const char *interface,
            uint32_t) noexcept {
    auto &state = *static_cast<ClientState *>(data);
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        state.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !state.seat) {
        state.seat =
            static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, 5));
    }
}

void global_remove(void *, wl_registry *, uint32_t) noexcept {}

constexpr wl_registry_listener registry_listener{.global = global, .global_remove = global_remove};

void pointer_enter(void *, wl_pointer *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t) noexcept {}
void pointer_leave(void *, wl_pointer *, uint32_t, wl_surface *) noexcept {}
void pointer_motion(void *data, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) noexcept {
    ++static_cast<ClientState *>(data)->motions;
}
void pointer_button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t) noexcept {}
void pointer_axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) noexcept {}
void pointer_frame(void *, wl_pointer *) noexcept {}
void pointer_axis_source(void *, wl_pointer *, uint32_t) noexcept {}
void pointer_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) noexcept {}
void pointer_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) noexcept {}

constexpr wl_pointer_listener pointer_listener{.enter = pointer_enter,
                                               .leave = pointer_leave,
                                               .motion = pointer_motion,
                                               .button = pointer_button,
                                               .axis = pointer_axis,
                                               .frame = pointer_frame,
                                               .axis_source = pointer_axis_source,
                                               .axis_stop = pointer_axis_stop,
                                               .axis_discrete = pointer_axis_discrete,
                                               .axis_value120 = nullptr,
                                               .axis_relative_direction = nullptr,
                                               .warp = nullptr};

void round_trip(wl_display *server, wl_event_loop *loop, wl_display *client) {
    wl_callback *callback = wl_display_sync(client);
    bool done = false;
    static constexpr wl_callback_listener listener{
        .done = [](void *data, wl_callback *, uint32_t) noexcept {
            *static_cast<bool *>(data) = true;
        }};
    wl_callback_add_listener(callback, &listener, &done);
    for (int i = 0; i < 1000 && !done; ++i) {
        wl_display_flush(client);
        wl_event_loop_dispatch(loop, 1);
        wl_display_flush_clients(server);
        read_client(client);
    }
    wl_callback_destroy(callback);
    check(done, "client round trip timed out");
}

struct Summary {
    unsigned iterations = 0, fd_order_honoured = 0, frame_before_input = 0, input_before_commit = 0,
             committed = 0;
    std::vector<double> ready_to_write_us, queue_to_write_us, frame_work_us;
};

double median(std::vector<double> values) {
    if (values.empty()) {
        return 0;
    }
    std::ranges::sort(values);
    const size_t middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

void run(Bench &bench, wl_display *server, wl_display *client, bool frame_first, unsigned count,
         Summary *summary) {
    for (unsigned i = 0; i < count; ++i) {
        check(bench.output->frame_pending, "output frame was not pending between iterations");
        current = Iteration{};
        current.active = true;
        if (frame_first) {
            signal_fd(bench.frame_fd);
            signal_fd(bench.input_fd);
        } else {
            signal_fd(bench.input_fd);
            signal_fd(bench.frame_fd);
        }
        current.ready_ns = now_ns();
        wl_event_loop_dispatch(bench.loop, 0);
        // wl_display_run flushes clients at the top of its next iteration.
        wl_display_flush_clients(server);
        current.active = false;
        read_client(client);
        // Level-triggered fds stay on epoll's ready list until a wait finds
        // them idle. Retire both so the next writes set the dispatch order.
        wl_event_loop_dispatch(bench.loop, 0);
        check(current.frame_dispatched && current.input_dispatched,
              "an iteration did not dispatch both sources");
        check(current.written_ns != 0, "input never reached the client socket");
        if (!summary) {
            continue;
        }
        ++summary->iterations;
        summary->fd_order_honoured += current.frame_fd_first == frame_first;
        summary->frame_before_input += current.frame_before_input;
        summary->committed += current.committed;
        summary->input_before_commit += current.committed && current.input_before_commit;
        summary->ready_to_write_us.push_back(
            static_cast<double>(current.written_ns - current.ready_ns) / 1000.0);
        summary->queue_to_write_us.push_back(
            static_cast<double>(current.written_ns - current.queued_ns) / 1000.0);
        if (current.committed) {
            summary->frame_work_us.push_back(static_cast<double>(current.frame_work_ns) / 1000.0);
        }
    }
}

void emit(const char *metric, double value, const char *unit, const char *better) {
    printf("{\"bench\":\"input-flush\",\"metric\":\"%s\",\"value\":%.3f,\"unit\":\"%s\","
           "\"better\":\"%s\"}\n",
           metric, value, unit, better);
}

void emit_count(const char *metric, unsigned value, const char *better) {
    printf("{\"bench\":\"input-flush\",\"metric\":\"%s\",\"value\":%u,\"unit\":\"count\","
           "\"better\":\"%s\"}\n",
           metric, value, better);
}

} // namespace

int main() {
    auto created = seaside::Server::create();
    check(created.has_value(), "cannot create the server");
    auto server = std::move(*created);
    wl_display *display = server->display();
    wl_event_loop *loop = wl_display_get_event_loop(display);
    auto scene_created = seaside::Scene::create(display);
    check(scene_created.has_value(), "cannot create the scene");
    auto scene = std::move(*scene_created);

    wlr_backend *backend = wlr_headless_backend_create(loop);
    wlr_renderer *renderer = wlr_pixman_renderer_create();
    check(backend && renderer, "cannot create the headless backend");
    Observer observer;
    auto input_created = seaside::TtyInput::create(backend, observer, {.pointer_targets = true});
    check(input_created.has_value(), "cannot create input");
    auto input = std::move(*input_created);
    check(input->enable_keyboard(display), "cannot create the seat");
    check(server->start(backend, renderer).has_value(), "cannot start the server");

    wlr_keyboard keyboard{};
    wlr_pointer pointer{};
    wlr_keyboard_init(&keyboard, &keyboard_impl, "bench keyboard");
    wlr_pointer_init(&pointer, &pointer_impl, "bench pointer");
    wl_signal_emit_mutable(&backend->events.new_input, &keyboard.base);
    wl_signal_emit_mutable(&backend->events.new_input, &pointer.base);

    wlr_output *output = wlr_headless_add_output(backend, OUTPUT_WIDTH, OUTPUT_HEIGHT);
    check(output && wlr_output_init_render(output, server->allocator(), renderer),
          "cannot create the output");
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    // A refresh of 1 mHz parks the headless frame timer; this bench emits frames.
    wlr_output_state_set_custom_mode(&state, OUTPUT_WIDTH, OUTPUT_HEIGHT, 1);
    check(wlr_output_commit_state(output, &state), "cannot enable the output");
    wlr_output_state_finish(&state);
    wlr_output_create_global(output, display);
    check(scene->add_output(output).has_value(), "cannot add the output to the scene");
    // As the session does: each repaint flushes the seat's focused clients first.
    scene->set_input_flush(
        input->seat(),
        [](void *data) noexcept {
            static_cast<seaside::TtyInput *>(data)->flush_pending_clients();
        },
        input.get());
    // An opaque full-screen wallpaper gives every frame a real composite.
    std::vector<uint8_t> pixels(static_cast<size_t>(OUTPUT_WIDTH) * OUTPUT_HEIGHT * 4);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<uint8_t>(i * 2654435761u >> 24);
    }
    seaside::SceneImage wallpaper(seaside_scene_create_image(
        OUTPUT_WIDTH, OUTPUT_HEIGHT, pixels.data(), release_wallpaper, nullptr));
    check(wallpaper != nullptr, "cannot create the wallpaper");
    scene->set_wallpaper(std::move(wallpaper));
    // Compose every frame, as with a capture, blur or overlapping windows.
    wlr_output_lock_attach_render(output, true);
    scene->set_before_frame(before_frame, nullptr);
    scene->set_frame_observer(frame_observed, nullptr);

    int ends[2];
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0, "socketpair failed");
    wl_client *peer = wl_client_create(display, ends[0]);
    wl_display *client = wl_display_connect_to_fd(ends[1]);
    check(peer && client, "client connection failed");
    watched_fd = ends[0];
    ClientState client_state;
    wl_registry *registry = wl_display_get_registry(client);
    wl_registry_add_listener(registry, &registry_listener, &client_state);
    round_trip(display, loop, client);
    check(client_state.compositor && client_state.seat, "missing client globals");
    client_state.pointer = wl_seat_get_pointer(client_state.seat);
    wl_pointer_add_listener(client_state.pointer, &pointer_listener, &client_state);
    wl_surface *surface = wl_compositor_create_surface(client_state.compositor);
    round_trip(display, loop, client);
    wl_resource *resource = wl_client_get_object(peer, wl_proxy_get_id((wl_proxy *)surface));
    check(resource, "missing client surface");
    observer.surface = wlr_surface_from_resource(resource);
    input->set_focus(observer.surface);
    input->refresh_pointer();
    round_trip(display, loop, client);

    Bench bench{loop, output, &pointer, eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK),
                eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    check(bench.frame_fd >= 0 && bench.input_fd >= 0, "eventfd failed");
    wl_event_source *flip =
        wl_event_loop_add_fd(loop, bench.frame_fd, WL_EVENT_READABLE, on_flip, &bench);
    wl_event_source *events =
        wl_event_loop_add_fd(loop, bench.input_fd, WL_EVENT_READABLE, on_input, &bench);
    check(flip && events, "cannot add the bench sources");
    // Let the scene's first frame commit, which leaves the next frame pending.
    for (int i = 0; i < 100 && !output->frame_pending; ++i) {
        wl_event_loop_dispatch(loop, 1);
    }
    wl_display_flush_clients(display);

    run(bench, display, client, true, WARMUP, nullptr);
    Summary frame_first, input_first;
    run(bench, display, client, true, ITERATIONS, &frame_first);
    run(bench, display, client, false, ITERATIONS, &input_first);
    check(client_state.motions >= 2 * ITERATIONS, "client did not receive pointer motion");

    emit("input_first_queue_to_write_us", median(input_first.queue_to_write_us), "us", "lower");
    emit("input_first_ready_to_write_us", median(input_first.ready_to_write_us), "us", "lower");
    emit("frame_first_ready_to_write_us", median(frame_first.ready_to_write_us), "us", "lower");
    std::vector<double> work = frame_first.frame_work_us;
    work.insert(work.end(), input_first.frame_work_us.begin(), input_first.frame_work_us.end());
    emit("frame_work_us", median(work), "us", "lower");
    emit_count("frame_first_iterations", frame_first.iterations, "higher");
    emit_count("frame_first_fd_order_honoured", frame_first.fd_order_honoured, "higher");
    emit_count("frame_first_commits", frame_first.committed, "higher");
    emit_count("frame_first_frame_built_before_input", frame_first.frame_before_input, "lower");
    emit_count("frame_first_input_before_commit", frame_first.input_before_commit, "higher");
    emit_count("input_first_iterations", input_first.iterations, "higher");
    emit_count("input_first_fd_order_honoured", input_first.fd_order_honoured, "higher");
    emit_count("input_first_commits", input_first.committed, "higher");
    emit_count("input_first_input_before_commit", input_first.input_before_commit, "higher");
    fflush(stdout);

    wl_event_source_remove(flip);
    wl_event_source_remove(events);
    close(bench.frame_fd);
    close(bench.input_fd);
    watched_fd = -1;
    wl_surface_destroy(surface);
    wl_pointer_release(client_state.pointer);
    wl_seat_release(client_state.seat);
    wl_compositor_destroy(client_state.compositor);
    wl_registry_destroy(registry);
    wl_display_flush(client);
    scene->set_before_frame(nullptr, nullptr);
    scene->set_frame_observer(nullptr, nullptr);
    wlr_output_lock_attach_render(output, false);
    wl_display_destroy_clients(display);
    wl_display_disconnect(client);
    input.reset();
    wlr_pointer_finish(&pointer);
    wlr_keyboard_finish(&keyboard);
    scene.reset();
    server.reset();
    return EXIT_SUCCESS;
}
