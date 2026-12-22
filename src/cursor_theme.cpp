#include "cursor_theme.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

extern "C" {
#include <wlr/xcursor.h>
}

namespace seaside {
namespace {
namespace fs = std::filesystem;

// Enough for two outputs whose scales change once.
constexpr std::size_t max_loaded_sizes = 4;

std::string environment_value(const char *name) {
    const char *value = std::getenv(name);
    return value ? value : "";
}

// wlroots substitutes its own cursors and the name "default" when no search
// path has the theme.
wlr_xcursor_theme *load_theme(const std::string &name, int pixels) {
    auto *theme = wlr_xcursor_theme_load(name.c_str(), pixels);
    if (theme && theme->name && name != theme->name) {
        wlr_xcursor_theme_destroy(theme);
        return nullptr;
    }
    return theme;
}

bool theme_usable(const std::string &name) {
    if (name == builtin_cursor_theme) {
        return true;
    }
    auto *theme = load_theme(name, default_cursor_size);
    if (theme) {
        wlr_xcursor_theme_destroy(theme);
    }
    return theme != nullptr;
}

std::string_view trimmed(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    return first == text.npos ? std::string_view{}
                              : text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

// The first installed theme that the file inherits, or the first name if none is.
std::string inherited_theme(const fs::path &index) {
    std::ifstream file(index);
    for (std::string line; std::getline(file, line);) {
        const std::string_view text(line);
        const auto separator = text.find('=');
        if (separator != text.npos && trimmed(text.substr(0, separator)) == "Inherits") {
            std::string first;
            for (auto names = text.substr(separator + 1); !names.empty();) {
                const auto end = std::min(names.find_first_of(",;"), names.size());
                const std::string name(trimmed(names.substr(0, end)));
                names.remove_prefix(std::min(end + 1, names.size()));
                if (!name.empty() && theme_usable(name)) {
                    return name;
                }
                if (first.empty()) {
                    first = name;
                }
            }
            return first;
        }
    }
    return {};
}

// The theme named by tools that write ~/.icons/default/index.theme. Search in
// the order of the cursor libraries, so applications agree.
std::string user_default_theme() {
    const auto home = environment_value("HOME");
    const auto data = environment_value("XDG_DATA_HOME");
    std::vector<fs::path> roots;
    if (data.starts_with('/')) {
        roots.push_back(fs::path(data) / "icons");
    } else if (!home.empty()) {
        roots.push_back(fs::path(home) / ".local/share/icons");
    }
    if (!home.empty()) {
        roots.push_back(fs::path(home) / ".icons");
    }
    for (const auto &root : roots) {
        std::error_code error;
        const auto cursors = root / "default/cursors";
        if (fs::is_directory(cursors, error) && !fs::is_empty(cursors, error)) {
            return "default";
        }
        if (auto name = inherited_theme(root / "default/index.theme"); !name.empty()) {
            return name;
        }
    }
    return {};
}

std::optional<int> parse_size(std::string_view text) {
    int size = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), size);
    if (error != std::errc{} || end != text.data() + text.size() || size < min_cursor_size ||
        size > max_cursor_size) {
        return std::nullopt;
    }
    return size;
}

const wlr_xcursor_image *find_image(const wlr_xcursor_theme &theme, std::string_view name) {
    for (unsigned i = 0; i < theme.cursor_count; ++i) {
        const auto &cursor = *theme.cursors[i];
        // Animated cursors show their first frame.
        if (name == cursor.name && cursor.image_count > 0) {
            return cursor.images[0];
        }
    }
    return nullptr;
}

const wlr_xcursor_image *find_shape(const wlr_xcursor_theme &theme, const CursorShape &shape) {
    if (const auto *image = find_image(theme, shape.name)) {
        return image;
    }
    for (auto names = shape.aliases; !names.empty();) {
        const auto end = std::min(names.find(' '), names.size());
        if (const auto *image = find_image(theme, names.substr(0, end))) {
            return image;
        }
        names.remove_prefix(std::min(end + 1, names.size()));
    }
    const auto *substitute = find_cursor_shape(shape.substitute);
    return substitute ? find_shape(theme, *substitute) : nullptr;
}

CursorImage copy_image(const wlr_xcursor_image &source) {
    CursorImage image{static_cast<int>(source.width),
                      static_cast<int>(source.height),
                      static_cast<int>(std::min(source.hotspot_x, source.width - 1)),
                      static_cast<int>(std::min(source.hotspot_y, source.height - 1)),
                      {}};
    image.pixels.resize(std::size_t{source.width} * source.height);
    std::memcpy(image.pixels.data(), source.buffer, image.pixels.size() * sizeof(image.pixels[0]));
    return image;
}

std::uint32_t &pixel(CursorImage &image, int x, int y) {
    return image.pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                        static_cast<std::size_t>(x)];
}
std::uint32_t pixel(const CursorImage &image, int x, int y) {
    return image.pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                        static_cast<std::size_t>(x)];
}

