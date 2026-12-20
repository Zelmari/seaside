#include "loop_scheduling.hpp"
#include "test_dbus_daemon.hpp"
#include "test_directory.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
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

namespace {
using namespace std::chrono_literals;
using seaside::CpuSource;
using seaside::SchedulingOps;

// Fake operations record their order and fail on request. Function pointers
// cannot capture, so the fakes share this state.
struct Fake {
    std::vector<std::string> calls;
    int guard = 0, limit = 0, direct = EPERM, rtkit = EPERM;
    // The policy the loop thread reports; rtkit success sets it unless told not to.
    std::atomic<int> policy{SCHED_OTHER};
    bool rtkit_applies = true;
    pid_t rtkit_thread = 0;
    int rtkit_priority = 0;
    std::chrono::milliseconds rtkit_timeout{};
    void (*handler)(int) = nullptr;
    std::atomic<pid_t> demoted{0};
};
Fake fake;

constexpr SchedulingOps fake_ops{
    .install_guard =
        [](void (*handler)(int)) {
            fake.calls.emplace_back("guard");
            fake.handler = handler;
            return fake.guard;
        },
    .limit_rttime =
        [] {
            fake.calls.emplace_back("limit");
            return fake.limit;
        },
    .raise_direct =
        [](int priority) {
            fake.calls.emplace_back("direct " + std::to_string(priority));
            if (fake.direct == 0) {
                fake.policy = SCHED_RR;
            }
            return fake.direct;
        },
    .raise_rtkit =
        [](pid_t thread, int priority, std::chrono::milliseconds timeout) {
            fake.calls.emplace_back("rtkit");
            fake.rtkit_thread = thread;
            fake.rtkit_priority = priority;
            fake.rtkit_timeout = timeout;
            if (fake.rtkit == 0 && fake.rtkit_applies) {
                fake.policy = SCHED_RR;
            }
            return fake.rtkit;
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
    void SetUp() override {
        RecordProperty("part", "3");
        RecordProperty("requirement", "plan-1-4-realtime-loop");
        fake.calls.clear();
        fake.guard = fake.limit = 0;
        fake.direct = fake.rtkit = EPERM;
        fake.policy = SCHED_OTHER;
        fake.rtkit_applies = true;
        fake.rtkit_thread = 0;
        fake.rtkit_priority = 0;
        fake.rtkit_timeout = {};
        fake.handler = nullptr;
        fake.demoted = 0;
    }
};

TEST_F(LoopSchedulingTest, DirectCallComesFirstAfterTheGuardAndLimit) {
    fake.direct = 0;
    const auto result = seaside::configure_loop_scheduling(fake_ops);
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit", "direct 1"}));
    EXPECT_EQ(result.source, CpuSource::direct);
    EXPECT_EQ(result.policy, SCHED_RR);
    EXPECT_EQ(result.priority, 1);
    EXPECT_FALSE(result.revoked);
    EXPECT_EQ(result.direct_error, 0);
    EXPECT_EQ(result.rtkit_error, 0);
}

TEST_F(LoopSchedulingTest, RtkitIsAskedForThisThreadWhenTheDirectCallIsRefused) {
    fake.rtkit = 0;
    const auto result = seaside::configure_loop_scheduling(fake_ops);
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit", "direct 1", "rtkit"}));
    EXPECT_EQ(fake.rtkit_thread, gettid());
    EXPECT_EQ(fake.rtkit_priority, 1);
    EXPECT_EQ(fake.rtkit_timeout, 1000ms);
    EXPECT_EQ(result.source, CpuSource::rtkit);
    EXPECT_EQ(result.policy, SCHED_RR);
    EXPECT_EQ(result.direct_error, EPERM);
    EXPECT_EQ(result.rtkit_error, 0);
}

TEST_F(LoopSchedulingTest, RtkitSuccessIsCheckedAgainstTheThreadsPolicy) {
    fake.rtkit = 0;
    fake.rtkit_applies = false;
    const auto result = seaside::configure_loop_scheduling(fake_ops);
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.policy, SCHED_OTHER);
    EXPECT_EQ(result.rtkit_error, EPERM);
}

TEST_F(LoopSchedulingTest, BothRefusalsLeaveTheThreadAtNormalPriority) {
    fake.rtkit = ETIMEDOUT;
    const auto result = seaside::configure_loop_scheduling(fake_ops);
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.policy, SCHED_OTHER);
    EXPECT_EQ(result.priority, 0);
    EXPECT_EQ(result.direct_error, EPERM);
    EXPECT_EQ(result.rtkit_error, ETIMEDOUT);
    const auto text = seaside::describe(result);
    EXPECT_NE(text.find("other priority 0 source none"), std::string::npos) << text;
    EXPECT_NE(text.find("rtkit: "), std::string::npos) << text;
}

