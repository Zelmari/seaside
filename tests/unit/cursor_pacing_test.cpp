#include "cursor_frame.hpp"
#include "cursor_pacing.hpp"
#include "wlr_compat.hpp"

#include <gtest/gtest.h>

extern "C" {
#include <wlr/types/wlr_output.h>
}

namespace {
int arms, delay;
std::int64_t now;
constexpr std::int64_t ms = 1'000'000;

struct Output {
    seaside::CursorPacing pacing;
    wlr_output output{};
    int logical = 0, staged = 0, moves = 0;

    Output(wl_event_loop *loop, bool vrr) {
        output.event_loop = loop;
        output.enabled = true;
        output.refresh = vrr ? 360000 : 60000;
        output.adaptive_sync_status =
            vrr ? WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED : WLR_OUTPUT_ADAPTIVE_SYNC_DISABLED;
        wl_signal_init(&output.events.frame);
        pacing.attach(output, [](void *data) { static_cast<Output *>(data)->stage(); }, this);
        pacing.set_fullscreen(true);
    }
    ~Output() { pacing.detach(); }

    void stage() {
        staged = logical;
        ++moves;
    }
    void motion() {
        ++logical;
        if (!pacing.defer(true, [] { return now; })) {
            pacing.cancel();
            stage();
        }
    }
    void frame(bool needs_frame) {
        output.needs_frame = needs_frame;
        wl_signal_emit_mutable(&output.events.frame, &output);
        output.needs_frame = false;
    }
    void commit(bool damage, uint32_t extra = 0) {
        wlr_output_state state{};
        wlr_output_state_init(&state);
        state.committed = WLR_OUTPUT_STATE_BUFFER | WLR_OUTPUT_STATE_DAMAGE | extra;
        if (damage) {
            pixman_region32_union_rect(&state.damage, &state.damage, 0, 0, 10, 10);
        }
        wlr_output_event_commit event{&output, {now / (1000 * ms), now % (1000 * ms)}, &state};
        pacing.committed(event);
        wlr_output_state_finish(&state);
    }
};

class CursorPacingTrial : public testing::Test {
  protected:
    void SetUp() override {
        ASSERT_TRUE(loop);
        now = 1000 * ms;
        arms = delay = 0;
        primary.commit(true);
        now += 16 * ms;
        primary.commit(true);
    }

    std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> loop{wl_event_loop_create(),
                                                                          wl_event_loop_destroy};
    Output primary{loop.get(), true}, secondary{loop.get(), false};
};

TEST(CursorQualification, HiddenMoveCannotQualifyWhenTheNextImageIsStagedBeforePresent) {
    seaside::CursorFrame submitted;
    wlr_output_cursor staged{};
    staged.visible = true;
    bool showing = true;
    submitted.submit(staged, showing, nullptr);
    submitted.present(nullptr, {}, false, {1, 0});

    // Hiding uses a transparent hardware image. wlroots' on-output flag can
    // stay true throughout both the hidden move and the subsequent show.
    showing = false;
    staged.x = 12;
    submitted.submit(staged, showing, nullptr);
    showing = true;
    staged.x = 14;
    EXPECT_FALSE(submitted.visible_motion());
    submitted.present(nullptr, {}, false, {2, 0});

    submitted.submit(staged, showing, nullptr);
    EXPECT_FALSE(submitted.visible_motion()); // First visible baseline after showing.
    submitted.present(nullptr, {}, false, {3, 0});
    staged.x = 18;
    submitted.submit(staged, showing, nullptr);
    EXPECT_TRUE(submitted.visible_motion());
    submitted.present(nullptr, {}, false, {4, 0});
    staged.x = 22;
    staged.visible = false; // Hotspot puts the entire image off-output.
    submitted.submit(staged, showing, nullptr);
    EXPECT_FALSE(submitted.visible_motion());
}

TEST_F(CursorPacingTrial, DamagedFramesStageTheLatestPixelOnTheirOwnOutput) {
    // 8 kHz reports; the fullscreen app produces one buffer every 16 ms.
    for (int frame = 0; frame < 60; ++frame) {
        for (int i = 0; i < 128; ++i) {
            now += 125'000;
            primary.motion();
        }
        secondary.motion();
        secondary.frame(true);
        primary.frame(false); // Unrequested page-flip opportunity.
        ASSERT_EQ(primary.moves, frame);
        primary.frame(true); // Game, overlay or capture requested this frame.
        ASSERT_EQ(primary.staged, primary.logical);
        primary.commit(true);
    }
    EXPECT_EQ(primary.logical, 7680);
    EXPECT_EQ(primary.moves, 60);
    EXPECT_EQ(secondary.moves, 60);
    EXPECT_EQ(arms, 60);
}

TEST_F(CursorPacingTrial, StallReleasesTheFinalPositionWithoutAnotherReport) {
    for (int i = 0; i < 137; ++i) {
        now += 125'000;
        primary.motion();
        primary.frame(false);
        primary.commit(false); // Cursor-only commits must not train the cadence.
    }
    EXPECT_EQ(arms, 1);
    EXPECT_EQ(delay, 17);
    ASSERT_EQ(wl_event_loop_dispatch(loop.get(), 100), 0);
    EXPECT_EQ(primary.moves, 1);
    EXPECT_EQ(primary.staged, 137);
    now += 40 * ms;
    primary.motion();
    EXPECT_EQ(primary.staged, 138);
    EXPECT_EQ(arms, 1);
}

TEST_F(CursorPacingTrial, NewContentAndLifecycleChangesBypassTheWait) {
    primary.output.needs_frame = true;
    primary.motion();
    EXPECT_EQ(primary.staged, 1);
    primary.output.needs_frame = false;
    primary.motion();
    primary.pacing.set_fullscreen(false);
    EXPECT_EQ(primary.staged, 2);
    primary.motion();
    EXPECT_EQ(primary.staged, 3);
    primary.pacing.set_fullscreen(true);
    primary.commit(true);
    now += 3 * ms;
    primary.commit(true); // Near-native 360 Hz workload.
    primary.motion();
    EXPECT_EQ(primary.staged, 4);
    now += 17 * ms;
    primary.commit(true);
    primary.motion();
    EXPECT_EQ(primary.staged, 4);
    primary.pacing.reset(); // VT pause, output removal or DPMS.
    primary.frame(true);
    EXPECT_EQ(primary.staged, 4);
    primary.motion();
    EXPECT_EQ(primary.staged, 6);
    primary.commit(true);
    now += 16 * ms;
    primary.commit(true);
    primary.commit(false, WLR_OUTPUT_STATE_MODE);
    primary.motion();
    EXPECT_EQ(primary.staged, 7);
}
} // namespace

extern "C" int __real_wl_event_source_timer_update(wl_event_source *, int);
extern "C" int __wrap_wl_event_source_timer_update(wl_event_source *source, int timeout) {
    if (timeout > 0) {
        ++arms;
        delay = timeout;
    }
    return __real_wl_event_source_timer_update(source, timeout);
}
