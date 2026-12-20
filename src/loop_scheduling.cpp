#include "loop_scheduling.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sched.h>
#include <sys/syscall.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

namespace seaside {
namespace {
using PolicyQuery = int (*)(pid_t, int *, int *);
using Demotion = int (*)(pid_t);

// Shared with the SIGXCPU handler, which may run on any thread.
std::atomic<pid_t> loop_thread{0};
std::atomic<PolicyQuery> guard_policy{nullptr};
std::atomic<Demotion> guard_demote{nullptr};
std::atomic<CpuSource> obtained{CpuSource::none};
std::atomic<bool> revoked{false};
static_assert(std::atomic<pid_t>::is_always_lock_free);
static_assert(std::atomic<PolicyQuery>::is_always_lock_free);
static_assert(std::atomic<Demotion>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

// A floor below which a real-time thread could be killed by an ordinary frame.
constexpr rlim_t rttime_minimum_us = 20'000;

bool realtime(int policy) noexcept {
    return policy == SCHED_RR || policy == SCHED_FIFO;
}

// RLIMIT_RTTIME delivers SIGXCPU to the process, so any thread may run this.
// It demotes the recorded loop thread, not the thread it runs on, and uses
// only atomics and raw system calls.
void on_rttime_exceeded(int) noexcept {
    const int saved = errno;
    const pid_t thread = loop_thread.load();
    const auto policy_of = guard_policy.load();
    const auto demote = guard_demote.load();
    int policy = SCHED_OTHER;
    int priority = 0;
    if (thread > 0 && policy_of && demote && policy_of(thread, &policy, &priority) == 0 &&
        realtime(policy) && demote(thread) == 0) {
        revoked.store(true);
    }
    errno = saved;
}

int install_guard(void (*handler)(int)) {
    struct sigaction action{};
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    return sigaction(SIGXCPU, &action, nullptr) == 0 ? 0 : errno;
}

int limit_rttime() {
    rlimit current{};
    if (getrlimit(RLIMIT_RTTIME, &current) != 0) {
        return errno;
    }
    const auto limit = loop_rttime_limit(current);
    if (!limit) {
        return ERANGE;
    }
    return setrlimit(RLIMIT_RTTIME, &*limit) == 0 ? 0 : errno;
}

int raise_direct(int priority) {
    const sched_param param{.sched_priority = priority};
    // On Linux, 0 names the calling thread rather than the whole process.
    return sched_setscheduler(0, SCHED_RR | SCHED_RESET_ON_FORK, &param) == 0 ? 0 : errno;
}

int thread_policy(pid_t thread, int *policy, int *priority) {
    // Raw system calls: this runs inside the SIGXCPU handler.
    const long result = syscall(SYS_sched_getscheduler, thread);
    sched_param param{};
    if (result < 0 || syscall(SYS_sched_getparam, thread, &param) != 0) {
        return errno;
    }
    *policy = static_cast<int>(result) & ~SCHED_RESET_ON_FORK;
    *priority = param.sched_priority;
    return 0;
}

int demote(pid_t thread) {
    // An unprivileged thread may leave real-time scheduling but may not clear
    // SCHED_RESET_ON_FORK, so the flag is kept.
    const sched_param param{.sched_priority = 0};
    return syscall(SYS_sched_setscheduler, thread, SCHED_OTHER | SCHED_RESET_ON_FORK, &param) == 0
               ? 0
               : errno;
}

using Bus = std::unique_ptr<sd_bus, decltype(&sd_bus_close_unref)>;

struct RtkitReply {
    bool done = false;
    int error = 0;
};

// A private system-bus connection driven to a fixed deadline: neither the
// connection handshake nor rtkit's authorization check can hold startup longer.
int raise_rtkit(pid_t thread, int priority, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    sd_bus *raw = nullptr;
    if (const int r = sd_bus_new(&raw); r < 0) {
        return -r;
    }
    Bus bus(raw, sd_bus_close_unref);
    const char *address = std::getenv("DBUS_SYSTEM_BUS_ADDRESS");
    const auto timeout_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(timeout).count());
    int r = sd_bus_set_address(raw, address && *address ? address
                                                        : "unix:path=/run/dbus/system_bus_socket");
    if (r >= 0) {
        r = sd_bus_set_bus_client(raw, 1);
    }
    if (r >= 0) {
        r = sd_bus_set_method_call_timeout(raw, timeout_us);
    }
    if (r >= 0) {
        r = sd_bus_start(raw);
    }
    RtkitReply reply;
    if (r >= 0) {
        r = sd_bus_call_method_async(
            raw, nullptr, "org.freedesktop.RealtimeKit1", "/org/freedesktop/RealtimeKit1",
            "org.freedesktop.RealtimeKit1", "MakeThreadRealtime",
            [](sd_bus_message *message, void *data, sd_bus_error *) {
                auto *result = static_cast<RtkitReply *>(data);
                result->done = true;
                if (sd_bus_message_is_method_error(message, nullptr)) {
                    const int error = sd_bus_message_get_errno(message);
                    result->error = error > 0 ? error : EPERM;
                }
                return 0;
            },
            &reply, "tu", static_cast<std::uint64_t>(thread), static_cast<std::uint32_t>(priority));
    }
    while (r >= 0 && !reply.done) {
        r = sd_bus_process(raw, nullptr);
        if (r != 0) {
            continue;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            return ETIMEDOUT;
        }
        r = sd_bus_wait(raw, static_cast<std::uint64_t>(remaining.count()));
        if (r == -EINTR) {
            r = 0;
        }
    }
    if (r < 0) {
        return -r;
    }
    return reply.error;
}

constexpr SchedulingOps system_ops{
    .install_guard = install_guard,
    .limit_rttime = limit_rttime,
    .raise_direct = raise_direct,
    .raise_rtkit = raise_rtkit,
    .thread_policy = thread_policy,
    .demote = demote,
};
} // namespace

const SchedulingOps &system_scheduling_ops() noexcept {
    return system_ops;
}

std::optional<rlimit> loop_rttime_limit(rlimit current) noexcept {
    const rlim_t hard = std::min(current.rlim_max, rttime_hard_us);
    if (hard < rttime_minimum_us) {
        return std::nullopt;
    }
    return rlimit{.rlim_cur = std::min(rttime_soft_us, hard / 4 * 3), .rlim_max = hard};
}

LoopScheduling configure_loop_scheduling(const SchedulingOps &ops) {
    const pid_t self = gettid();
    // The guard's inputs exist before the guard does, and the guard and limit
    // exist before the policy is raised.
    loop_thread.store(self);
    guard_policy.store(ops.thread_policy);
    guard_demote.store(ops.demote);
    revoked.store(false);
    obtained.store(CpuSource::none);
    LoopScheduling attempt;
    attempt.guard_error = ops.install_guard(on_rttime_exceeded);
    if (attempt.guard_error == 0) {
        attempt.guard_error = ops.limit_rttime();
    }
    if (attempt.guard_error == 0) {
        attempt.direct_error = ops.raise_direct(loop_rt_priority);
        if (attempt.direct_error == 0) {
            obtained.store(CpuSource::direct);
        } else {
            attempt.rtkit_error = ops.raise_rtkit(self, loop_rt_priority, rtkit_timeout);
            int policy = SCHED_OTHER;
            int priority = 0;
            if (attempt.rtkit_error == 0 &&
                (ops.thread_policy(self, &policy, &priority) != 0 || !realtime(policy))) {
                attempt.rtkit_error = EPERM;
            }
            if (attempt.rtkit_error == 0) {
                obtained.store(CpuSource::rtkit);
            }
        }
    }
    auto status = loop_scheduling_status();
    status.guard_error = attempt.guard_error;
    status.direct_error = attempt.direct_error;
    status.rtkit_error = attempt.rtkit_error;
    return status;
}

LoopScheduling loop_scheduling_status() noexcept {
    LoopScheduling status;
    const pid_t recorded = loop_thread.load();
    const pid_t thread = recorded > 0 ? recorded : gettid();
    const auto query = guard_policy.load();
    if ((query ? query : thread_policy)(thread, &status.policy, &status.priority) != 0) {
        status.policy = SCHED_OTHER;
        status.priority = 0;
    }
    status.source = obtained.load();
    status.revoked = revoked.load();
    return status;
}

const char *cpu_policy_name(int policy) noexcept {
    switch (policy) {
    case SCHED_OTHER:
        return "other";
    case SCHED_FIFO:
        return "fifo";
    case SCHED_RR:
        return "rr";
    case SCHED_BATCH:
        return "batch";
    case SCHED_IDLE:
        return "idle";
    default:
        return "unknown";
    }
}

const char *cpu_source_name(CpuSource source) noexcept {
    switch (source) {
    case CpuSource::direct:
        return "direct";
    case CpuSource::rtkit:
        return "rtkit";
    case CpuSource::none:
        break;
    }
    return "none";
}

std::string describe(const LoopScheduling &scheduling) {
    std::string text = "loop scheduling ";
    text += cpu_policy_name(scheduling.policy);
    text += " priority " + std::to_string(scheduling.priority) + " source ";
    text += cpu_source_name(scheduling.source);
    if (scheduling.revoked) {
        text += " (revoked by the CPU-time limit)";
    }
    const auto reason = [&text](const char *step, int error) {
        if (error != 0) {
            text += "; ";
            text += step;
            text += ": ";
            text += std::strerror(error);
        }
    };
    reason("guard", scheduling.guard_error);
    reason("direct", scheduling.direct_error);
    reason("rtkit", scheduling.rtkit_error);
    return text;
}

} // namespace seaside
