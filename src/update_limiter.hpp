#ifndef SEASIDE_UPDATE_LIMITER_HPP
#define SEASIDE_UPDATE_LIMITER_HPP

#include "state.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <memory>

struct wl_event_loop;
struct wl_event_source;

namespace seaside {

// Groups fast changes, such as a terminal that rewrites its title. The first
// change of a window is reported at once, the next ones at most once per
// interval, and the last one always arrives. No timer runs in between.
class UpdateLimiter final {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto interval = std::chrono::milliseconds(100);

    explicit UpdateLimiter(std::function<void(WindowId)> report) noexcept
        : report_(std::move(report)) {}
    ~UpdateLimiter() noexcept;
    UpdateLimiter(const UpdateLimiter &) = delete;
    UpdateLimiter &operator=(const UpdateLimiter &) = delete;

    void changed(wl_event_loop *loop, WindowId id);
    // Drops a waiting report, for a window that is gone.
    void forget(WindowId id) noexcept;

  private:
    struct Window {
        Clock::time_point next_report{};
        bool waiting = false;
    };
    struct SourceDeleter {
        void operator()(wl_event_source *source) const noexcept;
    };

    static int on_timer(void *self) noexcept;
    void report_due() noexcept;
    bool arm(Clock::time_point now) noexcept;

    std::function<void(WindowId)> report_;
    std::map<WindowId, Window> windows_;
    // Exists only while a report waits.
    std::unique_ptr<wl_event_source, SourceDeleter> timer_;
};

} // namespace seaside
#endif
