// Wake-up delay of the compositor's event-loop thread.
//
// The loop runs on a libwayland wl_event_loop, as the session's does, and is
// configured through the same scheduling entry point the session calls once
// its renderer and outputs are up. When that entry point is not part of the
// build, the loop stays at the scheduling policy it inherited.
//
// Two wake-up sources are measured, each on an idle machine and with every CPU
// in the affinity mask held busy by a normal-priority spinning thread:
//   timer: an absolute CLOCK_MONOTONIC timerfd deadline to its handler running;
//   fd:    another thread's eventfd write to its handler running.
//
// stdout carries one JSON object per line and nothing else.

#if __has_include("loop_scheduling.hpp")
#include "loop_scheduling.hpp"
#define SEASIDE_BENCH_LOOP_SCHEDULING 1
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <pthread.h>
#include <random>
#include <sched.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-server-core.h>

namespace {
constexpr int samples_per_run = 2000;
constexpr std::int64_t base_gap_ns = 1'000'000;
constexpr std::int64_t gap_jitter_ns = 500'000;
constexpr int warmup_samples = 20;

std::int64_t now_ns() noexcept {
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return std::int64_t{time.tv_sec} * 1'000'000'000 + time.tv_nsec;
}

timespec to_timespec(std::int64_t ns) noexcept {
    return {.tv_sec = static_cast<time_t>(ns / 1'000'000'000),
            .tv_nsec = static_cast<long>(ns % 1'000'000'000)};
}

void emit(const std::string &metric, double value, const char *unit, const char *better) {
    std::printf("{\"bench\":\"loop-wakeup\",\"metric\":\"%s\",\"value\":%.3f,\"unit\":\"%s\","
                "\"better\":\"%s\"}\n",
                metric.c_str(), value, unit, better);
}

void report(const std::string &prefix, std::vector<double> delays_us) {
    if (delays_us.empty()) {
        return;
    }
    std::ranges::sort(delays_us);
    const auto at = [&](double quantile) {
        const auto index = static_cast<std::size_t>(
            std::ceil(quantile * static_cast<double>(delays_us.size())) - 1.0);
        return delays_us[std::min(index, delays_us.size() - 1)];
    };
    emit(prefix + "_median_us", at(0.50), "us", "lower");
    emit(prefix + "_p95_us", at(0.95), "us", "lower");
    emit(prefix + "_p99_us", at(0.99), "us", "lower");
    emit(prefix + "_max_us", delays_us.back(), "us", "lower");
}

// Spinning threads at normal priority, one pinned to each CPU the bench may use.
class Saturation {
  public:
    Saturation() {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
            std::perror("loop-wakeup: sched_getaffinity");
            std::exit(EXIT_FAILURE);
        }
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed)) {
                continue;
            }
            threads_.emplace_back([this, cpu] {
                cpu_set_t one;
                CPU_ZERO(&one);
                CPU_SET(cpu, &one);
                pthread_setaffinity_np(pthread_self(), sizeof(one), &one);
                if (sched_getscheduler(0) != SCHED_OTHER) {
                    unprivileged_.store(false);
                }
                started_.fetch_add(1);
                std::uint64_t spins = 0;
                while (!stop_.load(std::memory_order_relaxed)) {
                    spins = spins + 1;
                }
                sink_.fetch_add(spins, std::memory_order_relaxed);
            });
        }
        while (started_.load() < static_cast<int>(threads_.size())) {
            std::this_thread::yield();
        }
    }
    ~Saturation() {
        stop_.store(true);
        for (auto &thread : threads_) {
            thread.join();
        }
    }
    Saturation(const Saturation &) = delete;
    Saturation &operator=(const Saturation &) = delete;
    bool all_normal_priority() const noexcept { return unprivileged_.load(); }
    std::size_t size() const noexcept { return threads_.size(); }

  private:
    std::atomic<bool> stop_{false};
    std::atomic<bool> unprivileged_{true};
    std::atomic<int> started_{0};
    std::atomic<std::uint64_t> sink_{0};
    std::vector<std::thread> threads_;
};

struct Loop {
    std::unique_ptr<wl_event_loop, decltype(&wl_event_loop_destroy)> loop{wl_event_loop_create(),
                                                                          wl_event_loop_destroy};
};

class Run {
  public:
    explicit Run(wl_event_loop *loop) : loop_(loop) {}
    Run(const Run &) = delete;
    Run &operator=(const Run &) = delete;

