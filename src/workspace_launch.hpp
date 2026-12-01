#ifndef SEASIDE_WORKSPACE_LAUNCH_HPP
#define SEASIDE_WORKSPACE_LAUNCH_HPP

#include "state.hpp"

#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

struct wl_client;
struct wl_display;

namespace seaside {

enum class WorkspaceLaunchError { unsupported, workspace_visible };
using WorkspaceLaunchResult = std::expected<WindowId, WorkspaceLaunchError>;
using WorkspaceLaunchCompletion = std::function<void(WorkspaceLaunchResult)>;

struct WorkspaceConnection {
    wl_client *client;
    int child_fd;
    // A private runtime owned by the Wayland connection, when requested.
    std::string_view runtime;
};

// The Wayland client is registered before the child obtains its socket end.
// On success the caller owns child_fd and libwayland owns the server end.
std::expected<WorkspaceConnection, int>
connect_workspace_client(wl_display *display, WorkspaceId workspace, std::string runtime = {});
std::optional<WorkspaceId> workspace_client(const wl_client *client) noexcept;
bool await_workspace_window(wl_client *client, WorkspaceLaunchCompletion complete);
void finish_workspace_launch(wl_client *client, WorkspaceLaunchResult result) noexcept;

} // namespace seaside
#endif
