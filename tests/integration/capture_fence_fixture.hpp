#ifndef SEASIDE_CAPTURE_FENCE_FIXTURE_HPP
#define SEASIDE_CAPTURE_FENCE_FIXTURE_HPP

struct wlr_renderer;

void capture_test_enable_fences(struct wlr_renderer *renderer);
bool capture_test_fence_pending(void);
void capture_test_complete_fence(void);
void capture_test_disable_fences(struct wlr_renderer *renderer);
// Control dispatch independently of the actual GPU fence. The callback
// still observes the real sync_file when delivery resumes.
void capture_test_hold_dma_completion();
bool capture_test_dma_completed();
void capture_test_deliver_dma_completion();
enum class DmaFault {
    none,
    begin,
    target_acquire,
    source_acquire,
    explicit_acquire,
    missing_fence,
    submit,
    publish,
    completion
};
bool capture_test_fail_begin(int width, int height);
void capture_test_dma_fault(DmaFault fault);
unsigned capture_test_dma_drains();
unsigned capture_test_dma_submissions();
void capture_test_block_next_draw(int fd);
void capture_test_wait_before_texture();
bool capture_test_last_draw_pending();

#endif
