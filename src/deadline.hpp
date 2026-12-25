#ifndef SEASIDE_DEADLINE_HPP
#define SEASIDE_DEADLINE_HPP

#include <chrono>
#include <functional>
#include <memory>

struct wl_event_loop;
struct wl_event_source;

namespace seaside {

// Runs a callback once on the event loop, after a delay. It never repeats by
// itself, and without a delay set it never wakes the process. The callback may
// set or clear it again, but must not destroy it.
class Deadline final {
  public:
    // Throws std::bad_alloc. Setting a delay later cannot fail.
    Deadline(wl_event_loop *loop, std::function<void()> reached);
    ~Deadline();
    Deadline(const Deadline &) = delete;
    Deadline &operator=(const Deadline &) = delete;

    // Replaces an earlier delay.
    void set(std::chrono::milliseconds delay) noexcept;
    // For work that must wait until the current events are handled. Asking
    // again before it runs changes nothing.
    void set_soon() noexcept;
    void clear() noexcept;
    bool pending() const noexcept { return pending_; }

  private:
    struct SourceDeleter {
        void operator()(wl_event_source *source) const noexcept;
    };
    static int on_timer(void *self) noexcept;

    std::function<void()> reached_;
    std::unique_ptr<wl_event_source, SourceDeleter> timer_;
    bool pending_ = false;
};

} // namespace seaside
#endif
