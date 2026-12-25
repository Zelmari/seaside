#ifndef SEASIDE_SESSION_CONTROL_HPP
#define SEASIDE_SESSION_CONTROL_HPP

#include "ipc.hpp"
#include "live_config.hpp"
#include "output_config.hpp"

struct wlr_security_context_manager_v1;

namespace seaside {

class Trace;

struct IpcAction {
    Action action;
    std::optional<WindowId> window;
};

IpcAction decode_ipc_action(std::string_view method, const IpcJson &params);
IpcResult desktop_action_result(std::expected<bool, DesktopActionError> result);
IpcJson ipc_diagnostic(const Diagnostic &diagnostic, std::string_view component = "config");
IpcJson ipc_action_result(bool changed);
IpcJson ipc_workspace_reference(std::optional<WorkspaceId> workspace, IpcJson data);
// An output's tearing capability, with the source of applied tearing:
// "client" when the window asked, "forced" by tearing = "always", or null.
IpcJson ipc_tearing_status(const seaside_scene_render_status &render);

class SessionControl {
  public:
    SessionControl(Scene &scene, Desktop &desktop, OutputConfig &output_config)
        : scene_(scene), desktop_(desktop), outputs_(output_config) {}
    IpcResult query(std::string_view method, const LiveConfig &config, Trace &trace,
                    std::string_view path, std::string_view phase, const IpcJson &last_error);
    IpcResult window_icon(WindowId id) const;
    // Window rows, as query.windows returns them.
    IpcJson windows() const;
    void publish(IpcServer &ipc);
    // Brings the events level with what a query is about to answer. Otherwise a
    // change that a client read, and that is then undone, would never be reported.
    void publish_before(std::string_view query, IpcServer &ipc);
    // Sends a new title, app ID or icon of a window that publish() announced.
    void publish_metadata(IpcServer &ipc, WindowId id);
    void set_renderer(const char *renderer) noexcept { renderer_ = renderer; }
    void set_sandboxes(wlr_security_context_manager_v1 *sandboxes) noexcept {
        sandboxes_ = sandboxes;
    }

  private:
    struct FocusState {
        std::optional<WindowId> window;
        std::optional<WorkspaceId> workspace;
        std::optional<OutputId> output;

        bool operator==(const FocusState &) const = default;
        IpcJson json() const;
    };

    struct WorkspaceState {
        std::optional<OutputId> owner;
        std::optional<OutputId> output;
        bool visible;

        bool operator==(const WorkspaceState &) const = default;
    };

    struct PublishedWindow {
        WorkspaceId workspace;
        WindowFlags flags;
        bool mapped;
        // The monitor that owns the workspace, also while it is hidden.
        std::optional<OutputId> output;
        // A window that hides and returns gets a new one.
        std::string identifier;

        bool operator==(const PublishedWindow &) const = default;
        IpcJson json() const;
    };

    struct WindowMetadata {
        std::string title;
        std::string app_id;
        std::optional<std::string> icon_name;
        bool has_icon_bitmap;
        std::uint64_t icon_revision;

        bool operator==(const WindowMetadata &) const = default;
        IpcJson json() const;
    };

    struct OutputState {
        WindowRect geometry;
        int refresh_millihz;
        int rotation;
        float scale;
        bool connected;
        bool enabled;
        bool primary;
        bool sleeping;
        bool adaptive_sync;

        bool operator==(const OutputState &) const = default;
    };
    struct PublishedOutput {
        std::string connector;
        std::string disabled_reason;
        OutputState state{};
    };

    IpcJson focus() const;
    IpcJson workspaces() const;
    IpcJson scratchpad() const;
    IpcJson window_row(WindowId id, const WindowState &window) const;
    IpcJson window_sandbox(WindowId id) const;
    IpcJson output_rows() const;
    IpcJson night_light(const ConfigTransaction &config) const;
    IpcJson adaptive_sync(const ConfigTransaction &config) const;
    IpcJson tearing(const ConfigTransaction &config) const;
    IpcJson diagnostics(Trace &trace) const;
    FocusState focus_state() const;
    WorkspaceState workspace_state(WorkspaceId id) const;
    PublishedWindow window_state(WindowId id, const WindowState &window) const;
    WindowMetadata window_metadata(WindowId id) const;

    Scene &scene_;
    Desktop &desktop_;
    OutputConfig &outputs_;
    const char *renderer_ = nullptr;
    wlr_security_context_manager_v1 *sandboxes_ = nullptr;
    std::map<WindowId, PublishedWindow> published_windows_;
    // Mapped windows only. Empty if a query has told something newer.
    std::map<WindowId, std::optional<WindowMetadata>> published_metadata_;
    std::map<WorkspaceId, WorkspaceState> published_workspaces_;
    std::map<OutputId, PublishedOutput> published_outputs_;
    FocusState published_focus_;
};

} // namespace seaside
#endif