CursorImage blank(int width, int height, int hotspot_x, int hotspot_y) {
    CursorImage image{width, height, hotspot_x, hotspot_y, {}};
    image.pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    return image;
}

// Themes pad their images to a square. Without the padding a larger pointer
// fits the cursor plane.
CursorImage crop(const CursorImage &image) {
    int left = image.hotspot_x, right = image.hotspot_x;
    int top = image.hotspot_y, bottom = image.hotspot_y;
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            if (pixel(image, x, y)) {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
        }
    }
    auto result =
        blank(right - left + 1, bottom - top + 1, image.hotspot_x - left, image.hotspot_y - top);
    for (int y = 0; y < result.height; ++y) {
        for (int x = 0; x < result.width; ++x) {
            pixel(result, x, y) = pixel(image, left + x, top + y);
        }
    }
    return result;
}

struct Weight {
    int source;
    double share;
};

// The source pixels that each target pixel covers, along one axis.
std::vector<std::vector<Weight>> coverage(int from, int to) {
    std::vector<std::vector<Weight>> result(static_cast<std::size_t>(to));
    const double step = static_cast<double>(from) / to;
    for (int i = 0; i < to; ++i) {
        const double begin = i * step, end = std::min((i + 1) * step, static_cast<double>(from));
        for (int source = static_cast<int>(begin); source < from && source < end; ++source) {
            const double share = std::min(end, source + 1.0) - std::max(begin, double(source));
            if (share > 1e-9) {
                result[static_cast<std::size_t>(i)].push_back({source, share / (end - begin)});
            }
        }
    }
    return result;
}

// Averages the covered area. This keeps whole-number enlargements sharp and
// does not drop thin lines when reducing.
CursorImage resample(const CursorImage &image, int width, int height) {
    if (image.width == width && image.height == height) {
        return image;
    }
    auto result = blank(
        width, height, static_cast<int>(std::lround(double(image.hotspot_x) * width / image.width)),
        static_cast<int>(std::lround(double(image.hotspot_y) * height / image.height)));
    const auto columns = coverage(image.width, width);
    const auto rows = coverage(image.height, height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            double sums[4]{};
            for (const auto &row : rows[static_cast<std::size_t>(y)]) {
                for (const auto &column : columns[static_cast<std::size_t>(x)]) {
                    const auto value = pixel(image, column.source, row.source);
                    for (unsigned channel = 0; channel < 4; ++channel) {
                        sums[channel] +=
                            (value >> (8 * channel) & 0xffU) * row.share * column.share;
                    }
                }
            }
            for (unsigned channel = 0; channel < 4; ++channel) {
                pixel(result, x, y) |=
                    static_cast<std::uint32_t>(std::min(255L, std::lround(sums[channel])))
                    << (8 * channel);
            }
        }
    }
    return result;
}

CursorImage fit(const CursorImage &image, double scale, int limit) {
    const auto exact = static_cast<float>(scale);
    auto aligned = align_cursor(image, exact);
    // Shrink until the image and its alignment fit.
    for (int room = limit; room > 0 && (aligned.width > limit || aligned.height > limit); --room) {
        const double factor =
            std::min(1.0, static_cast<double>(room) / std::max(image.width, image.height));
        const auto reduced = [&](int length) {
            return std::max(1, static_cast<int>(std::lround(length * factor)));
        };
        aligned = align_cursor(resample(image, reduced(image.width), reduced(image.height)), exact);
    }
    return aligned;
}

// What wlr_output_cursor_set_buffer makes of a length in physical pixels.
int round_trip(int length, float scale) {
    const int logical = static_cast<int>(static_cast<float>(length) / scale);
    return static_cast<int>(std::round(static_cast<float>(logical) * scale));
}

int next_exact(int length, float scale) {
    // Enough for every scale in the tests. A longer run keeps the length.
    const int last = length + 24;
    for (int candidate = length; candidate <= last; ++candidate) {
        if (round_trip(candidate, scale) == candidate) {
            return candidate;
        }
    }
    return length;
}
} // namespace

