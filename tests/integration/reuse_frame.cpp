// A composed frame with no damage commits the previous composed buffer again
// instead of rendering. These checks drive frames by hand on the headless
// backend: a hardware cursor move there sets needs_frame and adds no damage.

#include "scene_bridge.hpp"
#include "wlr_scene_compat.hpp"

#include <algorithm>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pixman.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "Reused frame at line %d: %s\n", __LINE__, #condition);                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

// Above 1000 Hz the headless backend arms no frame timer, so every frame here
// is one the test sends.
constexpr int WIDTH = 160, HEIGHT = 90, CURSOR_SIZE = 16, UNTIMED_MHZ = 2000000;
constexpr unsigned MOVES = 16;
constexpr uint32_t BLUE = 0x2040c0, ORANGE = 0xe08020;

struct Counts {
    unsigned passes, acquires, builds, commits, reused, failed;
};
static Counts counts;
static std::vector<struct wlr_buffer *> committed;
static std::vector<uint64_t> release_points;
static bool reject_next;
static struct wl_event_loop *loop;
static struct wlr_scene_output *viewport;

// Model the kernel handle only, as in the scanout release test, so the scene
// output has a release timeline for direct scanout.
enum { TEST_HANDLE = 92 };
static struct wlr_drm_syncobj_timeline *timeline;
extern "C" int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    CHECK(fd == -1 && !flags);
    *handle = TEST_HANDLE;
    return 0;
}
extern "C" int drmSyncobjDestroy(int fd, uint32_t handle) {
    CHECK(fd == -1 && handle == TEST_HANDLE);
    return 0;
}
extern "C" int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *,
                                        uint32_t count) {
    CHECK(fd == -1 && count == 1 && *handles == TEST_HANDLE);
    return 0;
}

template <typename Function> static Function next_symbol(const char *name) {
    void *symbol = dlsym(RTLD_NEXT, name);
    CHECK(symbol);
    return reinterpret_cast<Function>(symbol);
}

// wlroots calls these inside its shared library, beyond a linker wrap.
extern "C" struct wlr_render_pass *
wlr_renderer_begin_buffer_pass(struct wlr_renderer *renderer, struct wlr_buffer *buffer,
                               const struct wlr_buffer_pass_options *options) {
    using Begin = decltype(&wlr_renderer_begin_buffer_pass);
    static const Begin begin = next_symbol<Begin>("wlr_renderer_begin_buffer_pass");
    counts.passes++;
    return begin(renderer, buffer, options);
}

extern "C" struct wlr_buffer *wlr_swapchain_acquire(struct wlr_swapchain *swapchain) {
    using Acquire = decltype(&wlr_swapchain_acquire);
    static const Acquire acquire = next_symbol<Acquire>("wlr_swapchain_acquire");
    counts.acquires++;
    return acquire(swapchain);
}

static bool (*headless_test)(struct wlr_output *, const struct wlr_output_state *);
static bool allow_timeline(struct wlr_output *output, const struct wlr_output_state *state) {
    struct wlr_output_state supported = *state;
    supported.committed &= ~WLR_OUTPUT_STATE_SIGNAL_TIMELINE;
    supported.signal_timeline = nullptr;
    return headless_test(output, &supported);
}

extern "C" bool
__real_wlr_scene_output_build_state(struct wlr_scene_output *viewport,
                                    struct wlr_output_state *state,
                                    const struct wlr_scene_output_state_options *options);
extern "C" bool
__wrap_wlr_scene_output_build_state(struct wlr_scene_output *viewport,
                                    struct wlr_output_state *state,
                                    const struct wlr_scene_output_state_options *options) {
    counts.builds++;
    ::viewport = viewport;
    if (!timeline) {
        timeline = wlr_drm_syncobj_timeline_create(-1);
        CHECK(timeline);
        viewport->WLR_PRIVATE.out_timeline = timeline;
    }
    struct wlr_output *output = viewport->output;
    const struct wlr_output_impl *original = output->impl;
    struct wlr_output_impl test_impl = *original;
    headless_test = original->test;
    test_impl.test = allow_timeline;
    output->impl = &test_impl;
    output->backend->features.timeline = true;
    const bool built = __real_wlr_scene_output_build_state(viewport, state, options);
    output->backend->features.timeline = false;
    output->impl = original;
    return built;
}

