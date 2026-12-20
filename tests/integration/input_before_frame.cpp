// Output frames repaint at idle, after every fd source ready in the same
// dispatch, and focused clients are flushed before frame work and once per
// dispatch that delivers input.

#include "scene.hpp"
#include "server.hpp"
#include "tty_input.hpp"
#include "wlr_compat.hpp"

#include <dlfcn.h>
#include <linux/input-event-codes.h>
#include <pixman.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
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
#include <wlr/types/wlr_seat.h>
}

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "input-before-frame: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

struct Calls {
    bool dispatching;
    unsigned client_flushes, display_flushes;
    bool capture_idle;
    wl_event_source *captured_idle;
    bool captured_idle_removed;
    wlr_output *reject_next;
    int watched_fd = -1;
    unsigned writes;
} calls;

} // namespace

// libwayland writes to clients with sendmsg; count writes to the test client.
extern "C" __attribute__((used, visibility("default"))) ssize_t
sendmsg(int fd, const struct msghdr *message, int flags) {
    using sendmsg_fn = ssize_t (*)(int, const struct msghdr *, int);
    static auto real = reinterpret_cast<sendmsg_fn>(dlsym(RTLD_NEXT, "sendmsg"));
    calls.writes += fd == calls.watched_fd;
    return real(fd, message, flags);
}

extern "C" {
void __real_wl_client_flush(wl_client *client);
void __real_wl_display_flush_clients(wl_display *display);
wl_event_source *__real_wl_event_loop_add_idle(wl_event_loop *loop, wl_event_loop_idle_func_t func,
                                               void *data);
int __real_wl_event_source_remove(wl_event_source *source);
bool __real_wlr_output_commit_state(wlr_output *output, const wlr_output_state *state);

void __wrap_wl_client_flush(wl_client *client) {
    calls.client_flushes += calls.dispatching;
    __real_wl_client_flush(client);
}

void __wrap_wl_display_flush_clients(wl_display *display) {
    calls.display_flushes += calls.dispatching;
    __real_wl_display_flush_clients(display);
}

wl_event_source *__wrap_wl_event_loop_add_idle(wl_event_loop *loop, wl_event_loop_idle_func_t func,
                                               void *data) {
    auto *source = __real_wl_event_loop_add_idle(loop, func, data);
    if (calls.capture_idle) {
        calls.captured_idle = source;
    }
    return source;
}

int __wrap_wl_event_source_remove(wl_event_source *source) {
    if (source && source == calls.captured_idle) {
        calls.captured_idle_removed = true;
        calls.captured_idle = nullptr;
    }
    return __real_wl_event_source_remove(source);
}

bool __wrap_wlr_output_commit_state(wlr_output *output, const wlr_output_state *state) {
    if (output == calls.reject_next && (state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        calls.reject_next = nullptr;
        return false;
    }
    return __real_wlr_output_commit_state(output, state);
}
}

namespace {

constexpr wlr_keyboard_impl keyboard_impl{.name = "test", .led_update = nullptr};
constexpr wlr_pointer_impl pointer_impl{.name = "test"};

struct Observer : seaside::TtyInputObserver {
    wlr_surface *surface = nullptr;
    double x = 10;

    void motion(seaside_pointer_motion, double dx, double) noexcept override { x += dx; }

    bool pointer_target(seaside::TtyPointerTarget &target) noexcept override {
        if (!surface || (target.surface && target.surface != surface)) {
            return false;
        }
        target = {surface, x, 10, 1};
        return true;
    }
};

struct Frames {
    wlr_output *output;
    unsigned repaints, attempts, commits;
    bool input_dispatched;
    bool input_read_before_repaint, readable_at_commit;
    unsigned client_flushes_at_commit;
    int client_fd;
    // Stand-ins for presentation feedback queued before the frame and frame
    // callbacks sent after its commit, for a client outside the scene.
    wlr_seat *seat;
    bool model_presentation;
};

void before_frame(void *data, wlr_output *output) noexcept {
    auto &frames = *static_cast<Frames *>(data);
    if (output == frames.output) {
        ++frames.repaints;
        frames.input_read_before_repaint = frames.input_dispatched;
    }
}

bool readable(int fd) {
    pollfd poll_fd{fd, POLLIN, 0};
    return poll(&poll_fd, 1, 0) == 1 && (poll_fd.revents & POLLIN);
}

void frame_observed(void *data, wlr_output *output,
                    const seaside_scene_frame_observation *frame) noexcept {
    auto &frames = *static_cast<Frames *>(data);
    if (output != frames.output || strcmp(frame->event, "commit") != 0) {
        return;
    }
    ++frames.attempts;
    frames.commits += frame->succeeded;
    frames.readable_at_commit = readable(frames.client_fd);
    frames.client_flushes_at_commit = calls.client_flushes;
    if (frames.model_presentation) {
        wlr_seat_pointer_send_frame(frames.seat);
    }
}

void damage(wlr_output *output) {
    pixman_region32_t region;
    pixman_region32_init_rect(&region, 0, 0, output->width, output->height);
    wlr_output_event_damage event{output, &region};
    wl_signal_emit_mutable(&output->events.damage, &event);
    pixman_region32_fini(&region);
}

struct Sources {
    wlr_output *output;
    wlr_pointer *pointer;
    Frames *frames;
    int frame_fd, input_fd;
    unsigned motions_per_event = 1;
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
    auto &sources = *static_cast<Sources *>(data);
    drain(fd);
    if (sources.frames->model_presentation) {
        wlr_seat_pointer_send_frame(sources.frames->seat);
    }
    damage(sources.output);
    wlr_output_send_frame(sources.output);
    return 0;
}

int on_input(int fd, uint32_t, void *data) noexcept {
    auto &sources = *static_cast<Sources *>(data);
    drain(fd);
    sources.frames->input_dispatched = true;
    for (unsigned i = 0; i < sources.motions_per_event; ++i) {
        wlr_pointer_motion_event motion{};
        motion.pointer = sources.pointer;
        motion.delta_x = motion.unaccel_dx = i % 2 ? -1 : 1;
        wl_signal_emit_mutable(&sources.pointer->events.motion, &motion);
        wl_signal_emit_mutable(&sources.pointer->events.frame, sources.pointer);
    }
    return 0;
}

void dispatch(wl_event_loop *loop) {
    calls.dispatching = true;
    wl_event_loop_dispatch(loop, 0);
    calls.dispatching = false;
}

void read_client(wl_display *client) {
    while (wl_display_prepare_read(client) != 0) {
        wl_display_dispatch_pending(client);
    }
    wl_display_read_events(client);
    wl_display_dispatch_pending(client);
}

// Like wl_display_run: dispatch, then flush at the top of the next iteration.
void iterate(wl_display *server, wl_event_loop *loop, wl_display *client) {
    dispatch(loop);
    wl_display_flush_clients(server);
    read_client(client);
    // Level-triggered fds stay on epoll's ready list until a wait finds them
    // idle. Retire them so the next writes set the dispatch order.
    dispatch(loop);
}

struct ClientGlobals {
    wl_compositor *compositor = nullptr;
    wl_seat *seat = nullptr;
};

void global(void *data, wl_registry *registry, uint32_t name, const char *interface,
            uint32_t) noexcept {
    auto &globals = *static_cast<ClientGlobals *>(data);
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        globals.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !globals.seat) {
        globals.seat =
            static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, 5));
    }
}

