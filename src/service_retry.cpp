#include "service_retry.hpp"

#include <algorithm>

namespace seaside {

ServiceRetry::ServiceRetry(wl_event_loop *loop, std::function<void()> attempt, Delays delays)
    : delays_(delays), due_(loop, [this, attempt = std::move(attempt)] {
          running_ = true;
          attempt();
      }) {}

void ServiceRetry::start() noexcept {
    due_.set_soon();
}

void ServiceRetry::fault() noexcept {
    if (!running_ && !due_.pending()) {
        due_.set(delays_.after_fault);
    }
}

void ServiceRetry::failed() noexcept {
    running_ = false;
    due_.set(pause_);
    pause_ = std::min(pause_ * 2, delays_.longest);
}

void ServiceRetry::succeeded() noexcept {
    running_ = false;
    due_.clear();
    pause_ = delays_.first;
}

void ServiceRetry::stop() noexcept {
    running_ = false;
    due_.clear();
}

} // namespace seaside
