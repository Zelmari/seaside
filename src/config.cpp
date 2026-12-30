#include "config.hpp"
#include "cursor_art.hpp"
#include "palette.hpp"
#include "state.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <set>
#include <toml++/toml.hpp>

#if TOML_ENABLE_UNRELEASED_FEATURES
#error "Seaside configuration requires strict released TOML 1.0 syntax"
#endif

namespace seaside {
namespace {

std::string bounded(std::string_view text, std::size_t size) {
    auto end = std::min(size, text.size());
    // Diagnostics will later cross UTF-8 JSON/text boundaries. Do not truncate
    // a valid source path/key in the middle of a multibyte code point.
    while (end && end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U)
        --end;
    return std::string(text.substr(0, end));
}

bool retired_workspace_binding(std::string_view text, Chord chord) {
    if (chord.kind != ChordKind::keyboard || text.find('\0') != text.npos)
        return false;
    constexpr std::string_view whitespace = " \t\r\n";
    const auto begin = text.find_first_not_of(whitespace);
    if (begin == text.npos)
        return false;
    text.remove_prefix(begin);
    const auto separator = text.find_first_of(whitespace);
    if (separator == text.npos)
        return false;
    const auto command = text.substr(0, separator);
    const auto argument = text.find_first_not_of(whitespace, separator);
    if (argument == text.npos)
        return false;
    text.remove_prefix(argument);
    if (command == "transfer_workspace")
        return parse_output_selector(text).has_value();
    if (command != "workspace" && command != "move_to_workspace")
        return false;
    text = text.substr(0, text.find_last_not_of(whitespace) + 1);
    WorkspaceId id = 0;
    const auto [end, error] = std::from_chars(text.begin(), text.end(), id);
    return error == std::errc{} && end == text.end() && id > workspace_count &&
           id <= std::numeric_limits<std::int32_t>::max();
}

bool upgrade_stock_bindings(std::string_view text, BindingMap &bindings) {
    const bool upgrade_directions = text.contains(legacy_move_binding_example);
    const bool upgrade_scratchpad =
        text.contains(legacy_bindings_comment) && !text.contains(bindings_comment);
    const bool upgrade_playback = !text.contains(playback_bindings_comment) &&
                                  (upgrade_scratchpad || text.contains(bindings_comment));
    if ((!upgrade_directions && !upgrade_scratchpad && !upgrade_playback) || bindings.empty())
        return false;

    auto stock = legacy_default_bindings();
    const auto scratchpad = parse_chord("Super+grave").value();
    auto legacy_stock = stock;
    if (upgrade_scratchpad)
        legacy_stock.erase(scratchpad);
    if (upgrade_directions) {
        for (const auto *key : {"Left", "Right", "Up", "Down"})
            legacy_stock.erase(parse_chord(std::string("Super+Shift+") + key).value());
    }
    bool migrate_playback = upgrade_playback && legacy_stock == bindings;
    if (upgrade_playback && upgrade_scratchpad && !migrate_playback) {
        // Before screenshot shortcuts, both chords were absent from the template.
        legacy_stock.erase(parse_chord("Super+S").value());
        legacy_stock.erase(parse_chord("Super+Shift+S").value());
        migrate_playback = legacy_stock == bindings;
    }
    // Earlier migrations can still match stock maps that already contain
    // explicit playback defaults.
    for (const auto &[chord, action] : playback_bindings()) {
        if (const auto found = bindings.find(chord);
            found != bindings.end() && found->second == action)
            stock.emplace(chord, action);
    }
    BindingMap added;
    added.insert(stock.extract(scratchpad));
    if (upgrade_directions) {
        auto old = stock;
        BindingMap directional;
        for (const auto *key : {"Left", "Right", "Up", "Down"}) {
            auto chord = parse_chord(std::string("Super+Shift+") + key).value();
            directional.insert(old.extract(chord));
        }
        for (const auto *key : {"Super+S", "Super+Shift+S"}) {
            const auto chord = parse_chord(key).value();
            if (!bindings.contains(chord)) {
                old.erase(chord);
            }
        }
        if (bindings.contains(scratchpad)) {
            old.insert(*added.begin());
        }
        if (old == bindings) {
            bindings.merge(directional);
            if (upgrade_scratchpad) {
                bindings.merge(added);
            }
        }
    }
    if (upgrade_scratchpad && stock == bindings) {
        bindings.merge(added);
    }
    if (migrate_playback)
        bindings.insert(playback_bindings().begin(), playback_bindings().end());
    return migrate_playback;
}

// Accepts the type and subtype names that RFC 6838 allows.
bool mime_type(std::string_view text) {
    constexpr std::string_view first =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    const auto name = [&](std::string_view part) {
        return !part.empty() && part.size() <= 127 && first.contains(part.front()) &&
               std::ranges::all_of(part, [&](char character) {
                   return first.contains(character) ||
                          std::string_view("!#$&-^_.+").contains(character);
               });
    };
    const auto slash = text.find('/');
    return slash != text.npos && name(text.substr(0, slash)) && name(text.substr(slash + 1));
}

// toml++ bounds nested values, but not arbitrarily long dotted table paths.
// This lexical guard limits such paths before constructing a recursive DOM.
// Strings/comments are skipped; the actual TOML parser remains the authority.
bool safe_table_depth(std::string_view text) {
    enum class Quote { none, basic, literal, multi_basic, multi_literal };
    Quote quote = Quote::none;
    bool escaped = false;
    bool comment = false;
    unsigned dots = 0;
    unsigned pending_path = 0;
    unsigned depth = 0;
    std::array<unsigned, 64> nesting{};
    std::size_t level = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (comment) {
            if (c == '\n') {
                comment = false;
                dots = 0;
            }
            continue;
        }
        if (quote != Quote::none) {
            bool basic = quote == Quote::basic || quote == Quote::multi_basic;
            if (basic && escaped) {
                escaped = false;
                continue;
            }
            if (basic && c == '\\') {
                escaped = true;
                continue;
            }
            char ending = basic ? '"' : '\'';
            bool multi = quote == Quote::multi_basic || quote == Quote::multi_literal;
            if (c == ending && (!multi || text.substr(i, 3) == std::string(3, ending))) {
                if (multi) {
                    // TOML permits one/two content quotes before the closing
                    // triple. Consume the whole run so later keys stay visible.
                    while (i + 1 < text.size() && text[i + 1] == ending)
                        ++i;
                }
                quote = Quote::none;
            }
            continue;
        }
        if (c == '#') {
            comment = true;
            continue;
        }
        if (c == '"' || c == '\'') {
            bool multi = text.substr(i, 3) == std::string(3, c);
            quote = c == '"' ? (multi ? Quote::multi_basic : Quote::basic)
                             : (multi ? Quote::multi_literal : Quote::literal);
            if (multi)
                i += 2;
        } else if (c == '.') {
            if (++dots + depth > 64)
                return false;
        } else if (c == '=') {
            pending_path = dots;
            dots = 0;
        } else if (c == '[' || c == '{') {
            // Dotted fields followed by nested values multiply DOM depth even
            // when each individual path is short. Bound their combined cost.
            const auto cost = pending_path + 1;
            if (level == nesting.size() || depth + cost > 64)
                return false;
            nesting[level++] = cost;
            depth += cost;
            pending_path = dots = 0;
        } else if (c == ']' || c == '}') {
            if (level)
                depth -= nesting[--level];
            pending_path = dots = 0;
        } else if (c == ',' || c == '\n') {
            pending_path = 0;
            dots = 0;
        }
    }
    return true;
}

class Validator {
  public:
    explicit Validator(std::string_view path) : path_(bounded(path, 4096)) {}
    std::optional<Diagnostic> failure;

