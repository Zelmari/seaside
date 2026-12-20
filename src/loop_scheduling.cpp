#include "loop_scheduling.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <poll.h>
#include <sched.h>
#include <sys/syscall.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <utility>
#include <wayland-server-core.h>

namespace seaside {
namespace {
using PolicyQuery = int (*)(pid_t, int *, int *);
using Demotion = int (*)(pid_t);
using Clock = std::chrono::steady_clock;

// Shared with the SIGXCPU handler, which may run on any thread.
std::atomic<pid_t> loop_thread{0};
std::atomic<PolicyQuery> guard_policy{nullptr};
std::atomic<Demotion> guard_demote{nullptr};
std::atomic<CpuSource> obtained{CpuSource::none};
std::atomic<bool> revoked{false};
std::atomic<std::uint32_t> revocations{0};
std::atomic<std::int64_t> last_revocation_ns{0};
static_assert(std::atomic<pid_t>::is_always_lock_free);
static_assert(std::atomic<PolicyQuery>::is_always_lock_free);
static_assert(std::atomic<Demotion>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<std::int64_t>::is_always_lock_free);

// Only touched from the loop thread, outside the handler.
struct sigaction previous_action{};
bool guard_installed = false;

// A floor below which a real-time thread could be killed by an ordinary frame.
constexpr rlim_t rttime_minimum_us = 20'000;

bool realtime(int policy) noexcept {
    return policy == SCHED_RR || policy == SCHED_FIFO;
}

// RLIMIT_RTTIME delivers SIGXCPU to the process, so any thread may run this.
// It demotes the recorded loop thread, not just the thread it runs on, and
// uses only atomics and raw system calls.
void on_rttime_exceeded(int) noexcept {
    const int saved = errno;
    const pid_t thread = loop_thread.load();
    const auto policy_of = guard_policy.load();
    const auto demote = guard_demote.load();
    bool demoted = false;
    if (policy_of && demote) {
        const auto lower = [&](pid_t target) {
            int policy = SCHED_OTHER;
            int priority = 0;
            return policy_of(target, &policy, &priority) == 0 && realtime(policy) &&
                   demote(target) == 0;
        };
        if (thread > 0) {
            demoted = lower(thread);
        }
        // Whichever real-time thread used up the budget, stop it as well.
        if (static_cast<pid_t>(syscall(SYS_gettid)) != thread && lower(0)) {
            demoted = true;
        }
    }
    if (demoted) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        last_revocation_ns.store(std::int64_t{now.tv_sec} * 1'000'000'000 + now.tv_nsec);
        revocations.fetch_add(1);
        revoked.store(true);
    }
    errno = saved;
}

int install_guard(void (*handler)(int)) {
    struct sigaction action{};
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    struct sigaction previous{};
    if (sigaction(SIGXCPU, &action, &previous) != 0) {
        return errno;
    }
    if (!guard_installed) {
        previous_action = previous;
        guard_installed = true;
    }
    return 0;
}

void restore_guard() {
    if (guard_installed) {
        sigaction(SIGXCPU, &previous_action, nullptr);
        guard_installed = false;
    }
}

int get_rttime(rlimit *limit) {
    return getrlimit(RLIMIT_RTTIME, limit) == 0 ? 0 : errno;
}

int set_rttime(const rlimit &limit) {
    return setrlimit(RLIMIT_RTTIME, &limit) == 0 ? 0 : errno;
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

constexpr char rtkit_name[] = "org.freedesktop.RealtimeKit1";
constexpr char rtkit_path[] = "/org/freedesktop/RealtimeKit1";

// A private system-bus connection driven by the event loop. One call is in
// flight at a time, and a deadline set at connection covers the handshake and
// every call, so a silent bus or polkit cannot hold a request open.
class SystemRtkit final : public RtkitClient {
  public:
    static int connect(wl_event_loop *loop, std::chrono::milliseconds deadline,
                       std::unique_ptr<RtkitClient> *client) {
        sd_bus *bus = nullptr;
        if (const int r = sd_bus_new(&bus); r < 0) {
            return -r;
        }
        auto created = std::unique_ptr<SystemRtkit>(new SystemRtkit(loop, bus, deadline));
        const char *address = std::getenv("DBUS_SYSTEM_BUS_ADDRESS");
        const auto timeout_us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(deadline).count());
        int r = sd_bus_set_address(
            bus, address && *address ? address : "unix:path=/run/dbus/system_bus_socket");
        if (r >= 0) {
            r = sd_bus_set_bus_client(bus, 1);
        }
        if (r >= 0) {
            r = sd_bus_set_method_call_timeout(bus, timeout_us);
        }
        if (r >= 0) {
            r = sd_bus_start(bus);
        }
        if (r >= 0) {
            r = sd_bus_get_fd(bus);
        }
        if (r < 0) {
            return -r;
        }
        created->io_ = wl_event_loop_add_fd(loop, r, 0, on_io, created.get());
        created->timer_ = wl_event_loop_add_timer(loop, on_timer, created.get());
        if (!created->io_ || !created->timer_) {
            return ENOMEM;
        }
        created->rearm();
        *client = std::move(created);
        return 0;
    }

    ~SystemRtkit() override {
        for (auto *source : {io_, timer_, deferred_}) {
            if (source) {
                wl_event_source_remove(source);
            }
        }
        // Closing drops the floating reply slots without running them.
        sd_bus_close_unref(bus_);
    }

    void rttime_max(Done done) override {
        call(std::move(done), true, [this] {
            return sd_bus_call_method_async(bus_, nullptr, rtkit_name, rtkit_path,
                                            "org.freedesktop.DBus.Properties", "Get", on_reply,
                                            this, "ss", rtkit_name, "RTTimeUSecMax");
        });
    }

    void make_realtime(pid_t thread, int priority, Done done) override {
        call(std::move(done), false, [this, thread, priority] {
            return sd_bus_call_method_async(bus_, nullptr, rtkit_name, rtkit_path, rtkit_name,
                                            "MakeThreadRealtime", on_reply, this, "tu",
                                            static_cast<std::uint64_t>(thread),
                                            static_cast<std::uint32_t>(priority));
        });
    }

  private:
    SystemRtkit(wl_event_loop *loop, sd_bus *bus, std::chrono::milliseconds deadline)
        : loop_(loop), bus_(bus), deadline_(Clock::now() + deadline) {}

    template <typename Send> void call(Done done, bool value, Send send) {
        pending_ = std::move(done);
        expects_value_ = value;
        if (Clock::now() >= deadline_) {
            defer(ETIMEDOUT);
        } else if (const int r = send(); r < 0) {
            defer(-r);
        }
        rearm();
    }

    // Callbacks never run inside the call that starts them.
    void defer(int error) {
        deferred_error_ = error;
        if (!deferred_) {
            deferred_ = wl_event_loop_add_idle(
                loop_,
                [](void *data) {
                    auto *self = static_cast<SystemRtkit *>(data);
                    self->deferred_ = nullptr;
                    self->complete(self->deferred_error_, 0);
                },
                this);
        }
    }

    void complete(int error, std::int64_t value) {
        if (!pending_) {
            return;
        }
        auto done = std::move(pending_);
        pending_ = nullptr;
        done(error, value);
    }

    static int on_reply(sd_bus_message *message, void *data, sd_bus_error *) {
        auto *self = static_cast<SystemRtkit *>(data);
        if (sd_bus_message_is_method_error(message, nullptr)) {
            const int error = sd_bus_message_get_errno(message);
            self->complete(error > 0 ? error : EPERM, 0);
            return 0;
        }
        std::int64_t value = 0;
        if (self->expects_value_ && sd_bus_message_read(message, "v", "x", &value) < 0) {
            self->complete(EPROTO, 0);
            return 0;
        }
        self->complete(0, value);
        return 0;
    }

    static int on_io(int, std::uint32_t, void *data) {
        static_cast<SystemRtkit *>(data)->dispatch();
        return 0;
    }

    static int on_timer(void *data) {
        static_cast<SystemRtkit *>(data)->dispatch();
        return 0;
    }

    void dispatch() {
        int r = 0;
        while ((r = sd_bus_process(bus_, nullptr)) > 0) {
        }
        if (r < 0) {
            complete(-r, 0);
        } else if (pending_ && Clock::now() >= deadline_) {
            complete(ETIMEDOUT, 0);
        }
        rearm();
    }

    void rearm() {
        const int events = sd_bus_get_events(bus_);
        std::uint32_t mask = 0;
        if (events > 0 && (events & POLLIN)) {
            mask |= WL_EVENT_READABLE;
        }
        if (events > 0 && (events & POLLOUT)) {
            mask |= WL_EVENT_WRITABLE;
        }
        wl_event_source_fd_update(io_, mask);
        if (!pending_) {
            wl_event_source_timer_update(timer_, 0);
            return;
        }
        auto wake = deadline_;
        std::uint64_t bus_usec = 0;
        if (sd_bus_get_timeout(bus_, &bus_usec) >= 0 && bus_usec != UINT64_MAX) {
            // sd-bus reports CLOCK_MONOTONIC, which steady_clock is on Linux.
            wake = std::min(wake, Clock::time_point(std::chrono::microseconds(bus_usec)));
        }
        const auto wait = std::chrono::ceil<std::chrono::milliseconds>(wake - Clock::now());
        wl_event_source_timer_update(timer_, static_cast<int>(std::max<long>(1, wait.count())));
    }

    wl_event_loop *loop_;
    sd_bus *bus_;
    Clock::time_point deadline_;
    wl_event_source *io_ = nullptr;
    wl_event_source *timer_ = nullptr;
    wl_event_source *deferred_ = nullptr;
    int deferred_error_ = 0;
    bool expects_value_ = false;
    Done pending_;
};

constexpr SchedulingOps system_ops{
    .install_guard = install_guard,
    .restore_guard = restore_guard,
    .get_rttime = get_rttime,
    .set_rttime = set_rttime,
    .raise_direct = raise_direct,
    .connect_rtkit = SystemRtkit::connect,
    .thread_policy = thread_policy,
    .demote = demote,
};
} // namespace

class LoopSchedulingRequest {
  public:
    LoopSchedulingRequest(wl_event_loop *loop, LoopSchedulingDone done, const SchedulingOps &ops,
                          std::chrono::milliseconds deadline)
        : loop_(loop), done_(std::move(done)), ops_(ops), deadline_(deadline) {}
    LoopSchedulingRequest(const LoopSchedulingRequest &) = delete;
    LoopSchedulingRequest &operator=(const LoopSchedulingRequest &) = delete;
    ~LoopSchedulingRequest() {
        if (release_) {
            wl_event_source_remove(release_);
        }
    }

