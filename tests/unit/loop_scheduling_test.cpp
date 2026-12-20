#include "loop_scheduling.hpp"
#include "test_dbus_daemon.hpp"
#include "test_directory.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <sched.h>
#include <string>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-server-core.h>

namespace {
using namespace std::chrono_literals;
using seaside::CpuSource;
using seaside::LoopScheduling;
using seaside::RtkitClient;
using seaside::SchedulingOps;

std::string limit_text(const rlimit &limit) {
    const auto text = [](rlim_t value) {
        return value == RLIM_INFINITY ? std::string("inf") : std::to_string(value);
    };
    return "limit " + text(limit.rlim_cur) + "/" + text(limit.rlim_max);
}

// Fake operations record their order and fail on request. Function pointers
// cannot capture, so the fakes share this state.
struct Fake {
    std::vector<std::string> calls;
    int guard = 0, set_limit = 0, direct = EPERM, connect = 0;
    int max_error = 0, realtime_error = 0;
    std::int64_t max_us = 200'000;
    rlimit limit{RLIM_INFINITY, RLIM_INFINITY};
    // The loop thread's policy; a successful request sets it unless told not to.
    std::atomic<int> policy{SCHED_OTHER};
    bool rtkit_applies = true;
    pid_t rtkit_thread = 0;
    int rtkit_priority = 0;
    std::atomic<pid_t> demoted{0};
};
Fake fake;

// Answers from the loop, never inside the call, as the real client does.
class FakeRtkitClient final : public RtkitClient {
  public:
    explicit FakeRtkitClient(wl_event_loop *loop) : loop_(loop) {}
    ~FakeRtkitClient() override {
        if (idle_) {
            wl_event_source_remove(idle_);
        }
    }
    void rttime_max(Done done) override {
        fake.calls.emplace_back("rttime_max");
        answer(std::move(done), fake.max_error, fake.max_us);
    }
    void make_realtime(pid_t thread, int priority, Done done) override {
        fake.calls.emplace_back("make_realtime");
        fake.rtkit_thread = thread;
        fake.rtkit_priority = priority;
        if (fake.realtime_error == 0 && fake.rtkit_applies) {
            fake.policy = SCHED_RR;
        }
        answer(std::move(done), fake.realtime_error, 0);
    }

  private:
    void answer(Done done, int error, std::int64_t value) {
        pending_ = [done = std::move(done), error, value] { done(error, value); };
        idle_ = wl_event_loop_add_idle(
            loop_,
            [](void *data) {
                auto *self = static_cast<FakeRtkitClient *>(data);
                self->idle_ = nullptr;
                auto run = std::move(self->pending_);
                run();
            },
            this);
    }

    wl_event_loop *loop_;
    wl_event_source *idle_ = nullptr;
    std::function<void()> pending_;
};

constexpr SchedulingOps fake_ops{
    .install_guard =
        [](void (*)(int)) {
            fake.calls.emplace_back("guard");
            return fake.guard;
        },
    .restore_guard = [] { fake.calls.emplace_back("restore"); },
    .get_rttime =
        [](rlimit *limit) {
            *limit = fake.limit;
            return 0;
        },
    .set_rttime =
        [](const rlimit &limit) {
            fake.calls.emplace_back(limit_text(limit));
            if (fake.set_limit == 0) {
                fake.limit = limit;
            }
            return fake.set_limit;
        },
    .raise_direct =
        [](int priority) {
            fake.calls.emplace_back("direct " + std::to_string(priority));
            if (fake.direct == 0) {
                fake.policy = SCHED_RR;
            }
            return fake.direct;
        },
    .connect_rtkit =
        [](wl_event_loop *loop, std::chrono::milliseconds, std::unique_ptr<RtkitClient> *client) {
            fake.calls.emplace_back("connect");
            if (fake.connect == 0) {
                *client = std::make_unique<FakeRtkitClient>(loop);
            }
            return fake.connect;
        },
    .thread_policy =
        [](pid_t, int *policy, int *priority) {
            *policy = fake.policy.load();
            *priority = *policy == SCHED_RR ? 1 : 0;
            return 0;
        },
    .demote =
        [](pid_t thread) {
            fake.demoted = thread;
            fake.policy = SCHED_OTHER;
            return 0;
        },
};

using Loop = std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)>;