    std::vector<double> timer() {
        const int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd < 0) {
            std::perror("loop-wakeup: timerfd_create");
            std::exit(EXIT_FAILURE);
        }
        fd_ = fd;
        delays_.clear();
        delays_.reserve(samples_per_run + warmup_samples);
        arm_timer(now_ns());
        auto *source = wl_event_loop_add_fd(loop_, fd, WL_EVENT_READABLE, on_timer, this);
        while (delays_.size() < samples_per_run + warmup_samples) {
            if (wl_event_loop_dispatch(loop_, -1) < 0 && errno != EINTR) {
                std::perror("loop-wakeup: dispatch");
                std::exit(EXIT_FAILURE);
            }
        }
        wl_event_source_remove(source);
        close(fd);
        return trimmed();
    }

    std::vector<double> written() {
        const int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (fd < 0) {
            std::perror("loop-wakeup: eventfd");
            std::exit(EXIT_FAILURE);
        }
        fd_ = fd;
        delays_.clear();
        delays_.reserve(samples_per_run + warmup_samples);
        handled_.store(0);
        auto *source = wl_event_loop_add_fd(loop_, fd, WL_EVENT_READABLE, on_write, this);
        std::thread writer([this, fd] {
            std::minstd_rand random(0x5ea51de);
            std::int64_t next = now_ns();
            for (int sample = 0; sample < samples_per_run + warmup_samples; ++sample) {
                next += base_gap_ns + static_cast<std::int64_t>(random() % gap_jitter_ns);
                const auto deadline = to_timespec(next);
                while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr) ==
                       EINTR) {
                }
                while (handled_.load(std::memory_order_acquire) < sample) {
                    std::this_thread::yield();
                }
                written_at_.store(now_ns(), std::memory_order_release);
                const std::uint64_t one = 1;
                if (write(fd, &one, sizeof(one)) != sizeof(one)) {
                    std::perror("loop-wakeup: eventfd write");
                    std::exit(EXIT_FAILURE);
                }
                next = std::max(next, now_ns());
            }
        });
        while (delays_.size() < samples_per_run + warmup_samples) {
            if (wl_event_loop_dispatch(loop_, -1) < 0 && errno != EINTR) {
                std::perror("loop-wakeup: dispatch");
                std::exit(EXIT_FAILURE);
            }
        }
        writer.join();
        wl_event_source_remove(source);
        close(fd);
        return trimmed();
    }

  private:
    void arm_timer(std::int64_t after) {
        deadline_ = after + base_gap_ns + static_cast<std::int64_t>(random_() % gap_jitter_ns);
        const itimerspec spec{.it_interval = {}, .it_value = to_timespec(deadline_)};
        if (timerfd_settime(fd_, TFD_TIMER_ABSTIME, &spec, nullptr) != 0) {
            std::perror("loop-wakeup: timerfd_settime");
            std::exit(EXIT_FAILURE);
        }
    }

    static int on_timer(int fd, std::uint32_t, void *data) {
        const std::int64_t woke = now_ns();
        auto *self = static_cast<Run *>(data);
        std::uint64_t expirations = 0;
        if (read(fd, &expirations, sizeof(expirations)) != sizeof(expirations)) {
            return 0;
        }
        self->delays_.push_back(static_cast<double>(woke - self->deadline_) / 1000.0);
        self->arm_timer(now_ns());
        return 0;
    }

    static int on_write(int fd, std::uint32_t, void *data) {
        const std::int64_t woke = now_ns();
        auto *self = static_cast<Run *>(data);
        std::uint64_t count = 0;
        if (read(fd, &count, sizeof(count)) != sizeof(count)) {
            return 0;
        }
        const std::int64_t written = self->written_at_.load(std::memory_order_acquire);
        self->delays_.push_back(static_cast<double>(woke - written) / 1000.0);
        self->handled_.store(static_cast<int>(self->delays_.size()), std::memory_order_release);
        return 0;
    }

    std::vector<double> trimmed() const {
        return {delays_.begin() + warmup_samples, delays_.end()};
    }

    wl_event_loop *loop_;
    int fd_ = -1;
    std::int64_t deadline_ = 0;
    std::minstd_rand random_{0x5ea51de};
    std::vector<double> delays_;
    std::atomic<int> handled_{0};
    std::atomic<std::int64_t> written_at_{0};
};

void configure_loop_thread() {
#ifdef SEASIDE_BENCH_LOOP_SCHEDULING
    const auto obtained = seaside::configure_loop_scheduling();
    std::fprintf(stderr, "loop-wakeup: %s\n", seaside::describe(obtained).c_str());
#else
    std::fputs("loop-wakeup: no loop scheduling entry point in this build\n", stderr);
#endif
}
} // namespace

int main() {
    // The session configures its loop thread before the threads that come
    // after it; the bench does the same so its helpers start the same way.
    configure_loop_thread();
    sched_param param{};
    const int policy = sched_getscheduler(0) & ~SCHED_RESET_ON_FORK;
    sched_getparam(0, &param);
    emit("policy", policy, "count", "none");
    emit("priority", param.sched_priority, "count", "none");

    Loop loop;
    if (!loop.loop) {
        std::fputs("loop-wakeup: could not create an event loop\n", stderr);
        return EXIT_FAILURE;
    }
    Run run(loop.loop.get());
    report("timer_idle", run.timer());
    report("fd_idle", run.written());
    {
        Saturation busy;
        if (!busy.all_normal_priority()) {
            std::fputs("loop-wakeup: a load thread inherited a real-time policy\n", stderr);
            return EXIT_FAILURE;
        }
        std::fprintf(stderr, "loop-wakeup: %zu load threads\n", busy.size());
        report("timer_busy", run.timer());
        report("fd_busy", run.written());
    }
    return EXIT_SUCCESS;
}