    void fail(const toml::node *node, std::string_view field, std::string_view message) {
        if (failure)
            return;
        Diagnostic diagnostic{path_, 0, 0, bounded(field, 256), bounded(message, 512)};
        if (node) {
            diagnostic.line = node->source().begin.line;
            diagnostic.column = node->source().begin.column;
        }
        failure = std::move(diagnostic);
    }

    const toml::table *table(const toml::table &parent, std::string_view key,
                             std::string_view field) {
        auto *node = parent.get(key);
        if (!node)
            return nullptr;
        if (!node->is_table()) {
            fail(node, field, "Expected a table");
            return nullptr;
        }
        return node->as_table();
    }

    void keys(const toml::table &table, std::initializer_list<std::string_view> allowed,
              std::string_view prefix) {
        for (const auto &[key, node] : table) {
            if (std::find(allowed.begin(), allowed.end(), key.str()) == allowed.end()) {
                auto field = std::string(prefix);
                if (!field.empty())
                    field += '.';
                field += key.str();
                fail(&node, field, "Unknown configuration key");
            }
        }
    }

    std::optional<std::string> string(const toml::node *node, std::string_view field) {
        if (!node)
            return {};
        if (!node->is_string()) {
            fail(node, field, "Expected a string");
            return {};
        }
        auto result = node->as_string()->get();
        if (result.find('\0') != std::string::npos) {
            fail(node, field, "NUL bytes are not permitted");
            return {};
        }
        return result;
    }

    void rgb_color(const toml::node *node, std::string_view field, std::uint32_t &target,
                   std::optional<std::string> *role = nullptr) {
        const auto value = string(node, field);
        if (!value)
            return;
        if (role && value->starts_with(palette_reference_prefix)) {
            const auto name = std::string_view(*value).substr(palette_reference_prefix.size());
            if (is_palette_role(name))
                *role = std::string(name);
            else
                fail(node, field, "Unknown wallpaper color; see [colors] for the names");
            return;
        }
        if (value->size() == 7 && value->front() == '#') {
            std::uint32_t color;
            const auto end = value->data() + value->size();
            const auto [parsed, error] = std::from_chars(value->data() + 1, end, color, 16);
            if (error == std::errc{} && parsed == end) {
                target = color;
                return;
            }
        }
        fail(node, field,
             role ? "Expected a quoted #RRGGBB hex color or colors:NAME"
                  : "Expected a quoted #RRGGBB hex color");
    }

    std::optional<std::string> audio_node(const toml::node *node, std::string_view field) {
        auto value = string(node, field);
        if (!value || *value == "auto")
            return {};
        if (value->empty() || value->size() > 4096) {
            fail(node, field, "Expected auto or a nonempty PipeWire node name");
            return {};
        }
        return value;
    }

