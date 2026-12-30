#include "palette.hpp"
#include "render_assets.hpp"
#include "test_directory.hpp"

#include <cmath>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace seaside {
namespace {

// BGRA pixels, as decode_wallpaper() makes them.
PixelImage image(int width, int height, auto color) {
    PixelImage result;
    result.width = width;
    result.height = height;
    result.pixels.resize(static_cast<std::size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::uint32_t rgb = color(x, y);
            auto *pixel = &result.pixels[(static_cast<std::size_t>(y) * width + x) * 4];
            pixel[0] = rgb & 0xff;
            pixel[1] = rgb >> 8 & 0xff;
            pixel[2] = rgb >> 16 & 0xff;
            pixel[3] = 0xff;
        }
    }
    return result;
}

std::uint32_t role(const Palette &palette, std::string_view name,
                   ColorScheme scheme = ColorScheme::dark) {
    return *palette.color(name, scheme);
}

int channel(std::uint32_t rgb, int shift) {
    return static_cast<int>(rgb >> shift & 0xff);
}

// Red, green or blue, by the strongest channel.
int strongest(std::uint32_t rgb) {
    const int r = channel(rgb, 16), g = channel(rgb, 8), b = channel(rgb, 0);
    return r >= g && r >= b ? 0 : g >= b ? 1 : 2;
}

void expect_readable(const Palette &palette) {
    for (const auto scheme : {ColorScheme::dark, ColorScheme::light}) {
        const auto background = role(palette, "background", scheme);
        EXPECT_GE(contrast_ratio(role(palette, "foreground", scheme), background), 7);
        EXPECT_GE(contrast_ratio(role(palette, "foreground_muted", scheme), background), 4.5);
        EXPECT_GE(contrast_ratio(role(palette, "accent", scheme), background), 4.5);
        EXPECT_GE(contrast_ratio(role(palette, "accent_variant", scheme), background), 4.5);
        EXPECT_GE(
            contrast_ratio(role(palette, "on_accent", scheme), role(palette, "accent", scheme)), 3);
    }
}

TEST(Palette, SolidColorGivesItsHueAsTheAccent) {
    const auto blue = extract_palette(image(320, 200, [](int, int) { return 0x2050d0; }));
    ASSERT_EQ(blue.extracted.size(), 1U);
    EXPECT_EQ(blue.extracted[0].color, 0x2050d0U);
    EXPECT_DOUBLE_EQ(blue.extracted[0].weight, 1);
    EXPECT_EQ(strongest(role(blue, "accent")), 2);
    EXPECT_EQ(strongest(role(blue, "accent", ColorScheme::light)), 2);
    // Dark backgrounds for the dark scheme, light ones for the light scheme.
    EXPECT_LT(channel(role(blue, "background"), 8), 60);
    EXPECT_GT(channel(role(blue, "background", ColorScheme::light), 8), 230);
    expect_readable(blue);

    const auto red = extract_palette(image(7, 3, [](int, int) { return 0xc02020; }));
    EXPECT_EQ(strongest(role(red, "accent")), 0);
    expect_readable(red);
}

TEST(Palette, GrayImageGivesGrayColors) {
    for (const auto gray : {0x000000U, 0x808080U, 0xffffffU}) {
        const auto palette = extract_palette(image(64, 64, [&](int, int) { return gray; }));
        for (const auto name : {"accent", "background", "foreground", "accent_500"}) {
            const auto color = role(palette, name);
            EXPECT_LE(std::abs(channel(color, 16) - channel(color, 0)), 2) << name;
        }
        expect_readable(palette);
    }
    EXPECT_EQ(palette_from_color(0), wallpaper_palette(nullptr));
}

TEST(Palette, GradientFindsBothEndsAndTonesRunFromLightToDark) {
    // Orange on the left to teal on the right.
    const auto palette = extract_palette(image(1920, 1080, [](int x, int) {
        const double t = x / 1919.0;
        const auto mix = [&](int from, int to) {
            return static_cast<std::uint32_t>(std::lround(from + (to - from) * t));
        };
        return mix(0xf0, 0x10) << 16 | mix(0x80, 0x90) << 8 | mix(0x10, 0x90);
    }));
    EXPECT_GE(palette.extracted.size(), 4U);
    double weights = 0;
    for (const auto &sample : palette.extracted) {
        weights += sample.weight;
    }
    EXPECT_NEAR(weights, 1, 1e-9);
    const auto accent = role(palette, "accent");
    const auto variant = role(palette, "accent_variant");
    // One end is orange and the other teal.
    EXPECT_NE(strongest(accent) == 0, strongest(variant) == 0);
    expect_readable(palette);
    for (std::size_t i = 1; i < palette.tones.size(); ++i) {
        const auto lighter = palette.tones[i - 1];
        const auto darker = palette.tones[i];
        EXPECT_GT(contrast_ratio(lighter, 0), contrast_ratio(darker, 0)) << i;
    }
}