bool run_until(wl_event_loop *loop, const std::function<bool()> &done,
               std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        wl_event_loop_dispatch(loop, 10);
    }
    return done();
}

// Whether this process may take real-time scheduling without rtkit, checked on
// a throwaway thread so the test process keeps its policy.
bool direct_realtime_allowed() {
    bool allowed = false;
    std::thread([&] {
        const sched_param param{.sched_priority = 1};
        allowed = sched_setscheduler(0, SCHED_RR | SCHED_RESET_ON_FORK, &param) == 0;
    }).join();
    return allowed;
}

class LoopSchedulingTest : public testing::Test {
  protected:
    Loop loop{wl_event_loop_create(), wl_event_loop_destroy};
    std::optional<LoopScheduling> outcome;

    void SetUp() override {
        RecordProperty("part", "3");
        RecordProperty("requirement", "plan-1-4-realtime-loop");
        ASSERT_TRUE(loop);
        fake.calls.clear();
        fake.guard = fake.set_limit = fake.connect = 0;
        fake.max_error = fake.realtime_error = 0;
        fake.direct = EPERM;
        fake.max_us = 200'000;
        fake.limit = {RLIM_INFINITY, RLIM_INFINITY};
        fake.policy = SCHED_OTHER;
        fake.rtkit_applies = true;
        fake.rtkit_thread = 0;
        fake.rtkit_priority = 0;
        fake.demoted = 0;
    }

    seaside::LoopSchedulingHandle start(const SchedulingOps &ops = fake_ops,
                                        std::chrono::milliseconds deadline = 1s) {
        return seaside::start_loop_scheduling(
            loop.get(), [this](const LoopScheduling &status) { outcome = status; }, ops, deadline);
    }

    LoopScheduling settle(const SchedulingOps &ops = fake_ops) {
        auto request = start(ops);
        EXPECT_TRUE(run_until(loop.get(), [this] { return outcome.has_value(); }));
        return outcome.value_or(LoopScheduling{});
    }
};

TEST_F(LoopSchedulingTest, DirectPathLowersOnlyTheSoftLimit) {
    fake.direct = 0;
    auto request = start();
    // Settled before start returns: nothing waits on the loop.
    ASSERT_TRUE(outcome);
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit 150000/inf", "direct 1"}));
    EXPECT_EQ(fake.limit.rlim_max, RLIM_INFINITY);
    EXPECT_EQ(outcome->source, CpuSource::direct);
    EXPECT_EQ(outcome->policy, SCHED_RR);
    EXPECT_EQ(outcome->priority, 1);
    EXPECT_FALSE(outcome->revoked);
    EXPECT_EQ(outcome->direct_error, 0);
    EXPECT_EQ(outcome->rtkit_error, 0);
}

TEST_F(LoopSchedulingTest, DirectPathKeepsALowerExistingLimit) {
    fake.direct = 0;
    fake.limit = {50'000, 400'000};
    const auto result = settle();
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit 50000/400000", "direct 1"}));
    EXPECT_EQ(result.source, CpuSource::direct);
}

TEST_F(LoopSchedulingTest, RtkitRunsOnTheLoopAndLowersTheHardLimitFirst) {
    auto request = start();
    ASSERT_FALSE(outcome);
    EXPECT_EQ(seaside::loop_scheduling_status().source, CpuSource::pending);
    ASSERT_TRUE(run_until(loop.get(), [this] { return outcome.has_value(); }));
    EXPECT_EQ(fake.calls,
              (std::vector<std::string>{"guard", "limit 150000/inf", "direct 1", "connect",
                                        "rttime_max", "limit 150000/200000", "make_realtime"}));
    EXPECT_EQ(fake.rtkit_thread, gettid());
    EXPECT_EQ(fake.rtkit_priority, 1);
    EXPECT_EQ(outcome->source, CpuSource::rtkit);
    EXPECT_EQ(outcome->policy, SCHED_RR);
    EXPECT_EQ(outcome->direct_error, EPERM);
    EXPECT_EQ(outcome->rtkit_error, 0);
}