void global_remove(void *, wl_registry *, uint32_t) noexcept {}

constexpr wl_registry_listener registry_listener{.global = global, .global_remove = global_remove};

void round_trip(wl_display *server, wl_event_loop *loop, wl_display *client) {
    bool done = false;
    static constexpr wl_callback_listener listener{
        .done = [](void *data, wl_callback *, uint32_t) noexcept {
            *static_cast<bool *>(data) = true;
        }};
    wl_callback *callback = wl_display_sync(client);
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

wlr_output *add_output(wlr_backend *backend, wlr_allocator *allocator, wlr_renderer *renderer) {
    wlr_output *output = wlr_headless_add_output(backend, 64, 32);
    check(output && wlr_output_init_render(output, allocator, renderer), "cannot create output");
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    // 1 mHz parks the headless frame timer; frames come from this test.
    wlr_output_state_set_custom_mode(&state, 64, 32, 1);
    check(wlr_output_commit_state(output, &state), "cannot enable output");
    wlr_output_state_finish(&state);
    return output;
}

bool commit_empty(wlr_output *output, bool enabled) {
    wlr_output_state state;
    wlr_output_state_init(&state);
    if (!enabled) {
        wlr_output_state_set_enabled(&state, false);
    }
    const bool committed = wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    return committed;
}

} // namespace

