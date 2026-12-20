// Cursor-only frame cost on a static composed output.
//
// A hardware cursor move sets the output's needs_frame flag without adding
// scene damage. This benchmark drives such frames through the scene bridge on
// the headless backend and counts the work done for each: render passes begun,
// swapchain buffers acquired and distinct buffers committed. A control run
// adds a small region of real damage to every frame, which must still render.
//
// The counters are deterministic. The CPU time is the calling thread's time
// for each cursor move and frame dispatch, reported as a median.
//
// Stdout carries one JSON object per line and nothing else.

#include "scene_bridge.hpp"
#include "wlr_scene_compat.hpp"

#include <algorithm>
#include <dlfcn.h>
#include <pixman.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <vector>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "cursor-frame bench at line %d: %s\n", __LINE__, #condition);          \
            exit(EXIT_FAILURE);                                                                    \
        }                                                                                          \
    } while (0)

constexpr int WIDTH = 1920, HEIGHT = 1080, REFRESH_MHZ = 360000, CURSOR_SIZE = 32;
constexpr unsigned FRAMES = 1000;

static unsigned passes, acquires, commits;
static std::vector<const wlr_buffer *> committed;

// wlroots calls these from inside its own shared library, where a linker wrap
// cannot reach. Interpose the exported symbols and forward to the library.
template <typename Function> static Function next_symbol(const char *name) {
    void *symbol = dlsym(RTLD_NEXT, name);
    CHECK(symbol);
    return reinterpret_cast<Function>(symbol);
}

extern "C" struct wlr_render_pass *
wlr_renderer_begin_buffer_pass(struct wlr_renderer *renderer, struct wlr_buffer *buffer,
                               const struct wlr_buffer_pass_options *options) {
    using Begin = decltype(&wlr_renderer_begin_buffer_pass);
    static const Begin begin = next_symbol<Begin>("wlr_renderer_begin_buffer_pass");
    passes++;
    return begin(renderer, buffer, options);
}

extern "C" struct wlr_buffer *wlr_swapchain_acquire(struct wlr_swapchain *swapchain) {
    using Acquire = decltype(&wlr_swapchain_acquire);
    static const Acquire acquire = next_symbol<Acquire>("wlr_swapchain_acquire");
    acquires++;
    return acquire(swapchain);
}

