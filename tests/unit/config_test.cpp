#include "config.hpp"
#include "config_edit.hpp"

#include <array>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <random>
#include <sstream>

#ifndef SEASIDE_SOURCE_ROOT
#define SEASIDE_SOURCE_ROOT "."
#endif

namespace {
class ConfigTest : public testing::Test {
    void SetUp() override {
        RecordProperty("part", "2");
        RecordProperty("requirement", "spec-8.1-8.2-9");
    }
};

TEST_F(ConfigTest, CursorFollowsTheEnvironmentUnlessNamed) {
    for (const char *text : {"", "[cursor]\ntheme='auto'\nsize='auto'"}) {
        const auto config = seaside::parse_config(text);
        ASSERT_TRUE(config);
        EXPECT_FALSE(config->cursor.theme);
        EXPECT_FALSE(config->cursor.size);
    }
    const auto named = seaside::parse_config("[cursor]\ntheme='Bibata Modern'\nsize=32");
    ASSERT_TRUE(named);
    EXPECT_EQ(named->cursor.theme, "Bibata Modern");
    EXPECT_EQ(named->cursor.size, 32);
}

TEST_F(ConfigTest, CompiledDefaultsMatchApprovedValues) {
    auto value = seaside::default_config();
    EXPECT_TRUE(value.autostart.commands.empty());
    EXPECT_EQ(value.wallpaper.path, "/usr/share/seaside/wallpapers/black.png");
    EXPECT_TRUE(value.window.tiling);
    EXPECT_EQ(value.window.layout, seaside::Layout::dwindle);
    EXPECT_EQ(value.window.gaps_outer, 10);
    EXPECT_EQ(value.window.gaps_inner, 5);
    EXPECT_EQ(value.window.border_width, 2);
    EXPECT_EQ(value.window.corner_radius, 0);
    EXPECT_TRUE(value.window.titlebars);
    EXPECT_FALSE(value.window.allow_edge_drag);
    EXPECT_TRUE(value.window.float_fixed_size);
    EXPECT_FALSE(value.monitors.primary);
    EXPECT_FALSE(value.monitors.left_to_right);
    EXPECT_FALSE(value.monitors.defaults.resolution);
    EXPECT_FALSE(value.monitors.defaults.refresh_rate);
    EXPECT_FALSE(value.monitors.defaults.position);
    EXPECT_EQ(value.monitors.defaults.scale, 1.0);
    EXPECT_EQ(value.monitors.defaults.rotation, 0);
    EXPECT_TRUE(value.monitors.output.empty());
    EXPECT_EQ(value.dwindle.insertion, seaside::Insertion::focused);
    EXPECT_EQ(value.dwindle.split_ratio, 0.5);
    EXPECT_EQ(value.scrolling.default_column_width, 0.5);
    EXPECT_EQ(value.input.mouse.profile, "flat");
    EXPECT_EQ(value.input.mouse.sensitivity, 0.0);
    EXPECT_FALSE(value.input.mouse.auto_center_on_lock);
    EXPECT_EQ(value.idle.display_off_after_minutes, 15);
    EXPECT_TRUE(value.idle.app_inhibitors);
    EXPECT_TRUE(value.idle.media_keeps_awake);
    EXPECT_TRUE(value.idle.games_keep_awake);
    EXPECT_EQ(value.idle.game_app_ids, (std::vector<std::string>{"steam_app_*", "gamescope"}));
    EXPECT_TRUE(value.idle.gamepad_activity);
    EXPECT_TRUE(value.render.direct_scanout);
    EXPECT_EQ(value.render.adaptive_sync, seaside::AdaptiveSync::off);
    EXPECT_EQ(value.render.tearing, seaside::TearingMode::client);
    EXPECT_EQ(value.render.fullscreen_aspect, seaside::FullscreenAspect::preserve);
    EXPECT_FALSE(value.render.overlays_over_fullscreen);
    EXPECT_FALSE(value.night_light.enabled);
    EXPECT_EQ(value.night_light.temperature_kelvin, 4500);
    EXPECT_FALSE(value.clipboard.history);
    EXPECT_EQ(value.keybinds.size(), 57U);
}

TEST_F(ConfigTest, CanonicalGenerationMatchesIndependentReferenceAndCompiledDefaults) {
    std::ifstream file(std::string(SEASIDE_SOURCE_ROOT) + "/docs/config.example.toml");
    ASSERT_TRUE(file);
    std::string reference{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    EXPECT_EQ(seaside::default_template(), reference);
    auto parsed = seaside::parse_config(reference);
    ASSERT_TRUE(parsed) << (parsed ? "" : parsed.error().message);
    EXPECT_EQ(*parsed, seaside::default_config());
    auto empty = seaside::parse_config("");
    ASSERT_TRUE(empty);
    EXPECT_EQ(*empty, seaside::default_config());
}

TEST_F(ConfigTest, EveryCommentedShortcutExampleCanBeUncommented) {
    std::istringstream lines{std::string(seaside::default_template())};
    std::string text;
    std::size_t examples = 0;
    bool keybinds = false;
    for (std::string line; std::getline(lines, line);) {
        keybinds |= line == "[keybinds]";
        if (keybinds && line.starts_with("# \"")) {
            line.erase(0, 2);
            ++examples;
        }
        text += line + '\n';
    }
    ASSERT_GT(examples, 0U);
    const auto parsed = seaside::parse_config(text);
    ASSERT_TRUE(parsed) << parsed.error().message;
    // An example that reuses a default chord or another example's would not add one.
    EXPECT_EQ(parsed->keybinds.size(), seaside::default_config().keybinds.size() + examples);
}

TEST_F(ConfigTest, ClipboardHistoryIsAnOnOffSetting) {
    EXPECT_TRUE(seaside::parse_config("[clipboard]\nhistory = true\n").value().clipboard.history);
    EXPECT_FALSE(seaside::parse_config("[clipboard]\n").value().clipboard.history);
    EXPECT_FALSE(seaside::parse_config("[clipboard]\nhistory = 1\n"));
    EXPECT_FALSE(seaside::parse_config("[clipboard]\nsize = 5\n"));
}

TEST_F(ConfigTest, BorderColorsCanNameWallpaperColors) {
    auto parsed = seaside::parse_config("[window]\nactive_border_color = 'colors:accent'\n"
                                        "inactive_border_color = 'colors:accent_700'\n"
                                        "[colors]\nenabled = false\n"
                                        "templates = [{ input = '/a', output = '/b' }]\n");
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_EQ(parsed->window.active_border_role, "accent");
    EXPECT_EQ(parsed->window.inactive_border_role, "accent_700");
    // The fixed colors stay as the fallback.
    EXPECT_EQ(parsed->window.active_border_color, 0xbfbfbfU);
    EXPECT_FALSE(parsed->colors.enabled);
    ASSERT_EQ(parsed->colors.templates.size(), 1U);
    EXPECT_EQ(parsed->colors.templates[0].input, "/a");
    EXPECT_EQ(parsed->colors.templates[0].output, "/b");
    for (const auto *text : {"[window]\nactive_border_color = 'colors:nope'",
                             "[colors]\ntemplates = [{ input = 'a', output = '/b' }]",
                             "[colors]\ntemplates = [{ input = '/a' }]",
                             "[colors]\ntemplates = [{ input = '/a', output = '/b', x = 1 }]",
                             "[colors]\ntemplates = ['/a']"}) {
        EXPECT_FALSE(seaside::parse_config(text)) << text;
    }
}

TEST_F(ConfigTest, ClipboardPersistenceDefaultsToTheClipboardOnly) {
    const auto defaults = seaside::parse_config("[clipboard]\n").value().clipboard;
    EXPECT_TRUE(defaults.persist);
    EXPECT_FALSE(defaults.persist_primary);
    EXPECT_EQ(defaults.persist_max_mb, 16);
    const auto set = seaside::parse_config("[clipboard]\npersist = false\npersist_primary = true\n"
                                           "persist_max_mb = 64\n")
                         .value()
                         .clipboard;
    EXPECT_FALSE(set.persist);
    EXPECT_TRUE(set.persist_primary);
    EXPECT_EQ(set.persist_max_mb, 64);
    EXPECT_FALSE(seaside::parse_config("[clipboard]\npersist = 1\n"));
    EXPECT_FALSE(seaside::parse_config("[clipboard]\npersist_max_mb = 0\n"));
    EXPECT_FALSE(seaside::parse_config("[clipboard]\npersist_max_mb = 2048\n"));
}

TEST_F(ConfigTest, TearingModeReadsTheOldBoolAndPrefersTheNewKey) {
    using seaside::TearingMode;
    const struct {
        const char *text;
        TearingMode mode;
        bool warns;
    } cases[] = {
        {"[render]\ntearing='off'", TearingMode::off, false},
        {"[render]\ntearing='client'", TearingMode::client, false},
        {"[render]\ntearing='always'", TearingMode::always, false},
        {"[render]\nallow_tearing=true", TearingMode::client, false},
        {"[render]\nallow_tearing=false", TearingMode::off, false},
        {"[render]\nallow_tearing=true\ntearing='client'", TearingMode::client, false},
        {"[render]\ntearing='off'\nallow_tearing=false", TearingMode::off, false},
        {"[render]\nallow_tearing=true\ntearing='always'", TearingMode::always, true},
        {"[render]\nallow_tearing=false\ntearing='client'", TearingMode::client, true},
        {"[render]\ntearing='off'\nallow_tearing=true", TearingMode::off, true},
        {"render.allow_tearing=false\nrender.tearing='always'", TearingMode::always, true},
    };
    for (const auto &[text, mode, warns] : cases) {
        SCOPED_TRACE(text);
        std::vector<seaside::Diagnostic> warnings;
        // The parser reports a conflict to its caller and never logs it.
        testing::internal::CaptureStderr();
        const auto parsed = seaside::parse_config(text, "tearing.toml", nullptr, &warnings);
        EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
        ASSERT_TRUE(parsed) << parsed.error().message;
        EXPECT_EQ(parsed->render.tearing, mode);
        ASSERT_EQ(warnings.size(), warns ? 1U : 0U);
        if (warns) {
            EXPECT_EQ(warnings[0].path, "tearing.toml");
            EXPECT_EQ(warnings[0].field, "render.tearing");
            EXPECT_GT(warnings[0].line, 0U);
            EXPECT_NE(warnings[0].message.find("overrides allow_tearing"), std::string::npos);
        }
    }
    // Rewriting another setting validates the result silently.
    testing::internal::CaptureStderr();
    const auto edited =
        seaside::rewrite_setting("[render]\nallow_tearing=true\ntearing='always'\n",
                                 seaside::default_config(), {seaside::Setting::idle_minutes, 5});
    EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
    EXPECT_TRUE(edited);
    for (const auto *text :
         {"[render]\ntearing='on'", "[render]\ntearing=true", "[render]\ntearing='Always'",
          "[render]\ntearing=''", "[render]\ntearing='always'\nallow_tearing='yes'"}) {
        SCOPED_TRACE(text);
        const auto parsed = seaside::parse_config(text);
        ASSERT_FALSE(parsed);
        EXPECT_TRUE(parsed.error().field.starts_with("render.")) << parsed.error().field;
    }
    for (const auto mode : {TearingMode::off, TearingMode::client, TearingMode::always})
        EXPECT_EQ(seaside::parse_tearing_mode(seaside::tearing_mode_name(mode)), mode);
}

TEST_F(ConfigTest, TearingSettingReplacesTheOldKeyInPlace) {
    using seaside::TearingMode;
    const struct {
        const char *before;
        const char *mode;
        const char *after;
    } cases[] = {
        {"", "always", "[render]\ntearing = 'always'\n"},
        {"[render]\ntearing = \"off\" # mine\n", "always", "[render]\ntearing = 'always' # mine\n"},
        {"[render]\nallow_tearing = true # mine\nblur.enabled = false\n", "always",
         "[render]\ntearing = 'always' # mine\nblur.enabled = false\n"},
        {"[render]\nallow_tearing = true\ntearing = \"client\"\n", "off",
         "[render]\ntearing = 'off'\n"},
        {"render.allow_tearing = false\n", "client", "render.tearing = 'client'\n"},
        {"[render]\ndirect_scanout = true\n", "always",
         "[render]\ntearing = 'always'\ndirect_scanout = true\n"},
    };
    for (const auto &[before, mode, after] : cases) {
        SCOPED_TRACE(before);
        const auto active = seaside::parse_config(before);
        ASSERT_TRUE(active);
        const auto result = seaside::rewrite_setting(
            before, *active, {seaside::Setting::tearing, std::string(mode)});
        ASSERT_TRUE(result) << result.error().message;
        EXPECT_EQ(*result, after);
        const auto parsed = seaside::parse_config(*result);
        ASSERT_TRUE(parsed);
        EXPECT_EQ(seaside::tearing_mode_name(parsed->render.tearing), mode);
    }
    const auto inline_table =
        seaside::rewrite_setting("render = { allow_tearing = false }\n", seaside::default_config(),
                                 {seaside::Setting::tearing, std::string("always")});
    ASSERT_TRUE(inline_table) << inline_table.error().message;
    EXPECT_EQ(seaside::parse_config(*inline_table)->render.tearing, TearingMode::always);
    EXPECT_EQ(inline_table->find("allow_tearing"), std::string::npos) << *inline_table;
    EXPECT_FALSE(seaside::rewrite_setting("", seaside::default_config(),
                                          {seaside::Setting::tearing, std::string("on")}));
    EXPECT_EQ(seaside::parse_setting("render.tearing"), seaside::Setting::tearing);
}

TEST_F(ConfigTest, TearingToggleSwapsClientAndAlwaysAndLeavesOffForTheLastMode) {
    using seaside::TearingMode;
    using seaside::toggle_tearing_mode;
    for (const auto last : {TearingMode::off, TearingMode::client, TearingMode::always}) {
        EXPECT_EQ(toggle_tearing_mode(TearingMode::client, last), TearingMode::always);
        EXPECT_EQ(toggle_tearing_mode(TearingMode::always, last), TearingMode::client);
    }
    EXPECT_EQ(toggle_tearing_mode(TearingMode::off, TearingMode::always), TearingMode::always);
    EXPECT_EQ(toggle_tearing_mode(TearingMode::off, TearingMode::client), TearingMode::client);
    EXPECT_EQ(toggle_tearing_mode(TearingMode::off, TearingMode::off), TearingMode::client);
    // Without the session's memory, rewriting resolves toggle from the file.
    const struct {
        const char *before, *after;
    } cases[] = {
        {"[render]\ntearing = 'client'\n", "[render]\ntearing = 'always'\n"},
        {"[render]\ntearing = 'always'\n", "[render]\ntearing = 'client'\n"},
        {"[render]\ntearing = 'off'\n", "[render]\ntearing = 'client'\n"},
        {"", "[render]\ntearing = 'always'\n"},
    };
    for (const auto &[before, after] : cases) {
        SCOPED_TRACE(before);
        const auto active = seaside::parse_config(before);
        ASSERT_TRUE(active);
        const auto result = seaside::rewrite_setting(
            before, *active, {seaside::Setting::tearing, std::string("toggle")});
        ASSERT_TRUE(result) << result.error().message;
        EXPECT_EQ(*result, after);
    }
}

TEST_F(ConfigTest, OverlaysOverFullscreenIsWrittenNextToTheOtherRenderSettings) {
    using seaside::Setting;
    const std::string before = "[render]\ntearing = 'off' # films\n\n[idle]\n";
    const auto active = seaside::parse_config(before);
    ASSERT_TRUE(active);
    const auto on =
        seaside::rewrite_setting(before, *active, {Setting::overlays_over_fullscreen, true});
    ASSERT_TRUE(on) << on.error().message;
    EXPECT_EQ(*on,
              "[render]\noverlays_over_fullscreen = true\ntearing = 'off' # films\n\n[idle]\n");
    EXPECT_TRUE(seaside::parse_config(*on)->render.overlays_over_fullscreen);
    const auto off =
        seaside::rewrite_setting(*on, *active, {Setting::overlays_over_fullscreen, false});
    ASSERT_TRUE(off) << off.error().message;
    EXPECT_FALSE(seaside::parse_config(*off)->render.overlays_over_fullscreen);
    EXPECT_EQ(seaside::parse_setting("render.overlays_over_fullscreen"),
              Setting::overlays_over_fullscreen);
}

TEST_F(ConfigTest, FloatFixedSizeIsWrittenIntoTheWindowTable) {
    using seaside::Setting;
    const std::string before = "[window]\ntiling = true # tiles\n\n[idle]\n";
    const auto active = seaside::parse_config(before);
    ASSERT_TRUE(active);
    const auto off = seaside::rewrite_setting(before, *active, {Setting::float_fixed_size, false});
    ASSERT_TRUE(off) << off.error().message;
    EXPECT_EQ(*off, "[window]\nfloat_fixed_size = false\ntiling = true # tiles\n\n[idle]\n");
    EXPECT_FALSE(seaside::parse_config(*off)->window.float_fixed_size);
    const auto on = seaside::rewrite_setting(*off, *active, {Setting::float_fixed_size, true});
    ASSERT_TRUE(on) << on.error().message;
    EXPECT_TRUE(seaside::parse_config(*on)->window.float_fixed_size);
    EXPECT_EQ(seaside::parse_setting("window.float_fixed_size"), Setting::float_fixed_size);
}

TEST_F(ConfigTest, TearingAndOverlaysSkipTheOutputApply) {
    const auto active = seaside::default_config().render;
    auto candidate = active;
    EXPECT_FALSE(seaside::render_needs_output_apply(active, candidate));
    candidate.tearing = seaside::TearingMode::always;
    EXPECT_FALSE(seaside::render_needs_output_apply(active, candidate));
    candidate.overlays_over_fullscreen = true;
    EXPECT_FALSE(seaside::render_needs_output_apply(active, candidate));
    candidate.adaptive_sync = seaside::AdaptiveSync::always;
    EXPECT_TRUE(seaside::render_needs_output_apply(active, candidate));
    candidate = active;
    candidate.direct_scanout = false;
    EXPECT_TRUE(seaside::render_needs_output_apply(active, candidate));
}

TEST_F(ConfigTest, ApprovedFieldsAcceptValidValues) {
    const std::array valid{
        "[autostart]\ncommands = ['foot']",
        "[wallpaper]\npath = '/tmp/壁紙.webp'",
        "[window]\ntiling=false\nlayout='scrolling'\ngaps_outer=0\ngaps_inner=512\nborder_width=64",
        "[workspaces]\nmode='per-monitor'",
        "[monitors]\nprimary='connector:DP-1'\nresolution='1920x1080'\nrefresh_rate=144\nscale=1."
        "25\nrotation=270\nposition=[-1920,0]",
        "[monitors]\nprimary='identity:serial'\nresolution='auto'\nrefresh_rate='auto'\nposition='"
        "auto'",
        "[dwindle]\ninsertion='largest'\nsplit_ratio=0.95",
        "[scrolling]\ndefault_column_width=4",
        "[input.mouse]\nprofile='flat'\nsensitivity=-1",
        "[idle]\ndisplay_off_after_minutes=0",
        "[render]\ndirect_scanout=false\nadaptive_sync='always'\nallow_tearing=true\nfullscreen_"
        "aspect='stretch'",
        "[render]\nadaptive_sync='fullscreen'",
        "[night_light]\nenabled=true\ntemperature_kelvin=1000",
    };
    for (auto text : valid) {
        SCOPED_TRACE(text);
        auto result = seaside::parse_config(text);
        EXPECT_TRUE(result) << (result ? "" : result.error().field + ": " + result.error().message);
    }
}

TEST_F(ConfigTest, DefaultBrowserAcceptsOnlyAnApplicationId) {
    for (const auto *value : {"firefox", "firefox.desktop", "org.mozilla.Firefox.desktop",
                              "vendor-app_browser.desktop"}) {
        SCOPED_TRACE(value);
        const auto parsed =
            seaside::parse_config(std::string("[applications]\ndefault_browser='") + value + "'");
        ASSERT_TRUE(parsed);
        EXPECT_EQ(parsed->applications.default_browser, value);
    }
    for (const auto *value : {"''", "'chromium'", "'/usr/bin/firefox'", "'a/b.desktop'",
                              "'firefox %u'", "'a.desktop;b.desktop'", "'.desktop'", "false"}) {
        SCOPED_TRACE(value);
        const auto parsed =
            seaside::parse_config(std::string("[applications]\ndefault_browser=") + value);
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().field, "applications.default_browser");
    }
}

TEST_F(ConfigTest, OpenWithDefaultsToFirefoxForDocumentsAndIsCompleteWhenPresent) {
    using OpenWith = decltype(seaside::Config::Applications::open_with);
    const OpenWith defaults{{"application/json", "firefox"},
                            {"application/pdf", "firefox"},
                            {"application/xml", "firefox"},
                            {"image/svg+xml", "firefox"},
                            {"text/xml", "firefox"}};
    const auto open_with = [](std::string_view text) {
        return seaside::parse_config(text).value().applications.open_with;
    };
    EXPECT_EQ(open_with(""), defaults);
    EXPECT_EQ(open_with("[applications]\ndefault_browser='chromium.desktop'"), defaults);
    EXPECT_EQ(open_with(seaside::default_template()), defaults);
    EXPECT_EQ(open_with("[applications.open_with]"), OpenWith{});
    EXPECT_EQ(open_with("[applications.open_with]\n'application/pdf'='org.pwmt.zathura.desktop'\n"
                        "'text/html'='firefox'\n'x-scheme-handler/mailto'='mail.desktop'"),
              (OpenWith{{"application/pdf", "org.pwmt.zathura.desktop"},
                        {"text/html", "firefox"},
                        {"x-scheme-handler/mailto", "mail.desktop"}}));
}

TEST_F(ConfigTest, OpenWithRejectsInvalidTypesAndApplications) {
    for (const auto *type :
         {"pdf", "application/", "/pdf", "image/*", "a/b/c", "text/html;charset=utf-8",
          "text/plain ", "-a/b", "x-scheme-handler/http", "x-scheme-handler/https"}) {
        SCOPED_TRACE(type);
        const auto parsed = seaside::parse_config(std::string("[applications.open_with]\n'") +
                                                  type + "'='firefox'");
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().field, std::string("applications.open_with.") + type);
        EXPECT_EQ(parsed.error().line, 2U);
    }
    for (const auto *value : {"''", "'zathura'", "'/usr/bin/zathura'", "'zathura.desktop %f'",
                              "'a.desktop;b.desktop'", "false", "['firefox']"}) {
        SCOPED_TRACE(value);
        const auto parsed = seaside::parse_config(
            std::string("[applications.open_with]\n'application/pdf'=") + value);
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().field, "applications.open_with.application/pdf");
    }
    std::string many = "[applications.open_with]\n";
    for (int i = 0; i < 256; ++i)
        many += "'application/x-" + std::to_string(i) + "'='firefox'\n";
    EXPECT_TRUE(seaside::parse_config(many));
    const auto excess = seaside::parse_config(many + "'application/pdf'='firefox'");
    ASSERT_FALSE(excess);
    EXPECT_EQ(excess.error().field, "applications.open_with");
    const auto scalar = seaside::parse_config("[applications]\nopen_with='firefox'");
    ASSERT_FALSE(scalar);
    EXPECT_EQ(scalar.error().field, "applications.open_with");
}

