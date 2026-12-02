#ifndef SEASIDE_CAPTURE_FENCE_FIXTURE_HPP
#define SEASIDE_CAPTURE_FENCE_FIXTURE_HPP

struct wlr_renderer;

void capture_test_enable_fences(struct wlr_renderer *renderer);
bool capture_test_fence_pending(void);
void capture_test_complete_fence(void);
void capture_test_disable_fences(struct wlr_renderer *renderer);
// Hold delivery of the next real GPU completion after the kernel signals it.
void capture_test_hold_dma_completion();
bool capture_test_dma_completed();
void capture_test_deliver_dma_completion();
void capture_test_fail_dma_pass();

#endif
