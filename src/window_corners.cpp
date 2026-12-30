#include "window_corners.hpp"
#include "wlr_compat.hpp"

#include <cmath>
#include <drm_fourcc.h>
#include <new>

extern "C" {
#include <wlr/interfaces/wlr_buffer.h>
}

namespace seaside {

namespace {

struct corner_buffer {
    wlr_buffer base;
    std::vector<std::uint32_t> pixels;
};

void destroy_corner_buffer(wlr_buffer *base) noexcept {
    corner_buffer *buffer = wl_container_of(base, buffer, base);
    delete buffer;
}

bool corner_buffer_data(wlr_buffer *base, uint32_t flags, void **data, uint32_t *format,
                        size_t *stride) noexcept {
    corner_buffer *buffer = wl_container_of(base, buffer, base);
    if (flags != WLR_BUFFER_DATA_PTR_ACCESS_READ) {
        return false;
    }
    *data = buffer->pixels.data();
    *format = DRM_FORMAT_ARGB8888;
    *stride = static_cast<size_t>(base->width) * 4;
    return true;
}

void end_corner_buffer_data(wlr_buffer *) noexcept {}

const wlr_buffer_impl corner_buffer_impl = {
    .destroy = destroy_corner_buffer,
    .get_dmabuf = nullptr,
    .get_shm = nullptr,
    .begin_data_ptr_access = corner_buffer_data,
    .end_data_ptr_access = end_corner_buffer_data,
};

} // namespace

int corner_piece_pixels(const CornerShape &shape) noexcept {
    if (shape.radius <= 0 || !(shape.scale > 0)) {
        return 0;
    }
    return static_cast<int>(std::ceil(static_cast<double>(shape.radius) * shape.scale - 1e-6));
}

std::vector<std::uint8_t> corner_coverage(const CornerShape &shape) {
    const int pixels = corner_piece_pixels(shape);
    std::vector<std::uint8_t> coverage(static_cast<size_t>(pixels) * pixels);
    const double outer = shape.radius;
    const double inner = shape.radius > shape.border_width ? outer - shape.border_width : 0;
    // The centre of the curve, at the inner corner of the piece.
    const bool right =
        shape.corner == WindowCorner::top_right || shape.corner == WindowCorner::bottom_right;
    const bool bottom =
        shape.corner == WindowCorner::bottom_left || shape.corner == WindowCorner::bottom_right;
    const double cx = right ? 0 : outer, cy = bottom ? 0 : outer;
    constexpr int samples = 4;
    for (int y = 0; y < pixels; ++y) {
        for (int x = 0; x < pixels; ++x) {
            int inside = 0;
            for (int sy = 0; sy < samples; ++sy) {
                for (int sx = 0; sx < samples; ++sx) {
                    const double lx = (x + (sx + 0.5) / samples) / shape.scale - cx;
                    const double ly = (y + (sy + 0.5) / samples) / shape.scale - cy;
                    const double distance = std::hypot(lx, ly);
                    inside += distance <= outer && distance >= inner;
                }
            }
            coverage[static_cast<size_t>(y) * pixels + x] = static_cast<std::uint8_t>(
                (inside * 255 + samples * samples / 2) / (samples * samples));
        }
    }
    return coverage;
}

wlr_buffer *create_corner_buffer(const CornerShape &shape, std::uint32_t rgb) noexcept {
    const int pixels = corner_piece_pixels(shape);
    if (pixels <= 0) {
        return nullptr;
    }
    auto *buffer = new (std::nothrow) corner_buffer{};
    if (!buffer) {
        return nullptr;
    }
    try {
        const auto coverage = corner_coverage(shape);
        buffer->pixels.resize(coverage.size());
        const std::uint32_t r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
        for (size_t i = 0; i < coverage.size(); ++i) {
            const std::uint32_t a = coverage[i];
            buffer->pixels[i] = a << 24 | ((r * a + 127) / 255) << 16 | ((g * a + 127) / 255) << 8 |
                                ((b * a + 127) / 255);
        }
    } catch (...) {
        delete buffer;
        return nullptr;
    }
    wlr_buffer_init(&buffer->base, &corner_buffer_impl, pixels, pixels);
    return &buffer->base;
}

ContentCorner content_corner(int radius, int border_width) noexcept {
    if (radius <= 0) {
        return {0, 0};
    }
    if (border_width <= 0) {
        return {static_cast<float>(radius), 0};
    }
    const int inner = radius - border_width;
    // Half a pixel diagonal: a pixel whose centre lies further out is fully
    // outside the curve.
    return inner > 0 ? ContentCorner{static_cast<float>(inner), 0.71f} : ContentCorner{0, 0};
}

} // namespace seaside
