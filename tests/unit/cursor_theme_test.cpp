#include "cursor_theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <set>
#include <sstream>
#include <string>
#include <vector>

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

TEST(CursorArt, ListsLegacyNamesUnderTheirShapes) {
    for (const auto &[alias, shape] : {std::pair{"left_ptr", "default"},
                                       {"hand2", "pointer"},
                                       {"left_ptr_watch", "progress"},
                                       {"watch", "wait"},
                                       {"xterm", "text"},
                                       {"fleur", "move"},
                                       {"crossed_circle", "not-allowed"},
                                       {"openhand", "grab"},
                                       {"closedhand", "grabbing"},
                                       {"right_side", "e-resize"},
                                       {"top_side", "n-resize"},
                                       {"top_left_corner", "nw-resize"},
                                       {"bottom_left_corner", "sw-resize"},
                                       {"size_hor", "ew-resize"},
                                       {"size_ver", "ns-resize"},
                                       {"sb_h_double_arrow", "ew-resize"},
                                       {"sb_v_double_arrow", "ns-resize"},
                                       {"size_bdiag", "nesw-resize"},
                                       {"size-bdiag", "nesw-resize"},
                                       {"fd_double_arrow", "nesw-resize"},
                                       {"size_fdiag", "nwse-resize"},
                                       {"size-fdiag", "nwse-resize"},
                                       {"bd_double_arrow", "nwse-resize"},
                                       {"split_h", "col-resize"},
                                       {"split_v", "row-resize"}}) {
        SCOPED_TRACE(alias);
        const auto *found = seaside::find_cursor_shape(shape);
        ASSERT_TRUE(found);
        EXPECT_NE((" " + std::string(found->aliases) + " ").find(" " + std::string(alias) + " "),
                  std::string::npos);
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

class CursorChoiceTest : public testing::Test {
  protected:
    void SetUp() override {
        ASSERT_EQ(setenv("HOME", home.path().c_str(), 1), 0);
        ASSERT_EQ(unsetenv("XDG_DATA_HOME"), 0);
        const auto path = (home.path() / ".local/share/icons").string() + ":" +
                          (home.path() / ".icons").string() + ":" + system.path().string();
        ASSERT_EQ(setenv("XCURSOR_PATH", path.c_str(), 1), 0);
        // A distribution default that nothing but its own name may select.
        install(system.path(), "Distribution", {"left_ptr"});
        write_default(system.path(), "Distribution");
    }

    // Each cursor is a green square with its hotspot at 3,5.
    static void install(const fs::path &root, const std::string &name,
                        const std::vector<std::string> &cursors, std::uint32_t side = 8,
                        std::uint32_t nominal = 24) {
        fs::create_directories(root / name / "cursors");
        for (const auto &cursor : cursors) {
            std::ofstream file(root / name / "cursors" / cursor, std::ios::binary);
            file << "Xcur";
            const auto put = [&](std::uint32_t value) {
                file.write(reinterpret_cast<const char *>(&value), sizeof(value));
            };
            for (const auto value : {16U, 0x10000U, 1U, 0xfffd0002U, nominal, 28U, 36U, 0xfffd0002U,
                                     nominal, 1U, side, side, 3U, 5U, 0U}) {
                put(value);
            }
            for (std::uint32_t i = 0; i < side * side; ++i) {
                put(green);
            }
        }
    }

    static void write_default(const fs::path &root, const std::string &inherits) {
        fs::create_directories(root / "default");
        std::ofstream(root / "default/index.theme")
            << "[Icon Theme]\nInherits = " << inherits << "\n";
    }

    static constexpr std::uint32_t green = 0xff00ff00;
    TemporaryDirectory home, system;
};

TEST_F(CursorChoiceTest, PrefersConfigThenEnvironmentThenUserDefaultThenBuiltIn) {
    using seaside::choose_cursor;
    const auto builtin = choose_cursor({}, {}, {});
    EXPECT_EQ(builtin, seaside::CursorChoice{});
    EXPECT_EQ(builtin.theme, "Seaside");
    EXPECT_EQ(builtin.size, 24);

    install(home.path() / ".icons", "Mine", {"left_ptr"});
    write_default(home.path() / ".icons", "Mine,Distribution");
    const auto user = choose_cursor({}, {}, {});
    EXPECT_EQ(user.theme, "Mine");
    EXPECT_EQ(user.theme_source, "user-default");
    EXPECT_EQ(user.message, "");

    // The data directory comes first in the cursor libraries' search path.
    install(home.path() / ".local/share/icons", "Newer", {"left_ptr"});
    write_default(home.path() / ".local/share/icons", "Newer");
    EXPECT_EQ(choose_cursor({}, {}, {}).theme, "Newer");

    const seaside::CursorEnvironment environment{"Distribution", "32"};
    const auto inherited = choose_cursor({}, {}, environment);
    EXPECT_EQ(inherited.theme, "Distribution");
    EXPECT_EQ(inherited.theme_source, "environment");
    EXPECT_EQ(inherited.size, 32);
    EXPECT_EQ(inherited.size_source, "environment");

    const auto config = choose_cursor("Mine", 48, environment);
    EXPECT_EQ(config.theme, "Mine");
    EXPECT_EQ(config.theme_source, "config");
    EXPECT_EQ(config.size, 48);
    EXPECT_EQ(config.size_source, "config");
    // The two settings are independent.
    EXPECT_EQ(choose_cursor("Seaside", {}, environment).size, 32);
}

TEST_F(CursorChoiceTest, UsesTheUsersOwnDefaultThemeDirectory) {
    install(home.path() / ".icons", "default", {"left_ptr"});
    const auto choice = seaside::choose_cursor({}, {}, {});
    EXPECT_EQ(choice.theme, "default");
    EXPECT_EQ(choice.theme_source, "user-default");
}

TEST_F(CursorChoiceTest, UsesTheFirstInstalledThemeThatTheUsersDefaultInherits) {
    write_default(home.path() / ".icons", "Missing, Distribution");
    // Left by a tool that writes only the index.
    fs::create_directories(home.path() / ".icons/default/cursors");
    auto choice = seaside::choose_cursor({}, {}, {});
    EXPECT_EQ(choice.theme, "Distribution");
    EXPECT_EQ(choice.theme_source, "user-default");
    write_default(home.path() / ".icons", "Missing;Gone");
    choice = seaside::choose_cursor({}, {}, {});
    EXPECT_EQ(choice.theme, "Seaside");
    EXPECT_NE(choice.message.find("'Missing'"), std::string::npos) << choice.message;
}

TEST_F(CursorChoiceTest, FallsBackToTheBuiltInSetAndSaysWhy) {
    fs::create_directories(system.path() / "Icons only");
    for (const char *name : {"Missing", "Icons only"}) {
        const auto choice = seaside::choose_cursor(name, 32, {"Distribution", ""});
        EXPECT_EQ(choice.theme, "Seaside");
        EXPECT_EQ(choice.theme_source, "built-in");
        EXPECT_EQ(choice.size, 32);
        EXPECT_NE(choice.message.find(name), std::string::npos) << choice.message;
    }
    for (const char *size : {"0", "-24", "big", "24px", "1000"}) {
        const auto choice = seaside::choose_cursor({}, {}, {"", size});
        EXPECT_EQ(choice.size, 24) << size;
        EXPECT_NE(choice.message.find("XCURSOR_SIZE"), std::string::npos) << size;
    }
}

TEST_F(CursorChoiceTest, FindsShapesByLegacyNameThenSubstituteThenBuiltIn) {
    install(home.path() / ".icons", "Old", {"xterm", "sb_h_double_arrow"});
    seaside::CursorTheme theme("Old", 24);
    const auto uses_theme = [&](const char *name) {
        return theme.image(*seaside::find_cursor_shape(name), 1, 64).pixels.front() == green;
    };
    EXPECT_TRUE(uses_theme("text"));
    EXPECT_TRUE(uses_theme("vertical-text"));
    EXPECT_TRUE(uses_theme("ew-resize"));
    EXPECT_TRUE(uses_theme("e-resize"));
    EXPECT_TRUE(uses_theme("col-resize"));
    EXPECT_FALSE(uses_theme("default"));
    EXPECT_FALSE(uses_theme("wait"));
    const auto image = theme.image(*seaside::find_cursor_shape("text"), 1, 64);
    EXPECT_EQ(image.width, 8);
    EXPECT_EQ(image.hotspot_x, 3);
    EXPECT_EQ(image.hotspot_y, 5);
}

TEST_F(CursorChoiceTest, ShrinksThemeImagesThatDoNotFitTheCursorPlane) {
    install(home.path() / ".icons", "Huge", {"left_ptr"}, 200, 128);
    seaside::CursorTheme theme("Huge", 128);
    for (const double scale : {1.0, 1.5}) {
        const auto image = theme.image(*seaside::find_cursor_shape("default"), scale, 64);
        EXPECT_LE(image.width, 64);
        EXPECT_LE(image.height, 64);
        EXPECT_GE(image.width, 58);
        EXPECT_LT(image.hotspot_x, 4);
        EXPECT_EQ(std::ranges::max(image.pixels), green);
    }
}

// What wlr_output_cursor_set_buffer does to a size or hotspot.
int through_wlroots(int length, float scale) {
    const int logical = static_cast<int>(static_cast<float>(length) / scale);
    return static_cast<int>(std::round(static_cast<float>(logical) * scale));
}

TEST(CursorScale, KeepsEveryShapePixelForPixelAtFractionalScales) {
    for (const float scale : {1.0F, 1.1F, 1.2F, 1.25F, 1.333F, 1.5F, 1.75F, 2.0F, 2.25F, 3.0F}) {
        seaside::CursorTheme theme("Seaside", 24);
        for (const auto &shape : cursor_shapes()) {
            SCOPED_TRACE(std::string(shape.name) + " at " + std::to_string(scale));
            const auto image = theme.image(shape, scale, 128);
            EXPECT_EQ(through_wlroots(image.width, scale), image.width);
            EXPECT_EQ(through_wlroots(image.height, scale), image.height);
            EXPECT_EQ(through_wlroots(image.hotspot_x, scale), image.hotspot_x);
            EXPECT_EQ(through_wlroots(image.hotspot_y, scale), image.hotspot_y);
            // The artwork is only cropped and moved, never resampled.
            const auto drawn = draw_cursor(shape, static_cast<int>(std::lround(24 * scale)));
            const auto ink = [](const seaside::CursorImage &from) {
                std::vector<std::uint32_t> pixels;
                std::ranges::copy_if(from.pixels, std::back_inserter(pixels),
                                     [](auto pixel) { return pixel != 0; });
                return pixels;
            };
            EXPECT_EQ(ink(image), ink(drawn));
        }
    }
}

TEST(CursorScale, DrawsSmallerArtworkForASmallCursorPlane) {
    seaside::CursorTheme theme("Seaside", 96);
    for (const auto &shape : cursor_shapes()) {
        for (const double scale : {1.0, 1.5, 2.0}) {
            SCOPED_TRACE(std::string(shape.name) + " at " + std::to_string(scale));
            const auto image = theme.image(shape, scale, 64);
            EXPECT_LE(std::max(image.width, image.height), 64);
            EXPECT_GE(std::max(image.width, image.height), 48);
            EXPECT_LT(image.hotspot_x, image.width);
            EXPECT_LT(image.hotspot_y, image.height);
        }
    }
}

TEST(CursorScale, KeepsAClientsOwnResolution) {
    // A 2x client image of 4x4 logical pixels: left half red, right half blue.
    seaside::CursorImage client{8, 8, 2, 3, std::vector<std::uint32_t>(64)};
    for (std::size_t i = 0; i < client.pixels.size(); ++i) {
        client.pixels[i] = i % 8 < 4 ? 0xffff0000 : 0xff0000ff;
    }
    const auto doubled = seaside::scale_client_cursor(client, 4, 4, 2, 64);
    EXPECT_EQ(doubled.width, 8);
    EXPECT_EQ(doubled.pixels, client.pixels);
    EXPECT_EQ(doubled.hotspot_x, 4);
    EXPECT_EQ(doubled.hotspot_y, 6);
    const auto single = seaside::scale_client_cursor(client, 4, 4, 1, 64);
    EXPECT_EQ(single.width, 4);
    EXPECT_EQ(single.hotspot_x, 2);
    EXPECT_EQ(single.pixels[1], 0xffff0000);
    EXPECT_EQ(single.pixels[2], 0xff0000ff);
    // Whole-number enlargement stays sharp.
    const auto enlarged = seaside::scale_client_cursor(client, 8, 8, 3, 64);
    EXPECT_EQ(enlarged.width, 24);
    EXPECT_EQ(enlarged.pixels[11], 0xffff0000);
    EXPECT_EQ(enlarged.pixels[12], 0xff0000ff);
    // A client may place its hotspot outside the image.
    client.hotspot_x = -4;
    EXPECT_EQ(seaside::scale_client_cursor(client, 4, 4, 1.5, 64).hotspot_x, -6);
}

} // namespace
