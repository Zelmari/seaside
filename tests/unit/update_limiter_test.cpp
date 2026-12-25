#include "update_limiter.hpp"

#include <gtest/gtest.h>
#include <new>
#include <vector>
#include <wayland-server-core.h>

namespace seaside {
namespace {

using namespace std::chrono_literals;

struct Report {
    WindowId id;
    int value;
    UpdateLimiter::Clock::time_point time;
};

class UpdateLimiterTest : public ::testing::Test {
  protected:
    ~UpdateLimiterTest() override { wl_event_loop_destroy(loop); }

    void change(WindowId id, int next) {
        value = next;
        limiter->changed(loop, id);
    }
    // Runs the loop for a while and returns how often it woke up.
    int run(std::chrono::milliseconds time) {
        const auto end = UpdateLimiter::Clock::now() + time;
        int wakeups = 0;
        for (auto left = time; left > 0ms; left = std::chrono::ceil<std::chrono::milliseconds>(
                                               end - UpdateLimiter::Clock::now())) {
            const auto before = UpdateLimiter::Clock::now();
            EXPECT_EQ(wl_event_loop_dispatch(loop, static_cast<int>(left.count())), 0);
            wakeups += UpdateLimiter::Clock::now() - before < left;
        }
        return wakeups;
    }

    wl_event_loop *loop = wl_event_loop_create();
    int value = 0;
    std::vector<Report> reports;
    std::unique_ptr<UpdateLimiter> limiter = std::make_unique<UpdateLimiter>(
        [this](WindowId id) { reports.push_back({id, value, UpdateLimiter::Clock::now()}); });
};

TEST_F(UpdateLimiterTest, ReportsTheFirstChangeAtOnceAndTheLastOneLater) {
    change(1, 1);
    ASSERT_EQ(reports.size(), 1U);
    for (int next = 2; next <= 1000; ++next) {
        change(1, next);
    }
    EXPECT_EQ(reports.size(), 1U);
    run(150ms);
    ASSERT_EQ(reports.size(), 2U);
    EXPECT_EQ(reports.back().value, 1000);
    EXPECT_GE(reports[1].time - reports[0].time, UpdateLimiter::interval);
}

TEST_F(UpdateLimiterTest, LimitsAWindowThatNeverStops) {
    const auto start = UpdateLimiter::Clock::now();
    for (int next = 1; UpdateLimiter::Clock::now() - start < 450ms; ++next) {
        change(1, next);
        run(1ms);
    }
    run(150ms);
    EXPECT_GE(reports.size(), 4U);
    EXPECT_LE(reports.size(), 6U);
    EXPECT_EQ(reports.back().value, value);
    for (std::size_t i = 1; i < reports.size(); ++i) {
        EXPECT_GE(reports[i].time - reports[i - 1].time, UpdateLimiter::interval);
    }
}

TEST_F(UpdateLimiterTest, LimitsEachWindowOnItsOwn) {
    change(1, 1);
    change(1, 2);
    run(50ms);
    change(2, 3);
    change(2, 4);
    ASSERT_EQ(reports.size(), 2U);
    EXPECT_EQ(reports.back().id, 2U);
    run(200ms);
    ASSERT_EQ(reports.size(), 4U);
    EXPECT_EQ(reports[2].id, 1U);
    EXPECT_EQ(reports[3].id, 2U);
}

TEST_F(UpdateLimiterTest, SleepsWhenNothingWaits) {
    change(1, 1);
    EXPECT_EQ(run(150ms), 0);
    change(1, 2);
    change(1, 3);
    EXPECT_EQ(run(250ms), 1);
    EXPECT_EQ(reports.size(), 3U);
}

TEST_F(UpdateLimiterTest, ForgetsAWindowThatIsGone) {
    change(1, 1);
    change(1, 2);
    limiter->forget(1);
    run(150ms);
    EXPECT_EQ(reports.size(), 1U);
    // Its ID starts fresh.
    change(1, 3);
    EXPECT_EQ(reports.size(), 2U);
}

TEST_F(UpdateLimiterTest, TriesAgainAfterAFailedReport) {
    int failures = 0;
    std::vector<WindowId> delivered;
    UpdateLimiter failing([&](WindowId id) {
        if (id == 1 && delivered.size() == 2 && failures++ == 0) {
            throw std::bad_alloc();
        }
        delivered.push_back(id);
    });
    for (int i = 0; i < 2; ++i) {
        failing.changed(loop, 1);
        failing.changed(loop, 2);
    }
    run(300ms);
    EXPECT_EQ(failures, 1);
    // The other window is on time, and the failed one follows.
    EXPECT_EQ(delivered, (std::vector<WindowId>{1, 2, 2, 1}));
}

TEST_F(UpdateLimiterTest, CanBeDestroyedWhileAReportWaits) {
    change(1, 1);
    change(1, 2);
    limiter.reset();
    run(150ms);
    EXPECT_EQ(reports.size(), 1U);
}

} // namespace
} // namespace seaside