TEST_F(ConfigTest, NondefaultValuesPopulateEveryTypedConfigurationField) {
    auto parsed = seaside::parse_config(R"(
[autostart]
commands=['foot','echo hello']
[wallpaper]
path='/tmp/壁紙.webp'
[window]
tiling=false
titlebars=false
allow_edge_drag=true
float_fixed_size=false
layout='scrolling'
gaps_outer=21
gaps_inner=22
border_width=23
corner_radius=14
active_border_color='#00d0Ef'
inactive_border_color='#123456'
[appearance]
color_scheme='light'
[audio]
default_output='alsa_output.usb-Example'
default_input='alsa_input.usb-Example'
[power]
profile='performance'
[workspaces]
mode='per-monitor'
[monitors]
primary='identity:serial'
resolution='2560x1440'
refresh_rate=59.94
scale=1.25
rotation=270
position=[-2560,100]
[dwindle]
insertion='largest'
split_ratio=0.25
[scrolling]
default_column_width=0.75
[input.mouse]
profile='flat'
sensitivity=-0.7
scroll_direction='inverse'
auto_center_on_lock=true
[idle]
display_off_after_minutes=42
app_inhibitors=false
media_keeps_awake=false
games_keep_awake=false
game_app_ids=['steam_app_*', 'Deadlock*']
gamepad_activity=false
[render]
direct_scanout=false
adaptive_sync='always'
allow_tearing=false
fullscreen_aspect='stretch'
overlays_over_fullscreen=true
[render.blur]
enabled=true
strength=0.75
passes=4
[animations]
enabled=true
speed=2.5
duration_ms=120
window_ms=90
layout_ms=0
workspace_ms=300
curve='ease-out-expo'
workspace='slide-vertical'
[night_light]
enabled=true
temperature_kelvin=6000
[keybinds]
'Super+Q'='close_window'
)");
    ASSERT_TRUE(parsed);
    const auto &c = *parsed;
    EXPECT_EQ(c.autostart.commands, (std::vector<std::string>{"foot", "echo hello"}));
    EXPECT_EQ(c.wallpaper.path, "/tmp/壁紙.webp");
    EXPECT_FALSE(c.window.tiling);
    EXPECT_FALSE(c.window.titlebars);
    EXPECT_TRUE(c.window.allow_edge_drag);
    EXPECT_FALSE(c.window.float_fixed_size);
    EXPECT_EQ(c.window.layout, seaside::Layout::scrolling);
    EXPECT_EQ(c.window.gaps_outer, 21);
    EXPECT_EQ(c.window.gaps_inner, 22);
    EXPECT_EQ(c.window.border_width, 23);
    EXPECT_EQ(c.window.corner_radius, 14);
    EXPECT_EQ(c.window.active_border_color, 0x00d0efU);
    EXPECT_EQ(c.window.inactive_border_color, 0x123456U);
    EXPECT_EQ(c.appearance.color_scheme, seaside::ColorScheme::light);
    EXPECT_EQ(c.audio.default_output, "alsa_output.usb-Example");
    EXPECT_EQ(c.audio.default_input, "alsa_input.usb-Example");
    EXPECT_EQ(c.power.profile, seaside::PowerProfile::performance);
    ASSERT_TRUE(c.monitors.primary);
    EXPECT_EQ(c.monitors.primary->kind, seaside::SelectorKind::identity);
    EXPECT_EQ(c.monitors.primary->value, "serial");
    EXPECT_EQ(c.monitors.defaults.resolution, (seaside::Resolution{2560, 1440}));
    EXPECT_EQ(c.monitors.defaults.refresh_rate, 59.94);
    EXPECT_EQ(c.monitors.defaults.scale, 1.25);
    EXPECT_EQ(c.monitors.defaults.rotation, 270);
    EXPECT_EQ(c.monitors.defaults.position, (seaside::Position{-2560, 100}));
    EXPECT_EQ(c.dwindle.insertion, seaside::Insertion::largest);
    EXPECT_EQ(c.dwindle.split_ratio, 0.25);
    EXPECT_EQ(c.scrolling.default_column_width, 0.75);
    EXPECT_EQ(c.input.mouse.profile, "flat");
    EXPECT_EQ(c.input.mouse.sensitivity, -0.7);
    EXPECT_EQ(c.input.mouse.scroll_direction, seaside::ScrollDirection::inverse);
    EXPECT_TRUE(c.input.mouse.auto_center_on_lock);
    EXPECT_EQ(c.idle.display_off_after_minutes, 42);
    EXPECT_FALSE(c.idle.app_inhibitors);
    EXPECT_FALSE(c.idle.media_keeps_awake);
    EXPECT_FALSE(c.idle.games_keep_awake);
    EXPECT_EQ(c.idle.game_app_ids, (std::vector<std::string>{"steam_app_*", "Deadlock*"}));
    EXPECT_FALSE(c.idle.gamepad_activity);
    EXPECT_FALSE(c.render.direct_scanout);
    EXPECT_EQ(c.render.adaptive_sync, seaside::AdaptiveSync::always);
    EXPECT_EQ(c.render.tearing, seaside::TearingMode::off);
    EXPECT_EQ(c.render.fullscreen_aspect, seaside::FullscreenAspect::stretch);
    EXPECT_TRUE(c.render.overlays_over_fullscreen);
    EXPECT_TRUE(c.render.blur.enabled);
    EXPECT_EQ(c.render.blur.strength, 0.75);
    EXPECT_EQ(c.render.blur.passes, 4);
    EXPECT_TRUE(c.animations.enabled);
    EXPECT_EQ(c.animations.speed, 2.5);
    EXPECT_EQ(c.animations.duration_ms, 120U);
    EXPECT_EQ(c.animations.window_ms, 90U);
    EXPECT_EQ(c.animations.layout_ms, 0U);
    EXPECT_EQ(c.animations.workspace_ms, 300U);
    EXPECT_EQ(c.animations.curve, seaside::AnimationCurve::ease_out_expo);
    EXPECT_EQ(c.animations.workspace, seaside::WorkspaceAnimation::slide_vertical);
    EXPECT_TRUE(c.night_light.enabled);
    EXPECT_EQ(c.night_light.temperature_kelvin, 6000);
    ASSERT_EQ(c.keybinds.size(), 1U);
    EXPECT_EQ(c.keybinds.begin()->second.kind, seaside::ActionKind::close_window);
    EXPECT_EQ(c.keybinds.begin()->first, seaside::parse_chord("Super+Q").value());
    EXPECT_EQ(
        seaside::parse_config("[render]\nadaptive_sync='fullscreen'").value().render.adaptive_sync,
        seaside::AdaptiveSync::fullscreen);
}

