#include "deadline.hpp"
#include "test_loop.hpp"

#include <gtest/gtest.h>
#include <stdexcept>

namespace {
using namespace std::chrono_literals;
using seaside::Deadline;
using Clock = std::chrono::steady_clock;

class DeadlineTest : public testing::Test {
  protected:
    seaside::test::Loop loop;
    int runs = 0;
};

TEST_F(DeadlineTest, RunsOnceAfterTheDelayAndThenLetsTheProcessSleep) {
    Clock::time_point ran;
    Deadline deadline(loop, [&] {
        ++runs;
        ran = Clock::now();
        EXPECT_FALSE(deadline.pending());
    });
    EXPECT_FALSE(deadline.pending());
    EXPECT_EQ(loop.wakeups(50ms), 0);

    const auto start = Clock::now();
    deadline.set(40ms);
    EXPECT_TRUE(deadline.pending());
    ASSERT_TRUE(loop.run_until([&] { return runs == 1; }));
    EXPECT_GE(ran - start, 39ms);
    EXPECT_EQ(loop.wakeups(100ms), 0);
    EXPECT_EQ(runs, 1);
}

TEST_F(DeadlineTest, ReplacesOrDropsAnEarlierDelay) {
    Deadline deadline(loop, [&] { ++runs; });
    deadline.set(1h);
    deadline.set(1ms);
    ASSERT_TRUE(loop.run_until([&] { return runs == 1; }));

    deadline.set(1ms);
    deadline.clear();
    EXPECT_FALSE(deadline.pending());
    EXPECT_EQ(loop.wakeups(50ms), 0);
    EXPECT_EQ(runs, 1);
}

TEST_F(DeadlineTest, GroupsWorkUntilTheCurrentEventsAreHandled) {
    Deadline deadline(loop, [&] { ++runs; });
    for (int i = 0; i < 10; ++i) {
        deadline.set_soon();
    }
    EXPECT_EQ(runs, 0);
    ASSERT_TRUE(loop.run_until([&] { return runs > 0; }));
    EXPECT_EQ(loop.wakeups(50ms), 0);
    EXPECT_EQ(runs, 1);
}

TEST_F(DeadlineTest, CanBeSetAgainFromItsCallbackAndSurvivesAnError) {
    Deadline deadline(loop, [&] {
        if (++runs < 3) {
            deadline.set(0ms);
        }
        throw std::runtime_error("expected");
    });
    deadline.set_soon();
    ASSERT_TRUE(loop.run_until([&] { return runs == 3; }));
    EXPECT_EQ(loop.wakeups(50ms), 0);
}
} // namespace
