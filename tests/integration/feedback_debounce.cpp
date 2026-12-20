// The scanout-format feedback debounce enters scanout as fast as frame
// counting did, but leaves it by time: a brief interruption of direct
// scanout on a 500 Hz output does not flip the recommendation.

#include "scene_bridge.hpp"
#include "wlr_scene_compat.hpp"

#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "Feedback debounce at line %d: %s\n", __LINE__, #condition);           \
            exit(EXIT_FAILURE);                                                                    \
        }                                                                                          \
    } while (0)

static struct wlr_scene_output *viewport;

extern "C" bool
__real_wlr_scene_output_build_state(struct wlr_scene_output *output, struct wlr_output_state *state,
                                    const struct wlr_scene_output_state_options *options);
extern "C" bool
__wrap_wlr_scene_output_build_state(struct wlr_scene_output *output, struct wlr_output_state *state,
                                    const struct wlr_scene_output_state_options *options) {
    viewport = output;
    return __real_wlr_scene_output_build_state(output, state, options);
}

namespace {

using Clock = std::chrono::steady_clock;
constexpr int settled = 30;

struct Observer {
    wl_listener commit{};
    struct wlr_output *output = nullptr;
    unsigned frames = 0;
    int counter = -1;
};

void committed(wl_listener *listener, void *data) noexcept {
    Observer *observer = wl_container_of(listener, observer, commit);
    const auto *event = static_cast<wlr_output_event_commit *>(data);
    if (!event->state->buffer || !viewport || viewport->output != observer->output) {
        return;
    }
    ++observer->frames;
    observer->counter = viewport->WLR_PRIVATE.dmabuf_feedback_debounce;
    // Present every refresh, as a game would.
    wlr_output_update_needs_frame(observer->output);
}

} // namespace

int main(void) {
    struct wl_display *display = wl_display_create();
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    struct wlr_backend *backend = wlr_headless_backend_create(loop);
    struct wlr_renderer *renderer = wlr_pixman_renderer_create();
    struct wlr_allocator *allocator = wlr_allocator_autocreate(backend, renderer);
    CHECK(allocator && wlr_backend_start(backend));
    struct seaside_scene_bridge *scene = seaside_scene_create(display);
    CHECK(scene);
    // One opaque buffer covering the output is a scanout candidate each frame.
    auto *pixels = static_cast<uint8_t *>(malloc(64 * 36 * 4));
    CHECK(pixels);
    memset(pixels, 0xff, 64 * 36 * 4);
    struct wlr_buffer *wallpaper = seaside_scene_create_image(64, 36, pixels, free, pixels);
    CHECK(wallpaper);
    seaside_scene_set_wallpaper(scene, wallpaper);
    struct wlr_output *output = wlr_headless_add_output(backend, 64, 36);
    CHECK(output && wlr_output_init_render(output, allocator, renderer));
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, 64, 36, 500000);
    CHECK(wlr_output_commit_state(output, &state));
    wlr_output_state_finish(&state);

    Observer observer;
    observer.output = output;
    observer.commit.notify = committed;
    wl_signal_add(&output->events.commit, &observer.commit);
    CHECK(seaside_scene_add_output(scene, output) &&
          seaside_scene_place_output(scene, output, 0, 0));

    const auto run = [&](auto done, std::chrono::milliseconds limit) {
        const auto start = Clock::now();
        while (!done() && Clock::now() - start < limit) {
            CHECK(wl_event_loop_dispatch(loop, 1) >= 0);
        }
        return done();
    };

    // Entering scanout takes 30 frames (60 ms at 500 Hz) or 100 ms.
    CHECK(run([&] { return observer.frames > 0; }, std::chrono::milliseconds(1000)));
    const auto first = Clock::now();
    const unsigned initial = observer.frames;
    CHECK(run([&] { return observer.counter == settled; }, std::chrono::milliseconds(1000)));
    CHECK(observer.frames - initial <= 31 ||
          Clock::now() - first <= std::chrono::milliseconds(150));

    // 100 ms without a candidate, 50 frames, does not settle composition.
    wlr_output_lock_attach_render(output, true);
    bool composed = false;
    const unsigned locked = observer.frames;
    const auto interruption = Clock::now();
    while (Clock::now() - interruption < std::chrono::milliseconds(100)) {
        CHECK(wl_event_loop_dispatch(loop, 1) >= 0);
        composed |= observer.counter == 0;
    }
    CHECK(observer.frames > locked && !composed);
    wlr_output_lock_attach_render(output, false);
    CHECK(run([&] { return observer.counter == settled; }, std::chrono::milliseconds(1000)));

    // A sustained interruption still settles composition, after 500 ms.
    wlr_output_lock_attach_render(output, true);
    const auto sustained = Clock::now();
    CHECK(run([&] { return observer.counter == 0; }, std::chrono::milliseconds(2000)));
    CHECK(Clock::now() - sustained >= std::chrono::milliseconds(450));
    wlr_output_lock_attach_render(output, false);

    wl_list_remove(&observer.commit.link);
    viewport = nullptr;
    wlr_output_destroy(output);
    seaside_scene_destroy(scene);
    wlr_allocator_destroy(allocator);
    wlr_renderer_destroy(renderer);
    wlr_backend_destroy(backend);
    wl_display_destroy(display);
    return EXIT_SUCCESS;
}
