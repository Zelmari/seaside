#include "palette.hpp"

#include "render_assets.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <numbers>
#include <sys/stat.h>
#include <unistd.h>

namespace seaside {
namespace {

struct Lab {
    double l = 0, a = 0, b = 0;
};
struct Lch {
    double l = 0, c = 0, h = 0; // h in degrees
};
struct Rgb {
    double r = 0, g = 0, b = 0; // Linear light, 0..1 when in gamut.
};

double to_linear(double c) noexcept {
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}
double to_gamma(double c) noexcept {
    return c <= 0.0031308 ? 12.92 * c : 1.055 * std::pow(c, 1 / 2.4) - 0.055;
}

// Björn Ottosson's OKLab.
Lab to_lab(Rgb c) noexcept {
    const double l = std::cbrt(0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b);
    const double m = std::cbrt(0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b);
    const double s = std::cbrt(0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b);
    return {0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
            1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
            0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s};
}
Rgb to_rgb(Lab c) noexcept {
    const double l = std::pow(c.l + 0.3963377774 * c.a + 0.2158037573 * c.b, 3);
    const double m = std::pow(c.l - 0.1055613458 * c.a - 0.0638541728 * c.b, 3);
    const double s = std::pow(c.l - 0.0894841775 * c.a - 1.2914855480 * c.b, 3);
    return {4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
            -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
            -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s};
}
Lch to_lch(Lab c) noexcept {
    double h = std::atan2(c.b, c.a) * 180 / std::numbers::pi;
    if (h < 0) {
        h += 360;
    }
    return {c.l, std::hypot(c.a, c.b), h};
}
Lab to_lab(Lch c) noexcept {
    const double h = c.h * std::numbers::pi / 180;
    return {c.l, c.c * std::cos(h), c.c * std::sin(h)};
}

Rgb unpack(std::uint32_t rgb) noexcept {
    return {to_linear(((rgb >> 16) & 0xff) / 255.0), to_linear(((rgb >> 8) & 0xff) / 255.0),
            to_linear((rgb & 0xff) / 255.0)};
}
std::uint32_t pack(Rgb c) noexcept {
    const auto channel = [](double value) {
        return static_cast<std::uint32_t>(
            std::lround(std::clamp(to_gamma(std::clamp(value, 0.0, 1.0)), 0.0, 1.0) * 255));
    };
    return channel(c.r) << 16 | channel(c.g) << 8 | channel(c.b);
}

bool in_gamut(Rgb c) noexcept {
    constexpr double slack = 1e-4;
    return c.r >= -slack && c.r <= 1 + slack && c.g >= -slack && c.g <= 1 + slack &&
           c.b >= -slack && c.b <= 1 + slack;
}

// Keeps lightness and hue and gives up chroma until the color can be shown.
std::uint32_t make_color(Lch c) noexcept {
    c.l = std::clamp(c.l, 0.0, 1.0);
    if (!in_gamut(to_rgb(to_lab(c)))) {
        double low = 0, high = c.c;
        for (int i = 0; i < 24; ++i) {
            const double middle = (low + high) / 2;
            (in_gamut(to_rgb(to_lab(Lch{c.l, middle, c.h}))) ? low : high) = middle;
        }
        c.c = low;
    }
    return pack(to_rgb(to_lab(c)));
}

double luminance(std::uint32_t rgb) noexcept {
    const auto c = unpack(rgb);
    return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
}

double distance(const Lab &x, const Lab &y) noexcept {
    return (x.l - y.l) * (x.l - y.l) + (x.a - y.a) * (x.a - y.a) + (x.b - y.b) * (x.b - y.b);
}

double hue_distance(double x, double y) noexcept {
    const double d = std::fmod(std::abs(x - y), 360.0);
    return d > 180 ? 360 - d : d;
}

struct Cluster {
    Lab center;
    double weight = 0;
};

// Averages cells of a grid of at most 64 by 64, reading 4 by 4 pixels in each.
std::vector<Lab> sample(const PixelImage &image) {
    std::vector<Lab> points;
    if (image.width <= 0 || image.height <= 0 ||
        image.pixels.size() < static_cast<std::size_t>(image.width) * image.height * 4) {
        return points;
    }
    constexpr int grid = 64;
    constexpr int reads = 4;
    const int columns = std::min(grid, image.width);
    const int rows = std::min(grid, image.height);
    points.reserve(static_cast<std::size_t>(columns) * rows);
    for (int row = 0; row < rows; ++row) {
        for (int column = 0; column < columns; ++column) {
            Rgb sum;
            int count = 0;
            for (int dy = 0; dy < reads; ++dy) {
                for (int dx = 0; dx < reads; ++dx) {
                    // The middle of each of the 4x4 parts of the cell.
                    const auto x = static_cast<std::size_t>(((column * reads + dx) * 2 + 1) *
                                                            static_cast<std::int64_t>(image.width) /
                                                            (columns * reads * 2));
                    const auto y = static_cast<std::size_t>(
                        ((row * reads + dy) * 2 + 1) * static_cast<std::int64_t>(image.height) /
                        (rows * reads * 2));
                    const auto *pixel = &image.pixels[(y * image.width + x) * 4];
                    // BGRA, opaque after decoding.
                    sum.r += to_linear(pixel[2] / 255.0);
                    sum.g += to_linear(pixel[1] / 255.0);
                    sum.b += to_linear(pixel[0] / 255.0);
                    ++count;
                }
            }
            points.push_back(to_lab(Rgb{sum.r / count, sum.g / count, sum.b / count}));
        }
    }
    return points;
}

// k-means in OKLab. The first center is the point nearest the mean, each next
// one the point farthest from those chosen, so no randomness is involved.
std::vector<Cluster> cluster(const std::vector<Lab> &points, std::size_t k) {
    std::vector<Cluster> clusters;
    if (points.empty()) {
        return clusters;
    }
    Lab mean;
    for (const auto &point : points) {
        mean.l += point.l;
        mean.a += point.a;
        mean.b += point.b;
    }
    const auto total = static_cast<double>(points.size());
    mean = {mean.l / total, mean.a / total, mean.b / total};
    std::vector<double> nearest(points.size());
    std::size_t first = 0;
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (distance(points[i], mean) < distance(points[first], mean)) {
            first = i;
        }
    }
    std::vector<Lab> centers{points[first]};
    for (std::size_t i = 0; i < points.size(); ++i) {
        nearest[i] = distance(points[i], centers.front());
    }
    constexpr double same = 1e-6; // Points closer than this are one color.
    while (centers.size() < k) {
        const auto far = std::ranges::max_element(nearest) - nearest.begin();
        if (nearest[far] < same) {
            break;
        }
        centers.push_back(points[far]);
        for (std::size_t i = 0; i < points.size(); ++i) {
            nearest[i] = std::min(nearest[i], distance(points[i], centers.back()));
        }
    }
    std::vector<std::size_t> owner(points.size());
    for (int iteration = 0; iteration < 20; ++iteration) {
        bool moved = false;
        for (std::size_t i = 0; i < points.size(); ++i) {
            std::size_t best = 0;
            for (std::size_t c = 1; c < centers.size(); ++c) {
                if (distance(points[i], centers[c]) < distance(points[i], centers[best])) {
                    best = c;
                }
            }
            moved |= iteration == 0 || owner[i] != best;
            owner[i] = best;
        }
        if (!moved) {
            break;
        }
        std::vector<Lab> sums(centers.size());
        std::vector<std::size_t> counts(centers.size());
        for (std::size_t i = 0; i < points.size(); ++i) {
            sums[owner[i]].l += points[i].l;
            sums[owner[i]].a += points[i].a;
            sums[owner[i]].b += points[i].b;
            ++counts[owner[i]];
        }
        for (std::size_t c = 0; c < centers.size(); ++c) {
            if (counts[c]) {
                const auto count = static_cast<double>(counts[c]);
                centers[c] = {sums[c].l / count, sums[c].a / count, sums[c].b / count};
            }
        }
    }
    std::vector<std::size_t> counts(centers.size());
    for (const auto c : owner) {
        ++counts[c];
    }
    for (std::size_t c = 0; c < centers.size(); ++c) {
        if (counts[c]) {
            clusters.push_back(
                {centers[c], static_cast<double>(counts[c]) / static_cast<double>(points.size())});
        }
    }
    std::ranges::stable_sort(clusters, std::greater{}, &Cluster::weight);
    return clusters;
}

// Chroma below this has no hue worth showing.
constexpr double gray = 0.03;

// Moves the lightness toward `to` in small steps until the color has the
// contrast ratio against `against`.
std::uint32_t with_contrast(Lch color, double to, std::uint32_t against, double ratio) noexcept {
    auto result = make_color(color);
    for (int step = 0; step < 100 && contrast_ratio(result, against) < ratio; ++step) {
        color.l += (to - color.l) * 0.1 + (to > color.l ? 0.002 : -0.002);
        result = make_color(color);
    }
    return result;
}

Palette::Scheme scheme(const Lch &accent, const Lch &variant, const std::vector<Cluster> &clusters,
                       bool dark) {
    const double tint = std::min(accent.c * 0.2, 0.025);
    const auto neutral = [&](double l, double c) { return make_color({l, c, accent.h}); };
    Palette::Scheme roles{};
    const auto set = [&](std::string_view name, std::uint32_t color) {
        roles[std::ranges::find(palette_scheme_roles, name) - palette_scheme_roles.begin()] = color;
    };
    const auto background = neutral(dark ? 0.17 : 0.97, tint);
    const double far = dark ? 1.0 : 0.0;
    set("background", background);
    set("surface", neutral(dark ? 0.22 : 0.93, tint));
    set("surface_variant", neutral(dark ? 0.29 : 0.88, tint));
    const double text_tint = std::min(accent.c * 0.1, 0.012);
    set("foreground", with_contrast({dark ? 0.93 : 0.23, text_tint, accent.h}, far, background, 7));
    set("foreground_muted",
        with_contrast({dark ? 0.76 : 0.42, text_tint, accent.h}, far, background, 4.5));
    const auto readable = [&](Lch color, double low, double high) {
        color.l = std::clamp(color.l, low, high);
        return with_contrast(color, far, background, 4.5);
    };
    const auto accent_color = dark ? readable(accent, 0.68, 0.84) : readable(accent, 0.40, 0.55);
    set("accent", accent_color);
    set("accent_variant", dark ? readable(variant, 0.62, 0.82) : readable(variant, 0.38, 0.55));
    const auto light_text = neutral(0.98, text_tint);
    const auto dark_text = neutral(0.16, tint);
    set("on_accent",
        contrast_ratio(light_text, accent_color) >= contrast_ratio(dark_text, accent_color)
            ? light_text
            : dark_text);

    // Terminal colors: black, red, green, yellow, blue, magenta, cyan, white,
    // then the bright ones. A hue moves to a color of the image near it.
    constexpr std::array<double, 6> hues{25, 145, 95, 260, 330, 195};
    const auto terminal_hue = [&](double hue) {
        double best = 21;
        double result = hue;
        for (const auto &c : clusters) {
            const auto lch = to_lch(c.center);
            if (lch.c >= 0.05 && hue_distance(lch.h, hue) < best) {
                best = hue_distance(lch.h, hue);
                result = lch.h;
            }
        }
        return result;
    };
    for (int bright = 0; bright < 2; ++bright) {
        const int base = 8 + bright * 8;
        set(palette_scheme_roles[base],
            neutral(dark ? (bright ? 0.45 : 0.27) : (bright ? 0.55 : 0.30), tint));
        set(palette_scheme_roles[base + 7],
            neutral(dark ? (bright ? 0.96 : 0.82) : (bright ? 0.99 : 0.88), text_tint));
        for (std::size_t i = 0; i < hues.size(); ++i) {
            const double l = dark ? (bright ? 0.80 : 0.71) : (bright ? 0.46 : 0.52);
            set(palette_scheme_roles[base + 1 + i],
                with_contrast({l, 0.14, terminal_hue(hues[i])}, far, background, dark ? 4.5 : 3.5));
        }
    }
    return roles;
}

Palette build(const std::vector<Cluster> &clusters) {
    Palette palette;
    for (const auto &c : clusters) {
        palette.extracted.push_back({pack(to_rgb(c.center)), c.weight});
    }
    // The accent is colorful and covers much of the image. Very dark and very
    // light colors have an uncertain hue, so they count less.
    const auto score = [](const Cluster &c) {
        const auto lch = to_lch(c.center);
        const double extremes = lch.l < 0.2 || lch.l > 0.92 ? 0.5 : 1.0;
        return lch.c * std::sqrt(c.weight) * extremes;
    };
    Lch accent{0.75, 0, 0};
    std::optional<Lch> variant;
    if (!clusters.empty()) {
        std::vector<const Cluster *> ranked;
        for (const auto &c : clusters) {
            ranked.push_back(&c);
        }
        std::ranges::stable_sort(
            ranked, [&](const Cluster *x, const Cluster *y) { return score(*x) > score(*y); });
        accent = to_lch(ranked.front()->center);
        if (accent.c < gray) {
            accent.c = 0;
            accent.h = 0;
        } else {
            for (const auto *c : ranked) {
                const auto lch = to_lch(c->center);
                if (lch.c >= gray && hue_distance(lch.h, accent.h) >= 30) {
                    variant = lch;
                    break;
                }
            }
        }
    }
    // Without a second hue, the variant is the accent turned a little.
    const Lch second = variant.value_or(Lch{accent.l, accent.c, std::fmod(accent.h + 40, 360.0)});
    palette.dark = scheme(accent, second, clusters, true);
    palette.light = scheme(accent, second, clusters, false);
    constexpr std::array<double, palette_tone_roles.size()> lightness{0.95, 0.88, 0.80, 0.72, 0.64,
                                                                      0.55, 0.46, 0.37, 0.28};
    for (std::size_t i = 0; i < lightness.size(); ++i) {
        palette.tones[i] = make_color({lightness[i], accent.c, accent.h});
    }
    return palette;
}

nlohmann::ordered_json roles_json(const Palette &palette, const Palette::Scheme &roles) {
    auto result = nlohmann::ordered_json::object();
    for (std::size_t i = 0; i < roles.size(); ++i) {
        result[std::string(palette_scheme_roles[i])] = palette_hex(roles[i]);
    }
    for (std::size_t i = 0; i < palette.tones.size(); ++i) {
        result[std::string(palette_tone_roles[i])] = palette_hex(palette.tones[i]);
    }
    return result;
}

const Palette::Scheme &active(const Palette &palette, const PaletteSource &source) noexcept {
    return source.scheme == ColorScheme::dark ? palette.dark : palette.light;
}

std::uint32_t role(const Palette &palette, const PaletteSource &source, std::string_view name) {
    return *palette.color(name, source.scheme);
}

std::string header(const PaletteSource &source, std::string_view comment) {
    std::string text(comment);
    text += " Generated by Seaside from ";
    text += source.wallpaper ? *source.wallpaper : std::string("the default wallpaper");
    text += ". Changes are overwritten.\n";
    return text;
}

std::string strip(std::uint32_t color) {
    return palette_hex(color).substr(1);
}

std::string shell_file(const Palette &palette, const PaletteSource &source) {
    auto text = header(source, "#");
    text += "wallpaper='";
    if (source.wallpaper) {
        for (const char c : *source.wallpaper) {
            text += c == '\'' ? std::string("'\\''") : std::string(1, c);
        }
    }
    text += "'\n";
    const auto &roles = active(palette, source);
    for (std::size_t i = 0; i < roles.size(); ++i) {
        text += std::string(palette_scheme_roles[i]) + "='" + palette_hex(roles[i]) + "'\n";
    }
    for (std::size_t i = 0; i < palette.tones.size(); ++i) {
        text += std::string(palette_tone_roles[i]) + "='" + palette_hex(palette.tones[i]) + "'\n";
    }
    return text;
}

std::string css_file(const Palette &palette, const PaletteSource &source) {
    auto text =
        "/*" + header(source, "").substr(0, header(source, "").size() - 1) + " */\n:root {\n";
    const auto &roles = active(palette, source);
    for (std::size_t i = 0; i < roles.size(); ++i) {
        text += "  --seaside-" + std::string(palette_scheme_roles[i]) + ": " +
                palette_hex(roles[i]) + ";\n";
    }
    for (std::size_t i = 0; i < palette.tones.size(); ++i) {
        text += "  --seaside-" + std::string(palette_tone_roles[i]) + ": " +
                palette_hex(palette.tones[i]) + ";\n";
    }
    return text + "}\n";
}

// For GTK themes, Waybar and wofi, which know @define-color but not :root.
std::string gtk_file(const Palette &palette, const PaletteSource &source) {
    auto text = "/*" + header(source, "").substr(0, header(source, "").size() - 1) + " */\n";
    const auto &roles = active(palette, source);
    for (std::size_t i = 0; i < roles.size(); ++i) {
        text += "@define-color " + std::string(palette_scheme_roles[i]) + " " +
                palette_hex(roles[i]) + ";\n";
    }
    for (std::size_t i = 0; i < palette.tones.size(); ++i) {
        text += "@define-color " + std::string(palette_tone_roles[i]) + " " +
                palette_hex(palette.tones[i]) + ";\n";
    }
    return text;
}

// Both schemes: foot 1.22 and newer switch between them with the desktop's
// dark or light preference.
std::string foot_file(const Palette &palette, const PaletteSource &source) {
    auto text = header(source, "#");
    for (const auto scheme : {ColorScheme::dark, ColorScheme::light}) {
        const auto get = [&](std::string_view name) { return strip(*palette.color(name, scheme)); };
        text += scheme == ColorScheme::dark ? "[colors-dark]\n" : "\n[colors-light]\n";
        text += "foreground=" + get("foreground") + "\n";
        text += "background=" + get("background") + "\n";
        text += "selection-foreground=" + get("foreground") + "\n";
        text += "selection-background=" + get("surface_variant") + "\n";
        text += "cursor=" + get("on_accent") + " " + get("accent") + "\n";
        for (int i = 0; i < 8; ++i) {
            text += "regular" + std::to_string(i) + "=" + get("color" + std::to_string(i)) + "\n";
        }
        for (int i = 0; i < 8; ++i) {
            text +=
                "bright" + std::to_string(i) + "=" + get("color" + std::to_string(i + 8)) + "\n";
        }
    }
    return text;
}

std::string kitty_file(const Palette &palette, const PaletteSource &source) {
    const auto get = [&](std::string_view name) {
        return palette_hex(role(palette, source, name));
    };
    auto text = header(source, "#");
    text += "foreground " + get("foreground") + "\n";
    text += "background " + get("background") + "\n";
    text += "selection_foreground " + get("foreground") + "\n";
    text += "selection_background " + get("surface_variant") + "\n";
    text += "cursor " + get("accent") + "\n";
    text += "cursor_text_color " + get("on_accent") + "\n";
    text += "url_color " + get("accent") + "\n";
    text += "active_border_color " + get("accent") + "\n";
    text += "inactive_border_color " + get("surface_variant") + "\n";
    for (int i = 0; i < 16; ++i) {
        text += "color" + std::to_string(i) + " " + get("color" + std::to_string(i)) + "\n";
    }
    return text;
}

std::string alacritty_file(const Palette &palette, const PaletteSource &source) {
    const auto get = [&](std::string_view name) {
        return "\"" + palette_hex(role(palette, source, name)) + "\"";
    };
    constexpr std::array<std::string_view, 8> names{"black", "red",     "green", "yellow",
                                                    "blue",  "magenta", "cyan",  "white"};
    auto text = header(source, "#");
    text += "[colors.primary]\nforeground = " + get("foreground") +
            "\nbackground = " + get("background") + "\n\n";
    text += "[colors.cursor]\ntext = " + get("on_accent") + "\ncursor = " + get("accent") + "\n\n";
    text += "[colors.selection]\ntext = " + get("foreground") +
            "\nbackground = " + get("surface_variant") + "\n";
    for (int bright = 0; bright < 2; ++bright) {
        text += bright ? "\n[colors.bright]\n" : "\n[colors.normal]\n";
        for (int i = 0; i < 8; ++i) {
            text += std::string(names[i]) + " = " + get("color" + std::to_string(i + bright * 8)) +
                    "\n";
        }
    }
    return text;
}

// Through a temporary file in the same folder, so the change is atomic.
std::optional<std::string> replace_file(const std::string &path, std::string_view text) {
    const auto failed = [&](std::string_view what) {
        return std::string(what) + " " + path + ": " + std::strerror(errno);
    };
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ignored);
    std::string temporary = path + ".XXXXXX";
    const int fd = ::mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) {
        return failed("Cannot create");
    }
    std::size_t offset = 0;
    while (offset < text.size()) {
        const auto count = ::write(fd, text.data() + offset, text.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            auto message = failed("Cannot write");
            ::close(fd);
            ::unlink(temporary.c_str());
            return message;
        }
        offset += static_cast<std::size_t>(count);
    }
    ::fchmod(fd, 0644);
    if (::close(fd) != 0 || ::rename(temporary.c_str(), path.c_str()) != 0) {
        auto message = failed("Cannot replace");
        ::unlink(temporary.c_str());
        return message;
    }
    return {};
}

