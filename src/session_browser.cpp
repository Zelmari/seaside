#include "session_browser.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <gio/gdesktopappinfo.h>
#include <map>
#include <nlohmann/json.hpp>
#include <set>

namespace seaside {
namespace {
constexpr char defaults[] = "Default Applications";
// For each managed type, the value Seaside wrote and, under TYPE-previous, the
// value it replaced. The group is named after the first setting that used it.
constexpr char ownership[] = "X-Seaside Browser";
constexpr std::string_view previous_suffix = "-previous";
// Types Firefox displays although some packages, such as Fedora's, leave them out
// of its desktop entry. These are the types the default config offers for it.
constexpr std::array firefox_mime_types{
    "application/json", "application/pdf", "application/xhtml+xml", "application/xml",
    "image/jpeg",       "image/png",       "image/svg+xml",         "text/html",
    "text/xml",         "video/webm"};

template <class T> using AppInfo = std::unique_ptr<T, decltype(&g_object_unref)>;
using Text = std::unique_ptr<char, decltype(&g_free)>;

struct DesktopEntry {
    std::string id;
    std::vector<std::string> types;
    bool browser = false;
    std::string message;

    bool supports(std::string_view type) const {
        return std::ranges::find(types, type) != types.end();
    }
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DesktopEntry, id, types, browser, message)

// Desktop entry IDs by the MIME type they should open.
using Associations = std::map<std::string, std::string, std::less<>>;

std::optional<std::string> value(GKeyFile *file, const char *group, const char *key) {
    const Text text(g_key_file_get_value(file, group, key, nullptr), g_free);
    if (!text)
        return std::nullopt;
    return std::string(text.get());
}

bool set_value(GKeyFile *file, const char *group, const char *key,
               const std::optional<std::string> &next) {
    if (next == value(file, group, key))
        return false;
    if (next)
        g_key_file_set_value(file, group, key, next->c_str());
    else
        g_key_file_remove_key(file, group, key, nullptr);
    return true;
}

std::string with_application(const std::string &id, const std::optional<std::string> &previous) {
    std::string result = id + ';';
    if (!previous)
        return result;
    // Keep the original precedence of fallback IDs and avoid duplicating the selected ID.
    std::string_view remaining(*previous);
    while (!remaining.empty()) {
        const auto end = remaining.find(';');
        const auto entry = remaining.substr(0, end);
        if (!entry.empty() && entry != id) {
            result.append(entry);
            result += ';';
        }
        if (end == remaining.npos)
            break;
        remaining.remove_prefix(end + 1);
    }
    return result;
}

struct MimeEdit {
    bool changed = false;
    // Types whose association was changed by something else since Seaside wrote it.
    std::set<std::string, std::less<>> overridden;
};

std::vector<std::string> owned_types(GKeyFile *file) {
    std::vector<std::string> types;
    const std::unique_ptr<char *, decltype(&g_strfreev)> keys(
        g_key_file_get_keys(file, ownership, nullptr, nullptr), g_strfreev);
    for (auto **key = keys.get(); key && *key; ++key) {
        if (!std::string_view(*key).ends_with(previous_suffix))
            types.emplace_back(*key);
    }
    return types;
}

MimeEdit update_defaults(GKeyFile *file, const Associations &wanted) {
    MimeEdit edit;
    // Versions that only managed the browser also stored its ID here under
    // "selection". It is dropped with the types that are no longer wanted.
    for (const auto &type : owned_types(file)) {
        if (wanted.contains(type))
            continue;
        const auto previous_key = type + std::string(previous_suffix);
        const auto written = value(file, ownership, type.c_str());
        if (written && written == value(file, defaults, type.c_str()))
            edit.changed |= set_value(file, defaults, type.c_str(),
                                      value(file, ownership, previous_key.c_str()));
        edit.changed |= set_value(file, ownership, type.c_str(), std::nullopt);
        edit.changed |= set_value(file, ownership, previous_key.c_str(), std::nullopt);
    }
    for (const auto &[type, id] : wanted) {
        const auto previous_key = type + std::string(previous_suffix);
        const auto current = value(file, defaults, type.c_str());
        const auto written = value(file, ownership, type.c_str());
        const bool owned = written && written == current;
        if (written && !owned && written->starts_with(id + ';')) {
            // An external save supersedes this application for this type. A
            // different configured application may use the new value as fallback.
            edit.overridden.insert(type);
            continue;
        }
        const auto previous = owned ? value(file, ownership, previous_key.c_str()) : current;
        const auto next = with_application(id, previous);
        edit.changed |= set_value(file, defaults, type.c_str(), next);
        edit.changed |= set_value(file, ownership, type.c_str(), next);
        edit.changed |= set_value(file, ownership, previous_key.c_str(), previous);
    }
    if (edit.changed && owned_types(file).empty())
        g_key_file_remove_group(file, ownership, nullptr);
    return edit;
}

std::expected<MimeEdit, std::string> apply_defaults(const ConfigStore &store,
                                                    const std::filesystem::path &path,
                                                    const Associations &wanted,
                                                    const std::function<bool()> &still_current) {
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        if (still_current && !still_current())
            return std::unexpected("A newer application selection is pending");
        // The desktop-specific file may share a directory with the general defaults.
        // Requiring a regular final component keeps a symlink from aliasing them.
        auto snapshot = store.read(path, true);
        if (!snapshot) {
            if (snapshot.error().error == std::errc::resource_unavailable_try_again)
                continue;
            return std::unexpected(snapshot.error().error.message());
        }
        const std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> file(g_key_file_new(),
                                                                          g_key_file_unref);
        if (*snapshot && !(*snapshot)->empty()) {
            GError *raw = nullptr;
            const auto flags =
                GKeyFileFlags(G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS);
            if (!g_key_file_load_from_data(file.get(), (*snapshot)->data(), (*snapshot)->size(),
                                           flags, &raw)) {
                const std::unique_ptr<GError, decltype(&g_error_free)> error(raw, g_error_free);
                return std::unexpected(error->message);
            }
        }
        const auto edit = update_defaults(file.get(), wanted);
        if (!edit.changed)
            return edit;
        gsize length = 0;
        const Text output(g_key_file_to_data(file.get(), &length, nullptr), g_free);
        const std::string_view next(output.get(), length);
        const auto saved =
            *snapshot ? store.replace_regular(path, **snapshot, next, still_current)
                      : store.publish(path, next, PublishMode::create_user_file, still_current);
        if ((saved && *saved == PublishResult::written) ||
            (!saved && saved.error().publication_committed))
            return edit;
        if (!saved && saved.error().error != std::errc::resource_unavailable_try_again &&
            saved.error().error != std::errc::no_such_file_or_directory)
            return std::unexpected(saved.error().error.message());
    }
    return std::unexpected("MIME defaults kept changing while Seaside was updating them");
}

template <class Result>
std::expected<Result, std::string> query_browser_information(std::string query,
                                                             std::vector<std::string> names) {
    // GIO indexes desktop entries once, including entries inside subdirectories
    // it does not watch. It also invalidates MIME defaults asynchronously. Use a
    // new process for each query so both views reflect the files on disk.
    char executable[] = "/proc/self/exe";
    char option[] = "--browser-query";
    std::vector<char *> args{executable, option, query.data()};
    for (auto &name : names)
        args.push_back(name.data());
    args.push_back(nullptr);
    char *raw_output = nullptr;
    GError *raw_error = nullptr;
    int wait_status = 0;
    const bool success = g_spawn_sync(nullptr, args.data(), nullptr, G_SPAWN_DEFAULT, nullptr,
                                      nullptr, &raw_output, nullptr, &wait_status, &raw_error) &&
                         g_spawn_check_wait_status(wait_status, &raw_error);
    const Text output(raw_output, g_free);
    const std::unique_ptr<GError, decltype(&g_error_free)> error(raw_error, g_error_free);
    if (!success)
        return std::unexpected(error->message);
    try {
        return nlohmann::json::parse(output.get()).get<Result>();
    } catch (const nlohmann::json::exception &) {
        return std::unexpected("Invalid response from the browser query");
    }
}

DesktopEntry inspect_entry(const char *id) {
    DesktopEntry result;
    result.id = id;
    const AppInfo<GDesktopAppInfo> entry(g_desktop_app_info_new(id), g_object_unref);
    if (!entry || g_desktop_app_info_get_is_hidden(entry.get())) {
        result.message = "The desktop entry is unavailable";
        return result;
    }

    auto *app = G_APP_INFO(entry.get());
    if (const auto *types = g_app_info_get_supported_types(app)) {
        for (; *types; ++types)
            result.types.emplace_back(*types);
    }
    const bool accepts_urls = g_app_info_supports_uris(app) ||
                              g_desktop_app_info_get_boolean(entry.get(), "DBusActivatable");
    result.browser = accepts_urls && result.supports(browser_mime_types[0]) &&
                     result.supports(browser_mime_types[1]);
    return result;
}

DesktopEntry inspect_requested(std::string_view requested) {
    if (requested != "firefox")
        return inspect_entry(std::string(requested).c_str());

    for (const auto *id :
         {"firefox.desktop", "org.mozilla.firefox.desktop", "firefox_firefox.desktop"}) {
        auto firefox = inspect_entry(id);
        if (firefox.browser) {
            firefox.types.insert(firefox.types.end(), firefox_mime_types.begin(),
                                 firefox_mime_types.end());
            return firefox;
        }
    }
    return inspect_entry("firefox.desktop");
}

std::string resolve_default(const char *type) {
    const AppInfo<GAppInfo> app(g_app_info_get_default_for_type(type, false), g_object_unref);
    const auto *id = app ? g_app_info_get_id(app.get()) : nullptr;
    return id ? id : "";
}
} // namespace