TEST_F(ConfigTest, AnimationsAreOffAndFastByDefault) {
    const auto defaults = seaside::default_config().animations;
    EXPECT_FALSE(defaults.enabled);
    EXPECT_EQ(defaults.speed, 1.0);
    EXPECT_EQ(defaults.duration_ms, 180U);
    EXPECT_FALSE(defaults.window_ms || defaults.layout_ms || defaults.workspace_ms);
    EXPECT_EQ(defaults.curve, seaside::AnimationCurve::ease_out_cubic);
    EXPECT_EQ(defaults.workspace, seaside::WorkspaceAnimation::slide);
    const auto parsed = seaside::parse_config("[animations]\nenabled=true\nworkspace='fade'");
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->animations.enabled);
    EXPECT_EQ(parsed->animations.duration_ms, 180U);
    EXPECT_EQ(parsed->animations.workspace, seaside::WorkspaceAnimation::fade);
}

TEST_F(ConfigTest, EveryTableRejectsUnknownFields) {
    for (auto table : {"autostart", "wallpaper", "window", "appearance", "audio", "power",
                       "workspaces", "monitors", "dwindle", "scrolling", "input", "input.mouse",
                       "idle", "render", "render.blur", "animations", "night_light"}) {
        const std::string text = "[" + std::string(table) + "]\nunknown_setting=1";
        SCOPED_TRACE(text);
        auto parsed = seaside::parse_config(text);
        ASSERT_FALSE(parsed);
        EXPECT_EQ(parsed.error().field, std::string(table) + ".unknown_setting");
    }
}

