#ifndef SEASIDE_DESKTOP_HPP
#define SEASIDE_DESKTOP_HPP

#include "palette.hpp"
#include "scene.hpp"
#include "update_limiter.hpp"
#include "window_manager.hpp"

#include <functional>
#include <set>
#include <utility>
#include <vector>

struct wl_event_source;

namespace seaside {

class TtyInput;

enum class DesktopActionError { no_target, not_found, invalid_state, locked };

// Connects the event-loop window policy to the production scene and input seat.
class Desktop final {
  public:
    Desktop(Scene &scene, const Config &config);
    ~Desktop() noexcept;
    Desktop(const Desktop &) = delete;
    Desktop &operator=(const Desktop &) = delete;

    void set_input(TtyInput *input) noexcept;
    // Project interactive resizes and window moves once per output frame.
    void enable_frame_paced_resize() noexcept;
    bool add_output(wlr_output *output, std::string_view id, WindowRect bounds) noexcept;
    void remove_output(wlr_output *output) noexcept;
    bool update_output(wlr_output *output, WindowRect bounds) noexcept;
    void set_primary_output(std::string_view id) noexcept;
    void apply_config(const Config &config) noexcept;
    // Colors for "colors:NAME" settings. Null uses their fixed colors.
    void set_palette(std::shared_ptr<const Palette> palette) noexcept;
    void on_projection(std::function<void()> notify) { projected_ = std::move(notify); }
    void on_attention(std::function<void(WindowId, WorkspaceId)> notify) {
        attention_ = std::move(notify);
    }
    // A mapped window changed its title, app ID or icon. Fast changes are grouped.
    void on_metadata(std::function<void(WindowId)> notify) { metadata_ = std::move(notify); }
    // failed() has become true. Runs in the middle of the failed operation, so
    // it must not throw or use this object.
    void on_failure(std::function<void()> notify) { failure_ = std::move(notify); }
    wlr_output *focused_output_handle() const noexcept;
    // The monitor that owns the window's workspace, also while it is hidden.
    wlr_output *window_output_handle(WindowId id) const noexcept;
    wlr_output *workspace_output_handle(WorkspaceId id) const noexcept;
    // The workspace with this number (1 to 10) on a connected monitor, by output ID.
    std::optional<WorkspaceId> workspace_on(std::string_view output,
                                            WorkspaceId number) const noexcept;
    WindowRect output_bounds(wlr_output *output) const noexcept;
    bool fullscreen_inhibits_idle(wlr_output *output) const noexcept;
    // Windows shown on this output now.
    std::vector<WindowId> visible_windows(wlr_output *output) const;
    std::optional<WindowId> keyboard_window() const noexcept { return keyboard_window_; }
    bool action(const Action &action, std::uint8_t modifiers = 0) noexcept;
    std::expected<bool, DesktopActionError> dispatch(const Action &action,
                                                     std::uint8_t modifiers = 0,
                                                     std::optional<WindowId> window = {}) noexcept;
    // Shows the window's workspace if needed and takes the keyboard from any panel.
    std::expected<bool, DesktopActionError> focus_window(WindowId id) noexcept;
    // Unlike the toggle actions, these can be repeated safely.
    std::expected<bool, DesktopActionError> set_window_maximized(WindowId id, bool on) noexcept;
    std::expected<bool, DesktopActionError> set_window_fullscreen(WindowId id, bool on) noexcept;
    std::expected<bool, DesktopActionError> move_background_window(WindowId id,
                                                                   WorkspaceId workspace) noexcept;
    void modifiers_changed(std::uint8_t modifiers) noexcept;
    void finish_focus_cycle(bool committed = false) noexcept;
    bool button(WindowId id, std::uint32_t button, bool pressed, std::uint8_t modifiers, double x,
                double y) noexcept;
    void motion(double x, double y) noexcept;
    void cancel_drag() noexcept;
    // While locked, every user action on windows fails with DesktopActionError::locked.
    // Apps can still open, change and close their own windows. Unlocking gives
    // the keyboard back to the window or panel that should have it now.
    void set_locked(bool locked) noexcept;

    const WindowManager &windows() const noexcept { return windows_; }
    Scene &scene() const noexcept { return scene_; }
    bool failed() const noexcept { return failed_; }

