#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

// The built-in Seaside cursor set. Every shape is drawn with cairo on a grid
// of 24 units, so the compositor can render the exact size an output needs and
// the build can write the same artwork as an XCursor theme.
namespace seaside {

inline constexpr char builtin_cursor_theme[] = "Seaside";
inline constexpr int default_cursor_size = 24;
inline constexpr int min_cursor_size = 8;
inline constexpr int max_cursor_size = 128;

// Premultiplied ARGB8888 in native byte order, without row padding.
struct CursorImage {
    int width = 0;
    int height = 0;
    int hotspot_x = 0;
    int hotspot_y = 0;
    std::vector<std::uint32_t> pixels;
};

class CursorCanvas;

struct CursorShape {
    // The CSS and wp_cursor_shape_v1 name.
    std::string_view name;
    void (*draw)(CursorCanvas &);
    // On the 24 unit grid.
    double hotspot_x, hotspot_y;
    // Names that X11 programs and toolkits look up, separated by spaces. The
    // hexadecimal ones are libXcursor's hashes of classic cursor bitmaps.
    std::string_view aliases;
    // The shape to look for in a theme that lacks this one.
    std::string_view substitute = {};
};

std::span<const CursorShape> cursor_shapes() noexcept;
// Null when no shape has this name.
const CursorShape *find_cursor_shape(std::string_view name) noexcept;

// A size-by-size image. Throws std::bad_alloc when cairo runs out of memory.
CursorImage draw_cursor(const CursorShape &shape, int size);

} // namespace seaside