    std::optional<std::string> application(const toml::node *node, std::string_view field) {
        auto value = string(node, field);
        if (!value)
            return {};
        const bool desktop_id =
            value->size() > sizeof(".desktop") - 1 && value->size() <= 255 &&
            value->front() != '.' && value->ends_with(".desktop") &&
            value->find_first_not_of(
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") == value->npos;
        if (*value == "firefox" || desktop_id)
            return value;
        fail(node, field, "Expected 'firefox' or a desktop entry ID ending in .desktop");
        return {};
    }

    void boolean(const toml::table &table, std::string_view key, std::string_view field,
                 bool &target) {
        auto *node = table.get(key);
        if (!node)
            return;
        if (!node->is_boolean()) {
            fail(node, field, "Expected a boolean");
            return;
        }
        target = node->as_boolean()->get();
    }

    void integer(const toml::table &table, std::string_view key, std::string_view field,
                 std::int32_t &target, std::int32_t minimum, std::int32_t maximum) {
        auto *node = table.get(key);
        if (!node)
            return;
        if (!node->is_integer()) {
            fail(node, field, "Expected an integer");
            return;
        }
        auto value = node->as_integer()->get();
        if (value < minimum || value > maximum) {
            fail(node, field, "Integer outside permitted range");
            return;
        }
        target = static_cast<std::int32_t>(value);
    }

    std::optional<double> number(const toml::node *node, std::string_view field, double minimum,
                                 double maximum) {
        if (!node)
            return {};
        if (!node->is_integer() && !node->is_floating_point()) {
            fail(node, field, "Expected a finite number");
            return {};
        }
        auto converted = node->value<double>();
        if (!converted) {
            fail(node, field, "Number cannot be represented safely");
            return {};
        }
        auto value = *converted;
        if (!std::isfinite(value) || value < minimum || value > maximum) {
            fail(node, field, "Number outside permitted finite range");
            return {};
        }
        return value;
    }

    template <typename Enum>
    void enumeration(const toml::table &table, std::string_view key, std::string_view field,
                     Enum &target,
                     std::initializer_list<std::pair<std::string_view, Enum>> values) {
        auto *node = table.get(key);
        auto value = string(node, field);
        if (!value)
            return;
        for (auto [name, item] : values) {
            if (*value == name) {
                target = item;
                return;
            }
        }
        fail(node, field, "Unknown enum value");
    }

    std::optional<Resolution> resolution(const toml::node *node, std::string_view field) {
        auto value = string(node, field);
        if (!value || *value == "auto")
            return {};
        auto split = value->find('x');
        Resolution result;
        bool valid = split != std::string::npos && split != 0 && split + 1 < value->size();
        if (valid) {
            auto [wend, wc] = std::from_chars(value->data(), value->data() + split, result.width);
            auto [hend, hc] = std::from_chars(value->data() + split + 1,
                                              value->data() + value->size(), result.height);
            valid = wc == std::errc{} && hc == std::errc{} && wend == value->data() + split &&
                    hend == value->data() + value->size() && result.width > 0 && result.height > 0;
        }
        if (!valid) {
            fail(node, field, "Expected auto or positive WIDTHxHEIGHT");
            return {};
        }
        return result;
    }

    std::optional<double> refresh(const toml::node *node, std::string_view field) {
        if (node && node->is_string()) {
            auto value = string(node, field);
            if (value && *value == "auto")
                return {};
            fail(node, field, "Use auto or an unquoted positive number in Hz, such as 180");
            return {};
        }
        return number(node, field, std::numeric_limits<double>::denorm_min(),
                      std::numeric_limits<double>::max());
    }

    std::optional<Position> position(const toml::node *node, std::string_view field) {
        if (!node)
            return {};
        if (node->is_string()) {
            auto value = string(node, field);
            if (value && *value == "auto")
                return {};
            fail(node, field, "Expected auto or two signed integer coordinates");
            return {};
        }
        auto *array = node->as_array();
        if (!array || array->size() != 2) {
            fail(node, field, "Expected two signed integer coordinates");
            return {};
        }
        Position result;
        std::array<std::int32_t *, 2> targets{&result.x, &result.y};
        for (std::size_t i = 0; i < 2; ++i) {
            const auto &coordinate = (*array)[i];
            if (!coordinate.is_integer()) {
                fail(&coordinate, field, "Expected integer coordinate");
                return {};
            }
            auto value = coordinate.as_integer()->get();
            if (value < std::numeric_limits<std::int32_t>::min() ||
                value > std::numeric_limits<std::int32_t>::max()) {
                fail(&coordinate, field, "Coordinate outside representable range");
                return {};
            }
            *targets[i] = static_cast<std::int32_t>(value);
        }
        return result;
    }

    std::int32_t rotation(const toml::table &table, std::string_view prefix) {
        std::int32_t value = 0;
        integer(table, "rotation", std::string(prefix) + ".rotation", value, 0, 270);
        if (value != 0 && value != 90 && value != 180 && value != 270) {
            fail(table.get("rotation"), std::string(prefix) + ".rotation",
                 "Expected 0, 90, 180 or 270");
        }
        return value;
    }

  private:
    std::string path_;
};

void parse_monitors(Validator &v, const toml::table &table, Config::Monitors &target) {
    v.keys(table,
           {"primary", "left_to_right", "resolution", "refresh_rate", "scale", "rotation",
            "position", "output"},
           "monitors");
    if (auto primary = v.string(table.get("primary"), "monitors.primary")) {
        if (*primary != "auto") {
            auto parsed = parse_output_selector(*primary);
            if (parsed)
                target.primary = std::move(*parsed);
            else
                v.fail(table.get("primary"), "monitors.primary", parsed.error().message);
        }
    }
    if (const auto *node = table.get("left_to_right")) {
        constexpr auto field = "monitors.left_to_right";
        const auto *array = node->as_array();
        if (!array) {
            v.fail(node, field, "Expected an array of output selectors");
            return;
        }
        std::set<std::string> seen;
        auto &order = target.left_to_right.emplace();
        for (const auto &item : *array) {
            auto value = v.string(&item, field);
            if (!value)
                return;
            auto selector = parse_output_selector(*value);
            if (!selector) {
                v.fail(&item, field, selector.error().message);
                return;
            }
            if (!seen.insert(std::move(*value)).second) {
                v.fail(&item, field, "Duplicate output selector");
                return;
            }
            order.push_back(std::move(*selector));
        }
    }
    target.defaults.resolution = v.resolution(table.get("resolution"), "monitors.resolution");
    target.defaults.refresh_rate = v.refresh(table.get("refresh_rate"), "monitors.refresh_rate");
    target.defaults.position = v.position(table.get("position"), "monitors.position");
    if (auto value = v.number(table.get("scale"), "monitors.scale", 0.5, 4.0))
        target.defaults.scale = *value;
    target.defaults.rotation = v.rotation(table, "monitors");
    auto *node = table.get("output");
    if (!node)
        return;
    auto *outputs = node->as_array();
    if (!outputs) {
        v.fail(node, "monitors.output", "Expected an array of output tables");
        return;
    }
    for (const auto &item : *outputs) {
        auto *entry = item.as_table();
        if (!entry) {
            v.fail(&item, "monitors.output", "Expected output table");
            return;
        }
        v.keys(*entry, {"match", "resolution", "refresh_rate", "scale", "rotation", "position"},
               "monitors.output");
        MonitorOverride output;
        auto match = v.string(entry->get("match"), "monitors.output.match");
        if (!match) {
            v.fail(&item, "monitors.output.match", "Output override requires match");
            return;
        }
        auto parsed = parse_output_selector(*match);
        if (!parsed) {
            v.fail(entry->get("match"), "monitors.output.match", parsed.error().message);
            return;
        }
        output.match = std::move(*parsed);
        if (entry->contains("resolution"))
            output.resolution.emplace(
                v.resolution(entry->get("resolution"), "monitors.output.resolution"));
        if (entry->contains("refresh_rate"))
            output.refresh_rate.emplace(
                v.refresh(entry->get("refresh_rate"), "monitors.output.refresh_rate"));
        if (entry->contains("position"))
            output.position.emplace(v.position(entry->get("position"), "monitors.output.position"));
        output.scale = v.number(entry->get("scale"), "monitors.output.scale", 0.5, 4.0);
        if (entry->contains("rotation"))
            output.rotation = v.rotation(*entry, "monitors.output");
        if (v.failure)
            return;
        target.output.push_back(std::move(output));
    }
}

// [render] tearing, or the older allow_tearing bool. When both are set,
// tearing wins; if they disagree, say so rather than fail a working config.
void tearing_mode(Validator &v, const toml::table &table, std::string_view path,
                  TearingMode &target, std::vector<Diagnostic> *warnings) {
    const auto *legacy_node = table.get("allow_tearing");
    bool legacy = true;
    v.boolean(table, "allow_tearing", "render.allow_tearing", legacy);
    if (legacy_node)
        target = legacy ? TearingMode::client : TearingMode::off;
    const auto *node = table.get("tearing");
    if (!node || v.failure)
        return;
    const auto name = v.string(node, "render.tearing");
    if (!name)
        return;
    const auto mode = parse_tearing_mode(*name);
    if (!mode) {
        v.fail(node, "render.tearing", "Expected off, client, or always");
        return;
    }
    if (legacy_node && *mode != target && warnings) {
        const auto &where = node->source().begin;
        warnings->push_back({bounded(path, 4096), where.line, where.column, "render.tearing",
                             "tearing = \"" + *name + "\" overrides allow_tearing = " +
                                 (legacy ? "true" : "false") + "; remove allow_tearing"});
    }
    target = *mode;
}

} // namespace

std::string_view tearing_mode_name(TearingMode mode) noexcept {
    switch (mode) {
    case TearingMode::off:
        return "off";
    case TearingMode::always:
        return "always";
    case TearingMode::client:
        break;
    }
    return "client";
}

std::optional<TearingMode> parse_tearing_mode(std::string_view name) noexcept {
    for (const auto mode : {TearingMode::off, TearingMode::client, TearingMode::always}) {
        if (name == tearing_mode_name(mode))
            return mode;
    }
    return std::nullopt;
}

TearingMode toggle_tearing_mode(TearingMode current, TearingMode last_on) noexcept {
    switch (current) {
    case TearingMode::client:
        return TearingMode::always;
    case TearingMode::always:
        return TearingMode::client;
    case TearingMode::off:
        break;
    }
    return last_on == TearingMode::off ? TearingMode::client : last_on;
}

bool render_needs_output_apply(const Config::Render &active,
                               const Config::Render &candidate) noexcept {
    auto ignored = candidate;
    ignored.tearing = active.tearing;
    ignored.overlays_over_fullscreen = active.overlays_over_fullscreen;
    return ignored != active;
}

bool config_needs_output_apply(const Config &active, const Config &candidate) noexcept {
    return candidate.monitors != active.monitors ||
           render_needs_output_apply(active.render, candidate.render);
}

Config default_config() {
    Config config;
    config.keybinds = default_bindings();
    // Documents a browser displays itself. Images, audio, video and plain text
    // stay with the viewers and editors people install for them.
    for (const auto *type :
         {"application/json", "application/pdf", "application/xml", "image/svg+xml", "text/xml"})
        config.applications.open_with.emplace(type, "firefox");
    return config;
}

std::string_view default_template() noexcept {
    static constexpr std::string_view text =
#include "config_template.inc"
        ;
    return text;
}

void log_config_warnings(const std::vector<Diagnostic> &warnings) noexcept {
    for (const auto &warning : warnings) {
        std::fprintf(stderr, "seaside configuration: %s:%u:%u %s %s\n", warning.path.c_str(),
                     warning.line, warning.column, warning.field.c_str(), warning.message.c_str());
    }
}

std::expected<Config, Diagnostic> parse_config(std::string_view text, std::string_view path,
                                               bool *migrated_playback,
                                               std::vector<Diagnostic> *warnings) {
    if (migrated_playback)
        *migrated_playback = false;
    std::vector<Diagnostic> found;
    if (text.size() > max_config_bytes || !safe_table_depth(text)) {
        return std::unexpected(Diagnostic{bounded(path, 4096), 0, 0, "",
                                          "Configuration exceeds size or nesting limit"});
    }
    try {
        auto parsed = toml::parse(text, bounded(path, 4096));
        Validator v(path);
        Config config = default_config();
        v.keys(parsed, {"autostart",  "wallpaper",    "colors",     "window",      "appearance",
                        "cursor",     "applications", "clipboard",  "audio",       "power",
                        "workspaces", "monitors",     "dwindle",    "scrolling",   "input",
                        "idle",       "render",       "animations", "night_light", "keybinds"},
               "");
        if (auto *table = v.table(parsed, "autostart", "autostart")) {
            v.keys(*table, {"commands"}, "autostart");
            if (auto *node = table->get("commands")) {
                auto *array = node->as_array();
                if (!array || array->size() > 128)
                    v.fail(node, "autostart.commands", "Expected at most 128 commands");
                else
                    for (const auto &item : *array) {
                        auto value = v.string(&item, "autostart.commands");
                        if (value && !value->empty() && value->size() <= 4096)
                            config.autostart.commands.push_back(std::move(*value));
                        else
                            v.fail(&item, "autostart.commands",
                                   "Expected a nonempty command of at most 4096 bytes");
                    }
            }
        }
        if (auto *table = v.table(parsed, "wallpaper", "wallpaper")) {
            v.keys(*table, {"path"}, "wallpaper");
            if (auto value = v.string(table->get("path"), "wallpaper.path")) {
                if (value->empty() || value->front() != '/' || value->size() > 4096)
                    v.fail(table->get("path"), "wallpaper.path",
                           "Expected an absolute path of at most 4096 bytes");
                else
                    config.wallpaper.path = std::move(*value);
            }
        }
        if (auto *table = v.table(parsed, "colors", "colors")) {
            v.keys(*table, {"enabled", "templates"}, "colors");
            v.boolean(*table, "enabled", "colors.enabled", config.colors.enabled);
            if (auto *node = table->get("templates")) {
                auto *array = node->as_array();
                if (!array || array->size() > 64)
                    v.fail(node, "colors.templates", "Expected at most 64 templates");
                else
                    for (const auto &item : *array) {
                        auto *entry = item.as_table();
                        if (!entry) {
                            v.fail(&item, "colors.templates",
                                   "Expected { input = \"/path\", output = \"/path\" }");
                            break;
                        }
                        v.keys(*entry, {"input", "output"}, "colors.templates");
                        Config::Colors::Template result;
                        for (auto [key, target] : {std::pair{"input", &result.input},
                                                   std::pair{"output", &result.output}}) {
                            const auto field = std::string("colors.templates.") + key;
                            auto value = v.string(entry->get(key), field);
                            if (!value || value->empty() || value->front() != '/' ||
                                value->size() > 4096)
                                v.fail(entry->get(key) ? entry->get(key) : &item, field,
                                       "Expected an absolute path of at most 4096 bytes");
                            else
                                *target = std::move(*value);
                        }
                        config.colors.templates.push_back(std::move(result));
                    }
            }
        }
        if (auto *table = v.table(parsed, "window", "window")) {
            v.keys(*table,
                   {"tiling", "titlebars", "allow_edge_drag", "float_fixed_size", "layout",
                    "gaps_outer", "gaps_inner", "border_width", "corner_radius",
                    "active_border_color", "inactive_border_color"},
                   "window");
            v.boolean(*table, "tiling", "window.tiling", config.window.tiling);
            v.boolean(*table, "titlebars", "window.titlebars", config.window.titlebars);
            v.boolean(*table, "allow_edge_drag", "window.allow_edge_drag",
                      config.window.allow_edge_drag);
            v.boolean(*table, "float_fixed_size", "window.float_fixed_size",
                      config.window.float_fixed_size);
            v.enumeration<Layout>(*table, "layout", "window.layout", config.window.layout,
                                  {{"dwindle", Layout::dwindle}, {"scrolling", Layout::scrolling}});
            v.integer(*table, "gaps_outer", "window.gaps_outer", config.window.gaps_outer, 0, 512);
            v.integer(*table, "gaps_inner", "window.gaps_inner", config.window.gaps_inner, 0, 512);
            v.integer(*table, "border_width", "window.border_width", config.window.border_width, 0,
                      64);
            v.integer(*table, "corner_radius", "window.corner_radius", config.window.corner_radius,
                      0, 128);
            v.rgb_color(table->get("active_border_color"), "window.active_border_color",
                        config.window.active_border_color, &config.window.active_border_role);
            v.rgb_color(table->get("inactive_border_color"), "window.inactive_border_color",
                        config.window.inactive_border_color, &config.window.inactive_border_role);
        }
        if (auto *table = v.table(parsed, "appearance", "appearance")) {
            v.keys(*table, {"color_scheme"}, "appearance");
            v.enumeration(*table, "color_scheme", "appearance.color_scheme",
                          config.appearance.color_scheme,
                          {{"dark", ColorScheme::dark}, {"light", ColorScheme::light}});
        }
        if (auto *table = v.table(parsed, "cursor", "cursor")) {
            v.keys(*table, {"theme", "size"}, "cursor");
            auto *node = table->get("theme");
            if (auto value = v.string(node, "cursor.theme"); value && *value != "auto") {
                // A directory name, listed with colons in the X11 search path.
                if (value->empty() || value->size() > 255 || value->front() == '.' ||
                    value->find_first_of("/:") != value->npos ||
                    std::ranges::any_of(*value, [](unsigned char c) { return c < ' '; }))
                    v.fail(node, "cursor.theme", "Expected auto or the name of a cursor theme");
                else
                    config.cursor.theme = std::move(*value);
            }
            node = table->get("size");
            if (node && node->value<std::string_view>() != "auto")
                v.integer(*table, "size", "cursor.size",
                          config.cursor.size.emplace(default_cursor_size), min_cursor_size,
                          max_cursor_size);
        }
        if (auto *table = v.table(parsed, "applications", "applications")) {
            v.keys(*table, {"default_browser", "open_with"}, "applications");
            if (auto value =
                    v.application(table->get("default_browser"), "applications.default_browser"))
                config.applications.default_browser = std::move(*value);
            if (auto *types = v.table(*table, "open_with", "applications.open_with")) {
                config.applications.open_with.clear();
                if (types->size() > 256)
                    v.fail(types, "applications.open_with", "Expected at most 256 file types");
                for (const auto &[key, node] : *types) {
                    const auto field = "applications.open_with." + std::string(key.str());
                    if (!mime_type(key.str()))
                        v.fail(&node, field, "Expected a MIME type such as application/pdf");
                    else if (key.str() == "x-scheme-handler/http" ||
                             key.str() == "x-scheme-handler/https")
                        v.fail(&node, field, "Use applications.default_browser for web links");
                    if (auto value = v.application(&node, field))
                        config.applications.open_with.emplace(key.str(), std::move(*value));
                }
            }
        }
        if (auto *table = v.table(parsed, "clipboard", "clipboard")) {
            v.keys(*table, {"history", "persist", "persist_primary", "persist_max_mb"},
                   "clipboard");
            v.boolean(*table, "history", "clipboard.history", config.clipboard.history);
            v.boolean(*table, "persist", "clipboard.persist", config.clipboard.persist);
            v.boolean(*table, "persist_primary", "clipboard.persist_primary",
                      config.clipboard.persist_primary);
            v.integer(*table, "persist_max_mb", "clipboard.persist_max_mb",
                      config.clipboard.persist_max_mb, 1, 1024);
        }
        if (auto *table = v.table(parsed, "audio", "audio")) {
            v.keys(*table, {"default_output", "default_input"}, "audio");
            config.audio.default_output =
                v.audio_node(table->get("default_output"), "audio.default_output");
            config.audio.default_input =
                v.audio_node(table->get("default_input"), "audio.default_input");
        }
        if (auto *table = v.table(parsed, "power", "power")) {
            v.keys(*table, {"profile"}, "power");
            if (table->contains("profile")) {
                v.enumeration(*table, "profile", "power.profile", config.power.profile.emplace(),
                              {{"saver", PowerProfile::saver},
                               {"balanced", PowerProfile::balanced},
                               {"performance", PowerProfile::performance}});
            }
        }
        if (auto *table = v.table(parsed, "workspaces", "workspaces")) {
            v.keys(*table, {"mode"}, "workspaces");
            if (const auto mode = v.string(table->get("mode"), "workspaces.mode");
                mode && *mode != "global" && *mode != "per-monitor")
                v.fail(table->get("mode"), "workspaces.mode",
                       "Unrecognized retired workspace mode");
        }
        if (auto *table = v.table(parsed, "monitors", "monitors"))
            parse_monitors(v, *table, config.monitors);
        if (auto *table = v.table(parsed, "dwindle", "dwindle")) {
            v.keys(*table, {"insertion", "split_ratio"}, "dwindle");
            v.enumeration<Insertion>(
                *table, "insertion", "dwindle.insertion", config.dwindle.insertion,
                {{"focused", Insertion::focused}, {"largest", Insertion::largest}});
            if (auto value = v.number(table->get("split_ratio"), "dwindle.split_ratio", 0.05, 0.95))
                config.dwindle.split_ratio = *value;
        }
        if (auto *table = v.table(parsed, "scrolling", "scrolling")) {
            v.keys(*table, {"default_column_width"}, "scrolling");
            if (auto value = v.number(table->get("default_column_width"),
                                      "scrolling.default_column_width", 0.10, 4.0))
                config.scrolling.default_column_width = *value;
        }
        if (auto *table = v.table(parsed, "input", "input")) {
            v.keys(*table, {"mouse"}, "input");
            if (auto *mouse = v.table(*table, "mouse", "input.mouse")) {
                v.keys(*mouse,
                       {"profile", "sensitivity", "scroll_direction", "auto_center_on_lock"},
                       "input.mouse");
                if (auto profile = v.string(mouse->get("profile"), "input.mouse.profile")) {
                    if (*profile != "flat")
                        v.fail(mouse->get("profile"), "input.mouse.profile",
                               "Only flat is supported");
                }
                if (auto value =
                        v.number(mouse->get("sensitivity"), "input.mouse.sensitivity", -1.0, 1.0))
                    config.input.mouse.sensitivity = *value;
                v.enumeration(
                    *mouse, "scroll_direction", "input.mouse.scroll_direction",
                    config.input.mouse.scroll_direction,
                    {{"normal", ScrollDirection::normal}, {"inverse", ScrollDirection::inverse}});
                v.boolean(*mouse, "auto_center_on_lock", "input.mouse.auto_center_on_lock",
                          config.input.mouse.auto_center_on_lock);
            }
        }
        if (auto *table = v.table(parsed, "idle", "idle")) {
            v.keys(*table,
                   {"display_off_after_minutes", "app_inhibitors", "media_keeps_awake",
                    "games_keep_awake", "game_app_ids", "gamepad_activity"},
                   "idle");
            v.integer(*table, "display_off_after_minutes", "idle.display_off_after_minutes",
                      config.idle.display_off_after_minutes, 0, 1440);
            v.boolean(*table, "app_inhibitors", "idle.app_inhibitors", config.idle.app_inhibitors);
            v.boolean(*table, "media_keeps_awake", "idle.media_keeps_awake",
                      config.idle.media_keeps_awake);
            v.boolean(*table, "games_keep_awake", "idle.games_keep_awake",
                      config.idle.games_keep_awake);
            v.boolean(*table, "gamepad_activity", "idle.gamepad_activity",
                      config.idle.gamepad_activity);
            if (auto *node = table->get("game_app_ids")) {
                auto *array = node->as_array();
                if (!array || array->size() > 64) {
                    v.fail(node, "idle.game_app_ids", "Expected at most 64 app ID patterns");
                } else {
                    config.idle.game_app_ids.clear();
                    for (const auto &item : *array) {
                        auto value = v.string(&item, "idle.game_app_ids");
                        if (value && !value->empty() && value->size() <= 256)
                            config.idle.game_app_ids.push_back(std::move(*value));
                        else
                            v.fail(&item, "idle.game_app_ids",
                                   "Expected a nonempty pattern of at most 256 bytes");
                    }
                }
            }
        }
        if (auto *table = v.table(parsed, "render", "render")) {
            v.keys(*table,
                   {"direct_scanout", "adaptive_sync", "tearing", "allow_tearing",
                    "fullscreen_aspect", "overlays_over_fullscreen", "blur"},
                   "render");
            v.boolean(*table, "direct_scanout", "render.direct_scanout",
                      config.render.direct_scanout);
            tearing_mode(v, *table, path, config.render.tearing, warnings ? &found : nullptr);
            v.enumeration<AdaptiveSync>(*table, "adaptive_sync", "render.adaptive_sync",
                                        config.render.adaptive_sync,
                                        {{"off", AdaptiveSync::off},
                                         {"fullscreen", AdaptiveSync::fullscreen},
                                         {"always", AdaptiveSync::always}});
            v.enumeration<FullscreenAspect>(
                *table, "fullscreen_aspect", "render.fullscreen_aspect",
                config.render.fullscreen_aspect,
                {{"preserve", FullscreenAspect::preserve}, {"stretch", FullscreenAspect::stretch}});
            v.boolean(*table, "overlays_over_fullscreen", "render.overlays_over_fullscreen",
                      config.render.overlays_over_fullscreen);
            if (auto *blur = v.table(*table, "blur", "render.blur")) {
                v.keys(*blur, {"enabled", "strength", "passes"}, "render.blur");
                v.boolean(*blur, "enabled", "render.blur.enabled", config.render.blur.enabled);
                if (auto strength = v.number(blur->get("strength"), "render.blur.strength", 0, 1))
                    config.render.blur.strength = *strength;
                v.integer(*blur, "passes", "render.blur.passes", config.render.blur.passes, 1, 4);
            }
        }
        if (auto *table = v.table(parsed, "animations", "animations")) {
            auto &animations = config.animations;
            v.keys(*table,
                   {"enabled", "speed", "duration_ms", "window_ms", "layout_ms", "workspace_ms",
                    "curve", "workspace"},
                   "animations");
            v.boolean(*table, "enabled", "animations.enabled", animations.enabled);
            if (auto speed = v.number(table->get("speed"), "animations.speed", 0.1, 10))
                animations.speed = *speed;
            const auto milliseconds = [&](std::string_view key, std::string_view field,
                                          std::optional<std::uint32_t> &target) {
                if (!table->contains(key))
                    return;
                std::int32_t value = 0;
                v.integer(*table, key, field, value, 0, 2000);
                target = static_cast<std::uint32_t>(value);
            };
            std::optional<std::uint32_t> duration;
            milliseconds("duration_ms", "animations.duration_ms", duration);
            animations.duration_ms = duration.value_or(animations.duration_ms);
            milliseconds("window_ms", "animations.window_ms", animations.window_ms);
            milliseconds("layout_ms", "animations.layout_ms", animations.layout_ms);
            milliseconds("workspace_ms", "animations.workspace_ms", animations.workspace_ms);
            v.enumeration<AnimationCurve>(*table, "curve", "animations.curve", animations.curve,
                                          {{"linear", AnimationCurve::linear},
                                           {"ease-out-cubic", AnimationCurve::ease_out_cubic},
                                           {"ease-out-quint", AnimationCurve::ease_out_quint},
                                           {"ease-out-expo", AnimationCurve::ease_out_expo}});
            v.enumeration<WorkspaceAnimation>(
                *table, "workspace", "animations.workspace", animations.workspace,
                {{"slide", WorkspaceAnimation::slide},
                 {"slide-vertical", WorkspaceAnimation::slide_vertical},
                 {"fade", WorkspaceAnimation::fade}});
        }
        if (auto *table = v.table(parsed, "night_light", "night_light")) {
            v.keys(*table, {"enabled", "temperature_kelvin"}, "night_light");
            v.boolean(*table, "enabled", "night_light.enabled", config.night_light.enabled);
            v.integer(*table, "temperature_kelvin", "night_light.temperature_kelvin",
                      config.night_light.temperature_kelvin, 1000, 10000);
        }
        if (auto *table = v.table(parsed, "keybinds", "keybinds")) {
            config.keybinds.clear();
            bool retired = false;
            std::set<Chord> chords;
            for (const auto &[key, node] : *table) {
                auto action_text = v.string(&node, "keybinds");
                if (!action_text)
                    break;
                auto chord = parse_chord(key.str());
                if (!chord) {
                    v.fail(&node, "keybinds", chord.error().message);
                    break;
                }
                if (!chords.insert(*chord).second) {
                    v.fail(&node, "keybinds", "Duplicate normalized chord");
                    break;
                }
                auto action = parse_action(*action_text, *chord);
                if (!action) {
                    if (retired_workspace_binding(*action_text, *chord)) {
                        retired = true;
                        continue;
                    }
                    v.fail(&node, "keybinds", action.error().message);
                    break;
                }
                config.keybinds.emplace(*chord, std::move(*action));
            }
            if (retired && !v.failure)
                std::fputs("seaside: ignored retired workspace bindings in the configuration\n",
                           stderr);
            if (!v.failure) {
                const bool migrated = upgrade_stock_bindings(text, config.keybinds);
                if (migrated_playback)
                    *migrated_playback = migrated;
            }
        }
        if (v.failure)
            return std::unexpected(std::move(*v.failure));
        if (warnings)
            warnings->insert(warnings->end(), std::make_move_iterator(found.begin()),
                             std::make_move_iterator(found.end()));
        return config;
    } catch (const toml::parse_error &error) {
        return std::unexpected(Diagnostic{bounded(path, 4096), error.source().begin.line,
                                          error.source().begin.column, "",
                                          bounded(error.description(), 512)});
    }
}

MonitorSettings effective_monitor_settings(const MonitorSettings &defaults,
                                           const MonitorOverride &override) {
    auto result = defaults;
    if (override.resolution)
        result.resolution = *override.resolution;
    if (override.refresh_rate)
        result.refresh_rate = *override.refresh_rate;
    if (override.scale)
        result.scale = *override.scale;
    if (override.rotation)
        result.rotation = *override.rotation;
    if (override.position)
        result.position = *override.position;
    return result;
}

std::expected<void, Diagnostic>
validate_monitor_matches(const Config &config, const std::vector<LiveOutputIdentity> &outputs) {
    const auto matching = [&](const OutputSelector &selector, const LiveOutputIdentity &output) {
        return selector.value ==
               (selector.kind == SelectorKind::identity ? output.identity : output.connector);
    };
    const auto failure = [](std::string_view field, std::string_view message) {
        return std::unexpected(Diagnostic{"", 0, 0, std::string(field), std::string(message)});
    };
    if (config.monitors.primary) {
        auto count = std::count_if(outputs.begin(), outputs.end(), [&](const auto &output) {
            return matching(*config.monitors.primary, output);
        });
        if (count > 1)
            return failure("monitors.primary", "Ambiguous primary output selector");
    }
    std::set<std::size_t> claimed;
    for (const auto &entry : config.monitors.output) {
        std::optional<std::size_t> matched;
        for (std::size_t i = 0; i < outputs.size(); ++i) {
            if (matching(entry.match, outputs[i])) {
                if (matched)
                    return failure("monitors.output.match", "Ambiguous output selector");
                matched = i;
            }
        }
        if (matched && !claimed.insert(*matched).second)
            return failure("monitors.output.match", "Duplicate overrides for one connected output");
    }
    return {};
}

} // namespace seaside
