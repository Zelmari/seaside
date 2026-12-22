#include "cursor_art.hpp"

#include <algorithm>
#include <array>
#include <cairo.h>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <new>
#include <numbers>

namespace seaside {
namespace {
constexpr double grid = 24;
constexpr double pi = std::numbers::pi;
// Where the outline of a 45 degree tip ends, in outline widths above the tip.
constexpr double tip_height = 1 + std::numbers::sqrt2;

struct Point {
    double x, y;
};
} // namespace

// Each shape is drawn twice: first grown by the outline in white, then in
// black. Cuts are white details on top of the black pass.
class CursorCanvas {
  public:
    CursorCanvas(cairo_t *cr, double scale, bool outline)
        : cr_(cr), scale_(scale), edge_(std::max(1.0, std::round(scale))), outline_(outline) {
        cairo_set_line_join(cr_, CAIRO_LINE_JOIN_MITER);
        cairo_set_miter_limit(cr_, 4);
    }

    // The outline's width in grid units. It is a whole number of pixels.
    double edge() const { return edge_ / scale_; }

    // The nearest whole pixel, but at least one, in grid units.
    double snap(double length) const { return std::max(1.0, std::round(length * scale_)) / scale_; }

    void polygon(std::initializer_list<Point> points) {
        path(points);
        cairo_close_path(cr_);
        paint_area();
    }

    // Corners are placed on whole pixels to keep straight edges sharp.
    void block(std::initializer_list<Point> points) {
        path(points, true);
        cairo_close_path(cr_);
        paint_area();
    }

    void bar(double left, double top, double right, double bottom) {
        block({{left, top}, {right, top}, {right, bottom}, {left, bottom}});
    }

    void line(std::initializer_list<Point> points, double width) {
        path(points);
        paint_line(width);
    }

    void arc(Point center, double radius, double from, double to, double width) {
        cairo_new_path(cr_);
        cairo_arc(cr_, center.x * scale_, center.y * scale_, radius * scale_, from, to);
        paint_line(width);
    }

    void disc(Point center, double radius) {
        cairo_new_path(cr_);
        cairo_arc(cr_, center.x * scale_, center.y * scale_, radius * scale_, 0, 2 * pi);
        paint_area();
    }

    // Control points of cubic segments, after the start point.
    void curve(Point start, std::initializer_list<Point> points) {
        cairo_new_path(cr_);
        cairo_move_to(cr_, start.x * scale_, start.y * scale_);
        for (auto point = points.begin(); point != points.end(); point += 3) {
            cairo_curve_to(cr_, point[0].x * scale_, point[0].y * scale_, point[1].x * scale_,
                           point[1].y * scale_, point[2].x * scale_, point[2].y * scale_);
        }
        cairo_close_path(cr_);
        paint_area();
    }

    void cut_disc(Point center, double radius) {
        if (!outline_) {
            cairo_new_path(cr_);
            cairo_arc(cr_, center.x * scale_, center.y * scale_, radius * scale_, 0, 2 * pi);
            white();
            cairo_fill(cr_);
        }
    }

    void cut_polygon(std::initializer_list<Point> points) {
        if (!outline_) {
            path(points);
            white();
            cairo_fill(cr_);
        }
    }

    void cut_line(std::initializer_list<Point> points, double width) {
        if (!outline_) {
            path(points);
            white();
            cairo_set_line_cap(cr_, CAIRO_LINE_CAP_BUTT);
            cairo_set_line_width(cr_, width * scale_);
            cairo_stroke(cr_);
        }
    }

    void cut_bar(double left, double top, double right, double bottom) {
        if (!outline_) {
            path({{left, top}, {right, top}, {right, bottom}, {left, bottom}}, true);
            white();
            cairo_fill(cr_);
        }
    }

    // A vertical cut as wide as the outline.
    void slit(double left, double top, double bottom) {
        const double aligned = std::round(left * scale_) / scale_;
        cut_bar(aligned, top, aligned + edge(), bottom);
    }

