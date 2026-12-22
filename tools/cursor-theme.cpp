// Writes the built-in Seaside cursors as an XCursor theme, or as a PNG sheet
// for looking at the artwork:
//   seaside-cursor-theme DIRECTORY
//   seaside-cursor-theme --sheet FILE.png
#include "cursor_art.hpp"

#include <array>
#include <cairo.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
using seaside::CursorImage;

// The nominal sizes toolkits ask for at common sizes and scales.
constexpr std::array theme_sizes{16, 24, 32, 36, 48, 64, 96};

void append(std::string &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<char>(value >> shift & 0xffU));
    }
}

// The file format is described in Xcursor(3).
std::string encode(const seaside::CursorShape &shape) {
    constexpr std::uint32_t image_type = 0xfffd0002, file_header = 16, toc_entry = 12,
                            image_header = 36, version = 1;
    std::string out = "Xcur";
    append(out, file_header);
    append(out, 0x10000);
    append(out, theme_sizes.size());
    std::uint32_t position = file_header + toc_entry * std::uint32_t{theme_sizes.size()};
    for (const int size : theme_sizes) {
        const auto pixels = static_cast<std::uint32_t>(size);
        append(out, image_type);
        append(out, pixels);
        append(out, position);
        position += image_header + 4 * pixels * pixels;
    }
    for (const int size : theme_sizes) {
        const auto image = seaside::draw_cursor(shape, size);
        for (const auto field :
             {image_header, image_type, static_cast<std::uint32_t>(size), version,
              static_cast<std::uint32_t>(image.width), static_cast<std::uint32_t>(image.height),
              static_cast<std::uint32_t>(image.hotspot_x),
              static_cast<std::uint32_t>(image.hotspot_y), std::uint32_t{0}}) {
            append(out, field);
        }
        for (const auto pixel : image.pixels) {
            append(out, pixel);
        }
    }
    return out;
}

void write_file(const fs::path &path, std::string_view content) {
    // Never write through a link that an earlier version left here.
    fs::remove(path);
    std::ofstream file(path, std::ios::binary);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    file.close();
    if (!file) {
        throw std::runtime_error("could not write " + path.string());
    }
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                              fs::perms::others_read);
}

void write_theme(const fs::path &directory) {
    const auto cursors = directory / "cursors";
    fs::create_directories(cursors);
    write_file(directory / "index.theme", "[Icon Theme]\n"
                                          "Name=Seaside\n"
                                          "Comment=Black cursors with a white outline\n"
                                          "Example=default\n");
    std::map<std::string, std::string> written;
    const auto link = [&](const std::string &name, const std::string &target) {
        fs::remove(cursors / name);
        fs::create_symlink(target, cursors / name);
    };
    for (const auto &shape : seaside::cursor_shapes()) {
        const std::string name(shape.name);
        auto content = encode(shape);
        if (const auto same = written.find(content); same != written.end()) {
            link(name, same->second);
        } else {
            write_file(cursors / name, content);
            written.emplace(std::move(content), name);
        }
        auto aliases = shape.aliases;
        while (!aliases.empty()) {
            const auto end = std::min(aliases.find(' '), aliases.size());
            link(std::string(aliases.substr(0, end)), name);
            aliases.remove_prefix(std::min(end + 1, aliases.size()));
        }
    }
}

using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;
using Context = std::unique_ptr<cairo_t, decltype(&cairo_destroy)>;

void place(cairo_t *cr, CursorImage image, double x, double y, int zoom) {
    const Surface surface(cairo_image_surface_create_for_data(
                              reinterpret_cast<unsigned char *>(image.pixels.data()),
                              CAIRO_FORMAT_ARGB32, image.width, image.height, image.width * 4),
                          cairo_surface_destroy);
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, zoom, zoom);
    cairo_set_source_surface(cr, surface.get(), 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    cairo_set_source_rgba(cr, 1, 0, 0, 0.8);
    if (zoom > 1) {
        cairo_rectangle(cr, image.hotspot_x + 0.3, image.hotspot_y + 0.3, 0.4, 0.4);
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

// Each shape at 24 and 48 pixels on light and dark, then 24 enlarged with the
// hotspot marked in red.
void write_sheet(const char *path) {
    constexpr int columns = 6, cell_width = 250, cell_height = 180;
    const auto shapes = seaside::cursor_shapes();
    const int rows = (static_cast<int>(shapes.size()) + columns - 1) / columns;
    const Surface surface(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, columns * cell_width, rows * cell_height),
        cairo_surface_destroy);
    const Context context(cairo_create(surface.get()), cairo_destroy);
    auto *cr = context.get();
    int index = 0;
    for (const auto &shape : shapes) {
        const double x = index % columns * cell_width, y = index / columns * cell_height;
        ++index;
        for (const auto &[offset, width, shade] :
             {std::array{0.0, 55.0, 0.95}, {55, 55, 0.12}, {110, 140, 0.55}}) {
            cairo_set_source_rgb(cr, shade, shade, shade);
            cairo_rectangle(cr, x + offset, y, width, cell_height - 2);
            cairo_fill(cr);
        }
        for (const int left : {4, 59}) {
            place(cr, draw_cursor(shape, 24), x + left + 12, y + 30, 1);
            place(cr, draw_cursor(shape, 48), x + left, y + 75, 1);
        }
        place(cr, draw_cursor(shape, 24), x + 115, y + 30, 5);
        cairo_set_source_rgb(cr, 0.8, 0.1, 0.1);
        cairo_move_to(cr, x + 4, y + 14);
        cairo_set_font_size(cr, 13);
        cairo_show_text(cr, std::string(shape.name).c_str());
    }
    if (cairo_surface_write_to_png(surface.get(), path) != CAIRO_STATUS_SUCCESS) {
        throw std::runtime_error(std::string("could not write ") + path);
    }
}
} // namespace

int main(int argc, char **argv) try {
    if (argc == 3 && std::string_view(argv[1]) == "--sheet") {
        write_sheet(argv[2]);
    } else if (argc == 2 && argv[1][0] != '-') {
        fs::path directory(argv[1]);
        // Meson runs this at install time with the staging root in DESTDIR.
        if (const char *root = std::getenv("DESTDIR"); root && *root) {
            directory = fs::path(root) / directory.relative_path();
        }
        write_theme(directory);
    } else {
        std::fputs("Usage: seaside-cursor-theme DIRECTORY | --sheet FILE.png\n", stderr);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
} catch (const std::exception &error) {
    std::fprintf(stderr, "seaside-cursor-theme: %s\n", error.what());
    return EXIT_FAILURE;
}
