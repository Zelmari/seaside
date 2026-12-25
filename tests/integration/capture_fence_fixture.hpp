#ifndef SEASIDE_CAPTURE_FENCE_FIXTURE_HPP
#define SEASIDE_CAPTURE_FENCE_FIXTURE_HPP

struct wlr_renderer;
struct wlr_surface;

void capture_test_set_explicit_surface(struct wlr_surface *surface);
// The client destroyed the protocol object, but its last buffer is still shown.
void capture_test_orphan_explicit_surface(void);
void capture_test_enable_fences(struct wlr_renderer *renderer);
bool capture_test_fence_pending(void);
void capture_test_complete_fence(void);
void capture_test_disable_fences(struct wlr_renderer *renderer);

#endif
