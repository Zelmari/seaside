#include "cursor_art.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <set>
#include <sstream>
#include <string>

extern "C" {
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/xcursor.h>
}

namespace {
namespace fs = std::filesystem;
using seaside::cursor_shapes;
using seaside::draw_cursor;

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        std::string pattern = (fs::temp_directory_path() / "seaside-cursor-XXXXXX").string();
        if (!mkdtemp(pattern.data())) {
            throw std::runtime_error("mkdtemp");
        }
        path_ = pattern;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;
    const fs::path &path() const { return path_; }

  private:
    fs::path path_;
};

TEST(CursorArt, HasEveryCursorShapeProtocolName) {
    for (int shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
         shape <= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE; ++shape) {
        const char *name =
            wlr_cursor_shape_v1_name(static_cast<wp_cursor_shape_device_v1_shape>(shape));
        ASSERT_TRUE(name);
        EXPECT_TRUE(seaside::find_cursor_shape(name)) << name;
    }
    EXPECT_FALSE(seaside::find_cursor_shape("left_ptr"));
    EXPECT_FALSE(seaside::find_cursor_shape(""));
}

TEST(CursorArt, DrawsBlackInkInsideAWhiteOutlineWithTheHotspotInside) {
    for (const auto &shape : cursor_shapes()) {
        for (const int size : {8, 16, 24, 30, 36, 48, 96, 128}) {
            SCOPED_TRACE(std::string(shape.name) + " at " + std::to_string(size));
            const auto image = draw_cursor(shape, size);
            ASSERT_EQ(image.width, size);
            ASSERT_EQ(image.height, size);
            ASSERT_EQ(image.pixels.size(), static_cast<std::size_t>(size * size));
            EXPECT_GE(image.hotspot_x, 0);
            EXPECT_LT(image.hotspot_x, size);
            EXPECT_GE(image.hotspot_y, 0);
            EXPECT_LT(image.hotspot_y, size);
            if (size < 16) {
                continue; // Too small for a fully covered pixel in every shape.
            }
            // Thin diagonals blend ink, outline and background at small sizes.
            EXPECT_TRUE(std::ranges::any_of(image.pixels, [](auto pixel) {
                return pixel >= 0xff000000 && pixel <= 0xff404040;
            }));
            EXPECT_TRUE(std::ranges::any_of(image.pixels,
                                            [](auto pixel) { return (pixel & 0xff) >= 0x80; }));
            // The outline is complete: black never reaches the image's edge.
            for (int i = 0; i < size; ++i) {
                const auto at = [&](int x, int y) {
                    return image.pixels[static_cast<std::size_t>(y * size + x)];
                };
                for (const auto pixel : {at(i, 0), at(i, size - 1), at(0, i), at(size - 1, i)}) {
                    EXPECT_NE(pixel, 0xff000000);
                }
            }
        }
    }
}

TEST(CursorArt, KeepsTheArrowTipAtTheHotspot) {
    const auto *arrow = seaside::find_cursor_shape("default");
    ASSERT_TRUE(arrow);
    for (const int size : {24, 36, 48}) {
        const auto image = draw_cursor(*arrow, size);
        EXPECT_EQ(image.hotspot_x, 0);
        EXPECT_EQ(image.hotspot_y, 0);
        EXPECT_NE(image.pixels[0] >> 24, 0U);
        // The left edge is a solid column of outline, not a blend.
        EXPECT_EQ(image.pixels[static_cast<std::size_t>(size * size / 4)], 0xffffffff);
    }
}

TEST(CursorThemeFiles, ResolveEveryNameToTheBuiltInArtwork) {
    const char *tool = std::getenv("SEASIDE_CURSOR_THEME_TOOL");
    ASSERT_TRUE(tool);
    const TemporaryDirectory root;
    const auto command = "'" + std::string(tool) + "' '" + (root.path() / "Seaside").string() + "'";
    ASSERT_EQ(unsetenv("DESTDIR"), 0);
    ASSERT_EQ(std::system(command.c_str()), 0);
    // A second run replaces the files of an earlier version.
    ASSERT_EQ(std::system(command.c_str()), 0);
    ASSERT_TRUE(fs::is_regular_file(root.path() / "Seaside/index.theme"));
    ASSERT_EQ(setenv("XCURSOR_PATH", root.path().c_str(), 1), 0);
    for (const int size : {24, 48}) {
        auto *theme = wlr_xcursor_theme_load("Seaside", size);
        ASSERT_TRUE(theme);
        ASSERT_STREQ(theme->name, "Seaside");
        std::set<std::string> names;
        for (const auto &shape : cursor_shapes()) {
            const auto expected = draw_cursor(shape, size);
            std::istringstream words(std::string(shape.name) + " " + std::string(shape.aliases));
            for (std::string name; words >> name;) {
                SCOPED_TRACE(name);
                EXPECT_TRUE(names.insert(name).second) << "listed twice";
                const auto *cursor = wlr_xcursor_theme_get_cursor(theme, name.c_str());
                ASSERT_TRUE(cursor);
                ASSERT_EQ(cursor->image_count, 1U);
                const auto &image = *cursor->images[0];
                ASSERT_EQ(image.width, static_cast<unsigned>(expected.width));
                ASSERT_EQ(image.height, static_cast<unsigned>(expected.height));
                EXPECT_EQ(image.hotspot_x, static_cast<unsigned>(expected.hotspot_x));
                EXPECT_EQ(image.hotspot_y, static_cast<unsigned>(expected.hotspot_y));
                EXPECT_EQ(std::memcmp(image.buffer, expected.pixels.data(),
                                      expected.pixels.size() * sizeof(expected.pixels[0])),
                          0);
            }
        }
        EXPECT_EQ(names.size(), theme->cursor_count);
        wlr_xcursor_theme_destroy(theme);
    }
}

} // namespace
