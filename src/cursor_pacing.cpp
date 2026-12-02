#include "cursor_pacing.hpp"
#include "wlr_compat.hpp"

#include <algorithm>
#include <ctime>

extern "C" {
#include <wlr/types/wlr_output.h>
}

namespace seaside {
namespace {
constexpr std::int64_t ns_per_ms = 1'000'000;
constexpr int max_wait_ms = 18; // Allow a 60 Hz game frame plus timer jitter.

std::int64_t nanoseconds(timespec time) {
    return time.tv_sec * 1'000'000'000LL + time.tv_nsec;
}
} // namespace

std::int64_t CursorPacing::monotonic_ns() noexcept {
    timespec now{};
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 ? nanoseconds(now) : 0;
}

void CursorPacing::attach(wlr_output &output, void (*stage)(void *), void *data) noexcept {
    timer_ = wl_event_loop_add_timer(output.event_loop, timeout, this);
    if (timer_) {
        output_ = &output;
        stage_ = stage;
        data_ = data;
        frame_.notify = frame;
        // Installed before the scene's frame listener.
        wl_signal_add(&output.events.frame, &frame_);
    }
}

void CursorPacing::detach() noexcept {
    if (timer_) {
        wl_event_source_remove(timer_);
        wl_list_remove(&frame_.link);
        timer_ = nullptr;
        output_ = nullptr;
    }
    pending_ = fullscreen_ = false;
    last_damage_ns_ = interval_ns_ = 0;
}

void CursorPacing::cancel() noexcept {
    if (pending_) {
        wl_event_source_timer_update(timer_, 0);
        pending_ = false;
    }
}

void CursorPacing::reset() noexcept {
    cancel();
    last_damage_ns_ = interval_ns_ = 0;
}

void CursorPacing::set_fullscreen(bool fullscreen) noexcept {
    if (fullscreen_ != fullscreen) {
        flush();
        reset();
        fullscreen_ = fullscreen;
    }
}

void CursorPacing::committed(const wlr_output_event_commit &event) noexcept {
    const auto fields = event.state->committed;
    if (fields & (WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE |
                  WLR_OUTPUT_STATE_TRANSFORM | WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)) {
        reset();
    }
    if (!output_ || !fullscreen_ ||
        output_->adaptive_sync_status != WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED ||
        !(fields & WLR_OUTPUT_STATE_BUFFER) || !(fields & WLR_OUTPUT_STATE_DAMAGE) ||
        !pixman_region32_not_empty(&event.state->damage)) {
        return;
    }
    // The scene reports damage since its previous commit, including in direct
    // scanout. Moving a qualified hardware plane alone doesn't damage content.
    const auto when = nanoseconds(event.when);
    const auto elapsed = when - last_damage_ns_;
    interval_ns_ = last_damage_ns_ && output_->refresh > 0 &&
                           elapsed >= 2'000'000'000'000LL / output_->refresh &&
                           elapsed <= 100 * ns_per_ms
                       ? elapsed
                       : 0;
    last_damage_ns_ = when;
}

bool CursorPacing::defer(bool moved, std::int64_t (*now_ns)()) noexcept {
    if (!interval_ns_ || !output_->enabled || output_->needs_frame ||
        output_->adaptive_sync_status != WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) {
        return false;
    }
    if (pending_) {
        return true; // More input never moves the deadline.
    }
    if (!moved) {
        return false;
    }
    const auto age = now_ns() - last_damage_ns_;
    if (age < 0 || age > 2 * interval_ns_) {
        interval_ns_ = 0;
        return false;
    }
    const int wait =
        std::min(max_wait_ms, static_cast<int>((interval_ns_ + ns_per_ms - 1) / ns_per_ms) + 1);
    pending_ = wl_event_source_timer_update(timer_, wait) == 0;
    return pending_;
}

void CursorPacing::flush() noexcept {
    if (pending_) {
        cancel();
        stage_(data_);
    }
}

int CursorPacing::timeout(void *data) noexcept {
    static_cast<CursorPacing *>(data)->flush();
    return 0;
}

void CursorPacing::frame(wl_listener *listener, void *) noexcept {
    CursorPacing *pacing = wl_container_of(listener, pacing, frame_);
    // Page flips also generate empty frame opportunities. Only hitch a ride
    // when something (content, overlay, capture, retry, ...) requested work.
    if (pacing->output_->needs_frame) {
        pacing->flush();
    }
}
} // namespace seaside
