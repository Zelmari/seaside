#include "adaptive_sync_rig.hpp"
#include "session_control.hpp"
#include "test_directory.hpp"
#include "trace.hpp"

#include <chrono>
#include <gtest/gtest.h>
#include <optional>
#include <utility>

namespace seaside {
namespace {

using namespace std::chrono_literals;
using bench::AdaptiveSyncRig;
using bench::commit_counters;
using bench::CommitCounters;

// One composed or scanned-out frame at the fixture's 60 Hz is about 17 ms.
constexpr auto a_few_frames = 200ms;

class AdaptiveSync : public testing::Test {
  protected:
    void TearDown() override {
        bench::reject_adaptive_sync(false);
        bench::reject_adaptive_sync_on_buffer(false);
        bench::model_drm_output(false);
    }

    void start(seaside::AdaptiveSync mode = seaside::AdaptiveSync::fullscreen) {
        ASSERT_TRUE(rig.start(mode));
        ASSERT_TRUE(rig.focus_game(true));
        before = commit_counters();
    }

    CommitCounters since() const {
        const auto &now = commit_counters();
        return {.commits = now.commits - before.commits,
                .bufferless = now.bufferless - before.bufferless,
                .sync_on_buffer = now.sync_on_buffer - before.sync_on_buffer,
                .sync_bufferless = now.sync_bufferless - before.sync_bufferless,
                .sync_rejected = now.sync_rejected - before.sync_rejected,
                .sync_tearing = now.sync_tearing - before.sync_tearing,
                .tearing = now.tearing - before.tearing};
    }

    bool settled() { return !rig.outputs().adaptive_sync_pending(rig.output()); }

    AdaptiveSyncRig rig;
    CommitCounters before;
};

TEST_F(AdaptiveSync, FullscreenTransitionsRideTheNextBufferCommit) {
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    // The projection only records the request; nothing is committed yet.
    EXPECT_EQ(since().commits, 0U);
    EXPECT_TRUE(rig.output().adaptive_sync_requested);
    EXPECT_TRUE(rig.outputs().adaptive_sync_pending(rig.output()));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    EXPECT_EQ(since().bufferless, 0U);
    EXPECT_EQ(since().sync_on_buffer, 1U);
    EXPECT_TRUE(settled());

    ASSERT_TRUE(rig.set_game_fullscreen(false));
    ASSERT_TRUE(rig.wait([&] { return !rig.adaptive_sync_applied(); }, 2s));
    EXPECT_EQ(since().bufferless, 0U);
    EXPECT_EQ(since().sync_on_buffer, 2U);
    EXPECT_EQ(since().sync_bufferless, 0U);
    EXPECT_FALSE(rig.output().adaptive_sync_requested);
    EXPECT_FALSE(rig.output().adaptive_sync_rejected);
}

TEST_F(AdaptiveSync, FocusThatReturnsQuicklyLeavesAdaptiveSyncOn) {
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    const auto changes = since().sync_on_buffer;
    for (int flap = 0; flap < 5; ++flap) {
        ASSERT_TRUE(rig.focus_game(false));
        ASSERT_FALSE(rig.has_fullscreen());
        ASSERT_TRUE(rig.pump(50ms));
        ASSERT_TRUE(rig.focus_game(true));
        ASSERT_TRUE(rig.has_fullscreen());
        ASSERT_TRUE(rig.pump(50ms));
    }
    ASSERT_TRUE(
        rig.pump(std::chrono::milliseconds(OutputConfig::adaptive_sync_release_ms) + 100ms));
    EXPECT_TRUE(rig.adaptive_sync_applied());
    EXPECT_EQ(since().sync_on_buffer, changes);
    EXPECT_EQ(since().bufferless, 0U);

    // Focus that stays away releases adaptive sync after the debounce.
    ASSERT_TRUE(rig.focus_game(false));
    ASSERT_TRUE(rig.pump(std::chrono::milliseconds(OutputConfig::adaptive_sync_release_ms) / 2));
    EXPECT_TRUE(rig.adaptive_sync_applied());
    EXPECT_TRUE(rig.outputs().adaptive_sync_pending(rig.output()));
    ASSERT_TRUE(rig.wait([&] { return !rig.adaptive_sync_applied(); }, 2s));
    EXPECT_EQ(since().sync_on_buffer, changes + 1);
    EXPECT_EQ(since().bufferless, 0U);
    EXPECT_TRUE(settled());
}

TEST_F(AdaptiveSync, TheCommitThatCarriesTheChangeIsNotATearingFlip) {
    bench::model_drm_output(true);
    ASSERT_NO_FATAL_FAILURE(start());
    rig.scene().set_render_policy(true, SEASIDE_TEARING_CLIENT, false, 4500);
    ASSERT_TRUE(rig.request_game_tearing());
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    EXPECT_EQ(since().sync_tearing, 0U);
    EXPECT_EQ(since().sync_rejected, 0U);
    EXPECT_EQ(since().bufferless, 0U);

    // Tearing resumes on the frames after the change.
    const auto tearing = since().tearing;
    for (int frame = 0; frame < 3; ++frame) {
        ASSERT_TRUE(rig.repaint_game());
        ASSERT_TRUE(rig.pump(30ms));
    }
    EXPECT_GT(since().tearing, tearing);
}

TEST_F(AdaptiveSync, RetriesOnAComposedFrameThenCommitsTheChangeOnItsOwn) {
    ASSERT_NO_FATAL_FAILURE(start());
    bench::reject_adaptive_sync_on_buffer(true);
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied() && settled(); }, a_few_frames));
    EXPECT_EQ(since().sync_rejected, 2U);
    EXPECT_EQ(since().sync_on_buffer, 0U);
    EXPECT_EQ(since().sync_bufferless, 1U);
    EXPECT_EQ(since().bufferless, 1U);
    EXPECT_FALSE(rig.output().adaptive_sync_rejected);
}

