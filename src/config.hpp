#ifndef SEASIDE_CONFIG_HPP
#define SEASIDE_CONFIG_HPP

#include "bindings.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace seaside {

inline constexpr std::size_t max_config_bytes = 1024 * 1024;
inline constexpr std::string_view legacy_bindings_comment =
    "# This table is the complete active map: delete/comment an entry to disable it.";
inline constexpr std::string_view bindings_comment =
    "# This table is the complete binding map. Delete or comment an entry to disable it.";
inline constexpr std::string_view playback_bindings_comment =
    "# Seaside playback shortcut migration is complete.";
inline constexpr std::string_view legacy_move_binding_example =
    "# \"Super+Shift+Left\" = \"move_window left\"";
enum class Layout { dwindle, scrolling };
enum class Insertion { focused, largest };
enum class AdaptiveSync { off, fullscreen, always };
// When a fullscreen window is presented with asynchronous page flips: never,
// when the window asks, or also without asking unless it shows video or photos.
enum class TearingMode { off, client, always };
enum class FullscreenAspect { preserve, stretch };
enum class ColorScheme { dark, light };
enum class ScrollDirection { normal, inverse };
enum class PowerProfile { saver, balanced, performance };
enum class AnimationCurve { linear, ease_out_cubic, ease_out_quint, ease_out_expo };
enum class WorkspaceAnimation { slide, slide_vertical, fade };

struct Resolution {
    std::int32_t width = 0;
    std::int32_t height = 0;
    bool operator==(const Resolution &) const = default;
};
struct Position {
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool operator==(const Position &) const = default;
};
struct MonitorSettings {
    std::optional<Resolution> resolution;
    std::optional<double> refresh_rate;
    double scale = 1.0;
    std::int32_t rotation = 0;
    std::optional<Position> position;
    bool operator==(const MonitorSettings &) const = default;
};
struct MonitorOverride {
    OutputSelector match;
    // The outer optional distinguishes omitted inheritance from explicit "auto".
    std::optional<std::optional<Resolution>> resolution;
    std::optional<std::optional<double>> refresh_rate;
    std::optional<double> scale;
    std::optional<std::int32_t> rotation;
    std::optional<std::optional<Position>> position;
    bool operator==(const MonitorOverride &) const = default;
};