    void start() {
        self_ = gettid();
        // The guard's inputs exist before the guard does, and the guard and
        // limit exist before the policy is raised.
        loop_thread.store(self_);
        guard_policy.store(ops_.thread_policy);
        guard_demote.store(ops_.demote);
        obtained.store(CpuSource::none);
        revoked.store(false);
        revocations.store(0);
        last_revocation_ns.store(0);
        attempt_.guard_error = ops_.get_rttime(&previous_);
        std::optional<rlimit> soft;
        if (attempt_.guard_error == 0 && !(soft = direct_rttime_limit(previous_))) {
            attempt_.guard_error = ERANGE;
        }
        if (attempt_.guard_error == 0) {
            attempt_.guard_error = ops_.install_guard(on_rttime_exceeded);
        }
        if (attempt_.guard_error == 0) {
            attempt_.guard_error = ops_.set_rttime(*soft);
            if (attempt_.guard_error != 0) {
                ops_.restore_guard();
            }
        }
        if (attempt_.guard_error != 0) {
            finish();
            return;
        }
        attempt_.direct_error = ops_.raise_direct(loop_rt_priority);
        if (attempt_.direct_error == 0) {
            obtained.store(CpuSource::direct);
            finish();
            return;
        }
        obtained.store(CpuSource::pending);
        attempt_.rtkit_error = ops_.connect_rtkit(loop_, deadline_, &client_);
        if (attempt_.rtkit_error != 0) {
            give_up(false);
            return;
        }
        client_->rttime_max([this](int error, std::int64_t value) { rtkit_max(error, value); });
    }