TEST_F(AdaptiveSync, ReportsARejectedChangeInTheOutputStatus) {
    test::Directory directory;
    const ConfigPaths paths{directory.path() / "config/seaside/config.toml",
                            directory.path() / "state/seaside/last-good-config.toml"};
    ConfigStore store;
    ASSERT_NO_FATAL_FAILURE(start());
    auto *loop = rig.scene().event_loop();
    auto trace = Trace::create(loop, paths.recovery.parent_path());
    ASSERT_TRUE(trace);
    auto live =
        LiveConfig::create(loop, store, paths, load_startup_config(store, paths), {}, {}, {});
    ASSERT_TRUE(live) << live.error();
    SessionControl control(rig.scene(), rig.desktop(), rig.outputs());
    const auto row = [&] {
        auto outputs = control.query("query.outputs", **live, **trace, "", "ready", nullptr);
        return outputs ? (*outputs)["outputs"][0]["adaptive_sync"] : IpcJson();
    };

    bench::reject_adaptive_sync(true);
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.output().adaptive_sync_rejected; }, a_few_frames));
    EXPECT_TRUE(settled());
    EXPECT_FALSE(rig.adaptive_sync_applied());
    EXPECT_EQ(since().sync_rejected, 2U);
    EXPECT_EQ(row(), (IpcJson{{"supported", true},
                              {"applied", false},
                              {"reason", "backend rejected adaptive sync"}}));

    bench::reject_adaptive_sync(false);
    ASSERT_TRUE(rig.set_game_fullscreen(false));
    ASSERT_TRUE(
        rig.pump(std::chrono::milliseconds(OutputConfig::adaptive_sync_release_ms) + 100ms));
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    EXPECT_EQ(row(), (IpcJson{{"supported", true}, {"applied", true}, {"reason", nullptr}}));
}