TEST_F(LoopSchedulingTest, RtkitMaximumSetsTheHardLimit) {
    fake.max_us = 100'000;
    const auto result = settle();
    EXPECT_EQ(fake.calls.at(5), "limit 75000/100000");
    EXPECT_EQ(result.source, CpuSource::rtkit);
}

TEST_F(LoopSchedulingTest, UnreachableRtkitRestoresTheLimitAndSignal) {
    fake.connect = ENOENT;
    const auto result = settle();
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit 150000/inf", "direct 1",
                                                    "connect", "limit inf/inf", "restore"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.rtkit_error, ENOENT);
    EXPECT_EQ(fake.limit.rlim_max, RLIM_INFINITY);
}

TEST_F(LoopSchedulingTest, AbsentRtkitServiceLeavesTheHardLimitAlone) {
    fake.max_error = EHOSTUNREACH;
    const auto result = settle();
    EXPECT_EQ(fake.calls,
              (std::vector<std::string>{"guard", "limit 150000/inf", "direct 1", "connect",
                                        "rttime_max", "limit inf/inf", "restore"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.rtkit_error, EHOSTUNREACH);
}

TEST_F(LoopSchedulingTest, RefusalRestoresTheSoftLimitUnderTheLoweredHardOne) {
    fake.realtime_error = EACCES;
    const auto result = settle();
    EXPECT_EQ(fake.calls,
              (std::vector<std::string>{"guard", "limit 150000/inf", "direct 1", "connect",
                                        "rttime_max", "limit 150000/200000", "make_realtime",
                                        "limit 200000/200000", "restore"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.policy, SCHED_OTHER);
    EXPECT_EQ(result.rtkit_error, EACCES);
    const auto text = seaside::describe(result);
    EXPECT_NE(text.find("other priority 0 source none"), std::string::npos) << text;
    EXPECT_NE(text.find("rtkit: "), std::string::npos) << text;
}

TEST_F(LoopSchedulingTest, RtkitSuccessIsCheckedAgainstTheThreadsPolicy) {
    fake.rtkit_applies = false;
    const auto result = settle();
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.rtkit_error, EPERM);
    EXPECT_EQ(fake.calls.back(), "restore");
}

TEST_F(LoopSchedulingTest, TimeoutKeepsTheGuardAndReportsALateAnswer) {
    fake.realtime_error = ETIMEDOUT;
    const auto result = settle();
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.rtkit_error, ETIMEDOUT);
    EXPECT_EQ(fake.calls.back(), "make_realtime");
    // rtkit acts on the request after all.
    fake.policy = SCHED_RR;
    const auto late = seaside::loop_scheduling_status();
    EXPECT_EQ(late.source, CpuSource::rtkit_late);
    EXPECT_STREQ(seaside::cpu_source_name(late.source), "rtkit (late)");
}

TEST_F(LoopSchedulingTest, NoPolicyIsRaisedWithoutTheGuard) {
    fake.direct = 0;
    fake.guard = EINVAL;
    auto result = settle();
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.guard_error, EINVAL);

    fake.calls.clear();
    outcome.reset();
    fake.guard = 0;
    fake.set_limit = EPERM;
    result = settle();
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit 150000/inf", "restore"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.policy, SCHED_OTHER);
    EXPECT_EQ(result.guard_error, EPERM);

    fake.calls.clear();
    outcome.reset();
    fake.set_limit = 0;
    fake.limit = {10'000, 10'000};
    result = settle();
    EXPECT_TRUE(fake.calls.empty());
    EXPECT_EQ(result.guard_error, ERANGE);
}

TEST_F(LoopSchedulingTest, CpuTimeSignalOnAnotherThreadDemotesTheLoopThread) {
    fake.direct = 0;
    // The real handler is installed; the fake operations stand in for the
    // scheduler, which an unprivileged test cannot raise.
    SchedulingOps ops = fake_ops;
    ops.install_guard = seaside::system_scheduling_ops().install_guard;
    ops.restore_guard = seaside::system_scheduling_ops().restore_guard;
    pid_t loop_tid = 0;
    std::thread([&] {
        loop_tid = gettid();
        const Loop private_loop(wl_event_loop_create(), wl_event_loop_destroy);
        std::optional<CpuSource> source;
        auto request = seaside::start_loop_scheduling(
            private_loop.get(), [&](const LoopScheduling &status) { source = status.source; }, ops);
        EXPECT_EQ(source, CpuSource::direct);
    }).join();
    ASSERT_NE(loop_tid, gettid());
    timespec before{};
    clock_gettime(CLOCK_MONOTONIC, &before);
    // The kernel picks the receiving thread; deliver it to this one.
    ASSERT_EQ(syscall(SYS_tgkill, getpid(), gettid(), SIGXCPU), 0);
    EXPECT_EQ(fake.demoted.load(), loop_tid);
    const auto status = seaside::loop_scheduling_status();
    EXPECT_TRUE(status.revoked);
    EXPECT_EQ(status.revocations, 1u);
    EXPECT_GE(status.last_revocation_ns, std::int64_t{before.tv_sec} * 1'000'000'000);
    EXPECT_EQ(status.policy, SCHED_OTHER);
    EXPECT_EQ(status.source, CpuSource::direct);
    EXPECT_NE(seaside::describe(status).find("revoked 1 times"), std::string::npos);
    seaside::system_scheduling_ops().restore_guard();
}

TEST_F(LoopSchedulingTest, CpuTimeSignalWithoutRealtimeChangesNothing) {
    fake.direct = 0;
    SchedulingOps ops = fake_ops;
    ops.install_guard = seaside::system_scheduling_ops().install_guard;
    ops.restore_guard = seaside::system_scheduling_ops().restore_guard;
    EXPECT_EQ(settle(ops).source, CpuSource::direct);
    fake.policy = SCHED_OTHER;
    ASSERT_EQ(syscall(SYS_tgkill, getpid(), gettid(), SIGXCPU), 0);
    EXPECT_EQ(fake.demoted.load(), 0);
    EXPECT_FALSE(seaside::loop_scheduling_status().revoked);
    EXPECT_EQ(seaside::loop_scheduling_status().revocations, 0u);
    seaside::system_scheduling_ops().restore_guard();
}

TEST_F(LoopSchedulingTest, LimitsNeverRaiseAnExistingHardLimit) {
    const auto direct = seaside::direct_rttime_limit({RLIM_INFINITY, RLIM_INFINITY});
    ASSERT_TRUE(direct);
    EXPECT_EQ(direct->rlim_cur, 150'000u);
    EXPECT_EQ(direct->rlim_max, RLIM_INFINITY);
    const auto direct_low = seaside::direct_rttime_limit({RLIM_INFINITY, 100'000});
    ASSERT_TRUE(direct_low);
    EXPECT_EQ(direct_low->rlim_cur, 75'000u);
    EXPECT_EQ(direct_low->rlim_max, 100'000u);
    EXPECT_FALSE(seaside::direct_rttime_limit({0, 10'000}));

    const auto rtkit = seaside::rtkit_rttime_limit({RLIM_INFINITY, RLIM_INFINITY}, 200'000);
    ASSERT_TRUE(rtkit);
    EXPECT_EQ(rtkit->rlim_cur, 150'000u);
    EXPECT_EQ(rtkit->rlim_max, 200'000u);
    const auto rtkit_low = seaside::rtkit_rttime_limit({RLIM_INFINITY, 100'000}, 200'000);
    ASSERT_TRUE(rtkit_low);
    EXPECT_EQ(rtkit_low->rlim_max, 100'000u);
    EXPECT_FALSE(seaside::rtkit_rttime_limit({RLIM_INFINITY, RLIM_INFINITY}, 0));
}

TEST_F(LoopSchedulingTest, SystemFallbackRestoresTheLimitAndSignalDisposition) {
    if (direct_realtime_allowed()) {
        GTEST_SKIP() << "This process may take real-time scheduling directly";
    }
    // No system bus is reachable at this address, so rtkit fails at once.
    const auto *previous = std::getenv("DBUS_SYSTEM_BUS_ADDRESS");
    const std::optional<std::string> saved =
        previous ? std::optional<std::string>(previous) : std::nullopt;
    seaside::test::Directory directory;
    const auto address = "unix:path=" + (directory.path() / "missing").string();
    ASSERT_EQ(setenv("DBUS_SYSTEM_BUS_ADDRESS", address.c_str(), 1), 0);
    rlimit limit_before{};
    ASSERT_EQ(getrlimit(RLIMIT_RTTIME, &limit_before), 0);
    struct sigaction action_before{};
    ASSERT_EQ(sigaction(SIGXCPU, nullptr, &action_before), 0);
    const auto result = seaside::configure_loop_scheduling();
    if (saved) {
        setenv("DBUS_SYSTEM_BUS_ADDRESS", saved->c_str(), 1);
    } else {
        unsetenv("DBUS_SYSTEM_BUS_ADDRESS");
    }
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.policy, SCHED_OTHER);
    EXPECT_EQ(result.guard_error, 0);
    EXPECT_EQ(result.direct_error, EPERM);
    EXPECT_NE(result.rtkit_error, 0);
    rlimit limit_after{};
    ASSERT_EQ(getrlimit(RLIMIT_RTTIME, &limit_after), 0);
    EXPECT_EQ(limit_after.rlim_cur, limit_before.rlim_cur);
    EXPECT_EQ(limit_after.rlim_max, limit_before.rlim_max);
    struct sigaction action_after{};
    ASSERT_EQ(sigaction(SIGXCPU, nullptr, &action_after), 0);
    EXPECT_EQ(action_after.sa_handler, action_before.sa_handler);
}

// SCHED_RESET_ON_FORK is only observable once real-time scheduling is held.
// Run under `prlimit --rtprio=1` to exercise it without rtkit.
TEST_F(LoopSchedulingTest, DirectPathKeepsTheHardLimitAndChildrenRunAtNormalPriority) {
    if (!direct_realtime_allowed()) {
        GTEST_SKIP() << "Real-time scheduling is not permitted; run under prlimit --rtprio=1";
    }
    rlimit before{};
    ASSERT_EQ(getrlimit(RLIMIT_RTTIME, &before), 0);
    std::optional<LoopScheduling> result;
    int thread_policy = -1;
    int child_policy = -1;
    std::thread([&] {
        result = seaside::configure_loop_scheduling();
        std::thread([&] { thread_policy = sched_getscheduler(0); }).join();
        const pid_t child = fork();
        if (child == 0) {
            _exit(sched_getscheduler(0) == SCHED_OTHER ? 0 : 1);
        }
        int status = 0;
        if (child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status)) {
            child_policy = WEXITSTATUS(status) == 0 ? SCHED_OTHER : SCHED_RR;
        }
        // Leave the process's scheduling as it was for the next test.
        const sched_param param{.sched_priority = 0};
        sched_setscheduler(0, SCHED_OTHER | SCHED_RESET_ON_FORK, &param);
    }).join();
    ASSERT_TRUE(result);
    ASSERT_EQ(result->source, CpuSource::direct) << seaside::describe(*result);
    EXPECT_EQ(result->policy, SCHED_RR);
    EXPECT_EQ(result->priority, 1);
    EXPECT_EQ(thread_policy, SCHED_OTHER);
    EXPECT_EQ(child_policy, SCHED_OTHER);
    rlimit after{};
    ASSERT_EQ(getrlimit(RLIMIT_RTTIME, &after), 0);
    EXPECT_EQ(after.rlim_max, before.rlim_max);
}

// A fake rtkit on a private bus checks the exchange on the wire.
enum class Answer { success, refuse, late };

class FakeRtkitService {
  public:
    FakeRtkitService(const std::string &address, Answer answer) : answer_(answer) {
        thread_ = std::thread([this, address] { serve(address); });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!ready_ && !failed_ && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
    }
    ~FakeRtkitService() {
        stop_ = true;
        thread_.join();
    }
    FakeRtkitService(const FakeRtkitService &) = delete;
    FakeRtkitService &operator=(const FakeRtkitService &) = delete;
    bool ready() const { return ready_; }
    std::uint64_t thread() const { return thread_id_; }
    std::uint32_t priority() const { return priority_; }

  private:
    static int call(sd_bus_message *message, void *data, sd_bus_error *) {
        auto *self = static_cast<FakeRtkitService *>(data);
        std::uint64_t thread = 0;
        std::uint32_t priority = 0;
        if (sd_bus_message_read(message, "tu", &thread, &priority) < 0) {
            return -EINVAL;
        }
        self->thread_id_ = thread;
        self->priority_ = priority;
        switch (self->answer_) {
        case Answer::refuse:
            return sd_bus_reply_method_errorf(message, SD_BUS_ERROR_ACCESS_DENIED, "not allowed");
        case Answer::late:
            fake.policy = SCHED_RR;
            std::this_thread::sleep_for(400ms);
            return sd_bus_reply_method_return(message, "");
        case Answer::success:
            fake.policy = SCHED_RR;
            return sd_bus_reply_method_return(message, "");
        }
        return -EINVAL;
    }

    static int maximum(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply,
                       void *, sd_bus_error *) {
        return sd_bus_message_append(reply, "x", std::int64_t{180'000});
    }

    void serve(const std::string &address) {
        static const sd_bus_vtable table[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_PROPERTY("RTTimeUSecMax", "x", maximum, 0, SD_BUS_VTABLE_PROPERTY_CONST),
            SD_BUS_METHOD("MakeThreadRealtime", "tu", "", call, 0),
            SD_BUS_VTABLE_END,
        };
        sd_bus *bus = nullptr;
        if (sd_bus_new(&bus) < 0 || sd_bus_set_address(bus, address.c_str()) < 0 ||
            sd_bus_set_bus_client(bus, 1) < 0 || sd_bus_start(bus) < 0 ||
            sd_bus_add_object_vtable(bus, nullptr, "/org/freedesktop/RealtimeKit1",
                                     "org.freedesktop.RealtimeKit1", table, this) < 0 ||
            sd_bus_request_name(bus, "org.freedesktop.RealtimeKit1", 0) < 0) {
            sd_bus_close_unref(bus);
            failed_ = true;
            return;
        }
        ready_ = true;
        while (!stop_) {
            if (sd_bus_process(bus, nullptr) == 0) {
                sd_bus_wait(bus, 10'000);
            }
        }
        sd_bus_close_unref(bus);
    }

    Answer answer_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> thread_id_{0};
    std::atomic<std::uint32_t> priority_{0};
    std::thread thread_;
};

class RtkitBusTest : public LoopSchedulingTest {
  protected:
    seaside::test::Directory directory;
    std::string address = "unix:path=" + (directory.path() / "bus").string();
    std::optional<std::string> saved;
    // Everything but the bus client is a fake.
    SchedulingOps ops = [] {
        SchedulingOps result = fake_ops;
        result.connect_rtkit = seaside::system_scheduling_ops().connect_rtkit;
        return result;
    }();

    void SetUp() override {
        LoopSchedulingTest::SetUp();
        if (const auto *previous = std::getenv("DBUS_SYSTEM_BUS_ADDRESS")) {
            saved = previous;
        }
        ASSERT_EQ(setenv("DBUS_SYSTEM_BUS_ADDRESS", address.c_str(), 1), 0);
    }
    void TearDown() override {
        if (saved) {
            setenv("DBUS_SYSTEM_BUS_ADDRESS", saved->c_str(), 1);
        } else {
            unsetenv("DBUS_SYSTEM_BUS_ADDRESS");
        }
    }
};

TEST_F(RtkitBusTest, SuccessfulAnswerUsesRtkitsMaximumAndNamesTheThread) {
    seaside::test::PrivateDaemon daemon{address};
    FakeRtkitService rtkit(address, Answer::success);
    ASSERT_TRUE(rtkit.ready());
    const auto result = settle(ops);
    EXPECT_EQ(result.source, CpuSource::rtkit) << seaside::describe(result);
    EXPECT_EQ(result.rtkit_error, 0);
    EXPECT_EQ(fake.limit.rlim_cur, 135'000u);
    EXPECT_EQ(fake.limit.rlim_max, 180'000u);
    EXPECT_EQ(rtkit.thread(), static_cast<std::uint64_t>(gettid()));
    EXPECT_EQ(rtkit.priority(), 1u);
}

TEST_F(RtkitBusTest, RefusalIsReportedAndUndone) {
    seaside::test::PrivateDaemon daemon{address};
    FakeRtkitService rtkit(address, Answer::refuse);
    ASSERT_TRUE(rtkit.ready());
    const auto result = settle(ops);
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.rtkit_error, EACCES);
    EXPECT_EQ(fake.calls.back(), "restore");
}

TEST_F(RtkitBusTest, AbsentServiceIsReportedAndUndone) {
    seaside::test::PrivateDaemon daemon{address};
    const auto result = settle(ops);
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_NE(result.rtkit_error, 0);
    EXPECT_EQ(fake.limit.rlim_max, RLIM_INFINITY);
    EXPECT_EQ(fake.calls.back(), "restore");
}

TEST_F(RtkitBusTest, LateAnswerTimesOutWithoutBlockingAndIsReportedTruthfully) {
    seaside::test::PrivateDaemon daemon{address};
    FakeRtkitService rtkit(address, Answer::late);
    ASSERT_TRUE(rtkit.ready());
    const auto started = std::chrono::steady_clock::now();
    auto request = start(ops, 200ms);
    // The loop is free while the request is pending.
    EXPECT_LT(std::chrono::steady_clock::now() - started, 100ms);
    ASSERT_TRUE(run_until(loop.get(), [this] { return outcome.has_value(); }));
    EXPECT_LT(std::chrono::steady_clock::now() - started, 390ms);
    EXPECT_EQ(outcome->rtkit_error, ETIMEDOUT);
    // A late answer stays possible, so the guard is kept.
    EXPECT_NE(fake.calls.back(), "restore");
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(seaside::loop_scheduling_status().source, CpuSource::rtkit_late);
}

TEST_F(RtkitBusTest, SilentBusCannotHoldTheHandshakePastTheDeadline) {
    // A socket that accepts connections and never answers the handshake.
    const auto path = directory.path() / "bus";
    const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(listener, 0);
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    const auto text = path.string();
    ASSERT_LT(text.size(), sizeof(name.sun_path));
    text.copy(name.sun_path, text.size());
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr *>(&name), sizeof(name)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    const auto started = std::chrono::steady_clock::now();
    auto request = start(ops, 200ms);
    ASSERT_TRUE(run_until(loop.get(), [this] { return outcome.has_value(); }));
    EXPECT_LT(std::chrono::steady_clock::now() - started, 900ms);
    EXPECT_EQ(outcome->rtkit_error, ETIMEDOUT);
    request.reset();
    close(listener);
}
} // namespace