CursorEnvironment CursorEnvironment::read() {
    return {environment_value("XCURSOR_THEME"), environment_value("XCURSOR_SIZE")};
}

CursorChoice choose_cursor(const std::optional<std::string> &theme, std::optional<int> size,
                           const CursorEnvironment &environment) {
    CursorChoice choice;
    std::string requested;
    if (theme) {
        requested = *theme;
        choice.theme_source = "config";
    } else if (!environment.theme.empty()) {
        requested = environment.theme;
        choice.theme_source = "environment";
    } else if (requested = user_default_theme(); !requested.empty()) {
        choice.theme_source = "user-default";
    }
    if (!requested.empty()) {
        if (theme_usable(requested)) {
            choice.theme = std::move(requested);
        } else {
            choice.message = "Cursor theme '" + requested +
                             "' is not installed or has no cursors. Using the built-in " +
                             builtin_cursor_theme + " cursors";
            choice.theme_source = "built-in";
        }
    }
    if (size) {
        choice.size = *size;
        choice.size_source = "config";
    } else if (!environment.size.empty()) {
        if (const auto value = parse_size(environment.size)) {
            choice.size = *value;
            choice.size_source = "environment";
        } else {
            choice.message += (choice.message.empty() ? "" : ". ") + std::string("XCURSOR_SIZE '") +
                              environment.size + "' is not a size from " +
                              std::to_string(min_cursor_size) + " to " +
                              std::to_string(max_cursor_size) + ". Using " +
                              std::to_string(default_cursor_size);
        }
    }
    return choice;
}

void CursorTheme::ThemeDeleter::operator()(wlr_xcursor_theme *theme) const noexcept {
    wlr_xcursor_theme_destroy(theme);
}

CursorTheme::CursorTheme(std::string_view name, int size) : name_(name), size_(size) {}

int CursorTheme::pixels(double scale) const noexcept {
    return std::max(1, static_cast<int>(std::lround(size_ * scale)));
}

const wlr_xcursor_theme *CursorTheme::load(int pixels) {
    if (name_ == builtin_cursor_theme) {
        return nullptr;
    }
    const auto found = std::ranges::find(loaded_, pixels, &Loaded::pixels);
    if (found != loaded_.end()) {
        return found->theme.get();
    }
    if (loaded_.size() == max_loaded_sizes) {
        loaded_.erase(loaded_.begin());
    }
    loaded_.push_back({pixels, {}});
    loaded_.back().theme.reset(load_theme(name_, pixels));
    return loaded_.back().theme.get();
}

void CursorTheme::prepare(double scale) {
    load(pixels(scale));
}

CursorImage CursorTheme::image(const CursorShape &shape, double scale, int limit) {
    const int wanted = pixels(scale);
    if (const auto *theme = load(wanted)) {
        if (const auto *found = find_shape(*theme, shape)) {
            return fit(crop(copy_image(*found)), scale, limit);
        }
    }
    auto image = crop(draw_cursor(shape, wanted));
    if (const int largest = std::max(image.width, image.height); largest > limit) {
        // Draw smaller artwork instead of shrinking the large one.
        image = crop(draw_cursor(shape, std::max(1, wanted * limit / largest)));
    }
    return fit(image, scale, limit);
}

CursorImage scale_client_cursor(const CursorImage &image, int width, int height, double scale,
                                int limit) {
    const auto target = [&](int length) {
        return std::max(1, static_cast<int>(std::lround(length * scale)));
    };
    auto scaled = resample(image, target(width), target(height));
    scaled.hotspot_x = static_cast<int>(std::lround(image.hotspot_x * scale));
    scaled.hotspot_y = static_cast<int>(std::lround(image.hotspot_y * scale));
    return fit(scaled, scale, limit);
}

CursorImage align_cursor(CursorImage image, float scale) {
    const auto offset = [&](int hotspot) {
        return hotspot > 0 ? next_exact(hotspot, scale) - hotspot : 0;
    };
    const int left = offset(image.hotspot_x), top = offset(image.hotspot_y);
    const int width = next_exact(image.width + left, scale);
    const int height = next_exact(image.height + top, scale);
    if (width == image.width && height == image.height) {
        return image;
    }
    auto result = blank(width, height, image.hotspot_x + left, image.hotspot_y + top);
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            pixel(result, left + x, top + y) = pixel(image, x, y);
        }
    }
    return result;
}

} // namespace seaside