TEST_F(ConfigTest, NumericEndpointsAndAdjacentValuesAreChecked) {
    struct Range {
        const char *table;
        const char *key;
        const char *minimum;
        const char *maximum;
        const char *below;
        const char *above;
    };
    const std::array ranges{
        Range{"window", "gaps_outer", "0", "512", "-1", "513"},
        Range{"window", "gaps_inner", "0", "512", "-1", "513"},
        Range{"window", "border_width", "0", "64", "-1", "65"},
        Range{"idle", "display_off_after_minutes", "0", "1440", "-1", "1441"},
        Range{"night_light", "temperature_kelvin", "1000", "10000", "999", "10001"},
        Range{"monitors", "scale", "0.5", "4.0", "0.49999", "4.00001"},
        Range{"dwindle", "split_ratio", "0.05", "0.95", "0.04999", "0.95001"},
        Range{"scrolling", "default_column_width", "0.10", "4.0", "0.09999", "4.00001"},
        Range{"input.mouse", "sensitivity", "-1.0", "1.0", "-1.00001", "1.00001"},
    };
    for (const auto &range : ranges) {
        for (auto number : {range.minimum, range.maximum, range.below, range.above}) {
            std::string text = "[" + std::string(range.table) + "]\n" + range.key + "=" + number;
            SCOPED_TRACE(text);
            EXPECT_EQ(seaside::parse_config(text).has_value(),
                      number == range.minimum || number == range.maximum);
        }
    }
    for (auto rotation : {0, 90, 180, 270}) {
        SCOPED_TRACE(rotation);
        EXPECT_TRUE(seaside::parse_config("[monitors]\nrotation=" + std::to_string(rotation)));
    }
    for (auto rotation : {-1, 1, 89, 91, 271, 360}) {
        SCOPED_TRACE(rotation);
        EXPECT_FALSE(seaside::parse_config("[monitors]\nrotation=" + std::to_string(rotation)));
    }
}

