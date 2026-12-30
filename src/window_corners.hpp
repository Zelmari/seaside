#ifndef SEASIDE_WINDOW_CORNERS_HPP
#define SEASIDE_WINDOW_CORNERS_HPP

#include <cstdint>
#include <vector>

struct wlr_buffer;

namespace seaside {

enum class WindowCorner { top_left, top_right, bottom_left, bottom_right };

// The rounded border of a window: a ring between radius and radius - width,
// both in logical pixels, drawn in four square corner pieces radius wide.
struct CornerShape {
    int radius;
    int border_width;
    float scale;
    WindowCorner corner;
    bool operator==(const CornerShape &) const = default;
};

// Pixels along each side of a piece: radius * scale, rounded up.
int corner_piece_pixels(const CornerShape &shape) noexcept;
// Coverage of each piece pixel by the ring, 0..255, row by row.
std::vector<std::uint8_t> corner_coverage(const CornerShape &shape);
// Premultiplied ARGB8888 piece in an RGB colour. Null without memory.
wlr_buffer *create_corner_buffer(const CornerShape &shape, std::uint32_t rgb) noexcept;

// How the window content is cut: pixels further than radius + margin from
// the centre of a corner's curve. With a border, the margin keeps every pixel
// the inner curve touches, so the border's soft inner edge covers the steps.
struct ContentCorner {
    float radius, margin;
    bool operator==(const ContentCorner &) const = default;
};
ContentCorner content_corner(int radius, int border_width) noexcept;

} // namespace seaside

#endif
