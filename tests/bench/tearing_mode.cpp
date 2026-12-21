// Tearing for fullscreen clients that do not ask for it. A fullscreen window
// shows FRAMES frames at 360 Hz on a headless output that models a DRM driver
// with asynchronous page flips and accepts every one. The window first
// presents with the vsync hint, as OpenGL and mailbox-mode Vulkan games
// through Xwayland do, and then with the async hint, as immediate-mode Vulkan
// games do. Every count reported is deterministic.
//
// The tearing mode is chosen through the scene's render policy. Where the
// build has a tearing mode header the benchmark asks for "always"; without
// it, as before the mode existed, the scene has only the client-requested
// behaviour and the benchmark measures that. The configuration file cannot
// select the mode portably: an unknown [render] key is a hard error.
#include "tearing_fixture.hpp"

#include "scene_bridge.hpp"

#include <stdio.h>
#include <stdlib.h>

#if __has_include("tearing_mode.hpp")
#include "tearing_mode.hpp"
#define SEASIDE_BENCH_TEARING_ALWAYS 1
#else
#define SEASIDE_BENCH_TEARING_ALWAYS 0
#endif

namespace {

constexpr unsigned FRAMES = 600;
constexpr uint64_t REFRESH_NS = 1000000000 / 360;

struct Result {
    unsigned async_presents = 0, late = 0;
};

void emit(const char *metric, double value, const char *unit, const char *better) {
    printf("{\"bench\":\"tearing-mode\",\"metric\":\"%s\",\"value\":%.4g,\"unit\":\"%s\","
           "\"better\":\"%s\"}\n",
           metric, value, unit, better);
}

bool run(TearingFixture &fixture, bool hint, Result *result) {
    // The hint is surface state: it applies with the next commit, and the
    // candidate changes on the frame after that.
    TearingFixture::Frame frame{};
    if (!fixture.set_async_hint(hint) || !fixture.present(&frame) || !fixture.present(&frame)) {
        return false;
    }
    for (unsigned i = 0; i < FRAMES; ++i) {
        TearingFixture::advance_clock(REFRESH_NS);
        if (!fixture.present(&frame)) {
            return false;
        }
        result->async_presents += frame.async ? 1 : 0;
        result->late += frame.late ? 1 : 0;
    }
    return true;
}

} // namespace

int main() {
    auto fixture = TearingFixture::create();
    if (!fixture) {
        fprintf(stderr, "tearing-mode: could not start the headless fixture\n");
        return EXIT_FAILURE;
    }
#if SEASIDE_BENCH_TEARING_ALWAYS
    seaside_scene_set_render_policy(fixture->scene(), true, SEASIDE_TEARING_ALWAYS, false, 4500);
#endif
    Result hintless, hinted;
    if (!run(*fixture, false, &hintless) || !run(*fixture, true, &hinted)) {
        fprintf(stderr, "tearing-mode: presenting failed\n");
        return EXIT_FAILURE;
    }
    emit("always_mode", SEASIDE_BENCH_TEARING_ALWAYS, "count", "none");
    emit("hintless_async_presents", hintless.async_presents, "count", "higher");
    emit("hintless_async_ratio", (double)hintless.async_presents / FRAMES, "ratio", "higher");
    emit("hintless_late_frame_done", hintless.late, "count", "lower");
    emit("hinted_async_presents", hinted.async_presents, "count", "higher");
    emit("hinted_async_ratio", (double)hinted.async_presents / FRAMES, "ratio", "higher");
    emit("hinted_late_frame_done", hinted.late, "count", "lower");
    return EXIT_SUCCESS;
}