int main() {
    auto created = seaside::Server::create();
    check(created.has_value(), "cannot create server");
    auto server = std::move(*created);
    wl_display *display = server->display();
    wl_event_loop *loop = wl_display_get_event_loop(display);
    auto scene_created = seaside::Scene::create(display);
    check(scene_created.has_value(), "cannot create scene");
    auto scene = std::move(*scene_created);
    wlr_backend *backend = wlr_headless_backend_create(loop);
    wlr_renderer *renderer = wlr_pixman_renderer_create();
    check(backend && renderer, "cannot create headless backend");
    Observer observer;
    auto input_created = seaside::TtyInput::create(backend, observer, {.pointer_targets = true});
    check(input_created && (*input_created)->enable_keyboard(display), "cannot create seat");
    auto input = std::move(*input_created);
    check(server->start(backend, renderer).has_value(), "cannot start server");
    wlr_keyboard keyboard{};
    wlr_pointer pointer{};
    wlr_keyboard_init(&keyboard, &keyboard_impl, "test keyboard");
    wlr_pointer_init(&pointer, &pointer_impl, "test pointer");
    wl_signal_emit_mutable(&backend->events.new_input, &keyboard.base);
    wl_signal_emit_mutable(&backend->events.new_input, &pointer.base);

    wlr_output *output = add_output(backend, server->allocator(), renderer);
    check(scene->add_output(output).has_value(), "cannot add output");
    scene->set_input_flush(
        input->seat(),
        [](void *data) noexcept {
            static_cast<seaside::TtyInput *>(data)->flush_pending_clients();
        },
        input.get());

    int ends[2];
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0, "socketpair failed");
    wl_client *peer = wl_client_create(display, ends[0]);
    wl_display *client = wl_display_connect_to_fd(ends[1]);
    check(peer && client, "client connection failed");
    ClientGlobals globals;
    wl_registry *registry = wl_display_get_registry(client);
    wl_registry_add_listener(registry, &registry_listener, &globals);
    round_trip(display, loop, client);
    check(globals.compositor && globals.seat, "missing client globals");
    wl_pointer *client_pointer = wl_seat_get_pointer(globals.seat);
    wl_keyboard *client_keyboard = wl_seat_get_keyboard(globals.seat);
    wl_surface *surface = wl_compositor_create_surface(globals.compositor);
    round_trip(display, loop, client);
    wl_resource *resource = wl_client_get_object(peer, wl_proxy_get_id((wl_proxy *)surface));
    check(resource, "missing client surface");
    observer.surface = wlr_surface_from_resource(resource);
    input->set_focus(observer.surface);
    input->refresh_pointer();
    round_trip(display, loop, client);

    Frames frames{};
    frames.output = output;
    frames.client_fd = ends[1];
    frames.seat = input->seat();
    calls.watched_fd = ends[0];
    scene->set_before_frame(before_frame, &frames);
    scene->set_frame_observer(frame_observed, &frames);

    // A frame event schedules one repaint at idle; a second one coalesces.
    wlr_output_send_frame(output);
    wlr_output_send_frame(output);
    check(frames.repaints == 0, "the frame event repainted synchronously");
    dispatch(loop);
    check(frames.repaints == 1, "frame events did not coalesce into one idle repaint");

    Sources sources{output, &pointer, &frames, eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK),
                    eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    check(sources.frame_fd >= 0 && sources.input_fd >= 0, "eventfd failed");
    wl_event_source *flip =
        wl_event_loop_add_fd(loop, sources.frame_fd, WL_EVENT_READABLE, on_flip, &sources);
    wl_event_source *events =
        wl_event_loop_add_fd(loop, sources.input_fd, WL_EVENT_READABLE, on_input, &sources);
    check(flip && events, "cannot add test sources");

    // A page flip ready before the input fd in one epoll batch.
    calls.client_flushes = calls.display_flushes = 0;
    frames.input_dispatched = false;
    const unsigned commits = frames.commits;
    signal_fd(sources.frame_fd);
    signal_fd(sources.input_fd);
    iterate(display, loop, client);
    check(frames.commits == commits + 1, "the flipped frame did not commit");
    check(frames.input_read_before_repaint,
          "the frame was built before the waiting input was read");
    check(frames.readable_at_commit && frames.client_flushes_at_commit > 0,
          "input did not reach the focused client before the frame's commit");
    // Not proof on its own: the baseline flushed only from wl_display_run.
    check(calls.display_flushes == 0, "dispatch flushed every client");

    // The input fd ready before the page flip.
    frames.input_dispatched = frames.readable_at_commit = false;
    signal_fd(sources.input_fd);
    signal_fd(sources.frame_fd);
    iterate(display, loop, client);
    check(frames.commits == commits + 2 && frames.readable_at_commit,
          "input ready before the flip did not reach the client before the commit");

    // Without input, events queued before the frame share one write with the
    // events sent after its commit.
    frames.model_presentation = true;
    for (int i = 0; i < 10; ++i) {
        calls.writes = 0;
        signal_fd(sources.frame_fd);
        iterate(display, loop, client);
        check(calls.writes == 1, "a frame with no input took more than one client write");
    }
    // With input, the input still reaches the client before the commit.
    frames.input_dispatched = frames.readable_at_commit = false;
    signal_fd(sources.frame_fd);
    signal_fd(sources.input_fd);
    iterate(display, loop, client);
    check(frames.input_read_before_repaint && frames.readable_at_commit,
          "input did not reach the client before the commit of a presented frame");
    frames.model_presentation = false;

    // Input with no frame is written once per dispatch, before it returns.
    calls.client_flushes = 0;
    sources.motions_per_event = 5;
    signal_fd(sources.input_fd);
    dispatch(loop);
    check(calls.client_flushes == 1, "an input burst was not flushed exactly once");
    check(readable(ends[1]), "input was not written before the dispatch returned");
    read_client(client);
    sources.motions_per_event = 1;

    // Key events take the same path.
    calls.client_flushes = 0;
    for (const bool pressed : {true, false}) {
        wlr_keyboard_key_event key{};
        key.keycode = KEY_A;
        key.update_state = true;
        key.state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
        wlr_keyboard_notify_key(&keyboard, &key);
    }
    check(input->snapshot().forwarded_key_events >= 2, "the client did not receive the key");
    dispatch(loop);
    check(calls.client_flushes == 1 && readable(ends[1]), "key events were not flushed once");
    read_client(client);

    // A rejected commit retries through wlr_output_schedule_frame.
    auto before = scene->snapshot();
    calls.reject_next = output;
    damage(output);
    wlr_output_send_frame(output);
    for (int i = 0; i < 10 && scene->snapshot().frames == before.frames; ++i) {
        dispatch(loop);
    }
    auto after = scene->snapshot();
    check(after.failed_frames == before.failed_frames + 1 && after.frames == before.frames + 1,
          "a rejected frame was not retried");
    check(output->frame_pending, "the retried frame did not commit");

    // An out-of-band commit after the frame event owns the next frame.
    unsigned repaints = frames.repaints, attempts = frames.attempts;
    const unsigned committed = frames.commits;
    wlr_output_send_frame(output);
    check(commit_empty(output, true) && output->frame_pending, "out-of-band commit failed");
    dispatch(loop);
    check(frames.repaints == repaints && frames.attempts == attempts,
          "repainted while an out-of-band commit was pending");
    damage(output);
    wlr_output_send_frame(output);
    dispatch(loop);
    check(frames.attempts == attempts + 1 && frames.commits == committed + 1,
          "the next frame event did not repaint");

    // Destroying an output removes its scheduled repaint.
    wlr_output *second = add_output(backend, server->allocator(), renderer);
    check(scene->add_output(second).has_value(), "cannot add second output");
    calls.capture_idle = true;
    wlr_output_send_frame(second);
    calls.capture_idle = false;
    check(calls.captured_idle != nullptr, "the second output did not schedule a repaint");
    scene->remove_output(second);
    check(calls.captured_idle_removed, "output removal left its repaint scheduled");
    dispatch(loop);
    wlr_output_destroy(second);

    // A disabled output skips the repaint.
    repaints = frames.repaints;
    attempts = frames.attempts;
    before = scene->snapshot();
    damage(output);
    wlr_output_send_frame(output);
    check(commit_empty(output, false) && !output->enabled, "cannot disable output");
    dispatch(loop);
    check(frames.repaints == repaints && frames.attempts == attempts &&
              scene->snapshot().failed_frames == before.failed_frames,
          "repainted a disabled output");

    wl_event_source_remove(flip);
    wl_event_source_remove(events);
    close(sources.frame_fd);
    close(sources.input_fd);
    scene->set_before_frame(nullptr, nullptr);
    scene->set_frame_observer(nullptr, nullptr);
    wl_surface_destroy(surface);
    wl_pointer_release(client_pointer);
    wl_keyboard_release(client_keyboard);
    wl_seat_release(globals.seat);
    wl_compositor_destroy(globals.compositor);
    wl_registry_destroy(registry);
    wl_display_flush(client);
    wl_display_destroy_clients(display);
    wl_display_disconnect(client);
    calls.watched_fd = -1;
    observer.surface = nullptr;
    // Destroying the input removes a flush still queued for its seat.
    calls.captured_idle = nullptr;
    calls.captured_idle_removed = false;
    calls.capture_idle = true;
    wlr_pointer_motion_event motion{};
    motion.pointer = &pointer;
    motion.delta_x = motion.unaccel_dx = 1;
    wl_signal_emit_mutable(&pointer.events.motion, &motion);
    calls.capture_idle = false;
    check(calls.captured_idle != nullptr, "motion did not queue a client flush");
    input.reset();
    check(calls.captured_idle_removed, "input destruction left its client flush queued");
    wlr_pointer_finish(&pointer);
    wlr_keyboard_finish(&keyboard);
    scene.reset();
    server.reset();
    puts("input-before-frame: ok");
    return EXIT_SUCCESS;
}