TEST(Palette, SameImageGivesTheSamePalette) {
    const auto noise = [](int x, int y) {
        return static_cast<std::uint32_t>((x * 2654435761U) ^ (y * 40503U)) & 0xffffff;
    };
    EXPECT_EQ(extract_palette(image(500, 300, noise)), extract_palette(image(500, 300, noise)));
    expect_readable(extract_palette(image(500, 300, noise)));
}

TEST(Palette, FilesAndTemplatesShowTheColors) {
    const auto palette = extract_palette(image(10, 10, [](int, int) { return 0x2050d0; }));
    const PaletteSource source{"/tmp/it's.png", ColorScheme::dark};
    const auto accent = palette_hex(role(palette, "accent"));
    const auto json = nlohmann::json::parse(palette_json_text(palette, source));
    EXPECT_EQ(json["wallpaper"], "/tmp/it's.png");
    EXPECT_EQ(json["scheme"], "dark");
    EXPECT_EQ(json["colors"]["accent"], accent);
    EXPECT_EQ(json["colors"]["accent_500"], palette_hex(palette.tones[4]));
    EXPECT_EQ(json["light"]["accent"], palette_hex(role(palette, "accent", ColorScheme::light)));
    EXPECT_EQ(json["colors"].size(), palette_scheme_roles.size() + palette_tone_roles.size());
    EXPECT_EQ(json["extracted"][0]["color"], "#2050d0");

    const auto files = palette_files(palette, source);
    const auto file = [&](std::string_view name) {
        for (const auto &[file, text] : files) {
            if (file == name) {
                return text;
            }
        }
        ADD_FAILURE() << name;
        return std::string();
    };
    EXPECT_NE(file("colors.sh").find("accent='" + accent + "'\n"), std::string::npos);
    EXPECT_NE(file("colors.sh").find("wallpaper='/tmp/it'\\''s.png'\n"), std::string::npos);
    EXPECT_NE(file("colors.css").find("--seaside-accent: " + accent + ";"), std::string::npos);
    EXPECT_NE(file("colors-gtk.css").find("@define-color accent " + accent + ";"),
              std::string::npos);
    EXPECT_NE(file("foot.ini").find("[colors-dark]\nforeground="), std::string::npos);
    EXPECT_NE(file("foot.ini")
                  .find("\n[colors-light]\nforeground=" +
                        palette_hex(role(palette, "foreground", ColorScheme::light)).substr(1)),
              std::string::npos);
    EXPECT_NE(file("kitty.conf").find("color15 #"), std::string::npos);
    EXPECT_NE(file("alacritty.toml").find("[colors.bright]\nblack = \"#"), std::string::npos);

    const auto light = palette_hex(role(palette, "accent", ColorScheme::light));
    EXPECT_EQ(render_palette_template("a={{accent}} b={{ accent.hex }} c={{light.accent}} "
                                      "d={{nope}} e={{accent.rgb}} {{",
                                      palette, source),
              "a=" + accent + " b=" + accent.substr(1) + " c=" + light +
                  " d={{nope}} e=" + std::to_string(role(palette, "accent") >> 16) + ", " +
                  std::to_string(role(palette, "accent") >> 8 & 0xff) + ", " +
                  std::to_string(role(palette, "accent") & 0xff) + " {{");
}

TEST(Palette, WritesFilesAndTemplates) {
    test::Directory directory;
    const auto palette = palette_from_color(0x406020);
    const PaletteSource source{{}, ColorScheme::light};
    {
        std::ofstream input(directory.path() / "in.conf");
        input << "border {{accent}}\n";
    }
    const auto out = directory.path() / "deep/out.conf";
    const auto problems = write_palette_files(
        (directory.path() / "colors").string(), palette, source,
        {{(directory.path() / "in.conf").string(), out.string()},
         {(directory.path() / "missing").string(), (directory.path() / "x").string()}});
    ASSERT_EQ(problems.size(), 1U);
    EXPECT_NE(problems[0].find("missing"), std::string::npos);
    std::ifstream json(directory.path() / "colors/colors.json");
    const auto parsed = nlohmann::json::parse(json);
    EXPECT_EQ(parsed["scheme"], "light");
    EXPECT_TRUE(parsed["wallpaper"].is_null());
    std::ifstream rendered(out);
    std::string line;
    std::getline(rendered, line);
    EXPECT_EQ(line, "border " + palette_hex(role(palette, "accent", ColorScheme::light)));
    EXPECT_FALSE(std::filesystem::exists(directory.path() / "x"));
}

TEST(Palette, RolesResolveWithFallback) {
    const auto palette = palette_from_color(0x2050d0);
    EXPECT_EQ(resolve_color(0x123456, std::nullopt, &palette, ColorScheme::dark), 0x123456U);
    EXPECT_EQ(resolve_color(0x123456, "accent", nullptr, ColorScheme::dark), 0x123456U);
    EXPECT_EQ(resolve_color(0x123456, "accent", &palette, ColorScheme::dark),
              role(palette, "accent"));
    EXPECT_TRUE(is_palette_role("color15"));
    EXPECT_TRUE(is_palette_role("accent_900"));
    EXPECT_FALSE(is_palette_role("accent_1000"));
}

} // namespace
} // namespace seaside