TEST_F(AdaptiveSync, RuntimeModeChangesRideTheNextFrameAndAreReportedOnIt) {
    test::Directory directory;
    const ConfigPaths paths{directory.path() / "config/seaside/config.toml",
                            directory.path() / "state/seaside/last-good-config.toml"};
    ConfigStore store;
    ASSERT_NO_FATAL_FAILURE(start(seaside::AdaptiveSync::off));
    auto *loop = rig.scene().event_loop();
    auto trace = Trace::create(loop, paths.recovery.parent_path());
    ASSERT_TRUE(trace);
    auto live =
        LiveConfig::create(loop, store, paths, load_startup_config(store, paths), {}, {}, {});
    ASSERT_TRUE(live) << live.error();
    SessionControl control(rig.scene(), rig.desktop(), rig.outputs());
    const auto query = [&](const char *method) {
        auto result = control.query(method, **live, **trace, "", "ready", nullptr);
        return result ? *result : IpcJson();
    };

    for (const auto mode : {seaside::AdaptiveSync::always, seaside::AdaptiveSync::off,
                            seaside::AdaptiveSync::fullscreen}) {
        SCOPED_TRACE(static_cast<int>(mode));
        ASSERT_TRUE(rig.repaint_game());
        ASSERT_TRUE(rig.pump(30ms));
        const bool expected = mode == seaside::AdaptiveSync::always;
        const auto commits = commit_counters().commits;
        rig.outputs().set_adaptive_sync(mode);
        EXPECT_EQ(commit_counters().commits, commits);
        if (rig.adaptive_sync_applied() != expected) {
            EXPECT_TRUE(query("query.adaptive_sync")["outputs"][0]["pending"]);
            ASSERT_TRUE(
                rig.wait([&] { return commit_counters().commits > commits; }, a_few_frames));
        }
        EXPECT_EQ(rig.adaptive_sync_applied(), expected);
        EXPECT_EQ(query("query.outputs")["outputs"][0]["adaptive_sync"]["applied"], expected);
        const auto status = query("query.adaptive_sync")["outputs"][0];
        EXPECT_EQ(status["requested"], expected);
        EXPECT_EQ(status["applied"], expected);
        EXPECT_EQ(status["pending"], false);
    }
    EXPECT_EQ(since().bufferless, 0U);
    EXPECT_EQ(since().sync_on_buffer, 2U);
    EXPECT_EQ(query("query.adaptive_sync")["mode"], "off");

    // With fullscreen mode set at run time, the game turns it on again. The
    // session publishes with the committed configuration, as the rig does.
    rig.config().render.adaptive_sync = seaside::AdaptiveSync::fullscreen;
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    EXPECT_EQ(since().bufferless, 0U);
}

TEST_F(AdaptiveSync, AFailedOutputApplyKeepsAPendingRequest) {
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.outputs().adaptive_sync_pending(rig.output()));
    rig.drm().fail_apply = true;
    EXPECT_FALSE(rig.outputs().apply(rig.config()));
    rig.drm().fail_apply = false;
    EXPECT_TRUE(rig.output().adaptive_sync_requested);
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    EXPECT_EQ(since().bufferless, 0U);
    EXPECT_TRUE(settled());
}

TEST_F(AdaptiveSync, AFailedOutputApplyKeepsAnArmedRelease) {
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_TRUE(rig.set_game_fullscreen(true));
    ASSERT_TRUE(rig.wait([&] { return rig.adaptive_sync_applied(); }, a_few_frames));
    ASSERT_TRUE(rig.focus_game(false));
    ASSERT_TRUE(rig.outputs().adaptive_sync_pending(rig.output()));
    rig.drm().fail_apply = true;
    EXPECT_FALSE(rig.outputs().apply(rig.config()));
    rig.drm().fail_apply = false;
    ASSERT_TRUE(rig.wait([&] { return !rig.adaptive_sync_applied(); }, 2s));
    EXPECT_FALSE(rig.output().adaptive_sync_requested);
    EXPECT_EQ(since().bufferless, 0U);
}

TEST_F(AdaptiveSync, ADisplayThatRejectsBufferCommitsGoesStraightToTheStandaloneCommit) {
    ASSERT_NO_FATAL_FAILURE(start());
    bench::reject_adaptive_sync_on_buffer(true);
    const auto transition = [&](bool fullscreen) {
        return rig.set_game_fullscreen(fullscreen) &&
               rig.wait([&] { return rig.adaptive_sync_applied() == fullscreen && settled(); }, 2s);
    };
    ASSERT_TRUE(transition(true));
    EXPECT_EQ(since().sync_rejected, 2U);
    EXPECT_EQ(since().bufferless, 1U);
    // Later changes skip the two frames a rejected buffer commit costs.
    ASSERT_TRUE(transition(false));
    ASSERT_TRUE(transition(true));
    EXPECT_EQ(since().sync_rejected, 2U);
    EXPECT_EQ(since().bufferless, 3U);
    EXPECT_EQ(since().sync_bufferless, 3U);

    // A new output configuration tries the buffer commit again.
    bench::reject_adaptive_sync_on_buffer(false);
    ASSERT_TRUE(rig.outputs().apply(rig.config()));
    ASSERT_TRUE(transition(false));
    EXPECT_EQ(since().bufferless, 3U);
    EXPECT_EQ(since().sync_on_buffer, 1U);
}