TEST_F(ConfigTest, WrongTypesUnknownFieldsAndInvalidEnumsAreRejected) {
    const std::array invalid{
        "window=1",
        "[input]\nmouse=[]",
        "[unknown]",
        "[input.keyboard]",
        "[window]\nnew_feature=true",
        "[autostart]\ncommands=1",
        "[autostart]\ncommands=[1]",
        "[autostart]\ncommands=['']",
        "[wallpaper]\npath=3",
        "[wallpaper]\npath='relative.png'",
        "[wallpaper]\nfit='contain'",
        "[window]\ntiling=1",
        "[window]\ntitlebars='false'",
        "[window]\nfloat_fixed_size=0",
        "[window]\ngaps_outer=true",
        "[window]\ngaps_inner=1.0",
        "[window]\nborder_width='2'",
        "[window]\ncorner_radius=-1",
        "[window]\ncorner_radius=129",
        "[window]\ncorner_radius=4.5",
        "[window]\nactive_border_color='#ffcc'",
        "[window]\ninactive_border_color='#12345z'",
        "[appearance]\ncolor_scheme='automatic'",
        "[cursor]\ntheme=''",
        "[cursor]\ntheme='../Adwaita'",
        "[cursor]\ntheme='.hidden'",
        "[cursor]\ntheme='a:b'",
        "[cursor]\ntheme=24",
        "[cursor]\nsize=7",
        "[cursor]\nsize=129",
        "[cursor]\nsize='24'",
        "[cursor]\nsize=24.0",
        "[cursor]\nshape='arrow'",
        "[audio]\ndefault_input=''",
        "[audio]\ndefault_output=180",
        "[power]\nprofile='power-saver'",
        "[window]\nlayout='master'",
        "[workspaces]\nmode='local'",
        "[monitors]\nprimary=1",
        "[monitors]\nprimary='DP-1'",
        "[monitors]\nresolution='0x1080'",
        "[monitors]\nresolution='1920X1080'",
        "[monitors]\nresolution='2147483648x1080'",
        "[monitors]\nrefresh_rate=0",
        "[monitors]\nrefresh_rate=-1",
        "[monitors]\nrefresh_rate='144'",
        "[monitors]\nscale=true",
        "[monitors]\nrotation=90.0",
        "[monitors]\nposition=[0]",
        "[monitors]\nposition=[false,0]",
        "[monitors]\nposition=[0,1.0]",
        "[monitors]\nposition=[2147483648,0]",
        "[monitors]\nposition='left'",
        "[monitors]\noutput={}",
        "[[monitors.output]]\nscale=1",
        "[[monitors.output]]\nmatch='connector:DP-1'\nprimary='auto'",
        "[[monitors.output]]\nmatch=1",
        "[dwindle]\ninsertion='random'",
        "[dwindle]\nsplit_ratio=true",
        "[scrolling]\ndefault_column_width='auto'",
        "[input.mouse]\nprofile='adaptive'",
        "[input.mouse]\nsensitivity=false",
        "[input.mouse]\nscroll_direction='up'",
        "[input.mouse]\nauto_center_on_lock='true'",
        "[render.blur]\nstrength=1.01",
        "[render.blur]\npasses=0",
        "[render.blur]\npasses=5",
        "[idle]\ndisplay_off_after_minutes=1.0",
        "[idle]\napp_inhibitors='yes'",
        "[idle]\nmedia_keeps_awake=1",
        "[idle]\ngames_keep_awake='true'",
        "[idle]\ngamepad_activity=0",
        "[idle]\ngame_app_ids='steam_app_*'",
        "[idle]\ngame_app_ids=['']",
        "[idle]\ngame_app_ids=[1]",
        "[render]\ndirect_scanout='true'",
        "[render]\nadaptive_sync=true",
        "[render]\nadaptive_sync='auto'",
        "[render]\nallow_tearing=1",
        "[render]\nfullscreen_aspect='cover'",
        "[render]\noverlays_over_fullscreen='true'",
        "[render]\nexplicit_sync=false",
        "[animations]\nenabled='true'",
        "[animations]\nspeed=0",
        "[animations]\nspeed=10.5",
        "[animations]\nduration_ms=-1",
        "[animations]\nduration_ms=2001",
        "[animations]\nduration_ms=180.0",
        "[animations]\nwindow_ms=2001",
        "[animations]\ncurve='bounce'",
        "[animations]\nworkspace='zoom'",
        "[night_light]\nenabled=0",
        "[night_light]\ntemperature_kelvin=4500.0",
        "keybinds=[]",
    };
    for (auto text : invalid) {
        SCOPED_TRACE(text);
        EXPECT_FALSE(seaside::parse_config(text));
    }
    for (auto field : {"monitors.scale", "monitors.refresh_rate", "dwindle.split_ratio",
                       "scrolling.default_column_width", "input.mouse.sensitivity"}) {
        for (auto number : {"nan", "+nan", "inf", "-inf"}) {
            const std::string input = std::string(field) + "=" + number;
            SCOPED_TRACE(input);
            EXPECT_FALSE(seaside::parse_config(input));
        }
    }
}