  private:
    void rtkit_max(int error, std::int64_t value) {
        const rlim_t maximum = value > 0 ? static_cast<rlim_t>(value) : 0;
        std::optional<rlimit> limit;
        if (error == 0 && !(limit = rtkit_rttime_limit(previous_, maximum))) {
            error = ERANGE;
        }
        if (error == 0) {
            // rtkit refuses a process whose hard limit exceeds its maximum.
            // From here the lowered hard limit cannot be raised again.
            error = ops_.set_rttime(*limit);
            hard_ = error == 0 ? std::optional(limit->rlim_max) : std::nullopt;
        }
        if (error != 0) {
            attempt_.rtkit_error = error;
            give_up(false);
            return;
        }
        client_->make_realtime(self_, loop_rt_priority,
                               [this](int result, std::int64_t) { rtkit_answered(result); });
    }

    void rtkit_answered(int error) {
        int policy = SCHED_OTHER;
        int priority = 0;
        if (error == 0 &&
            (ops_.thread_policy(self_, &policy, &priority) != 0 || !realtime(policy))) {
            error = EPERM;
        }
        attempt_.rtkit_error = error;
        if (error == 0) {
            obtained.store(CpuSource::rtkit);
            finish();
            return;
        }
        // Without an answer rtkit may still act on the request, so the guard
        // and its limit stay.
        give_up(error == ETIMEDOUT);
    }

