#include "capture_dmabuf_fixture.hpp"

#include "linux-dmabuf-v1-client-protocol.h"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

zwp_linux_dmabuf_feedback_v1 *DmaFeedback::request(zwp_linux_dmabuf_v1 *factory) {
    static constexpr zwp_linux_dmabuf_feedback_v1_listener listener{
        .done = [](void *data, auto *) { static_cast<DmaFeedback *>(data)->done = true; },
        .format_table =
            [](void *data, auto *, int fd, uint32_t size) {
                struct Entry {
                    uint32_t format, padding;
                    uint64_t modifier;
                };
                auto *table =
                    static_cast<const Entry *>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
                close(fd);
                if (table != MAP_FAILED) {
                    auto *feedback = static_cast<DmaFeedback *>(data);
                    // The renderer's default feedback has one main-device tranche.
                    for (size_t i = 0; i < size / sizeof(Entry); ++i) {
                        if (table[i].modifier == DRM_FORMAT_MOD_LINEAR) {
                            feedback->xrgb_linear |= table[i].format == DRM_FORMAT_XRGB8888;
                            feedback->argb_linear |= table[i].format == DRM_FORMAT_ARGB8888;
                        }
                    }
                    munmap(const_cast<Entry *>(table), size);
                }
            },
        .main_device =
            [](void *data, auto *, wl_array *device) {
                if (device->size == sizeof(dev_t)) {
                    memcpy(&static_cast<DmaFeedback *>(data)->main_device, device->data,
                           sizeof(dev_t));
                }
            },
        .tranche_done = [](void *, auto *) {},
        .tranche_target_device = [](void *, auto *, wl_array *) {},
        .tranche_formats = [](void *, auto *, wl_array *) {},
        .tranche_flags = [](void *, auto *, uint32_t) {},
    };
    auto *resource = zwp_linux_dmabuf_v1_get_default_feedback(factory);
    zwp_linux_dmabuf_feedback_v1_add_listener(resource, &listener, this);
    return resource;
}

DmaTarget::~DmaTarget() {
    if (bo) {
        gbm_bo_destroy(bo);
    }
    if (device) {
        gbm_device_destroy(device);
    }
    if (drm_fd >= 0) {
        close(drm_fd);
    }
}

bool DmaTarget::allocate(const DmaFeedback &feedback, uint32_t width, uint32_t height,
                         uint32_t format) {
    if (!((format == DRM_FORMAT_XRGB8888 && feedback.xrgb_linear) ||
          (format == DRM_FORMAT_ARGB8888 && feedback.argb_linear))) {
        return false;
    }
    drmDevicePtr gpu;
    if (drmGetDeviceFromDevId(feedback.main_device, 0, &gpu) != 0) {
        return false;
    }
    if (gpu->available_nodes & (1 << DRM_NODE_RENDER)) {
        drm_fd = open(gpu->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
    }
    drmFreeDevice(&gpu);
    if (drm_fd < 0) {
        return false;
    }
    device = gbm_create_device(drm_fd);
    constexpr uint64_t linear = DRM_FORMAT_MOD_LINEAR;
    if (device) {
        bo = gbm_bo_create_with_modifiers2(device, width, height, format, &linear, 1,
                                           GBM_BO_USE_RENDERING);
    }
    return bo && gbm_bo_get_modifier(bo) == linear;
}

wl_buffer *DmaTarget::export_buffer(zwp_linux_dmabuf_v1 *factory, uint64_t modifier) const {
    auto *params = zwp_linux_dmabuf_v1_create_params(factory);
    for (int plane = 0; plane < gbm_bo_get_plane_count(bo); ++plane) {
        const int fd = gbm_bo_get_fd_for_plane(bo, plane);
        if (fd < 0) {
            zwp_linux_buffer_params_v1_destroy(params);
            return nullptr;
        }
        zwp_linux_buffer_params_v1_add(params, fd, plane, gbm_bo_get_offset(bo, plane),
                                       gbm_bo_get_stride_for_plane(bo, plane), modifier >> 32,
                                       modifier);
        close(fd);
    }
    auto *buffer = zwp_linux_buffer_params_v1_create_immed(
        params, gbm_bo_get_width(bo), gbm_bo_get_height(bo), gbm_bo_get_format(bo), 0);
    zwp_linux_buffer_params_v1_destroy(params);
    return buffer;
}

bool DmaTarget::add_reader(int fence_fd) const {
    dma_buf_import_sync_file fence{.flags = DMA_BUF_SYNC_READ, .fd = fence_fd};
    const int fd = gbm_bo_get_fd_for_plane(bo, 0);
    if (fd < 0) {
        return false;
    }
    const bool ok = drmIoctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &fence) == 0;
    close(fd);
    return ok;
}

bool DmaTarget::pixels_match(uint32_t background, uint32_t cursor, int x, int y, int size) const {
    const auto width = gbm_bo_get_width(bo), height = gbm_bo_get_height(bo);
    const auto stride = gbm_bo_get_stride_for_plane(bo, 0), offset = gbm_bo_get_offset(bo, 0);
    const size_t bytes = offset + height * stride;
    const int fd = gbm_bo_get_fd_for_plane(bo, 0);
    if (fd < 0) {
        return false;
    }
    void *mapping = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    dma_buf_sync sync{.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    if (mapping == MAP_FAILED || drmIoctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
        if (mapping != MAP_FAILED) {
            munmap(mapping, bytes);
        }
        close(fd);
        return false;
    }
    auto *pixels = reinterpret_cast<const uint32_t *>(static_cast<const char *>(mapping) + offset);
    bool match = true;
    for (int row = 0; row < int(height); ++row) {
        for (int col = 0; col < int(width); ++col) {
            const bool inside = row >= y && row < y + size && col >= x && col < x + size;
            const auto pixel = pixels[row * (stride / 4) + col] & 0xffffff;
            if (pixel != (inside ? cursor : background)) {
                if (match) {
                    fprintf(stderr, "DMA pixel at (%d,%d) expected %06x, got %06x\n", col, row,
                            inside ? cursor : background, pixel);
                }
                match = false;
            }
        }
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    const bool ended = drmIoctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0;
    munmap(mapping, bytes);
    close(fd);
    return match && ended;
}