extern "C" bool __real_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state);
extern "C" bool __wrap_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state) {
    const bool ok = __real_wlr_output_commit_state(output, state);
    if (ok && (state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        commits++;
        if (std::ranges::find(committed, state->buffer) == committed.end()) {
            committed.push_back(state->buffer);
        }
    }
    return ok;
}

static void reset_counters() {
    passes = acquires = commits = 0;
    committed.clear();
}

static uint64_t thread_ns() {
    struct timespec now;
    CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

static double median(std::vector<uint64_t> &samples) {
    std::ranges::sort(samples);
    const size_t middle = samples.size() / 2;
    return samples.size() % 2 ? (double)samples[middle]
                              : ((double)samples[middle - 1] + (double)samples[middle]) / 2;
}

static void emit(const char *metric, double value, const char *unit, const char *better) {
    printf("{\"bench\":\"cursor-frame\",\"metric\":\"%s\",\"value\":%.6g,\"unit\":\"%s\","
           "\"better\":\"%s\"}\n",
           metric, value, unit, better);
}

static struct wlr_output_cursor *stage_cursor(struct wlr_output *output,
                                              struct wlr_allocator *allocator,
                                              struct wlr_renderer *renderer) {
    struct wlr_buffer *buffer = wlr_allocator_create_buffer(allocator, CURSOR_SIZE, CURSOR_SIZE,
                                                            &output->swapchain->format);
    CHECK(buffer);
    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, buffer, nullptr);
    CHECK(pass);
    wlr_render_rect_options options{};
    options.box.width = options.box.height = CURSOR_SIZE;
    options.color.r = options.color.a = 1;
    wlr_render_pass_add_rect(pass, &options);
    CHECK(wlr_render_pass_submit(pass));
    struct wlr_output_cursor *cursor = wlr_output_cursor_create(output);
    CHECK(cursor && wlr_output_cursor_move(cursor, 10, 10) &&
          wlr_output_cursor_set_buffer(cursor, buffer, 1, 1));
    wlr_buffer_drop(buffer);
    // A software cursor would add scene damage and defeat the measurement.
    CHECK(output->hardware_cursor == cursor);
    return cursor;
}

static void settle(struct wl_event_loop *loop, struct wlr_output *output) {
    // Let the initial frames render and present, then drain any queued frame.
    for (int i = 0; i < 50; i++) {
        CHECK(wl_event_loop_dispatch(loop, 5) >= 0);
    }
    if (output->needs_frame) {
        wlr_output_send_frame(output);
    }
    CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
}

static void damage_output(struct wlr_output *output, unsigned i) {
    // The same signal a software cursor uses: real scene damage in a small box.
    pixman_region32_t region;
    pixman_region32_init_rect(&region, (int)(i * 37 % (WIDTH - 64)), (int)(i * 23 % (HEIGHT - 64)),
                              64, 64);
    struct wlr_output_event_damage event = {.output = output, .damage = &region};
    wl_signal_emit_mutable(&output->events.damage, &event);
    pixman_region32_fini(&region);
}

int main() {
    wlr_log_init(WLR_SILENT, nullptr);
    struct wl_display *display = wl_display_create();
    CHECK(display);
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    struct wlr_backend *backend = wlr_headless_backend_create(loop);
    struct wlr_renderer *renderer = wlr_pixman_renderer_create();
    CHECK(backend && renderer);
    struct wlr_allocator *allocator = wlr_allocator_autocreate(backend, renderer);
    CHECK(allocator && wlr_backend_start(backend));
    struct seaside_scene_bridge *scene = seaside_scene_create(display);
    struct wlr_output *output = wlr_headless_add_output(backend, WIDTH, HEIGHT);
    CHECK(scene && output && wlr_output_init_render(output, allocator, renderer));
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, WIDTH, HEIGHT, REFRESH_MHZ);
    CHECK(wlr_output_commit_state(output, &state));
    wlr_output_state_finish(&state);
    CHECK(wlr_output_configure_primary_swapchain(output, nullptr, &output->swapchain));
    struct wlr_output_cursor *cursor = stage_cursor(output, allocator, renderer);

    CHECK(seaside_scene_add_output(scene, output) &&
          seaside_scene_place_output(scene, output, 0, 0));
    // Keep the output composed, as with render.direct_scanout off or a capture
    // running. A single wallpaper buffer would otherwise go to direct scanout.
    wlr_output_lock_attach_render(output, true);
    auto *pixels = static_cast<uint8_t *>(calloc(64 * 36, 4));
    CHECK(pixels);
    for (size_t i = 0; i < 64 * 36; i++) {
        pixels[i * 4 + 0] = (uint8_t)i;
        pixels[i * 4 + 1] = (uint8_t)(i >> 3);
        pixels[i * 4 + 2] = 0x80;
        pixels[i * 4 + 3] = 0xff;
    }
    struct wlr_buffer *wallpaper = seaside_scene_create_image(64, 36, pixels, free, pixels);
    CHECK(wallpaper);
    seaside_scene_set_wallpaper(scene, wallpaper);
    settle(loop, output);

    // Frames triggered only by a hardware cursor move: needs_frame, no damage.
    std::vector<uint64_t> undamaged_ns;
    undamaged_ns.reserve(FRAMES);
    reset_counters();
    for (unsigned i = 0; i < FRAMES; i++) {
        const uint64_t start = thread_ns();
        CHECK(wlr_output_cursor_move(cursor, 100 + (double)(i % 2), 100));
        CHECK(output->needs_frame);
        wlr_output_send_frame(output);
        undamaged_ns.push_back(thread_ns() - start);
        CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
    }
    CHECK(commits == FRAMES);
    const unsigned undamaged_passes = passes, undamaged_acquires = acquires,
                   undamaged_commits = commits;
    const size_t undamaged_buffers = committed.size();

    // Control: every frame carries real damage and must still render once.
    std::vector<uint64_t> damaged_ns;
    damaged_ns.reserve(FRAMES);
    reset_counters();
    for (unsigned i = 0; i < FRAMES; i++) {
        const uint64_t start = thread_ns();
        damage_output(output, i);
        CHECK(output->needs_frame);
        wlr_output_send_frame(output);
        damaged_ns.push_back(thread_ns() - start);
        CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
    }
    CHECK(commits == FRAMES);

    emit("render_passes_per_undamaged_frame", (double)undamaged_passes / FRAMES, "count", "lower");
    emit("swapchain_acquires_per_undamaged_frame", (double)undamaged_acquires / FRAMES, "count",
         "lower");
    emit("distinct_buffers_committed_undamaged", (double)undamaged_buffers, "count", "lower");
    emit("commits_per_undamaged_frame", (double)undamaged_commits / FRAMES, "count", "higher");
    emit("cpu_ns_per_undamaged_frame_median", median(undamaged_ns), "ns", "lower");
    // Control metrics. Render passes per damaged frame must stay exactly 1.
    emit("render_passes_per_damaged_frame", (double)passes / FRAMES, "count", "higher");
    emit("cpu_ns_per_damaged_frame_median", median(damaged_ns), "ns", "lower");

    wlr_output_lock_attach_render(output, false);
    wlr_output_cursor_destroy(cursor);
    wlr_output_destroy(output);
    seaside_scene_destroy(scene);
    wlr_allocator_destroy(allocator);
    wlr_renderer_destroy(renderer);
    wlr_backend_destroy(backend);
    wl_display_destroy(display);
    return EXIT_SUCCESS;
}