  private:
    // The monitor that focus_monitor or move_to_monitor names.
    std::optional<std::string_view> monitor_target(const Action &action) const noexcept;
    void apply_border_colors() noexcept;
    struct Output {
        std::string id;
        WindowRect work;
        bool fullscreen = false;
        // The workspace shown at the last projection, to see switches.
        std::optional<WorkspaceId> shown{};
    };
    struct PointerPosition {
        double x, y;
    };
    struct Drag {
        WindowId window;
        std::uint32_t button;
        bool resize;
        double x, y;
        bool started = false;
        bool client = false;
        bool tiled = false;
        bool resize_edges_locked = false;
        std::uint32_t available_resize_edges = 0;
        std::uint32_t resize_edges = 0;
        WindowRect initial_geometry{};
        std::optional<PointerPosition> pending{};
        // A paced move has updated the model but not yet projected it.
        bool move_pending = false;
        std::pair<int, int> applied_edge_delta{};
        std::pair<int, int> delta(double target_x, double target_y) const noexcept;
    };
    struct OpeningWindow {
        OpeningWindow(Desktop &desktop, WorkspaceId workspace)
            : desktop(desktop), workspace(workspace) {}
        ~OpeningWindow();
        OpeningWindow(const OpeningWindow &) = delete;
        OpeningWindow &operator=(const OpeningWindow &) = delete;

        Desktop &desktop;
        WorkspaceId workspace;
        wl_event_source *deadline = nullptr;
        WindowId id = 0;
        WindowRect geometry{};
        std::uint32_t serial = 0;
    };
    struct PresentedWindow {
        WindowRect geometry;
        WorkspaceId workspace; // The displayed workspace, including for pinned windows.
    };

    static std::uint64_t on_window(void *self, const seaside_scene_window_event *event) noexcept;
    static void on_layer_changed(void *self, bool work_area_changed) noexcept;
    static int on_opening_deadline(void *self) noexcept;
    void publish_metadata(WindowId id);
    static void before_output_frame(void *self, wlr_output *output) noexcept;
    std::uint64_t window_event(const seaside_scene_window_event &event);
    void fail() noexcept;
    void project_all();
    void project_window(WindowId id, bool resize = false, bool geometry_only = false);
    void project(WindowId resize = 0, WindowId root = 0, WindowId previous_focus = 0);
    void project_focus(std::optional<WindowId> previous);
    WindowId seat_focus_candidate() const;
    void refresh_layer_focus();
    void place_hidden_workspace(WorkspaceId workspace);
    void place_window(const WindowState &state, bool activated,
                      const WindowState *resized = nullptr, const WindowState *dragged = nullptr);
    void update_keyboard_focus(wlr_surface *layer_focus, WindowId focused) noexcept;
    bool stage_opening(WindowId id);
    bool finish_opening(WorkspaceId workspace);
    void apply_drag_motion(double x, double y, bool paced_move = false);
    bool schedule_window_frames(WindowId id);
    bool update_size_limits(WindowId id);
    bool discard_drag();
    bool begin_client_drag(const seaside_scene_window_event &event);
    ResizeResult resize(WindowId id, Direction direction, int distance);

    Scene &scene_;
    WindowManager windows_;
    BindingMap bindings_;
    std::function<void()> projected_;
    std::function<void(WindowId, WorkspaceId)> attention_;
    std::function<void(WindowId)> metadata_;
    std::function<void()> failure_;
    UpdateLimiter metadata_limiter_{[this](WindowId id) { publish_metadata(id); }};
    FullscreenAspect fullscreen_aspect_ = FullscreenAspect::preserve;
    Config::Window border_;
    ColorScheme color_scheme_ = ColorScheme::dark;
    std::shared_ptr<const Palette> palette_;
    std::map<wlr_output *, Output> outputs_;
    std::map<WindowId, PresentedWindow> presented_;
    std::map<WorkspaceId, OpeningWindow> opening_;
    std::set<WindowId> fitting_;
    TtyInput *input_ = nullptr;
    std::optional<Drag> drag_;
    std::optional<PointerPosition> pointer_;
    std::uint8_t cycle_modifiers_ = 0;
    bool frame_paced_resize_ = false;
    bool failed_ = false;
    bool locked_ = false;
    std::optional<WindowId> keyboard_window_;
};

} // namespace seaside
#endif