  private:
    void path(std::initializer_list<Point> points, bool snap = false) {
        cairo_new_path(cr_);
        for (const auto &point : points) {
            const double x = point.x * scale_, y = point.y * scale_;
            cairo_line_to(cr_, snap ? std::round(x) : x, snap ? std::round(y) : y);
        }
    }

    void white() { cairo_set_source_rgb(cr_, 1, 1, 1); }

    void paint_area() {
        if (outline_) {
            white();
            cairo_fill_preserve(cr_);
            cairo_set_line_width(cr_, 2 * edge_);
            cairo_stroke(cr_);
        } else {
            cairo_set_source_rgb(cr_, 0, 0, 0);
            cairo_fill(cr_);
        }
    }

    void paint_line(double width) {
        cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr_, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr_, width * scale_ + (outline_ ? 2 * edge_ : 0));
        if (outline_) {
            white();
        } else {
            cairo_set_source_rgb(cr_, 0, 0, 0);
        }
        cairo_stroke(cr_);
        cairo_set_line_join(cr_, CAIRO_LINE_JOIN_MITER);
    }

    cairo_t *cr_;
    double scale_, edge_;
    bool outline_;
};

namespace {
// The outline's tip is exactly at the origin, which is the hotspot.
void arrow(CursorCanvas &c) {
    const double x = c.edge(), y = tip_height * c.edge();
    // The wing ends on a whole pixel: y + wing is 11 at the nominal size.
    constexpr double wing = 11 - tip_height;
    c.polygon({{x, y},
               {x, y + 11.6},
               {x + 2.8, y + 9},
               {x + 4.8, y + 13.4},
               {x + 7, y + 12.4},
               {x + 5, y + wing},
               {x + wing, y + wing}});
}

void hourglass(CursorCanvas &c, double left, double top, double width, double height) {
    const double right = left + width, bottom = top + height;
    const double x = left + width / 2, y = top + height / 2;
    const double cap = height / 9, inset = width / 10, wall = 1.1;
    c.polygon({{left + inset, top},
               {right - inset, top},
               {right - inset, y - height / 5},
               {x + 1.3, y},
               {right - inset, y + height / 5},
               {right - inset, bottom},
               {left + inset, bottom},
               {left + inset, y + height / 5},
               {x - 1.3, y},
               {left + inset, y - height / 5}});
    c.bar(left, top, right, top + cap);
    c.bar(left, bottom - cap, right, bottom);
    c.cut_polygon({{left + inset + wall, top + cap},
                   {right - inset - wall, top + cap},
                   {right - inset - wall, y - height / 5 - 0.3},
                   {x, y - 0.6},
                   {left + inset + wall, y - height / 5 - 0.3}});
    c.cut_polygon({{left + inset + wall, bottom - cap},
                   {left + inset + wall, y + height / 5 + 0.3},
                   {x, y + 0.6},
                   {right - inset - wall, y + height / 5 + 0.3},
                   {right - inset - wall, bottom - cap}});
    // The sand.
    c.polygon({{x, bottom - cap - height / 6},
               {right - inset - wall, bottom - cap},
               {left + inset + wall, bottom - cap}});
}

// A two-headed arrow through the center along a unit direction.
void double_arrow(CursorCanvas &c, Point along, double reach, double head, double half_shaft) {
    const Point across{-along.y, along.x};
    const double middle = c.snap(12);
    half_shaft = c.snap(half_shaft);
    // A diagonal head has upright edges, so its tip must be on whole pixels.
    const double part = std::max(std::abs(along.x), std::abs(along.y));
    reach = c.snap(reach * part) / part;
    const auto at = [&](double forward, double side) {
        return Point{middle + along.x * forward + across.x * side,
                     middle + along.y * forward + across.y * side};
    };
    c.polygon({at(-reach, 0), at(-reach + head, head), at(-reach + head, half_shaft),
               at(reach - head, half_shaft), at(reach - head, head), at(reach, 0),
               at(reach - head, -head), at(reach - head, -half_shaft),
               at(-reach + head, -half_shaft), at(-reach + head, -head)});
}

void horizontal(CursorCanvas &c) {
    double_arrow(c, {1, 0}, 9, 4, 1);
}
void vertical(CursorCanvas &c) {
    double_arrow(c, {0, 1}, 9, 4, 1);
}
constexpr double diagonal = std::numbers::sqrt2 / 2;
void falling(CursorCanvas &c) {
    double_arrow(c, {diagonal, diagonal}, 9, 4, 1);
}
void rising(CursorCanvas &c) {
    double_arrow(c, {diagonal, -diagonal}, 9, 4, 1);
}
void four_way(CursorCanvas &c) {
    double_arrow(c, {1, 0}, 10, 3, 1);
    double_arrow(c, {0, 1}, 10, 3, 1);
}

void column(CursorCanvas &c) {
    c.bar(11, 4, 13, 20);
    c.block({{2, 12}, {6, 8}, {6, 11}, {11, 11}, {11, 13}, {6, 13}, {6, 16}});
    c.block({{22, 12}, {18, 8}, {18, 11}, {13, 11}, {13, 13}, {18, 13}, {18, 16}});
}

void row(CursorCanvas &c) {
    c.bar(4, 11, 20, 13);
    c.block({{12, 2}, {8, 6}, {11, 6}, {11, 11}, {13, 11}, {13, 6}, {16, 6}});
    c.block({{12, 22}, {8, 18}, {11, 18}, {11, 13}, {13, 13}, {13, 18}, {16, 18}});
}

void all_scroll(CursorCanvas &c) {
    c.disc({12, 12}, 2);
    c.block({{12, 2}, {9, 5}, {15, 5}});
    c.block({{12, 22}, {9, 19}, {15, 19}});
    c.block({{2, 12}, {5, 9}, {5, 15}});
    c.block({{22, 12}, {19, 9}, {19, 15}});
}

void text(CursorCanvas &c) {
    c.block({{8, 3},
             {16, 3},
             {16, 5},
             {13, 5},
             {13, 19},
             {16, 19},
             {16, 21},
             {8, 21},
             {8, 19},
             {11, 19},
             {11, 5},
             {8, 5}});
}

void vertical_text(CursorCanvas &c) {
    c.block({{3, 8},
             {5, 8},
             {5, 11},
             {19, 11},
             {19, 8},
             {21, 8},
             {21, 16},
             {19, 16},
             {19, 13},
             {5, 13},
             {5, 16},
             {3, 16}});
}

void crosshair(CursorCanvas &c) {
    c.bar(11, 2, 13, 9);
    c.bar(11, 15, 13, 22);
    c.bar(2, 11, 9, 13);
    c.bar(15, 11, 22, 13);
}

void plus(CursorCanvas &c, double left, double top, double size, double thick) {
    const double a = (size - thick) / 2, b = a + thick;
    c.block({{left + a, top},
             {left + b, top},
             {left + b, top + a},
             {left + size, top + a},
             {left + size, top + b},
             {left + b, top + b},
             {left + b, top + size},
             {left + a, top + size},
             {left + a, top + b},
             {left, top + b},
             {left, top + a},
             {left + a, top + a}});
}

void cell(CursorCanvas &c) {
    plus(c, 4, 4, 16, 6);
    c.cut_bar(11, 6, 13, 18);
    c.cut_bar(6, 11, 18, 13);
}

void prohibited(CursorCanvas &c, Point at, double radius, double width) {
    const double reach = radius * diagonal;
    c.disc(at, radius + width / 2);
    c.cut_disc(at, radius - width / 2);
    c.line({{at.x - reach, at.y - reach}, {at.x + reach, at.y + reach}}, width);
}

void question(CursorCanvas &c, Point center) {
    c.arc({center.x, center.y}, 2.6, pi, 2.45 * pi, 2);
    c.line({{center.x + 0.4, center.y + 2.6}, {center.x, center.y + 3.6}, {center.x, center.y + 4}},
           2);
    c.disc({center.x, center.y + 7.3}, 1.3);
}

void magnifier(CursorCanvas &c) {
    c.line({{15.2, 15.2}, {20, 20}}, 3);
    c.disc({10, 10}, 7.5);
    c.cut_disc({10, 10}, 5.5);
}

// Fingers point up. Their tops differ between the open and closed hands.
void palm(CursorCanvas &c, double top) {
    c.curve({7, top}, {{7, top},
                       {19, top},
                       {19, top},
                       {19, 17},
                       {18.6, 18.6},
                       {17, 21},
                       {17, 21},
                       {9.5, 21},
                       {9.5, 21},
                       {8.6, 19.4},
                       {7.4, 18.6},
                       {6, 16.4}});
}

void context_menu(CursorCanvas &c) {
    arrow(c);
    c.bar(12, 11, 21, 22);
    c.cut_bar(14, 13, 19, 14);
    c.cut_bar(14, 16, 19, 17);
    c.cut_bar(14, 19, 19, 20);
}

void help(CursorCanvas &c) {
    arrow(c);
    question(c, {17, 12});
}

void pointer(CursorCanvas &c) {
    c.line({{8.5, 2.5}, {8.5, 13}}, 3);
    c.line({{12, 9}, {12, 14}}, 3);
    c.line({{15, 10}, {15, 14}}, 3);
    c.line({{17.7, 11.3}, {17.7, 14}}, 2.6);
    c.line({{4.6, 12.6}, {8, 16.5}}, 2.8);
    palm(c, 13);
    c.slit(10, 9, 14);
    c.slit(13, 10, 14);
    c.slit(16, 11, 14);
}

void grab(CursorCanvas &c) {
    c.line({{8.5, 5}, {8.5, 13}}, 3);
    c.line({{12, 3.5}, {12, 14}}, 3);
    c.line({{15, 4.5}, {15, 14}}, 3);
    c.line({{17.7, 7.3}, {17.7, 14}}, 2.6);
    c.line({{4.6, 12.6}, {8, 16.5}}, 2.8);
    palm(c, 13);
    c.slit(10, 4, 12);
    c.slit(13, 4, 12);
    c.slit(16, 6, 12);
}

void grabbing(CursorCanvas &c) {
    c.line({{8.5, 9.5}, {8.5, 13}}, 3);
    c.line({{12, 8.8}, {12, 14}}, 3);
    c.line({{15, 9.2}, {15, 14}}, 3);
    c.line({{17.7, 10.3}, {17.7, 14}}, 2.6);
    c.line({{6, 13.6}, {8, 16.5}}, 2.8);
    palm(c, 13);
    c.slit(10, 8, 12);
    c.slit(13, 8, 12);
    c.slit(16, 9, 12);
}

void wait(CursorCanvas &c) {
    hourglass(c, 6, 3, 12, 18);
}

void progress(CursorCanvas &c) {
    arrow(c);
    hourglass(c, 12, 10, 9, 13);
}

void copy(CursorCanvas &c) {
    arrow(c);
    plus(c, 13, 12, 9, 3);
}

void alias(CursorCanvas &c) {
    arrow(c);
    c.arc({19, 19}, 5, pi, 1.5 * pi, 2.4);
    c.polygon({{18.4, 10}, {18.4, 18}, {22.6, 14}});
}

void no_drop(CursorCanvas &c) {
    arrow(c);
    prohibited(c, {17, 16.5}, 4.2, 1.8);
}

void not_allowed(CursorCanvas &c) {
    prohibited(c, {12, 12}, 7.7, 2.6);
}

void zoom_in(CursorCanvas &c) {
    magnifier(c);
    c.bar(7, 9, 13, 11);
    c.bar(9, 7, 11, 13);
}

void zoom_out(CursorCanvas &c) {
    magnifier(c);
    c.bar(7, 9, 13, 11);
}

void up_arrow(CursorCanvas &c) {
    c.block({{12, 3}, {7, 8}, {11, 8}, {11, 20}, {13, 20}, {13, 8}, {17, 8}});
}

void x_cursor(CursorCanvas &c) {
    c.line({{6, 6}, {18, 18}}, 3.2);
    c.line({{18, 6}, {6, 18}}, 3.2);
}

void pencil(CursorCanvas &c) {
    c.polygon({{2, 22}, {3.6, 16}, {16.4, 3.2}, {20.8, 7.6}, {8, 20.4}});
    c.cut_line({{14, 5.6}, {18.4, 10}}, 1.2);
}

constexpr std::array shapes{
    CursorShape{"default", arrow, 0, 0,
                "left_ptr arrow top_left_arrow left_arrow right_ptr size-bdiag"},
    CursorShape{"context-menu", context_menu, 0, 0, "08ffe1e65f80fcfdf9fff11263e74c48", "default"},
    CursorShape{"help", help, 0, 0,
                "question_arrow whats_this left_ptr_help gumby "
                "5c6cd98b3f3ebcb1f9c7f1c204630408 d9ce0ab605698f320427677b458ad60b"},
    CursorShape{"pointer", pointer, 8.5, 1,
                "hand2 hand1 hand pointing_hand "
                "9d800788f1b08800ae810202380a0822 e29285e634086352946a0e7090d73106"},
    CursorShape{"progress", progress, 0, 0,
                "left_ptr_watch half-busy 00000000000000020006000e7e9ffc3f "
                "08e8e1c95fe2fc01f976f1e063a24ccd 3ecb610c1bf2410f44200f48c40d3599"},
    CursorShape{"wait", wait, 12, 12, "watch 0426c94ea35c87780ff01dc239897213"},
    CursorShape{"cell", cell, 12, 12, "plus", "crosshair"},
    CursorShape{"crosshair", crosshair, 12, 12,
                "cross tcross cross_reverse diamond_cross target color-picker"},
    CursorShape{"text", text, 12, 12, "xterm ibeam"},
    CursorShape{"vertical-text", vertical_text, 12, 12, "048008013003cff3c00c801001200000", "text"},
    CursorShape{"alias", alias, 0, 0,
                "0876e1c15ff2fc01f906f1c363074c0f dnd-link link 3085a0e285430894940527032f8b26df "
                "640fb0e74195791501fd1ed57b41487f a2a266d0498c3109214a4fbd64ab0fc8"},
    CursorShape{"copy", copy, 0, 0,
                "08ffe1cb5fe6fc01f906f1c063814ccf dnd-copy 1081e37283d90000800003c07f3ef6bf "
                "6407b0e94181790501fd1e167b474872 b66166c04f8c3109214a4fbd64a50fc8"},
    CursorShape{"move", four_way, 12, 12,
                "fleur size_all dnd-move 4498f0e0c1937ffe01fd06f973665830 "
                "9081237383d90e509aa00f00170e968f"},
    CursorShape{"no-drop", no_drop, 0, 0, "dnd-no-drop", "not-allowed"},
    CursorShape{"not-allowed", not_allowed, 12, 12,
                "03b6e0fcb3499374a867d041f52298f0 forbidden crossed_circle circle "
                "03b6e0fcb3499374a867c041f52298f0"},
    CursorShape{"grab", grab, 12, 12, "openhand 5aca4d189052212118709018842178c0"},
    CursorShape{"grabbing", grabbing, 12, 12,
                "closedhand dnd-none 208530c400c041818281048008011002 "
                "fcf21c00b30f7e3f83fe0dfd12e71cff"},
    CursorShape{"e-resize", horizontal, 12, 12, "right_side right_tee", "ew-resize"},
    CursorShape{"n-resize", vertical, 12, 12, "top_side top_tee", "ns-resize"},
    CursorShape{"ne-resize", rising, 12, 12, "top_right_corner ur_angle", "nesw-resize"},
    CursorShape{"nw-resize", falling, 12, 12, "top_left_corner ul_angle", "nwse-resize"},
    CursorShape{"s-resize", vertical, 12, 12, "bottom_side bottom_tee", "ns-resize"},
    CursorShape{"se-resize", falling, 12, 12, "bottom_right_corner lr_angle", "nwse-resize"},
    CursorShape{"sw-resize", rising, 12, 12, "bottom_left_corner ll_angle", "nesw-resize"},
    CursorShape{"w-resize", horizontal, 12, 12, "left_side left_tee", "ew-resize"},
    CursorShape{"ew-resize", horizontal, 12, 12,
                "sb_h_double_arrow h_double_arrow size_hor size-hor sb_left_arrow sb_right_arrow "
                "028006030e0e7ebffc7f7070c0600140"},
    CursorShape{"ns-resize", vertical, 12, 12,
                "sb_v_double_arrow v_double_arrow double_arrow size_ver size-ver sb_down_arrow "
                "00008160000006810000408080010102"},
    CursorShape{"nesw-resize", rising, 12, 12,
                "50585d75b494802d0151028115016902 fd_double_arrow size_bdiag "
                "fcf1c3c7cd4491d801f1e1c78f100000"},
    CursorShape{"nwse-resize", falling, 12, 12,
                "38c5dff7c7b8962045400281044508d2 bd_double_arrow size_fdiag size-fdiag "
                "c7088f0f3e6c8088236ef8e1e3e70000"},
    CursorShape{"col-resize", column, 12, 12, "split_h 14fef782d02440884392942c11205230",
                "ew-resize"},
    CursorShape{"row-resize", row, 12, 12, "split_v 2870a09082c103050810ffdffffe0204", "ns-resize"},
    CursorShape{"all-scroll", all_scroll, 12, 12, "", "move"},
    CursorShape{"zoom-in", zoom_in, 10, 10, "f41c0e382c94c0958e07017e42b00462 zoom_in"},
    CursorShape{"zoom-out", zoom_out, 10, 10, "f41c0e382c97c0938e07017e42800402 zoom_out"},
    CursorShape{"dnd-ask", help, 0, 0, "", "help"},
    CursorShape{"all-resize", four_way, 12, 12, "", "move"},
    // Outside cursor-shape and CSS, but in the X11 cursor font.
    CursorShape{"up-arrow", up_arrow, 12, 1, "up_arrow sb_up_arrow center_ptr"},
    CursorShape{"x-cursor", x_cursor, 12, 12, "X_cursor pirate"},
    CursorShape{"pencil", pencil, 2, 22, "draft_large draft_small"},
};

using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;
using Context = std::unique_ptr<cairo_t, decltype(&cairo_destroy)>;
} // namespace

