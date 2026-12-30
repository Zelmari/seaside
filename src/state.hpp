#ifndef SEASIDE_STATE_HPP
#define SEASIDE_STATE_HPP

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace seaside {
using WindowId = std::uint64_t;
using WorkspaceId = std::uint32_t;
using OutputId = std::string;
// The scratchpad uses an internal ID outside the public numbered range.
inline constexpr WorkspaceId scratchpad_workspace = 0;
inline constexpr std::string_view scratchpad_name = "scratchpad";
// Every monitor has its own numbered workspaces 1 to workspace_count. A
// WorkspaceId counts on through the monitors in the order they first appeared:
// the first monitor has IDs 1 to 10, the second 11 to 20. Users and IPC only
// ever see the number within the monitor.
inline constexpr WorkspaceId workspace_count = 10;
// Monitors get a slot the first time they appear and keep it for the session.
inline constexpr WorkspaceId workspace_slot_limit = 64;
inline constexpr WorkspaceId workspace_number(WorkspaceId id) noexcept {
    return id == scratchpad_workspace ? 0 : (id - 1) % workspace_count + 1;
}
inline constexpr WorkspaceId workspace_slot(WorkspaceId id) noexcept {
    return id == scratchpad_workspace ? 0 : (id - 1) / workspace_count;
}
inline constexpr WorkspaceId slot_workspace(WorkspaceId slot, WorkspaceId number) noexcept {
    return slot * workspace_count + number;
}

enum class StateError {
    invalid_id,
    duplicate,
    missing_window,
    missing_workspace,
    missing_output,
    not_initialized,
    already_mapped,
    not_mapped,
    wrong_owner,
    id_exhausted,
    allocation
};

struct WindowState {
    WindowId id;
    WorkspaceId home_workspace;
    bool initialized = false;
    bool mapped = false;
    std::optional<bool> tiling_override;
    std::uint64_t initial_mapping_seq = 0;
};
struct WorkspaceState {
    WorkspaceId id;
    std::optional<OutputId> owner_or_last_output;
    std::set<WindowId> windows;
};
struct OutputState {
    OutputId id;
    std::optional<WorkspaceId> shown;
};

// Event-loop-owned logical registry. It supplies lifetime/membership primitives,
// not automatic migration, focus, workspace selection or layout policy.
class State final {
  public:
    std::expected<void, StateError> add_output(std::string_view id) noexcept;
    std::expected<void, StateError> remove_output(std::string_view id) noexcept;
    std::expected<void, StateError> add_workspace(WorkspaceId id) noexcept;
    std::expected<void, StateError> assign_workspace(WorkspaceId workspace,
                                                     std::string_view output) noexcept;
    std::expected<void, StateError> show_workspace(std::string_view output,
                                                   WorkspaceId workspace) noexcept;
    std::expected<void, StateError> show_scratchpad(std::string_view output) noexcept;
    std::expected<WindowId, StateError> create_window(WorkspaceId workspace) noexcept;
    std::expected<void, StateError> initialize_window(WindowId window) noexcept;
    std::expected<void, StateError> map_window(WindowId window) noexcept;
    std::expected<void, StateError> unmap_window(WindowId window) noexcept;
    std::expected<void, StateError> destroy_window(WindowId window) noexcept;
    std::expected<void, StateError> move_window(WindowId window, WorkspaceId destination) noexcept;
    std::expected<void, StateError> set_tiling_override(WindowId window,
                                                        std::optional<bool> value) noexcept;
    void clear_tiling_overrides() noexcept;

    // Borrowed views expire when their corresponding record is erased. Retain
    // IDs across asynchronous work, then re-resolve rather than capturing views.
    const WindowState *window(WindowId id) const noexcept;
    const WorkspaceState *workspace(WorkspaceId id) const noexcept;
    const OutputState *output(std::string_view id) const noexcept;
    const auto &windows() const noexcept { return windows_; }
    const auto &workspaces() const noexcept { return workspaces_; }
    std::expected<std::vector<WindowId>, StateError> mapped_windows(WorkspaceId id) const noexcept;
    bool valid() const noexcept;
    std::size_t output_count() const noexcept { return outputs_.size(); }
    std::size_t window_count() const noexcept { return windows_.size(); }

  private:
    WorkspaceState *workspace_record(WorkspaceId id) noexcept;

    WorkspaceState scratchpad_{scratchpad_workspace, {}, {}};
    std::map<WindowId, WindowState> windows_;
    std::map<WorkspaceId, WorkspaceState> workspaces_;
    std::map<OutputId, OutputState, std::less<>> outputs_;
    WindowId next_window_id_ = 1;
    std::uint64_t next_mapping_seq_ = 1;
};

} // namespace seaside
#endif