    void give_up(bool late_answer_possible) {
        obtained.store(CpuSource::none);
        if (!late_answer_possible) {
            rlimit restored = previous_;
            if (hard_) {
                restored.rlim_max = *hard_;
                restored.rlim_cur = std::min(previous_.rlim_cur, *hard_);
            }
            ops_.set_rttime(restored);
            ops_.restore_guard();
        }
        finish();
    }

    void finish() {
        if (client_ && !release_) {
            // The client may be running this from one of its own callbacks.
            release_ = wl_event_loop_add_idle(
                loop_,
                [](void *data) {
                    auto *self = static_cast<LoopSchedulingRequest *>(data);
                    self->release_ = nullptr;
                    self->client_.reset();
                },
                this);
        }
        auto status = loop_scheduling_status();
        status.guard_error = attempt_.guard_error;
        status.direct_error = attempt_.direct_error;
        status.rtkit_error = attempt_.rtkit_error;
        if (auto done = std::exchange(done_, nullptr)) {
            done(status);
        }
    }

    wl_event_loop *loop_;
    LoopSchedulingDone done_;
    SchedulingOps ops_;
    std::chrono::milliseconds deadline_;
    pid_t self_ = 0;
    rlimit previous_{};
    std::optional<rlim_t> hard_;
    LoopScheduling attempt_;
    std::unique_ptr<RtkitClient> client_;
    wl_event_source *release_ = nullptr;
};

void LoopSchedulingRequestDeleter::operator()(LoopSchedulingRequest *request) const noexcept {
    delete request;
}

const SchedulingOps &system_scheduling_ops() noexcept {
    return system_ops;
}

std::optional<rlimit> direct_rttime_limit(rlimit current) noexcept {
    if (current.rlim_max < rttime_minimum_us) {
        return std::nullopt;
    }
    const rlim_t soft = current.rlim_max == RLIM_INFINITY
                            ? rttime_soft_us
                            : std::min(rttime_soft_us, current.rlim_max / 4 * 3);
    return rlimit{.rlim_cur = std::min(current.rlim_cur, soft), .rlim_max = current.rlim_max};
}

std::optional<rlimit> rtkit_rttime_limit(rlimit current, rlim_t rtkit_max) noexcept {
    const rlim_t hard = std::min(current.rlim_max, rtkit_max);
    if (hard < rttime_minimum_us) {
        return std::nullopt;
    }
    return rlimit{.rlim_cur = std::min(rttime_soft_us, hard / 4 * 3), .rlim_max = hard};
}

LoopSchedulingHandle start_loop_scheduling(wl_event_loop *loop, LoopSchedulingDone done,
                                           const SchedulingOps &ops,
                                           std::chrono::milliseconds deadline) {
    LoopSchedulingHandle request(new LoopSchedulingRequest(loop, std::move(done), ops, deadline));
    request->start();
    return request;
}

LoopScheduling configure_loop_scheduling(const SchedulingOps &ops,
                                         std::chrono::milliseconds deadline) {
    const std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> loop(
        wl_event_loop_create(), wl_event_loop_destroy);
    std::optional<LoopScheduling> result;
    if (!loop) {
        return loop_scheduling_status();
    }
    auto request = start_loop_scheduling(
        loop.get(), [&result](const LoopScheduling &status) { result = status; }, ops, deadline);
    // Every client settles by its deadline; the margin only guards a fake.
    const auto limit = Clock::now() + deadline + std::chrono::seconds(1);
    while (!result && Clock::now() < limit) {
        wl_event_loop_dispatch(loop.get(), 50);
    }
    request.reset();
    return result ? *result : loop_scheduling_status();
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
    if (realtime(status.policy) &&
        (status.source == CpuSource::none || status.source == CpuSource::pending)) {
        status.source = CpuSource::rtkit_late;
    }
    status.revoked = revoked.load();
    status.revocations = revocations.load();
    status.last_revocation_ns = last_revocation_ns.load();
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
    case CpuSource::pending:
        return "pending";
    case CpuSource::direct:
        return "direct";
    case CpuSource::rtkit:
        return "rtkit";
    case CpuSource::rtkit_late:
        return "rtkit (late)";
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
        text +=
            " (revoked " + std::to_string(scheduling.revocations) + " times by the CPU-time limit)";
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
