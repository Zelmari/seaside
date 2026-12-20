#ifndef SEASIDE_LOOP_SCHEDULING_HPP
#define SEASIDE_LOOP_SCHEDULING_HPP

#include <chrono>
#include <optional>
#include <string>
#include <sys/resource.h>
#include <sys/types.h>

namespace seaside {

enum class CpuSource { none, direct, rtkit };

// The event-loop thread's scheduling as it is now. policy excludes
// SCHED_RESET_ON_FORK. source records how real-time priority was obtained, and
// stays set after the CPU-time guard revokes it.
struct LoopScheduling {
    int policy = 0;
    int priority = 0;
    CpuSource source = CpuSource::none;
    bool revoked = false;
    // Positive errno values from the attempts that failed; 0 when not tried
    // or successful.
    int guard_error = 0;
    int direct_error = 0;
    int rtkit_error = 0;
};

// Every operation returns 0 or a positive errno value. thread_policy and demote
// run inside a SIGXCPU handler and must be async-signal-safe.
struct SchedulingOps {
    int (*install_guard)(void (*handler)(int));
    int (*limit_rttime)();
    int (*raise_direct)(int priority);
    int (*raise_rtkit)(pid_t thread, int priority, std::chrono::milliseconds timeout);
    int (*thread_policy)(pid_t thread, int *policy, int *priority);
    int (*demote)(pid_t thread);
};

inline constexpr int loop_rt_priority = 1;
inline constexpr std::chrono::milliseconds rtkit_timeout{1000};
inline constexpr rlim_t rttime_soft_us = 150'000;
inline constexpr rlim_t rttime_hard_us = 200'000;

const SchedulingOps &system_scheduling_ops() noexcept;

// Gives the calling thread, the compositor's event-loop thread, SCHED_RR at
// priority 1 with SCHED_RESET_ON_FORK, so no thread or process created later
// inherits it. A SIGXCPU guard and RLIMIT_RTTIME are installed first; the guard
// demotes this thread by its recorded id whichever thread takes the signal.
// The direct system call is tried first, then rtkit's MakeThreadRealtime with a
// one-second deadline. Every failure leaves the thread at its current policy.
// Call once, from the loop thread, after the renderer and first outputs exist.
LoopScheduling configure_loop_scheduling(const SchedulingOps &ops = system_scheduling_ops());

// The recorded loop thread's current scheduling, from any thread.
LoopScheduling loop_scheduling_status() noexcept;

// The limit to apply given the current one: never above an existing hard
// limit, and with the soft limit below the hard one so the guard runs before
// the kernel's SIGKILL. Empty when an existing hard limit is too small to run a
// real-time loop at all.
std::optional<rlimit> loop_rttime_limit(rlimit current) noexcept;

const char *cpu_policy_name(int policy) noexcept;
const char *cpu_source_name(CpuSource source) noexcept;
std::string describe(const LoopScheduling &scheduling);

} // namespace seaside
#endif