TEST_F(ConfigTest, BindingTablesReplaceInsteadOfMergeAndRejectNormalizedDuplicates) {
    auto empty = seaside::parse_config("[keybinds]");
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->keybinds.empty());
    auto single = seaside::parse_config("[keybinds]\n'Super+B'='exec firefox'");
    ASSERT_TRUE(single);
    ASSERT_EQ(single->keybinds.size(), 1U);
    EXPECT_EQ(single->keybinds.begin()->first, seaside::parse_chord("Super+B").value());
    EXPECT_EQ(single->keybinds.begin()->second.kind, seaside::ActionKind::exec);
    EXPECT_EQ(single->keybinds.begin()->second.text, "firefox");
    EXPECT_FALSE(single->keybinds.contains(seaside::parse_chord("Super+Return").value()));
    EXPECT_FALSE(
        seaside::parse_config("[keybinds]\n'Super+Ctrl+A'='exit'\n'Ctrl+Super+A'='close_window'"));
    EXPECT_FALSE(seaside::parse_config("[keybinds]\n'Prior'='exit'\n'Page_Up'='close_window'"));
    EXPECT_EQ(seaside::parse_config("[keybinds]").value().keybinds.size(), 0U);
    EXPECT_EQ(seaside::parse_config("").value().keybinds, seaside::default_bindings());
}

TEST_F(ConfigTest, NonRepresentableIntegerToFloatConversionsAreRejected) {
    for (auto field : {"monitors.scale", "monitors.refresh_rate", "dwindle.split_ratio",
                       "scrolling.default_column_width", "input.mouse.sensitivity"}) {
        for (auto integer : {"9007199254740993", "9223372036854775807", "-9223372036854775808"}) {
            const std::string text = std::string(field) + "=" + integer;
            SCOPED_TRACE(text);
            EXPECT_FALSE(seaside::parse_config(text));
        }
    }
    for (auto field : {"scale", "refresh_rate"}) {
        SCOPED_TRACE(field);
        EXPECT_FALSE(seaside::parse_config("[[monitors.output]]\nmatch='connector:DP-1'\n" +
                                           std::string(field) + "=9007199254740993"));
    }
}

TEST_F(ConfigTest, RetiredWorkspaceBindingsLeaveOtherSettingsUsable) {
    const auto parsed = seaside::parse_config(R"(
[workspaces]
mode = "per-monitor"
[window]
allow_edge_drag = true
[keybinds]
"Super+A" = "transfer_workspace identity:Room display"
"Super+B" = "workspace 11"
"Super+C" = "move_to_workspace 19"
"Super+D" = "workspace 10"
)");
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->window.allow_edge_drag);
    ASSERT_EQ(parsed->keybinds.size(), 1U);
    EXPECT_EQ(parsed->keybinds.begin()->second.argument, 10);
}

// Shortcuts newer than the stock-table migrations.
constexpr std::array newer_chords{"Super+comma",        "Super+period",    "Super+Shift+comma",
                                  "Super+Shift+period", "Super+Ctrl+Left", "Super+Ctrl+Right",
                                  "Super+Ctrl+Up",      "Super+Ctrl+Down"};

TEST_F(ConfigTest, AddsDirectionalMovesToAnOldStockMap) {
    auto old = seaside::default_bindings();
    const auto scratchpad = seaside::parse_chord("Super+grave").value();
    old.erase(scratchpad);
    for (const auto *direction : {"Left", "Right", "Up", "Down"}) {
        old.erase(seaside::parse_chord(std::string("Super+Shift+") + direction).value());
    }
    old.erase(seaside::parse_chord("Super+S").value());
    old.erase(seaside::parse_chord("Super+Shift+S").value());
    old.erase(seaside::parse_chord("Super+V").value());
    for (const auto *newer : newer_chords) {
        old.erase(seaside::parse_chord(newer).value());
    }
    std::string text = "[keybinds]\n";
    for (const auto &[chord, action] : old) {
        text += '"' + seaside::format_chord(chord) + "\" = \"" + seaside::format_action(action) +
                "\"\n";
    }
    text += std::string(seaside::legacy_bindings_comment) + '\n';
    text += seaside::legacy_move_binding_example;
    const auto migrated = seaside::parse_config(text);
    ASSERT_TRUE(migrated);
    EXPECT_EQ(migrated->keybinds.size(), old.size() + 5);
    EXPECT_EQ(migrated->keybinds.at(scratchpad).kind, seaside::ActionKind::toggle_scratchpad);
    EXPECT_FALSE(migrated->keybinds.contains(seaside::parse_chord("Super+S").value()));
    EXPECT_TRUE(migrated->keybinds.contains(seaside::parse_chord("Super+Shift+Up").value()));
}

