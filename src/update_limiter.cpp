#include "update_limiter.hpp"

#include <algorithm>
#include <utility>
#include <wayland-server-core.h>

namespace seaside {

UpdateLimiter::~UpdateLimiter() noexcept = default;

void UpdateLimiter::SourceDeleter::operator()(wl_event_source *source) const noexcept {
    wl_event_source_remove(source);
}

void UpdateLimiter::changed(wl_event_loop *loop, WindowId id) {
    auto &window = windows_[id];
    if (window.waiting) {
        return;
    }
    const auto now = Clock::now();
    if (now < window.next_report) {
        window.waiting = true;
        if (timer_) {
            return;
        }
        timer_.reset(wl_event_loop_add_timer(loop, on_timer, this));
        if (timer_ && arm(now)) {
            return;
        }
        // Without a timer, too many reports are better than a missing one.
        timer_.reset();
        window.waiting = false;
    }
    window.next_report = now + interval;
    report_(id);
}

void UpdateLimiter::forget(WindowId id) noexcept {
    windows_.erase(id);
}

int UpdateLimiter::on_timer(void *self) noexcept {
    static_cast<UpdateLimiter *>(self)->report_due();
    return 0;
}

void UpdateLimiter::report_due() noexcept {
    const auto now = Clock::now();
    for (auto next = windows_.begin(); next != windows_.end();) {
        const auto id = next->first;
        if (next->second.waiting && next->second.next_report <= now) {
            next->second = {.next_report = now + interval, .waiting = false};
            try {
                report_(id);
            } catch (...) {
                // Out of memory. Try again after the interval.
                if (const auto window = windows_.find(id); window != windows_.end()) {
                    window->second.waiting = true;
                }
            }
        }
        // The report may have changed the list.
        next = windows_.upper_bound(id);
    }
    if (!arm(now)) {
        timer_.reset();
    }
}

bool UpdateLimiter::arm(Clock::time_point now) noexcept {
    auto next = Clock::time_point::max();
    for (const auto &[id, window] : windows_) {
        if (window.waiting) {
            next = std::min(next, window.next_report);
        }
    }
    if (!timer_ || next == Clock::time_point::max()) {
        return false;
    }
    // Zero would switch the timer off.
    const auto delay = std::chrono::ceil<std::chrono::milliseconds>(next - now);
    return wl_event_source_timer_update(timer_.get(),
                                        std::max(1, static_cast<int>(delay.count()))) == 0;
}

} // namespace seaside