extern "C" bool __real_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state);
extern "C" bool __wrap_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state) {
    if (!(state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        return __real_wlr_output_commit_state(output, state);
    }
    if (reject_next) {
        reject_next = false;
        // The retry runs in the same loop iteration. Let a frame interval
        // pass first: the scanout-format feedback debounce is time-based,
        // and a rejected scanout attempt that took no time to undo would
        // keep the next frames building while it settles.
        usleep(20000);
        return false;
    }
    // The headless backend has no timelines. Record the release point that a
    // DRM backend would signal, then commit the rest.
    struct wlr_output_state supported = *state;
    if (state->committed & WLR_OUTPUT_STATE_SIGNAL_TIMELINE) {
        CHECK(state->signal_timeline == timeline);
        release_points.push_back(state->signal_point);
        supported.committed &= ~WLR_OUTPUT_STATE_SIGNAL_TIMELINE;
        supported.signal_timeline = nullptr;
    }
    const bool ok = __real_wlr_output_commit_state(output, &supported);
    if (ok) {
        counts.commits++;
        committed.push_back(state->buffer);
    }
    return ok;
}

static void observe(void *, struct wlr_output *, const seaside_scene_frame_observation *frame) {
    if (strcmp(frame->event, "commit") == 0) {
        counts.reused += frame->reused;
        counts.failed += !frame->succeeded;
        CHECK(!frame->reused || (!frame->tearing && frame->presentation_mode &&
                                 strcmp(frame->presentation_mode, "composed") == 0));
    }
}

struct Fixture {
    struct wl_display *display;
    struct wlr_backend *backend;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct seaside_scene_bridge *scene;
    struct wlr_output *output;
    struct wlr_output_cursor *cursor;
    unsigned moves;
};

static void reset() {
    // Deliver queued presentation events and idle frames before counting.
    CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
    counts = {};
    committed.clear();
    release_points.clear();
}

static struct wlr_buffer *last_commit() {
    CHECK(!committed.empty());
    return committed.back();
}

// The scene repaints a frame event at idle. Run that repaint, and any retry
// it schedules, as the event loop would in the same iteration.
static void frame(Fixture &f) {
    CHECK(f.output->needs_frame);
    wlr_output_send_frame(f.output);
    wl_event_loop_dispatch_idle(loop);
}

static void cursor_frame(Fixture &f) {
    f.moves++;
    CHECK(wlr_output_cursor_move(f.cursor, 40 + (double)(f.moves % 2), 30));
    frame(f);
}

static uint32_t center_pixel(struct wlr_buffer *buffer) {
    void *data = nullptr;
    uint32_t format = 0;
    size_t stride = 0;
    CHECK(wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format,
                                           &stride));
    CHECK(format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888);
    uint32_t value = 0;
    memcpy(&value,
           static_cast<const uint8_t *>(data) + stride * (size_t)(buffer->height / 2) +
               4 * (size_t)(buffer->width / 2),
           sizeof(value));
    wlr_buffer_end_data_ptr_access(buffer);
    return value & 0xffffff;
}

static void paint(Fixture &f, uint32_t color) {
    constexpr int size = 8;
    auto *pixels = static_cast<uint8_t *>(calloc(size * size, 4));
    CHECK(pixels);
    for (int i = 0; i < size * size; i++) {
        memcpy(pixels + (ptrdiff_t)i * 4, &color, 4);
        pixels[i * 4 + 3] = 0xff;
    }
    struct wlr_buffer *buffer = seaside_scene_create_image(size, size, pixels, free, pixels);
    CHECK(buffer);
    seaside_scene_set_wallpaper(f.scene, buffer);
}

static void commit_output(Fixture &f, struct wlr_output_state *state) {
    CHECK(wlr_output_commit_state(f.output, state));
    wlr_output_state_finish(state);
    CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
}

// N cursor moves commit N times, all with the buffer of the last composed
// commit, and render nothing.
static void expect_reuse(Fixture &f, struct wlr_buffer *front, uint32_t color) {
    reset();
    for (unsigned i = 0; i < MOVES; i++) {
        cursor_frame(f);
    }
    CHECK(counts.commits == MOVES && counts.reused == MOVES && !counts.failed);
    CHECK(!counts.passes && !counts.acquires && !counts.builds);
    CHECK(std::ranges::all_of(committed, [front](auto *buffer) { return buffer == front; }));
    CHECK(f.output->swapchain && wlr_swapchain_has_buffer(f.output->swapchain, front));
    CHECK(center_pixel(front) == color);
    // A composed scene output has no render timeline here, and a reused
    // composed frame adds no release point of its own.
    CHECK(release_points.empty());
}

// After a change that a build must see, the next cursor-only frame renders
// a composed frame, and the following ones reuse that frame.
template <typename Change> static void expect_rebuild(Fixture &f, uint32_t color, Change change) {
    change();
    reset();
    cursor_frame(f);
    CHECK(counts.builds == 1 && counts.passes == 1 && counts.commits == 1 && !counts.reused);
    struct wlr_buffer *front = last_commit();
    CHECK(center_pixel(front) == color);
    expect_reuse(f, front, color);
}

