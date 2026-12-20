// Tearing under rejected asynchronous commits. A fullscreen client asking for
// asynchronous presentation shows FRAMES frames at 360 Hz on a headless output
// that models a DRM driver. The driver rejects asynchronous commits in four
// patterns seen on real hardware; every count reported is deterministic.
#include "tearing_fixture.hpp"

#include <stdio.h>
#include <stdlib.h>

namespace {

constexpr unsigned FRAMES = 600;
constexpr uint64_t REFRESH_NS = 1000000000 / 360;
// A pointer moved through a game menu while the game keeps drawing.
constexpr unsigned MENU_MOTION_PERIOD = 3;
constexpr unsigned EVENT_FRAME = 10;

enum class Pattern {
    // The cursor is hidden once, as a game takes a pointer lock.
    cursor_hide,
    // The cursor moves every MENU_MOTION_PERIOD frames.
    cursor_menu,
    // One rejection with no cursor change, as after a switch between scanout
    // and composition changes the buffer's pitch or modifier.
    transient,
    // Every asynchronous commit is rejected: a kernel or driver that cannot
    // flip this plane configuration asynchronously.
    unsupported,
};

struct Result {
    unsigned async_presents = 0, rerendered = 0, late = 0, attempts = 0, presented = 0;
};

void emit(const char *pattern, const char *metric, double value, const char *unit,
          const char *better) {
    printf("{\"bench\":\"tearing-reject\",\"metric\":\"%s_%s\",\"value\":%.4g,\"unit\":\"%s\","
           "\"better\":\"%s\"}\n",
           pattern, metric, value, unit, better);
}

bool run(TearingFixture &fixture, Pattern pattern, Result *result) {
    if (!fixture.reset_candidate()) {
        return false;
    }
    part8_async_model &model = part8_async;
    const auto start = model;
    model.reject_all = pattern == Pattern::unsupported;
    bool hidden = false;
    for (unsigned frame = 0; frame < FRAMES; ++frame) {
        TearingFixture::advance_clock(REFRESH_NS);
        bool ok = true;
        if (pattern == Pattern::cursor_hide && frame == EVENT_FRAME) {
            ok = fixture.hide_cursor(hidden = true);
        } else if (pattern == Pattern::cursor_menu && frame % MENU_MOTION_PERIOD == 0) {
            ok = fixture.move_cursor();
        } else if (pattern == Pattern::transient && frame == EVENT_FRAME) {
            model.reject_next = 1;
        }
        TearingFixture::Frame presented{};
        if (!ok || !fixture.present(&presented)) {
            return false;
        }
        result->rerendered += presented.builds > 1 ? 1 : 0;
        result->late += presented.late ? 1 : 0;
    }
    result->async_presents = model.async_presented - start.async_presented;
    result->attempts = model.attempts - start.attempts;
    result->presented = model.presented - start.presented;
    model.reject_all = false;
    model.reject_next = 0;
    if (hidden && !fixture.hide_cursor(false)) {
        return false;
    }
    // Leave the cursor and the model clean for the next pattern.
    TearingFixture::Frame settle{};
    return fixture.present(&settle) && result->presented >= FRAMES;
}

} // namespace

int main() {
    auto fixture = TearingFixture::create();
    if (!fixture) {
        fprintf(stderr, "tearing-reject: could not start the headless fixture\n");
        return EXIT_FAILURE;
    }
    const struct {
        Pattern pattern;
        const char *name;
    } patterns[] = {
        {Pattern::cursor_hide, "cursor_hide"},
        {Pattern::cursor_menu, "cursor_menu"},
        {Pattern::transient, "transient"},
        {Pattern::unsupported, "unsupported"},
    };
    for (const auto &[pattern, name] : patterns) {
        Result result;
        if (!run(*fixture, pattern, &result)) {
            fprintf(stderr, "tearing-reject: pattern %s failed\n", name);
            return EXIT_FAILURE;
        }
        emit(name, "async_presents", result.async_presents, "count", "higher");
        emit(name, "rerendered_frames", result.rerendered, "count", "lower");
        emit(name, "late_frame_done", result.late, "count", "lower");
        emit(name, "commits_per_frame", (double)result.attempts / result.presented, "count",
             "lower");
    }
    return EXIT_SUCCESS;
}