DefaultApplicationsStatus::DefaultApplicationsStatus(const Config::Applications &requested) {
    browser.requested = requested.default_browser;
    for (const auto &[type, application] : requested.open_with)
        open_with.push_back({type, application, "checking", {}, {}});
}

DefaultApplicationsStatus apply_default_applications(const ConfigStore &store,
                                                     const std::filesystem::path &path,
                                                     const Config::Applications &requested,
                                                     const std::function<bool()> &still_current) {
    DefaultApplicationsStatus status(requested);
    auto &browser = status.browser;
    const auto for_each_status = [&](const auto &action) {
        action(browser);
        for (auto &item : status.open_with)
            action(item);
    };

    std::set<std::string> names{requested.default_browser};
    for (const auto &[type, application] : requested.open_with)
        names.insert(application);
    const auto entries = query_browser_information<std::map<std::string, DesktopEntry>>(
        "entries", {names.begin(), names.end()});
    Associations wanted;
    std::vector<std::string_view> browser_types;
    if (entries) {
        // An explicit file type takes precedence over the browser's local documents.
        const auto &browser_entry = entries->at(browser.requested);
        for (const std::string_view type : browser_mime_types) {
            if (browser_entry.browser && browser_entry.supports(type) &&
                !requested.open_with.contains(type)) {
                wanted.emplace(type, browser_entry.id);
                browser_types.push_back(type);
            }
        }
        for (const auto &item : status.open_with) {
            if (const auto &entry = entries->at(item.requested); entry.supports(item.type))
                wanted.emplace(item.type, entry.id);
        }

        const auto edit = apply_defaults(store, path, wanted, still_current);
        const auto overridden = [&](std::string_view type) {
            return edit && edit->overridden.contains(type);
        };
        const auto report = [&](auto &item, bool usable, const char *unusable, bool external) {
            if (!edit) {
                item.state = "mimeapps-error";
                item.message = path.string() + ": " + edit.error();
            } else if (!usable) {
                const auto &entry = entries->at(item.requested);
                item.state = "unavailable";
                item.message = entry.message.empty() ? unusable : entry.message;
            } else {
                item.state = external ? "external-override" : "applied";
            }
        };
        report(browser, browser_entry.browser, "The desktop entry must accept HTTP and HTTPS URLs",
               std::ranges::any_of(browser_types, overridden));
        for (auto &item : status.open_with)
            report(item, wanted.contains(item.type),
                   "The desktop entry does not list this file type", overridden(item.type));
    } else {
        for_each_status([&](auto &item) {
            item.state = "lookup-error";
            item.message = entries.error();
        });
    }

    std::vector<std::string> types(browser_mime_types.begin(), browser_mime_types.end());
    for (const auto &item : status.open_with)
        types.push_back(item.type);
    auto effective =
        query_browser_information<std::map<std::string, std::string>>("defaults", types);
    if (!effective) {
        for_each_status([&](auto &item) {
            if (item.message.empty())
                item.message = effective.error();
        });
        return status;
    }
    const auto check = [&](auto &item, std::string_view type) {
        if (item.state == "applied" &&
            effective->at(std::string(type)) != wanted.find(type)->second) {
            item.state = "not-effective";
            item.message = "The desktop resolves a different default association";
        }
    };
    for (const auto type : browser_types)
        check(browser, type);
    for (std::size_t i = 0; i < browser_mime_types.size(); ++i) {
        if (const auto &id = effective->at(browser_mime_types[i]); !id.empty())
            browser.effective[i] = id;
    }
    for (auto &item : status.open_with) {
        check(item, item.type);
        if (const auto &id = effective->at(item.type); !id.empty())
            item.effective = id;
    }
    return status;
}

int report_browser_information(std::span<char *const> arguments) {
    auto response = nlohmann::json::object();
    if (arguments.empty())
        return EXIT_FAILURE;
    const bool entries = std::string_view(arguments.front()) == "entries";
    for (const auto *name : arguments.subspan(1)) {
        if (entries)
            response[name] = inspect_requested(name);
        else
            response[name] = resolve_default(name);
    }
    const auto json = response.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return std::puts(json.c_str()) >= 0 && std::fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
} // namespace seaside