static void setup(Fixture &f) {
    f.display = wl_display_create();
    CHECK(f.display);
    loop = wl_display_get_event_loop(f.display);
    f.backend = wlr_headless_backend_create(loop);
    f.renderer = wlr_pixman_renderer_create();
    CHECK(f.backend && f.renderer);
    f.allocator = wlr_allocator_autocreate(f.backend, f.renderer);
    CHECK(f.allocator && wlr_backend_start(f.backend));
    f.scene = seaside_scene_create(f.display);
    f.output = wlr_headless_add_output(f.backend, WIDTH, HEIGHT);
    CHECK(f.scene && f.output && wlr_output_init_render(f.output, f.allocator, f.renderer));
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, WIDTH, HEIGHT, UNTIMED_MHZ);
    commit_output(f, &state);
    CHECK(wlr_output_configure_primary_swapchain(f.output, nullptr, &f.output->swapchain));

    struct wlr_buffer *image = wlr_allocator_create_buffer(f.allocator, CURSOR_SIZE, CURSOR_SIZE,
                                                           &f.output->swapchain->format);
    CHECK(image);
    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(f.renderer, image, nullptr);
    CHECK(pass);
    wlr_render_rect_options rect{};
    rect.box.width = rect.box.height = CURSOR_SIZE;
    rect.color.g = rect.color.a = 1;
    wlr_render_pass_add_rect(pass, &rect);
    CHECK(wlr_render_pass_submit(pass));
    f.cursor = wlr_output_cursor_create(f.output);
    CHECK(f.cursor && wlr_output_cursor_set_buffer(f.cursor, image, 0, 0));
    wlr_buffer_drop(image);
    CHECK(f.output->hardware_cursor == f.cursor);

    seaside_scene_set_frame_observer(f.scene, observe, nullptr);
    CHECK(seaside_scene_add_output(f.scene, f.output) &&
          seaside_scene_place_output(f.scene, f.output, 0, 0));
    // Compose, as with direct scanout disabled. A lone wallpaper scans out.
    wlr_output_lock_attach_render(f.output, true);
    paint(f, BLUE);
    for (int i = 0; i < 20; i++) {
        CHECK(wl_event_loop_dispatch(loop, 5) >= 0);
    }
    if (f.output->needs_frame) {
        frame(f);
    }
}

