#ifndef SEASIDE_CAPTURE_FENCE_FIXTURE_HPP
#define SEASIDE_CAPTURE_FENCE_FIXTURE_HPP
#include <cstdint>

struct wlr_renderer;

void capture_test_enable_fences(struct wlr_renderer *renderer);
bool capture_test_fence_pending(void);
void capture_test_complete_fence(void);
unsigned capture_test_waiter_arms();
void capture_test_set_acquire_point(std::uint64_t point);
void capture_test_signal_point(std::uint64_t point);
void capture_test_disable_fences(struct wlr_renderer *renderer);

#endif
