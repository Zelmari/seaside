#include "deadline.hpp"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <new>
#include <utility>
#include <wayland-server-core.h>

namespace seaside {
using namespace std::chrono_literals;

Deadline::Deadline(wl_event_loop *loop, std::function<void()> reached)
    : reached_(std::move(reached)), timer_(wl_event_loop_add_timer(loop, on_timer, this)) {
    if (!timer_) {
        throw std::bad_alloc();
    }
}

Deadline::~Deadline() = default;

void Deadline::SourceDeleter::operator()(wl_event_source *source) const noexcept {
    wl_event_source_remove(source);
}

void Deadline::set(std::chrono::milliseconds delay) noexcept {
    // Zero would switch the timer off.
    const auto milliseconds = std::clamp<std::chrono::milliseconds::rep>(delay.count(), 1, INT_MAX);
    wl_event_source_timer_update(timer_.get(), static_cast<int>(milliseconds));
    pending_ = true;
}

void Deadline::set_soon() noexcept {
    if (!pending_) {
        set(1ms);
    }
}

void Deadline::clear() noexcept {
    if (std::exchange(pending_, false)) {
        wl_event_source_timer_update(timer_.get(), 0);
    }
}

int Deadline::on_timer(void *self) noexcept {
    auto &deadline = *static_cast<Deadline *>(self);
    deadline.pending_ = false;
    try {
        deadline.reached_();
    } catch (...) {
        std::fputs("seaside: a delayed task failed\n", stderr);
    }
    return 0;
}

} // namespace seaside
