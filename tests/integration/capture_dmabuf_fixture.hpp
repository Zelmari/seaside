#pragma once

#include <cstdint>
#include <sys/types.h>

struct gbm_bo;
struct gbm_device;
struct wl_buffer;
struct zwp_linux_dmabuf_v1;
struct zwp_linux_dmabuf_feedback_v1;

struct DmaFeedback {
    bool done, xrgb_linear, argb_linear;
    dev_t main_device;
    zwp_linux_dmabuf_feedback_v1 *request(zwp_linux_dmabuf_v1 *factory);
};

struct DmaTarget {
    gbm_device *device = nullptr;
    gbm_bo *bo = nullptr;
    int drm_fd = -1;
    ~DmaTarget();
    bool allocate(const DmaFeedback &feedback, uint32_t width, uint32_t height, uint32_t format);
    wl_buffer *export_buffer(zwp_linux_dmabuf_v1 *factory, uint64_t modifier) const;
    bool pixels_match(uint32_t background, uint32_t cursor, int x, int y, int cursor_size) const;
    bool add_reader(int fence_fd) const;
};
