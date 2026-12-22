#pragma once

#include "cursor_art.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct wlr_xcursor_theme;

namespace seaside {

// XCURSOR_THEME and XCURSOR_SIZE as Seaside received them. Read these before
// the session replaces them with the choice it publishes to applications.
struct CursorEnvironment {
    std::string theme;
    std::string size;
    static CursorEnvironment read();
};

struct CursorChoice {
    std::string theme = builtin_cursor_theme;
    int size = default_cursor_size;
    // "config", "environment", "user-default" or "built-in".
    std::string_view theme_source = "built-in";
    std::string_view size_source = "built-in";
    // Why a requested theme or size is not in use, or empty.
    std::string message;
    bool operator==(const CursorChoice &) const = default;
};

// The strongest usable choice: the config, the environment, the user's own
// default theme, then the built-in set. The distribution's default theme is
// not consulted. An unusable theme selects the built-in set, not the next one.
CursorChoice choose_cursor(const std::optional<std::string> &theme, std::optional<int> size,
                           const CursorEnvironment &environment);

// Images for the compositor's own pointer, in an output's physical pixels.
class CursorTheme {
  public:
    CursorTheme(std::string_view name, int size);

    // Read a theme's files for this output scale now rather than at the first
    // use of a shape. The built-in set has no files.
    void prepare(double scale);

    // Never larger than limit in either direction. A shape the theme lacks
    // comes from the built-in set.
    CursorImage image(const CursorShape &shape, double scale, int limit);

  private:
    struct ThemeDeleter {
        void operator()(wlr_xcursor_theme *theme) const noexcept;
    };
    struct Loaded {
        int pixels;
        std::unique_ptr<wlr_xcursor_theme, ThemeDeleter> theme;
    };
    const wlr_xcursor_theme *load(int pixels);
    int pixels(double scale) const noexcept;

    std::string name_;
    int size_;
    std::vector<Loaded> loaded_;
};

// Resample a client's image, which covers width by height logical pixels with
// its hotspot in logical pixels, for an output scale.
CursorImage scale_client_cursor(const CursorImage &image, int width, int height, double scale,
                                int limit);

// wlroots converts a cursor's size and hotspot to logical pixels and back,
// losing fractions. Pad the image so that both survive at this scale and the
// image is shown pixel for pixel.
CursorImage align_cursor(CursorImage image, float scale);

} // namespace seaside
