#ifndef SEASIDE_LOOP_SCHEDULING_HPP
#define SEASIDE_LOOP_SCHEDULING_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <sys/resource.h>
#include <sys/types.h>

struct wl_event_loop;

namespace seaside {

// rtkit_late: the thread is real-time although no request recorded success,
// for example because rtkit answered after the deadline.
enum class CpuSource { none, pending, direct, rtkit, rtkit_late };

// The event-loop thread's scheduling as it is now. policy excludes
// SCHED_RESET_ON_FORK. source records how real-time priority was obtained, and
// stays set after the CPU-time guard revokes it.
struct LoopScheduling {
    int policy = 0;
    int priority = 0;
    CpuSource source = CpuSource::none;
    bool revoked = false;
    std::uint32_t revocations = 0;
    // CLOCK_MONOTONIC nanoseconds of the latest revocation, 0 when none.
    std::int64_t last_revocation_ns = 0;
    // Positive errno values from the attempts that failed; 0 when not tried
    // or successful.
    int guard_error = 0;
    int direct_error = 0;
    int rtkit_error = 0;
};

// An rtkit connection attached to an event loop. Callbacks run later from that
// loop, never from inside the call that starts them, with 0 or a positive errno
// value. A callback must not destroy the client directly.
class RtkitClient {
  public:
    using Done = std::function<void(int error, std::int64_t value)>;
    RtkitClient() = default;
    RtkitClient(const RtkitClient &) = delete;
    RtkitClient &operator=(const RtkitClient &) = delete;
    virtual ~RtkitClient() = default;
    // rtkit's RTTimeUSecMax property; also shows that rtkit is reachable.
    virtual void rttime_max(Done done) = 0;
    virtual void make_realtime(pid_t thread, int priority, Done done) = 0;
};

// Every operation returns 0 or a positive errno value. thread_policy and demote
// run inside a SIGXCPU handler and must be async-signal-safe; thread 0 is the
// calling thread.
struct SchedulingOps {
    int (*install_guard)(void (*handler)(int));
    void (*restore_guard)();
    int (*get_rttime)(rlimit *limit);
    int (*set_rttime)(const rlimit &limit);
    int (*raise_direct)(int priority);
    int (*connect_rtkit)(wl_event_loop *loop, std::chrono::milliseconds deadline,
                         std::unique_ptr<RtkitClient> *client);
    int (*thread_policy)(pid_t thread, int *policy, int *priority);
    int (*demote)(pid_t thread);
};

inline constexpr int loop_rt_priority = 1;
inline constexpr std::chrono::milliseconds rtkit_timeout{5000};
inline constexpr rlim_t rttime_soft_us = 150'000;

const SchedulingOps &system_scheduling_ops() noexcept;

class LoopSchedulingRequest;
struct LoopSchedulingRequestDeleter {
    void operator()(LoopSchedulingRequest *request) const noexcept;
};
using LoopSchedulingHandle = std::unique_ptr<LoopSchedulingRequest, LoopSchedulingRequestDeleter>;
using LoopSchedulingDone = std::function<void(const LoopScheduling &)>;

// Gives the calling thread, the compositor's event-loop thread, SCHED_RR at
// priority 1 with SCHED_RESET_ON_FORK, so no thread or process created later
// inherits it.
//
// A SIGXCPU guard and a soft RLIMIT_RTTIME come first; the guard demotes this
// thread by its recorded id whichever thread takes the signal. The direct
// system call leaves the hard limit alone. Only if it is refused and rtkit
// answers is the hard limit lowered to rtkit's RTTimeUSecMax, as rtkit
// requires, before MakeThreadRealtime is sent. The rtkit exchange runs on loop
// and never blocks it; until it settles the source is pending. When neither
// path succeeds and no late answer is possible, the limit and SIGXCPU
// disposition are restored. done runs once, when the outcome is known, possibly
// before this returns. Call once, from the loop thread, after the renderer and
// first outputs exist; destroy the handle on that thread before the loop.
LoopSchedulingHandle start_loop_scheduling(wl_event_loop *loop, LoopSchedulingDone done,
                                           const SchedulingOps &ops = system_scheduling_ops(),
                                           std::chrono::milliseconds deadline = rtkit_timeout);

// The same, waiting on a private event loop until the outcome is known.
LoopScheduling configure_loop_scheduling(const SchedulingOps &ops = system_scheduling_ops(),
                                         std::chrono::milliseconds deadline = rtkit_timeout);

// The recorded loop thread's current scheduling, from any thread.
LoopScheduling loop_scheduling_status() noexcept;

// The soft limit that lets the guard run while leaving the hard limit as it
// is. Empty when an existing hard limit is too small to run a real-time loop.
std::optional<rlimit> direct_rttime_limit(rlimit current) noexcept;
// The limit rtkit accepts: a hard limit no higher than the current one or
// rtkit's maximum, and a soft limit below it so the guard runs before the
// kernel's SIGKILL.
std::optional<rlimit> rtkit_rttime_limit(rlimit current, rlim_t rtkit_max) noexcept;

const char *cpu_policy_name(int policy) noexcept;
const char *cpu_source_name(CpuSource source) noexcept;
std::string describe(const LoopScheduling &scheduling);

} // namespace seaside
#endif