std::optional<std::string> read_template(const std::string &path, std::string &text) {
    constexpr std::size_t limit = 1024 * 1024;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat info{};
    if (fd < 0 || ::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        static_cast<std::uintmax_t>(info.st_size) > limit) {
        if (fd >= 0) {
            ::close(fd);
        }
        return "Cannot read the template " + path + " (a file up to 1 MiB)";
    }
    text.resize(limit + 1);
    std::size_t offset = 0;
    while (offset < text.size()) {
        const auto count = ::read(fd, text.data() + offset, text.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    ::close(fd);
    if (offset > limit) {
        return "The template " + path + " is larger than 1 MiB";
    }
    text.resize(offset);
    return {};
}

} // namespace

Palette wallpaper_palette(const PixelImage *image) {
    return image ? extract_palette(*image) : palette_from_color(0x000000);
}

std::vector<std::string>
write_palette_files(const std::string &directory, const Palette &palette,
                    const PaletteSource &source,
                    const std::vector<Config::Colors::Template> &templates) {
    std::vector<std::string> problems;
    for (const auto &[name, text] : palette_files(palette, source)) {
        if (auto problem = replace_file(directory + "/" + name, text)) {
            problems.push_back(std::move(*problem));
        }
    }
    for (const auto &item : templates) {
        std::string text;
        if (auto problem = read_template(item.input, text)) {
            problems.push_back(std::move(*problem));
        } else if (auto written =
                       replace_file(item.output, render_palette_template(text, palette, source))) {
            problems.push_back(std::move(*written));
        }
    }
    return problems;
}

std::string palette_hex(std::uint32_t rgb) {
    char text[8];
    std::snprintf(text, sizeof(text), "#%06x", rgb & 0xffffff);
    return text;
}

double contrast_ratio(std::uint32_t first, std::uint32_t second) noexcept {
    const double x = luminance(first);
    const double y = luminance(second);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

Palette extract_palette(const PixelImage &image) {
    return build(cluster(sample(image), 8));
}

Palette palette_from_color(std::uint32_t rgb) {
    return build({Cluster{to_lab(unpack(rgb)), 1.0}});
}

std::string palette_json_text(const Palette &palette, const PaletteSource &source) {
    nlohmann::ordered_json json;
    json["version"] = 1;
    json["wallpaper"] = source.wallpaper ? nlohmann::ordered_json(*source.wallpaper) : nullptr;
    json["scheme"] = source.scheme == ColorScheme::dark ? "dark" : "light";
    json["colors"] = roles_json(palette, active(palette, source));
    json["dark"] = roles_json(palette, palette.dark);
    json["light"] = roles_json(palette, palette.light);
    auto extracted = nlohmann::ordered_json::array();
    for (const auto &sample : palette.extracted) {
        extracted.push_back({{"color", palette_hex(sample.color)},
                             {"weight", std::round(sample.weight * 1000) / 1000}});
    }
    json["extracted"] = std::move(extracted);
    return json.dump(2) + "\n";
}

std::vector<std::pair<std::string, std::string>> palette_files(const Palette &palette,
                                                               const PaletteSource &source) {
    return {
        {"colors.json", palette_json_text(palette, source)},
        {"colors.sh", shell_file(palette, source)},
        {"colors.css", css_file(palette, source)},
        {"colors-gtk.css", gtk_file(palette, source)},
        {"foot.ini", foot_file(palette, source)},
        {"kitty.conf", kitty_file(palette, source)},
        {"alacritty.toml", alacritty_file(palette, source)},
    };
}

std::string render_palette_template(std::string_view text, const Palette &palette,
                                    const PaletteSource &source) {
    std::string result;
    result.reserve(text.size());
    std::size_t at = 0;
    while (at < text.size()) {
        const auto open = text.find("{{", at);
        const auto close = open == text.npos ? text.npos : text.find("}}", open + 2);
        if (close == text.npos) {
            result.append(text.substr(at));
            break;
        }
        result.append(text.substr(at, open - at));
        auto name = text.substr(open + 2, close - open - 2);
        while (!name.empty() && name.front() == ' ') {
            name.remove_prefix(1);
        }
        while (!name.empty() && name.back() == ' ') {
            name.remove_suffix(1);
        }
        std::optional<std::string> value;
        if (name == "wallpaper") {
            value = source.wallpaper.value_or("");
        } else {
            auto scheme = source.scheme;
            if (name.starts_with("dark.")) {
                scheme = ColorScheme::dark;
                name.remove_prefix(5);
            } else if (name.starts_with("light.")) {
                scheme = ColorScheme::light;
                name.remove_prefix(6);
            }
            std::string_view format;
            if (const auto dot = name.rfind('.'); dot != name.npos) {
                format = name.substr(dot + 1);
                name = name.substr(0, dot);
            }
            if (const auto color = palette.color(name, scheme)) {
                if (format.empty()) {
                    value = palette_hex(*color);
                } else if (format == "hex") {
                    value = strip(*color);
                } else if (format == "rgb") {
                    value = std::to_string(*color >> 16 & 0xff) + ", " +
                            std::to_string(*color >> 8 & 0xff) + ", " +
                            std::to_string(*color & 0xff);
                }
            }
        }
        if (value) {
            result.append(*value);
        } else {
            result.append(text.substr(open, close + 2 - open));
        }
        at = close + 2;
    }
    return result;
}

} // namespace seaside