std::span<const CursorShape> cursor_shapes() noexcept {
    return shapes;
}

const CursorShape *find_cursor_shape(std::string_view name) noexcept {
    const auto found = std::ranges::find(shapes, name, &CursorShape::name);
    return found == shapes.end() ? nullptr : &*found;
}

CursorImage draw_cursor(const CursorShape &shape, int size) {
    const double scale = size / grid;
    CursorImage image{size,
                      size,
                      std::min(size - 1, static_cast<int>(shape.hotspot_x * scale)),
                      std::min(size - 1, static_cast<int>(shape.hotspot_y * scale)),
                      {}};
    image.pixels.resize(static_cast<std::size_t>(size) * static_cast<std::size_t>(size));
    // Cairo's ARGB32 rows are packed at every width.
    const Surface surface(
        cairo_image_surface_create_for_data(reinterpret_cast<unsigned char *>(image.pixels.data()),
                                            CAIRO_FORMAT_ARGB32, size, size, size * 4),
        cairo_surface_destroy);
    const Context context(cairo_create(surface.get()), cairo_destroy);
    for (const bool outline : {true, false}) {
        CursorCanvas canvas(context.get(), scale, outline);
        shape.draw(canvas);
    }
    cairo_surface_flush(surface.get());
    if (cairo_status(context.get()) != CAIRO_STATUS_SUCCESS) {
        throw std::bad_alloc();
    }
    return image;
}

} // namespace seaside
