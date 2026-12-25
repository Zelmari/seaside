#ifndef SEASIDE_SERVICE_RETRY_HPP
#define SEASIDE_SERVICE_RETRY_HPP

#include "deadline.hpp"

#include <chrono>
#include <functional>
#include <utility>

namespace seaside {

// Decides when to try an unavailable service again. The pause doubles after
// each failure, so a service that stays away soon costs almost nothing.
class ServiceRetry final {
  public:
    struct Delays {
        std::chrono::milliseconds after_fault{250};
        std::chrono::milliseconds first{1000};
        std::chrono::milliseconds longest{60'000};
    };

    // Each attempt must end in failed() or succeeded().
    ServiceRetry(wl_event_loop *loop, std::function<void()> attempt)
        : ServiceRetry(loop, std::move(attempt), Delays{}) {}
    ServiceRetry(wl_event_loop *loop, std::function<void()> attempt, Delays delays);

    // Tries at once, after the current events.
    void start() noexcept;
    // A working service failed. Does nothing during an attempt or its pause.
    void fault() noexcept;
    void failed() noexcept;
    void succeeded() noexcept;
    // No attempt until start() or the next fault.
    void stop() noexcept;

  private:
    const Delays delays_;
    std::chrono::milliseconds pause_ = delays_.first;
    bool running_ = false;
    Deadline due_;
};

} // namespace seaside
#endif