TEST_F(LoopSchedulingTest, NoPolicyIsRaisedWithoutTheGuard) {
    fake.direct = 0;
    fake.guard = EINVAL;
    auto result = seaside::configure_loop_scheduling(fake_ops);
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.guard_error, EINVAL);

    fake.calls.clear();
    fake.guard = 0;
    fake.limit = EPERM;
    result = seaside::configure_loop_scheduling(fake_ops);
    EXPECT_EQ(fake.calls, (std::vector<std::string>{"guard", "limit"}));
    EXPECT_EQ(result.source, CpuSource::none);
    EXPECT_EQ(result.policy, SCHED_OTHER);
    EXPECT_EQ(result.guard_error, EPERM);
}

TEST_F(LoopSchedulingTest, CpuTimeSignalOnAnotherThreadDemotesTheLoopThread) {
    fake.direct = 0;
    // The real handler is installed; the fake operations stand in for the
    // scheduler, which an unprivileged test cannot raise.
    SchedulingOps ops = fake_ops;
    ops.install_guard = seaside::system_scheduling_ops().install_guard;
    pid_t loop = 0;
    std::thread([&] {
        loop = gettid();
        EXPECT_EQ(seaside::configure_loop_scheduling(ops).source, CpuSource::direct);
    }).join();
    ASSERT_NE(loop, gettid());
    // The kernel picks the receiving thread; deliver it to this one.
    ASSERT_EQ(syscall(SYS_tgkill, getpid(), gettid(), SIGXCPU), 0);
    EXPECT_EQ(fake.demoted.load(), loop);
    const auto status = seaside::loop_scheduling_status();
    EXPECT_TRUE(status.revoked);
    EXPECT_EQ(status.policy, SCHED_OTHER);
    EXPECT_EQ(status.source, CpuSource::direct);
    EXPECT_NE(seaside::describe(status).find("revoked"), std::string::npos);
}

TEST_F(LoopSchedulingTest, CpuTimeSignalWithoutRealtimeChangesNothing) {
    SchedulingOps ops = fake_ops;
    ops.install_guard = seaside::system_scheduling_ops().install_guard;
    fake.rtkit = ENOENT;
    EXPECT_EQ(seaside::configure_loop_scheduling(ops).source, CpuSource::none);
    ASSERT_EQ(syscall(SYS_tgkill, getpid(), gettid(), SIGXCPU), 0);
    EXPECT_EQ(fake.demoted.load(), 0);
    EXPECT_FALSE(seaside::loop_scheduling_status().revoked);
}

