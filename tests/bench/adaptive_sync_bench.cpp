// Adaptive-sync transitions with adaptive_sync = "fullscreen" on a display
// that supports it. Prints one JSON object per metric on stdout.
//
// A commit without a buffer is a blocking KMS commit in wlroots 0.20, which
// holds the event loop for one to two refresh periods on real hardware. The
// counts here are deterministic; the headless output only models the display.

#include "adaptive_sync_rig.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace std::chrono_literals;
using seaside::bench::AdaptiveSyncRig;
using seaside::bench::commit_counters;

constexpr int cycles = 8;
constexpr int flaps = 20;
// Long enough for a deferred change to land, well inside the time limit.
constexpr auto settle = 2s;

void metric(const char *name, double value, const char *unit, const char *better) {
    std::printf(
        "{\"bench\":\"adaptive-sync\",\"metric\":\"%s\",\"value\":%g,\"unit\":\"%s\",\"better\":"
        "\"%s\"}\n",
        name, value, unit, better);
}

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "adaptive-sync bench: line %d: %s\n", __LINE__, #condition);      \
            return EXIT_FAILURE;                                                                   \
        }                                                                                          \
    } while (0)

} // namespace

int main() {
    AdaptiveSyncRig rig;
    REQUIRE(rig.start(seaside::AdaptiveSync::fullscreen));
    REQUIRE(!rig.adaptive_sync_applied());
    auto &counters = commit_counters();

    // Fullscreen enter and leave, each waited out until the display follows.
    const auto cycle_start = counters;
    for (int i = 0; i < cycles; ++i) {
        REQUIRE(rig.focus_game(true));
        REQUIRE(rig.set_game_fullscreen(true));
        REQUIRE(rig.wait([&] { return rig.adaptive_sync_applied(); }, settle));
        REQUIRE(rig.set_game_fullscreen(false));
        REQUIRE(rig.wait([&] { return !rig.adaptive_sync_applied(); }, settle));
    }
    const auto cycle_end = counters;

    // Focus moves between the fullscreen game and another window and back,
    // about three frames apart, then settles on the game.
    REQUIRE(rig.focus_game(true));
    REQUIRE(rig.set_game_fullscreen(true));
    REQUIRE(rig.wait([&] { return rig.adaptive_sync_applied(); }, settle));
    REQUIRE(rig.pump(50ms));
    const auto flap_start = counters;
    const auto projections = rig.projections, calls = rig.sync_calls;
    for (int i = 0; i < flaps; ++i) {
        REQUIRE(rig.focus_game(false));
        REQUIRE(!rig.has_fullscreen());
        REQUIRE(rig.pump(50ms));
        REQUIRE(rig.focus_game(true));
        REQUIRE(rig.has_fullscreen());
        REQUIRE(rig.pump(50ms));
    }
    REQUIRE(rig.pump(1s));
    REQUIRE(rig.adaptive_sync_applied());
    const auto flap_end = counters;

    metric("fullscreen_cycle_bufferless_commits",
           static_cast<double>(cycle_end.bufferless - cycle_start.bufferless), "count", "lower");
    metric("fullscreen_cycle_changes_on_buffer_commits",
           static_cast<double>(cycle_end.sync_on_buffer - cycle_start.sync_on_buffer), "count",
           "higher");
    metric("focus_flap_bufferless_commits",
           static_cast<double>(flap_end.bufferless - flap_start.bufferless), "count", "lower");
    metric("focus_flap_adaptive_sync_changes",
           static_cast<double>(flap_end.sync_on_buffer + flap_end.sync_bufferless -
                               flap_start.sync_on_buffer - flap_start.sync_bufferless),
           "count", "lower");
    metric("sync_fullscreen_calls_per_projection",
           rig.projections > projections ? static_cast<double>(rig.sync_calls - calls) /
                                               static_cast<double>(rig.projections - projections)
                                         : 0,
           "count", "lower");
    return EXIT_SUCCESS;
}