TEST_F(AdaptiveSync, ALiveAdaptiveSyncEditSkipsTheOutputApplyPath) {
    test::Directory directory;
    const ConfigPaths paths{directory.path() / "config/seaside/config.toml",
                            directory.path() / "state/seaside/last-good-config.toml"};
    ConfigStore store;
    ASSERT_TRUE(store.publish(paths.user, "[render]\nadaptive_sync = 'off'\n",
                              PublishMode::create_user_file));
    ASSERT_NO_FATAL_FAILURE(start(seaside::AdaptiveSync::off));
    auto *loop = rig.scene().event_loop();
    std::uint64_t applied_at = 0;
    unsigned full_applies = 0;
    // The session's apply and commit callbacks, with its publish config.
    std::unique_ptr<LiveConfig> owner;
    auto live = LiveConfig::create(
        loop, store, paths, load_startup_config(store, paths), {},
        [&](const Config &active, const Config &candidate,
            const LiveConfig::Prepared &) -> std::expected<void, Diagnostic> {
            applied_at = commit_counters().commits;
            const auto applied = rig.outputs().apply_change(active, candidate);
            if (!applied)
                return std::unexpected(applied.error());
            full_applies += *applied ? 1 : 0;
            return {};
        },
        [&](LiveConfig::Change change, const LiveConfig::Prepared &) {
            if (change == LiveConfig::Change::committed)
                rig.config() = owner->transaction().active();
        });
    ASSERT_TRUE(live) << live.error();
    owner = std::move(*live);
    owner->session_ready();
    ASSERT_TRUE(rig.set_game_fullscreen(true));

    for (const auto &[action, expected] :
         {std::pair{AdaptiveSyncAction::always, true}, std::pair{AdaptiveSyncAction::off, false},
          std::pair{AdaptiveSyncAction::fullscreen, true}}) {
        SCOPED_TRACE(static_cast<int>(action));
        std::optional<LiveConfig::EditResult> result;
        owner->edit({Setting::adaptive_sync, AdaptiveSyncEdit{action}},
                    [&](LiveConfig::EditResult edited) { result = std::move(edited); });
        // The game keeps presenting while the edit is saved and applied.
        ASSERT_TRUE(rig.wait(
            [&] {
                (void)rig.repaint_game();
                return result.has_value();
            },
            3s));
        ASSERT_TRUE(*result) << result->error().message;
        ASSERT_TRUE(rig.wait([&] { return commit_counters().commits > applied_at; }, a_few_frames));
        EXPECT_EQ(rig.adaptive_sync_applied(), expected);
    }
    EXPECT_EQ(full_applies, 0U);
    EXPECT_EQ(since().bufferless, 0U);
    EXPECT_EQ(since().sync_on_buffer, 3U);
}

TEST(AdaptiveSyncConfig, OnlyAnAdaptiveSyncChangeSkipsTheOutputApplyPath) {
    const auto active = default_config();
    auto candidate = active;
    EXPECT_FALSE(adaptive_sync_only_change(active, candidate));
    candidate.render.adaptive_sync = seaside::AdaptiveSync::always;
    EXPECT_TRUE(adaptive_sync_only_change(active, candidate));
    candidate.window.gaps_outer += 1;
    candidate.render.overlays_over_fullscreen = true;
    EXPECT_TRUE(adaptive_sync_only_change(active, candidate));
    auto scanout = candidate;
    scanout.render.direct_scanout = !scanout.render.direct_scanout;
    EXPECT_FALSE(adaptive_sync_only_change(active, scanout));
    auto monitors = candidate;
    monitors.monitors.defaults.scale = 2;
    EXPECT_FALSE(adaptive_sync_only_change(active, monitors));
}

} // namespace
} // namespace seaside