int main() {
    wlr_log_init(WLR_ERROR, nullptr);
    Fixture f{};
    setup(f);

    // Establish a composed frame, then move only the cursor.
    reset();
    paint(f, BLUE);
    frame(f);
    CHECK(counts.passes == 1 && !counts.reused);
    struct wlr_buffer *front = last_commit();
    CHECK(center_pixel(front) == BLUE);
    const auto frames_before = seaside_scene_get_snapshot(f.scene).frames;
    expect_reuse(f, front, BLUE);
    CHECK(seaside_scene_get_snapshot(f.scene).frames == frames_before + MOVES);

    // Real damage renders a new frame with the new pixels. The front buffer
    // is released before the build, so the swapchain hands it back as it
    // would without reuse: one acquire, into the buffer just shown.
    reset();
    paint(f, ORANGE);
    frame(f);
    CHECK(counts.builds == 1 && counts.passes == 1 && counts.acquires == 1 && !counts.reused);
    CHECK(last_commit() == front);
    front = last_commit();
    CHECK(center_pixel(front) == ORANGE);
    expect_reuse(f, front, ORANGE);

    // Output configuration that changes what a build would render.
    expect_rebuild(f, ORANGE, [&] {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_custom_mode(&state, WIDTH * 2, HEIGHT * 2, UNTIMED_MHZ);
        commit_output(f, &state);
    });
    expect_rebuild(f, ORANGE, [&] {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, false);
        commit_output(f, &state);
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, true);
        commit_output(f, &state);
    });
    expect_rebuild(f, ORANGE, [&] {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_render_format(&state, DRM_FORMAT_ARGB8888);
        commit_output(f, &state);
    });

    // Policy changes that can switch between scanout and composition.
    expect_rebuild(f, ORANGE, [&] { seaside_scene_set_blur(f.scene, true, 0.5, 1); });
    expect_rebuild(f, ORANGE, [&] { seaside_scene_set_blur(f.scene, false, 0.5, 1); });
    expect_rebuild(f, ORANGE,
                   [&] { seaside_scene_set_render_policy(f.scene, false, SEASIDE_TEARING_OFF, false, 4500); });
    expect_rebuild(f, ORANGE,
                   [&] { seaside_scene_set_render_policy(f.scene, true, SEASIDE_TEARING_OFF, false, 4500); });
    // Night light requests a LUT; headless has none, so the build clears it.
    expect_rebuild(f, ORANGE,
                   [&] { seaside_scene_set_render_policy(f.scene, true, SEASIDE_TEARING_OFF, true, 4500); });
    expect_rebuild(f, ORANGE,
                   [&] { seaside_scene_set_render_policy(f.scene, true, SEASIDE_TEARING_OFF, false, 4500); });
    // A gamma change pending in the scene output goes into a built state.
    expect_rebuild(f, ORANGE, [&] {
        CHECK(viewport);
        viewport->WLR_PRIVATE.gamma_lut_changed = true;
    });
    // Debug damage redraws every frame while it is on.
    viewport->scene->WLR_PRIVATE.debug_damage_option = WLR_SCENE_DEBUG_DAMAGE_RERENDER;
    for (unsigned i = 0; i < 3; i++) {
        reset();
        cursor_frame(f);
        CHECK(counts.builds == 1 && counts.passes == 1 && !counts.reused);
    }
    viewport->scene->WLR_PRIVATE.debug_damage_option = WLR_SCENE_DEBUG_DAMAGE_NONE;
    expect_reuse(f, last_commit(), ORANGE);
    // A pending adaptive-sync change rides the next buffer commit, so a
    // cursor-only frame builds instead of reusing. Headless rejects adaptive
    // sync: the frame and its composed retry fail, the scene hands the change
    // back to its owner, and a third build commits without it.
    reset();
    CHECK(seaside_scene_request_adaptive_sync(f.scene, f.output, true));
    CHECK(seaside_scene_adaptive_sync_pending(f.scene, f.output));
    cursor_frame(f);
    CHECK(!counts.reused && counts.builds == 3 && counts.failed == 2 && counts.commits == 1);
    CHECK(!seaside_scene_adaptive_sync_pending(f.scene, f.output));
    CHECK(center_pixel(last_commit()) == ORANGE);
    expect_reuse(f, last_commit(), ORANGE);
    // A capture or the direct-scanout setting takes and releases a render lock.
    expect_rebuild(f, ORANGE, [&] { wlr_output_lock_attach_render(f.output, true); });
    expect_rebuild(f, ORANGE, [&] { wlr_output_lock_attach_render(f.output, false); });

    // A rejected reuse fails that frame like a rejected composed frame. The
    // retry, scheduled for the same iteration, renders.
    reset();
    const auto failed_before = seaside_scene_get_snapshot(f.scene).failed_frames;
    reject_next = true;
    cursor_frame(f);
    CHECK(counts.reused == 1 && counts.failed == 1);
    CHECK(seaside_scene_get_snapshot(f.scene).failed_frames == failed_before + 1);
    CHECK(counts.builds == 1 && counts.passes == 1 && counts.commits == 1);
    CHECK(center_pixel(last_commit()) == ORANGE);
    expect_reuse(f, last_commit(), ORANGE);

    // A rejected scanout falls back to a composed retry, which cursor-only
    // frames then reuse with the reason it was composed. The client buffer
    // returns to scanout with its next damage.
    reset();
    wlr_output_lock_attach_render(f.output, false);
    wlr_output_schedule_frame(f.output);
    reject_next = true;
    frame(f);
    CHECK(counts.builds == 2 && counts.failed == 1 && counts.passes == 1 && counts.commits == 1);
    CHECK(wlr_swapchain_has_buffer(f.output->swapchain, last_commit()));
    expect_reuse(f, last_commit(), ORANGE);
    CHECK(wl_event_loop_dispatch(loop, 0) >= 0);
    const auto status = seaside_scene_get_render_status(f.scene, f.output);
    CHECK(status.presentation_mode && strcmp(status.presentation_mode, "composed") == 0);
    CHECK(status.fallback_reason && strcmp(status.fallback_reason, "scanout commit rejected") == 0);

    // Direct scanout never reuses: every cursor-only frame builds and gives
    // the backend a fresh release point for the client buffer.
    reset();
    paint(f, ORANGE);
    frame(f);
    CHECK(counts.builds == 1 && counts.commits == 1 && !counts.passes);
    CHECK(!wlr_swapchain_has_buffer(f.output->swapchain, last_commit()));
    reset();
    for (unsigned i = 0; i < MOVES; i++) {
        cursor_frame(f);
    }
    CHECK(counts.builds == MOVES && counts.commits == MOVES && !counts.reused && !counts.passes);
    CHECK(std::ranges::none_of(committed, [&](auto *buffer) {
        return wlr_swapchain_has_buffer(f.output->swapchain, buffer);
    }));
    CHECK(release_points.size() == MOVES);
    CHECK(std::ranges::adjacent_find(release_points, std::ranges::greater_equal{}) ==
          release_points.end());

    wlr_output_cursor_destroy(f.cursor);
    wlr_output_destroy(f.output);
    seaside_scene_destroy(f.scene);
    wlr_allocator_destroy(f.allocator);
    wlr_renderer_destroy(f.renderer);
    wlr_backend_destroy(f.backend);
    wl_display_destroy(f.display);
    return EXIT_SUCCESS;
}
