#ifndef SEASIDE_SESSION_BROWSER_HPP
#define SEASIDE_SESSION_BROWSER_HPP

#include "config.hpp"
#include "config_store.hpp"

#include <array>
#include <span>

namespace seaside {

inline constexpr std::array browser_mime_types{"x-scheme-handler/http", "x-scheme-handler/https",
                                               "text/html", "application/xhtml+xml"};

struct BrowserStatus {
    std::string requested;
    std::string_view state = "checking";
    std::array<std::optional<std::string>, browser_mime_types.size()> effective;
    std::string message;
};

struct FileTypeStatus {
    std::string type;
    std::string requested;
    std::string_view state;
    std::optional<std::string> effective;
    std::string message;
};

struct DefaultApplicationsStatus {
    // The state before anything is applied.
    explicit DefaultApplicationsStatus(const Config::Applications &requested = {});
    BrowserStatus browser;
    std::vector<FileTypeStatus> open_with;
};

// Requires validated application IDs and XDG_CURRENT_DESKTOP=Seaside.
// Uses blocking storage, so call before dispatch or on a worker.
DefaultApplicationsStatus
apply_default_applications(const ConfigStore &store, const std::filesystem::path &path,
                           const Config::Applications &requested,
                           const std::function<bool()> &still_current = {});

// Private entry point for uncached GIO queries: "entries ID..." or "defaults TYPE...".
int report_browser_information(std::span<char *const> arguments);

} // namespace seaside
#endif
