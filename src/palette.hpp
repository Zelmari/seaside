#ifndef SEASIDE_PALETTE_HPP
#define SEASIDE_PALETTE_HPP

#include "config.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace seaside {

struct PixelImage;

// Names a config can use as "colors:NAME", in the order they are written out.
// The scheme roles come in a dark and a light version, the tones only once.
inline constexpr auto palette_scheme_roles = std::to_array<std::string_view>({
    "background",     "surface",   "surface_variant", "foreground", "foreground_muted", "accent",
    "accent_variant", "on_accent", "color0",          "color1",     "color2",           "color3",
    "color4",         "color5",    "color6",          "color7",     "color8",           "color9",
    "color10",        "color11",   "color12",         "color13",    "color14",          "color15",
});
inline constexpr auto palette_tone_roles = std::to_array<std::string_view>({
    "accent_100",
    "accent_200",
    "accent_300",
    "accent_400",
    "accent_500",
    "accent_600",
    "accent_700",
    "accent_800",
    "accent_900",
});
inline constexpr std::string_view palette_reference_prefix = "colors:";

constexpr bool is_palette_role(std::string_view name) noexcept {
    for (const auto role : palette_scheme_roles) {
        if (role == name) {
            return true;
        }
    }
    for (const auto role : palette_tone_roles) {
        if (role == name) {
            return true;
        }
    }
    return false;
}

// Colors are 0xRRGGBB.
struct Palette {
    using Scheme = std::array<std::uint32_t, palette_scheme_roles.size()>;
    struct Sample {
        std::uint32_t color = 0;
        double weight = 0; // Share of the image, 0..1.
        bool operator==(const Sample &) const = default;
    };
    Scheme dark{};
    Scheme light{};
    std::array<std::uint32_t, palette_tone_roles.size()> tones{};
    // The main colors of the image, most common first.
    std::vector<Sample> extracted;
    bool operator==(const Palette &) const = default;

    std::optional<std::uint32_t> color(std::string_view role, ColorScheme scheme) const noexcept {
        const auto &roles = scheme == ColorScheme::dark ? dark : light;
        for (std::size_t i = 0; i < palette_scheme_roles.size(); ++i) {
            if (palette_scheme_roles[i] == role) {
                return roles[i];
            }
        }
        for (std::size_t i = 0; i < palette_tone_roles.size(); ++i) {
            if (palette_tone_roles[i] == role) {
                return tones[i];
            }
        }
        return {};
    }
};

// A color setting: the role it names, or else its fixed color. A missing
// palette or role falls back to the fixed color.
inline std::uint32_t resolve_color(std::uint32_t fixed, const std::optional<std::string> &role,
                                   const Palette *palette, ColorScheme scheme) noexcept {
    if (role && palette) {
        if (const auto color = palette->color(*role, scheme)) {
            return *color;
        }
    }
    return fixed;
}

// Deterministic: the same pixels always give the same palette. Reads at most
// a few thousand pixels, so it costs about the same for every image size.
Palette extract_palette(const PixelImage &image);
// The palette of an image that has only this color, like the bundled black one.
Palette palette_from_color(std::uint32_t rgb);

std::string palette_hex(std::uint32_t rgb);
// WCAG 2 contrast ratio, 1..21.
double contrast_ratio(std::uint32_t first, std::uint32_t second) noexcept;

// What colors.json and the colors.changed event contain.
struct PaletteSource {
    std::optional<std::string> wallpaper; // Unset for the bundled wallpaper.
    ColorScheme scheme = ColorScheme::dark;
};
std::string palette_json_text(const Palette &palette, const PaletteSource &source);

// The generated files, by name.
std::vector<std::pair<std::string, std::string>> palette_files(const Palette &palette,
                                                               const PaletteSource &source);
// Replaces {{role}} with #rrggbb, {{role.hex}} with rrggbb and {{role.rgb}}
// with "r, g, b". Also dark.role and light.role, and wallpaper. Other text,
// including unknown names, stays as it is.
std::string render_palette_template(std::string_view text, const Palette &palette,
                                    const PaletteSource &source);

// The palette of a decoded wallpaper; null is the bundled black one.
Palette wallpaper_palette(const PixelImage *image);

// Writes palette_files() into directory, creating it, then fills in each
// template. Each file is replaced at once, so readers never see half of it.
// Returns one message for each problem.
std::vector<std::string>
write_palette_files(const std::string &directory, const Palette &palette,
                    const PaletteSource &source,
                    const std::vector<Config::Colors::Template> &templates);

} // namespace seaside

#endif
