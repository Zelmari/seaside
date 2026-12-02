#pragma once

#include <cstdint>
#include <wayland-server-core.h>

struct wlr_output;
struct wlr_output_event_commit;

namespace seaside {

// Holds only a pending physical move. Logical coordinates, surface hit-tests
// and input protocol delivery continue to follow every report.
class CursorPacing {
  public:
    void attach(wlr_output &output, void (*stage)(void *), void *data) noexcept;
    void detach() noexcept;
    void cancel() noexcept;
    void reset() noexcept;
    void set_fullscreen(bool fullscreen) noexcept;
    void committed(const wlr_output_event_commit &event) noexcept;
    bool defer(bool moved, std::int64_t (*now_ns)() = monotonic_ns) noexcept;
    void flush() noexcept;

  private:
    static std::int64_t monotonic_ns() noexcept;
    static int timeout(void *data) noexcept;
    static void frame(wl_listener *listener, void *) noexcept;

    wlr_output *output_ = nullptr;
    void (*stage_)(void *) = nullptr;
    void *data_ = nullptr;
    wl_listener frame_{};
    wl_event_source *timer_ = nullptr;
    std::int64_t last_damage_ns_ = 0, interval_ns_ = 0;
    bool pending_ = false, fullscreen_ = false;
};

} // namespace seaside
