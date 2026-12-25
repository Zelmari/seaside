#include "deadline.hpp"
#include "service_retry.hpp"
#include "test_loop.hpp"

#include <gtest/gtest.h>
#include <stdexcept>
#include <vector>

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

TEST_F(DeadlineTest, SteadyRequestsDoNotPostponeIt) {
    Deadline deadline(loop, [&] { ++runs; });
    const auto limit = Clock::now() + 5s;
    while (runs == 0 && Clock::now() < limit) {
        deadline.set_soon();
        ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    }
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

class ServiceRetryTest : public testing::Test {
  protected:
    seaside::test::Loop loop;
    std::vector<Clock::time_point> attempts;
    seaside::ServiceRetry retry{loop,
                                [&] { attempts.push_back(Clock::now()); },
                                {.after_fault = 40ms, .first = 60ms, .longest = 100ms}};

    bool attempted(std::size_t count) {
        return loop.run_until([&] { return attempts.size() == count; });
    }
};

TEST_F(ServiceRetryTest, PausesLongerAfterEachFailureUpToALimit) {
    retry.start();
    ASSERT_TRUE(attempted(1));
    std::vector<Clock::time_point> failures;
    for (std::size_t count = 2; count <= 5; ++count) {
        failures.push_back(Clock::now());
        retry.failed();
        ASSERT_TRUE(attempted(count));
    }
    EXPECT_GE(attempts[1] - failures[0], 59ms);
    for (std::size_t i = 1; i < failures.size(); ++i) {
        EXPECT_GE(attempts[i + 1] - failures[i], 99ms);
    }
    // A working service starts over and needs no wakeups.
    retry.succeeded();
    EXPECT_EQ(loop.wakeups(200ms), 0);
    retry.start();
    ASSERT_TRUE(attempted(6));
    retry.failed();
    ASSERT_TRUE(attempted(7));
    retry.succeeded();
    EXPECT_EQ(seaside::ServiceRetry::Delays{}.longest, 1min);
}

TEST_F(ServiceRetryTest, IgnoresFaultsDuringAnAttemptAndItsPause) {
    const auto start = Clock::now();
    retry.fault();
    retry.fault();
    ASSERT_TRUE(attempted(1));
    EXPECT_GE(attempts[0] - start, 39ms);
    retry.fault();
    EXPECT_EQ(loop.wakeups(150ms), 0);
    const auto failure = Clock::now();
    retry.failed();
    retry.fault();
    ASSERT_TRUE(attempted(2));
    EXPECT_GE(attempts[1] - failure, 59ms);
    retry.succeeded();
    retry.fault();
    ASSERT_TRUE(attempted(3));
    retry.failed();
    retry.stop();
    EXPECT_EQ(loop.wakeups(200ms), 0);
}
} // namespace