TEST_F(ConfigTest, MigratesGeneratedStockAndHonorsScratchpadBindingEdits) {
    const auto chord = seaside::parse_chord("Super+grave").value();
    const std::string line = "\"Super+grave\" = \"toggle_scratchpad\"\n";
    std::string removed(seaside::default_template());
    ASSERT_NE(removed.find(line), std::string::npos);
    removed.erase(removed.find(line), line.size());
    const auto fresh_edit = seaside::parse_config(removed);
    ASSERT_TRUE(fresh_edit);
    EXPECT_FALSE(fresh_edit->keybinds.contains(chord));

    // Tables this old have no clipboard history shortcut, and do not get one.
    const std::string clipboard = "\"Super+V\" = \"exec seaside-clipboard pick\"\n";
    auto expected = seaside::default_bindings();
    expected.erase(seaside::parse_chord("Super+V").value());
    auto old_stock = removed;
    ASSERT_NE(old_stock.find(clipboard), std::string::npos);
    old_stock.erase(old_stock.find(clipboard), clipboard.size());
    // Nor the monitor and resize shortcuts.
    for (const auto *newer : newer_chords) {
        expected.erase(seaside::parse_chord(newer).value());
        const auto key = '"' + std::string(newer) + "\" = ";
        const auto start = old_stock.find(key);
        ASSERT_NE(start, std::string::npos);
        old_stock.erase(start, old_stock.find('\n', start) + 1 - start);
    }
    old_stock.replace(old_stock.find(seaside::bindings_comment), seaside::bindings_comment.size(),
                      seaside::legacy_bindings_comment);
    const auto migrated = seaside::parse_config(old_stock);
    ASSERT_TRUE(migrated);
    EXPECT_EQ(migrated->keybinds, expected);

    auto customized = old_stock;
    const std::string existing = "\"Super+Q\" = \"close_window\"";
    ASSERT_NE(customized.find(existing), std::string::npos);
    customized.replace(customized.find(existing), existing.size(), "\"Super+Q\" = \"exit\"");
    const auto custom_map = seaside::parse_config(customized);
    ASSERT_TRUE(custom_map);
    EXPECT_FALSE(custom_map->keybinds.contains(chord));

    const auto rebound =
        seaside::parse_config(removed + "\n\"Super+grave\" = \"move_to_scratchpad\"\n");
    ASSERT_TRUE(rebound);
    EXPECT_EQ(rebound->keybinds.at(chord).kind, seaside::ActionKind::move_to_scratchpad);
}

TEST_F(ConfigTest, MonitorOverridesDistinguishInheritanceFromExplicitAuto) {
    auto result = seaside::parse_config(
        "[monitors]\nresolution='1920x1080'\nrefresh_rate=144\nposition=[3,4]\nscale=1.5\nrotation="
        "90\n[[monitors.output]]\nmatch='connector:DP-1'\n[[monitors.output]]\nmatch='connector:DP-"
        "2'\nresolution='auto'\nrefresh_rate='auto'\nposition='auto'\nscale=2\nrotation=180");
    ASSERT_TRUE(result);
    ASSERT_EQ(result->monitors.output.size(), 2U);
    auto inherited =
        seaside::effective_monitor_settings(result->monitors.defaults, result->monitors.output[0]);
    EXPECT_EQ(inherited, result->monitors.defaults);
    auto automatic =
        seaside::effective_monitor_settings(result->monitors.defaults, result->monitors.output[1]);
    EXPECT_FALSE(automatic.resolution);
    EXPECT_FALSE(automatic.refresh_rate);
    EXPECT_FALSE(automatic.position);
    EXPECT_EQ(automatic.scale, 2);
    EXPECT_EQ(automatic.rotation, 180);
    EXPECT_TRUE(seaside::validate_monitor_matches(*result, {}));
}

TEST_F(ConfigTest, MonitorOrderRequiresUniqueSelectors) {
    const auto parsed =
        seaside::parse_config("[monitors]\nleft_to_right=['identity:panel-id','connector:DP-1']");
    ASSERT_TRUE(parsed);
    ASSERT_TRUE(parsed->monitors.left_to_right);
    EXPECT_EQ(*parsed->monitors.left_to_right,
              (std::vector<seaside::OutputSelector>{{seaside::SelectorKind::identity, "panel-id"},
                                                    {seaside::SelectorKind::connector, "DP-1"}}));
    const auto empty = seaside::parse_config("[monitors]\nleft_to_right=[]");
    ASSERT_TRUE(empty);
    ASSERT_TRUE(empty->monitors.left_to_right);
    EXPECT_TRUE(empty->monitors.left_to_right->empty());
    for (const auto *value : {"'connector:DP-1'", "['auto']", "['connector:']", "[1]",
                              "['connector:DP-1','connector:DP-1']"}) {
        SCOPED_TRACE(value);
        const auto rejected =
            seaside::parse_config(std::string("[monitors]\nleft_to_right=") + value);
        ASSERT_FALSE(rejected);
        EXPECT_EQ(rejected.error().field, "monitors.left_to_right");
    }
}

TEST_F(ConfigTest, ConnectedIdentityAmbiguityAndAliasedDuplicatesAreRejected) {
    auto duplicate = seaside::parse_config("[[monitors.output]]\nmatch='connector:DP-1'\n[["
                                           "monitors.output]]\nmatch='identity:serial'");
    ASSERT_TRUE(duplicate);
    EXPECT_TRUE(seaside::validate_monitor_matches(*duplicate, {}));
    EXPECT_FALSE(seaside::validate_monitor_matches(*duplicate, {{"serial", "DP-1"}}));
    auto ambiguous = seaside::parse_config("[monitors]\nprimary='identity:same'");
    ASSERT_TRUE(ambiguous);
    EXPECT_FALSE(
        seaside::validate_monitor_matches(*ambiguous, {{"same", "DP-1"}, {"same", "DP-2"}}));
    auto override = seaside::parse_config("[[monitors.output]]\nmatch='identity:same'");
    ASSERT_TRUE(override);
    EXPECT_FALSE(
        seaside::validate_monitor_matches(*override, {{"same", "DP-1"}, {"same", "DP-2"}}));
}

