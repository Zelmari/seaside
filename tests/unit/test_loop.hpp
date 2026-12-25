#ifndef SEASIDE_TEST_LOOP_HPP
#define SEASIDE_TEST_LOOP_HPP

#include <chrono>
#include <wayland-server-core.h>

namespace seaside::test {

// An event loop that runs until a condition holds, or counts how often it woke.
class Loop {
  public:
    using Clock = std::chrono::steady_clock;

    Loop() = default;
    ~Loop() { wl_event_loop_destroy(loop_); }
    Loop(const Loop &) = delete;
    Loop &operator=(const Loop &) = delete;
    operator wl_event_loop *() const noexcept { return loop_; }

    // Only waits for real events, so a missing one fails the test.
    template <class Condition>
    bool run_until(Condition condition,
                   std::chrono::milliseconds limit = std::chrono::seconds(20)) {
        for (const auto end = Clock::now() + limit; !condition();) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now());
            if (left.count() <= 0 ||
                wl_event_loop_dispatch(loop_, static_cast<int>(left.count())) < 0) {
                return false;
            }
        }
        return true;
    }

    int wakeups(std::chrono::milliseconds time) {
        int count = 0;
        for (const auto end = Clock::now() + time;;) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now());
            if (left.count() <= 0) {
                return count;
            }
            wl_event_loop_dispatch(loop_, static_cast<int>(left.count()));
            count += Clock::now() < end;
        }
    }

  private:
    wl_event_loop *loop_ = wl_event_loop_create();
};

} // namespace seaside::test
#endif
