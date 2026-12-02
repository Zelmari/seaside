#pragma once

struct wlr_box;
struct wlr_buffer;
struct wlr_renderer;

namespace seaside {
bool legacy_dma_renderer_supported(wlr_renderer *renderer) noexcept;
// 0 = active, 1 = successful completion, negative = failed/unknown.
int capture_sync_file_status(int fd) noexcept;

struct DmaSubmission {
    // If drawing began, either this fence covers every draw or the GLES
    // context was synchronously drained before returning.
    int fence_fd = -1;
    bool success = false;
};
DmaSubmission submit_legacy_dma(wlr_renderer *renderer, wlr_buffer *source, wlr_buffer *target,
                                const wlr_box &box) noexcept;
} // namespace seaside