struct Config {
    struct Autostart {
        std::vector<std::string> commands;
        bool operator==(const Autostart &) const = default;
    } autostart;
    struct Wallpaper {
        std::string path = "/usr/share/seaside/wallpapers/black.png";
        bool operator==(const Wallpaper &) const = default;
    } wallpaper;
    struct Window {
        bool tiling = true;
        bool titlebars = true;
        bool allow_edge_drag = false;
        bool float_fixed_size = true;
        Layout layout = Layout::dwindle;
        std::int32_t gaps_outer = 10;
        std::int32_t gaps_inner = 5;
        std::int32_t border_width = 2;
        std::int32_t corner_radius = 0;
        std::uint32_t active_border_color = 0xbfbfbf;
        std::uint32_t inactive_border_color = 0x595959;
        // Set by "colors:ROLE": the color comes from the wallpaper colors,
        // and the fixed color above is the fallback.
        std::optional<std::string> active_border_role;
        std::optional<std::string> inactive_border_role;
        bool operator==(const Window &) const = default;
    } window;
    struct Colors {
        // Colors are taken from the wallpaper and written to files.
        bool enabled = true;
        struct Template {
            std::string input;
            std::string output;
            bool operator==(const Template &) const = default;
        };
        std::vector<Template> templates;
        bool operator==(const Colors &) const = default;
    } colors;
    struct Appearance {
        ColorScheme color_scheme = ColorScheme::dark;
        bool operator==(const Appearance &) const = default;
    } appearance;
    struct Cursor {
        // Unset follows the environment, then the user's default theme.
        std::optional<std::string> theme;
        std::optional<std::int32_t> size;
        bool operator==(const Cursor &) const = default;
    } cursor;
    struct Applications {
        std::string default_browser = "firefox";
        // Applications by the MIME type they open. Unlike an absent table, an
        // empty one manages no file types.
        std::map<std::string, std::string, std::less<>> open_with;
        bool operator==(const Applications &) const = default;
    } applications;
    struct Clipboard {
        bool history = false;
        // Seaside keeps a copy of what was copied, to offer once its app closes.
        bool persist = true;
        bool persist_primary = false;
        std::int32_t persist_max_mb = 16;
        bool operator==(const Clipboard &) const = default;
    } clipboard;
    struct Audio {
        std::optional<std::string> default_output;
        std::optional<std::string> default_input;
        bool operator==(const Audio &) const = default;
    } audio;
    struct Power {
        std::optional<PowerProfile> profile;
        bool operator==(const Power &) const = default;
    } power;
    struct Monitors {
        std::optional<OutputSelector> primary;
        std::optional<std::vector<OutputSelector>> left_to_right;
        MonitorSettings defaults;
        std::vector<MonitorOverride> output;
        bool operator==(const Monitors &) const = default;
    } monitors;
    struct Dwindle {
        Insertion insertion = Insertion::focused;
        double split_ratio = 0.5;
        bool operator==(const Dwindle &) const = default;
    } dwindle;
    struct Scrolling {
        double default_column_width = 0.5;
        bool operator==(const Scrolling &) const = default;
    } scrolling;
    struct Input {
        struct Mouse {
            std::string profile = "flat";
            double sensitivity = 0.0;
            ScrollDirection scroll_direction = ScrollDirection::normal;
            bool auto_center_on_lock = false;
            bool operator==(const Mouse &) const = default;
        } mouse;
        bool operator==(const Input &) const = default;
    } input;
    struct Idle {
        std::int32_t display_off_after_minutes = 15;
        // Honour org.freedesktop.ScreenSaver and Inhibit portal requests.
        bool app_inhibitors = true;
        // A visible window of a playing MPRIS player keeps the displays on.
        bool media_keeps_awake = true;
        // Borderless windows covering a monitor and game_app_ids keep them on.
        bool games_keep_awake = true;
        std::vector<std::string> game_app_ids{"steam_app_*", "gamescope"};
        // Game controller input counts as activity.
        bool gamepad_activity = true;
        bool operator==(const Idle &) const = default;
    } idle;
    struct Render {
        bool direct_scanout = true;
        AdaptiveSync adaptive_sync = AdaptiveSync::off;
        // Also read from the older allow_tearing: true is client, false is off.
        TearingMode tearing = TearingMode::client;
        FullscreenAspect fullscreen_aspect = FullscreenAspect::preserve;
        bool overlays_over_fullscreen = false;
        struct Blur {
            bool enabled = false;
            double strength = 0.5;
            std::int32_t passes = 2;
            bool operator==(const Blur &) const = default;
        } blur;
        bool operator==(const Render &) const = default;
    } render;
    struct Animations {
        bool enabled = false;
        // Higher is faster: durations are divided by it.
        double speed = 1.0;
        std::uint32_t duration_ms = 180;
        // Unset follows duration_ms.
        std::optional<std::uint32_t> window_ms, layout_ms, workspace_ms;
        AnimationCurve curve = AnimationCurve::ease_out_cubic;
        WorkspaceAnimation workspace = WorkspaceAnimation::slide;
        bool operator==(const Animations &) const = default;
    } animations;
    struct NightLight {
        bool enabled = false;
        std::int32_t temperature_kelvin = 4500;
        bool operator==(const NightLight &) const = default;
    } night_light;
    BindingMap keybinds;
    bool operator==(const Config &) const = default;
};

Config default_config();
std::string_view default_template() noexcept;
// Problems that do not stop the config from loading are added to *warnings,
// for the caller to report once the config is accepted.
std::expected<Config, Diagnostic> parse_config(std::string_view text,
                                               std::string_view path = "config.toml",
                                               bool *migrated_playback = nullptr,
                                               std::vector<Diagnostic> *warnings = nullptr);
void log_config_warnings(const std::vector<Diagnostic> &warnings) noexcept;
std::string_view tearing_mode_name(TearingMode mode) noexcept;
std::optional<TearingMode> parse_tearing_mode(std::string_view name) noexcept;
// The mode "toggle" selects: client and always swap, and off returns to
// last_on, the last mode other than off in use.
TearingMode toggle_tearing_mode(TearingMode current, TearingMode last_on) noexcept;
// Whether a change between two render sections needs the output apply path.
// The tearing mode and overlays over fullscreen do not: the scene applies
// them on the next frame.
bool render_needs_output_apply(const Config::Render &active,
                               const Config::Render &candidate) noexcept;
// Whether a config change must go through the output apply path at all.
bool config_needs_output_apply(const Config &active, const Config &candidate) noexcept;
MonitorSettings effective_monitor_settings(const MonitorSettings &defaults,
                                           const MonitorOverride &override);

// Capability preparation receives only caller-supplied current identities. It
// validates ambiguity/duplicate matches without pretending to qualify DRM modes.
struct LiveOutputIdentity {
    std::string identity;
    std::string connector;
};
std::expected<void, Diagnostic>
validate_monitor_matches(const Config &config, const std::vector<LiveOutputIdentity> &outputs);

} // namespace seaside

#endif