TEST_F(ConfigTest, OverrideFieldTypesRangesAndExplicitZeroValuesAreValidated) {
    const std::string prefix = "[[monitors.output]]\nmatch='connector:DP-1'\n";
    for (auto invalid : {"resolution=1", "resolution='0x1'", "refresh_rate=0", "refresh_rate=nan",
                         "refresh_rate='144'", "scale=0.49", "scale=4.01", "scale=true",
                         "rotation=1", "rotation=false", "position=[0]", "position=[0.0,0]",
                         "position=[-2147483649,0]", "position='left'"}) {
        SCOPED_TRACE(invalid);
        EXPECT_FALSE(seaside::parse_config(prefix + invalid));
    }
    auto zero = seaside::parse_config("[monitors]\nrotation=90\nposition=[100,200]\n" + prefix +
                                      "rotation=0\nposition=[0,0]\nscale=0.5");
    ASSERT_TRUE(zero);
    ASSERT_EQ(zero->monitors.output.size(), 1U);
    auto effective =
        seaside::effective_monitor_settings(zero->monitors.defaults, zero->monitors.output.front());
    EXPECT_EQ(effective.rotation, 0);
    EXPECT_EQ(effective.scale, 0.5);
    EXPECT_EQ(effective.position, (seaside::Position{0, 0}));
    EXPECT_FALSE(seaside::parse_config("[monitors]\noutput=['not a table']"));
}

TEST_F(ConfigTest, FileAndStringByteLimitsAreExact) {
    std::string exact(seaside::max_config_bytes, ' ');
    EXPECT_TRUE(seaside::parse_config(exact));
    exact += ' ';
    EXPECT_FALSE(seaside::parse_config(exact));
    auto command = [](std::size_t length) {
        return "[autostart]\ncommands=['" + std::string(length, 'x') + "']";
    };
    EXPECT_TRUE(seaside::parse_config(command(4096)));
    EXPECT_FALSE(seaside::parse_config(command(4097)));
    std::string array = "[autostart]\ncommands=[";
    for (unsigned i = 0; i < 128; ++i)
        array += "'x',";
    EXPECT_TRUE(seaside::parse_config(array + "]"));
    EXPECT_FALSE(seaside::parse_config(array + "'x']"));
    EXPECT_TRUE(seaside::parse_config("[wallpaper]\npath='/" + std::string(4095, 'x') + "'"));
    EXPECT_FALSE(seaside::parse_config("[wallpaper]\npath='/" + std::string(4096, 'x') + "'"));
}

TEST_F(ConfigTest, NestedParserFailuresRetainSourceAndFieldDiagnostics) {
    struct Case {
        std::string_view text;
        std::string_view field;
    };
    const std::array cases{
        Case{"# source marker\n[[monitors.output]]\nmatch='invalid:DP-1'", "monitors.output.match"},
        Case{"# source marker\n[keybinds]\n'A'=7", "keybinds"},
        Case{"# source marker\n[keybinds]\n'Fn+F12'='exit'", "keybinds"},
        Case{"# source marker\n[keybinds]\n'A'='unknown_action'", "keybinds"},
    };
    for (const auto &[text, field] : cases) {
        SCOPED_TRACE(text);
        auto result = seaside::parse_config(text, "nested-errors.toml");
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().path, "nested-errors.toml");
        EXPECT_EQ(result.error().field, field);
        EXPECT_EQ(result.error().line, 3U);
        EXPECT_GT(result.error().column, 0U);
        EXPECT_FALSE(result.error().message.empty());
    }
}

TEST_F(ConfigTest, MalformedUtf8NulAndUnreleasedSyntaxFailWithBoundedDiagnostics) {
    const std::array invalid{
        std::string("[window"),
        std::string("window.tiling=true\nwindow.tiling=false"),
        std::string("[wallpaper]\npath=\"/bad\\u0000.png\""),
        std::string("[autostart]\ncommands=[\"bad\\u0000command\"]"),
        std::string("[wallpaper]\npath=\"/\xff.png\""),
        std::string("window.layout=\"\\e\""),
    };
    for (const auto &text : invalid) {
        auto result = seaside::parse_config(text, "custom.toml");
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().path, "custom.toml");
        EXPECT_GT(result.error().line, 0U);
        EXPECT_LE(result.error().field.size(), 256U);
        EXPECT_LE(result.error().message.size(), 512U);
    }
    auto field = seaside::parse_config("[window]\ngaps_outer=true", "custom.toml");
    ASSERT_FALSE(field);
    EXPECT_EQ(field.error().field, "window.gaps_outer");
    EXPECT_EQ(field.error().line, 2U);
    auto huge = seaside::parse_config(std::string(10000, 'x') + "=1", std::string(5000, 'p'));
    ASSERT_FALSE(huge);
    EXPECT_LE(huge.error().path.size(), 4096U);
    EXPECT_LE(huge.error().field.size(), 256U);
    std::string unicode;
    for (unsigned i = 0; i < 2000; ++i)
        unicode += "字";
    auto unicode_error = seaside::parse_config("'" + unicode + "'=1", unicode);
    ASSERT_FALSE(unicode_error);
    EXPECT_EQ(unicode_error.error().field.size() % 3, 0U);
    EXPECT_EQ(unicode_error.error().path.size() % 3, 0U);
}

TEST_F(ConfigTest, NestedValuesAndDottedTablesAreBoundedWithoutInspectingStrings) {
    EXPECT_FALSE(seaside::parse_config("x=" + std::string(10000, '[') + std::string(10000, ']')));
    std::string path = "[";
    for (unsigned i = 0; i < 100000; ++i)
        path += "a.";
    EXPECT_FALSE(seaside::parse_config(path + "a]"));
    EXPECT_FALSE(seaside::parse_config("autostart.commands=['''x'''' ]\n" + path + "a]"));
    EXPECT_FALSE(seaside::parse_config("autostart.commands=[\"\"\"x\"\"\"\"\" ]\n" + path + "a]"));
    EXPECT_FALSE(seaside::parse_config("x={" + path.substr(1) + "a=1}"));
    std::string compound = "x=";
    for (unsigned level = 0; level < 100; ++level) {
        compound += "{a.a.a.a.a.a.a.a=[\n";
    }
    compound += "1";
    for (unsigned level = 0; level < 100; ++level)
        compound += "]}";
    EXPECT_FALSE(seaside::parse_config(compound));
    EXPECT_TRUE(seaside::parse_config("# " + std::string(10000, '.') + "\n[wallpaper]\npath='/" +
                                      std::string(1000, '.') + "'"));
    EXPECT_TRUE(seaside::parse_config("[autostart]\ncommands=['''echo\n" + std::string(1000, '.') +
                                      "''']"));
}

TEST_F(ConfigTest, SeededMalformedCorpusNeverProducesUnboundedDiagnostics) {
    constexpr unsigned seed = 0x5EA512;
    RecordProperty("seed", std::to_string(seed));
    SCOPED_TRACE(seed);
    std::mt19937 random(seed);
    for (unsigned trial = 0; trial < 300; ++trial) {
        std::string input;
        for (unsigned i = 0, length = random() % 512; i < length; ++i)
            input += static_cast<char>(random() & 0xffU);
        std::string hex;
        constexpr char digits[] = "0123456789abcdef";
        for (unsigned char byte : input) {
            hex += digits[byte >> 4U];
            hex += digits[byte & 0xfU];
        }
        SCOPED_TRACE("trial=" + std::to_string(trial) + " input_hex=" + hex);
        auto result = seaside::parse_config(input, "seeded.toml");
        if (!result) {
            EXPECT_LE(result.error().message.size(), 512U) << "seed=" << seed << " trial=" << trial;
            EXPECT_LE(result.error().field.size(), 256U);
        }
    }
}
} // namespace