TEST_F(LoopSchedulingTest, CpuTimeLimitStaysBelowAnyExistingHardLimit) {
    const auto unlimited = seaside::loop_rttime_limit({RLIM_INFINITY, RLIM_INFINITY});
    ASSERT_TRUE(unlimited);
    EXPECT_EQ(unlimited->rlim_cur, 150'000u);
    EXPECT_EQ(unlimited->rlim_max, 200'000u);
    const auto lower = seaside::loop_rttime_limit({RLIM_INFINITY, 100'000});
    ASSERT_TRUE(lower);
    EXPECT_EQ(lower->rlim_cur, 75'000u);
    EXPECT_EQ(lower->rlim_max, 100'000u);
    EXPECT_FALSE(seaside::loop_rttime_limit({0, 10'000}));
}

TEST_F(LoopSchedulingTest, SystemPathFailsSoftlyAndLeavesALimitBehind) {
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
    rlimit limit{};
    ASSERT_EQ(getrlimit(RLIMIT_RTTIME, &limit), 0);
    EXPECT_LE(limit.rlim_cur, 150'000u);
    EXPECT_LE(limit.rlim_max, 200'000u);
}

// SCHED_RESET_ON_FORK is only observable once real-time scheduling is held.
// Run under `prlimit --rtprio=1` to exercise it without rtkit.
TEST_F(LoopSchedulingTest, ThreadsAndChildrenCreatedAfterwardsRunAtNormalPriority) {
    if (!direct_realtime_allowed()) {
        GTEST_SKIP() << "Real-time scheduling is not permitted; run under prlimit --rtprio=1";
    }
    std::optional<seaside::LoopScheduling> result;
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
}

// A fake rtkit on a private bus checks the request on the wire.
class FakeRtkit {
  public:
    explicit FakeRtkit(const std::string &address, bool answer) : answer_(answer) {
        thread_ = std::thread([this, address] { serve(address); });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!ready_ && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
    }
    ~FakeRtkit() {
        stop_ = true;
        thread_.join();
    }
    FakeRtkit(const FakeRtkit &) = delete;
    FakeRtkit &operator=(const FakeRtkit &) = delete;
    bool ready() const { return ready_; }
    std::uint64_t thread() const { return thread_id_; }
    std::uint32_t priority() const { return priority_; }

  private:
    static int call(sd_bus_message *message, void *data, sd_bus_error *) {
        auto *self = static_cast<FakeRtkit *>(data);
        std::uint64_t thread = 0;
        std::uint32_t priority = 0;
        if (sd_bus_message_read(message, "tu", &thread, &priority) < 0) {
            return -EINVAL;
        }
        self->thread_id_ = thread;
        self->priority_ = priority;
        if (!self->answer_) {
            return 1;
        }
        return sd_bus_reply_method_errorf(message, SD_BUS_ERROR_ACCESS_DENIED, "not allowed");
    }

    void serve(const std::string &address) {
        static const sd_bus_vtable table[] = {
            SD_BUS_VTABLE_START(0),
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

    bool answer_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> thread_id_{0};
    std::atomic<std::uint32_t> priority_{0};
    std::thread thread_;
};

class RtkitCallTest : public LoopSchedulingTest {
  protected:
    seaside::test::Directory directory;
    std::string address = "unix:path=" + (directory.path() / "bus").string();
    std::optional<std::string> saved;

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

TEST_F(RtkitCallTest, RequestNamesTheThreadAndPriorityAndReportsRefusal) {
    seaside::test::PrivateDaemon daemon{address};
    FakeRtkit rtkit(address, true);
    ASSERT_TRUE(rtkit.ready());
    const auto raise = seaside::system_scheduling_ops().raise_rtkit;
    EXPECT_EQ(raise(gettid(), 1, 1000ms), EACCES);
    EXPECT_EQ(rtkit.thread(), static_cast<std::uint64_t>(gettid()));
    EXPECT_EQ(rtkit.priority(), 1u);
}

TEST_F(RtkitCallTest, SilentServiceCannotHoldTheCallPastItsDeadline) {
    seaside::test::PrivateDaemon daemon{address};
    FakeRtkit rtkit(address, false);
    ASSERT_TRUE(rtkit.ready());
    const auto raise = seaside::system_scheduling_ops().raise_rtkit;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(raise(gettid(), 1, 200ms), ETIMEDOUT);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_GE(elapsed, 150ms);
    EXPECT_LT(elapsed, 900ms);
}

TEST_F(RtkitCallTest, SilentBusCannotHoldTheHandshakePastTheDeadline) {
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
    const auto raise = seaside::system_scheduling_ops().raise_rtkit;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(raise(gettid(), 1, 200ms), ETIMEDOUT);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 900ms);
    close(listener);
}
} // namespace
