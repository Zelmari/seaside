#ifndef SEASIDE_WINDOW_MANAGER_HPP
#define SEASIDE_WINDOW_MANAGER_HPP

#include "layout.hpp"

namespace seaside {

enum class ResizeResult { invalid, unchanged, changed };

struct WindowFlags {
    bool tiled;
    bool fullscreen;
    bool maximized;
    bool pinned;
    bool always_on_top;
    bool attention;

    bool operator==(const WindowFlags &) const = default;
};

struct WindowView {
    WindowRect geometry;
    bool visible = false;
    bool maximized = false;
    bool fullscreen = false;
    bool pinned = false;
    bool tiled = false;
    bool tile_layout = false;
    WindowRect clip;
    int border_width = 0;
    std::uint64_t stacking = 0;
    bool unclipped_move = false;
};

// Event-loop policy. The caller owns Wayland objects, configure sequencing,
// output placement, and the projection of these decisions into the scene.
class WindowManager final {
  public:
    explicit WindowManager(bool tiling = true);
    explicit WindowManager(const Config &config, bool track_keyboard_focus = false);
    WindowManager(const WindowManager &) = delete;
    WindowManager &operator=(const WindowManager &) = delete;

    bool add_output(std::string_view id, WindowRect bounds, WindowRect usable,
                    bool primary = false);
    bool remove_output(std::string_view id);
    bool update_output(std::string_view id, WindowRect bounds, WindowRect usable);
    bool focus_output(std::string_view id);
    bool set_primary_output(std::string_view id);
    std::optional<std::string_view> primary_output() const noexcept { return primary_output_; }
    bool has_fullscreen(std::string_view id) const;
    bool focus_output_at(double x, double y);
    std::optional<std::string_view> focused_output() const noexcept;
    std::optional<WindowRect> output_bounds(std::string_view id) const noexcept;
    std::optional<WorkspaceId> focused_workspace() const noexcept;
    // The workspace with this number (1 to 10) on a monitor, also an unplugged one.
    std::optional<WorkspaceId> workspace_on(std::string_view output,
                                            WorkspaceId number) const noexcept;
    // The nearest connected monitor in a direction from the focused one.
    std::optional<std::string_view> output_in(Direction direction) const noexcept;
    // Steps through connected monitors from left to right, then top to bottom,
    // and wraps around. Empty with fewer than two monitors.
    std::optional<std::string_view> next_output(int step) const noexcept;
    std::optional<std::string_view> workspace_output(WorkspaceId id) const noexcept;
    std::optional<std::string_view> workspace_owner(WorkspaceId id) const noexcept;
    bool workspace_visible(WorkspaceId id) const noexcept;
    bool background_window(WindowId id) const;
    std::optional<std::string_view> window_output(WindowId id) const noexcept;

    std::optional<WindowId> create_window(std::optional<WindowId> parent = {},
                                          std::optional<WorkspaceId> workspace = {});
    bool initialize_window(WindowId id);
    std::optional<WindowRect> initial_tile_geometry(WindowId id) const;
    bool map_window(WindowId id, WindowRect committed, bool ordinary_buffer = true);
    bool unmap_window(WindowId id);
    bool destroy_window(WindowId id);
    bool set_parent(WindowId id, std::optional<WindowId> parent, bool preserve_drag = false);
    bool commit_geometry(WindowId id, WindowRect committed);
    bool set_size_limits(WindowId id, int min_width, int min_height, int max_width, int max_height);
    WindowView view(WindowId id) const;
    WindowFlags window_flags(WindowId id) const;
    // Grows each time the window gets the keyboard. Null until it has had it
    // since it was mapped. Higher means more recently used.
    std::optional<std::uint64_t> last_focused(WindowId id) const;
    std::optional<WindowId> parent(WindowId id) const;
    bool is_descendant(WindowId id, WindowId ancestor) const;
    WindowId transient_root(WindowId id) const;

    std::optional<WindowId> focused_window() const noexcept { return focused_window_; }
    bool ordinary_focus_pair(WindowId previous) const;
    bool click(WindowId id);
    // Shows the window first when its workspace or the scratchpad is hidden.
    bool focus_window(WindowId id);
    bool focus_direction(Direction direction);
    bool cycle_focus(bool held);
    bool focus_cycle_active() const noexcept { return cycle_.has_value(); }
    void finish_focus_cycle();
    void record_seat_focus(std::optional<WindowId> id) noexcept;
    // Keyboard focus or unmapping clears the request.
    bool request_attention(WindowId id) noexcept;

    bool select_workspace(WorkspaceId id);
    bool move_to_workspace(WindowId id, WorkspaceId destination);
    bool move_background_window(WindowId id, WorkspaceId destination);
    // Moves the window to the workspace that the monitor shows, and follows it.
    bool move_to_output(WindowId id, std::string_view output);
    bool toggle_scratchpad();
    bool move_to_scratchpad(WindowId id);

    bool set_maximized(WindowId id, bool enabled, bool preserve_cycle = false);
    bool set_fullscreen(WindowId id, bool enabled, bool preserve_cycle = false);
    bool toggle_pin(WindowId id);
    bool toggle_always_on_top(WindowId id);
    bool toggle_tiling(WindowId id);
    // Returns whether the tiled layout settings or global tiling mode changed.
    bool apply_layout_config(const Config &config);
    bool allow_edge_drag() const noexcept { return allow_edge_drag_; }
    bool move_window(WindowId id, Direction direction, int distance = 32);
    bool move_window_by(WindowId id, int dx, int dy);
    bool swap_window(WindowId id, Direction direction);
    bool resize_window(WindowId id, Direction direction, int distance);
    ResizeResult resize_window_by(WindowId id, int dw, int dh);
    bool has_tile_resize_edge(WindowId id, Direction edge) const noexcept;
    bool resize_tile_edges(WindowId id, WindowRect start, Direction horizontal, int dx,
                           Direction vertical, int dy);
    bool resize_floating(WindowId id, WindowRect start, std::optional<int> dx,
                         std::optional<int> dy, bool from_left, bool from_top);
    bool begin_move(WindowId id);
    bool finish_move(WindowId id, double x, double y);
    void cancel_move(WindowId id);

    const State &state() const noexcept { return state_; }

  private:
    struct Output {
        WindowRect bounds;
        WindowRect usable;
        WorkspaceId slot = 0;
        bool connected = false;
    };

    struct Workspace {
        std::vector<WindowId> focus_history;
        WorkspaceLayout layout;
        std::uint64_t last_shown = 0;
    };

    struct Window {
        // Ordinary coordinates are local to the work area. Dialog movement
        // records an offset from the centered parent position instead.
        WindowRect ordinary;
        TileLimits limits;
        int dialog_dx = 0;
        int dialog_dy = 0;
        std::optional<WindowId> parent;
        std::uint64_t stacking = 0;
        std::uint64_t last_seat_focus = 0;
        bool positioned = false;
        bool edge_positioned = false;
        bool maximized = false;
        bool fullscreen = false;
        bool pinned = false;
        bool always_on_top = false;
        bool attention = false;
        // Whether the size limits fixed both dimensions to a size that fit
        // the monitor when the window mapped. Later limit changes leave it.
        bool fixed_size = false;
        // Set while the window waits on another monitor for its own to come back.
        std::optional<OutputId> return_output;
    };

    struct FocusCycle {
        std::vector<WindowId> windows;
        std::size_t next = 0;
    };

    struct TileMove {
        WorkspaceId workspace;
        TiledWindow tile;
        WorkspaceLayout previous;
        WindowRect geometry;
        int border_width;
        std::uint64_t stacking;
    };

    struct FloatingMove {
        WindowId id;
        WindowRect geometry;
    };

    bool show_workspace(std::string_view output, WorkspaceId workspace);
    bool show_scratchpad(std::string_view output);
    WorkspaceId numbered_focus() const noexcept;
    bool connected(std::string_view output) const noexcept;
    bool add_workspaces(WorkspaceId slot);
    WorkspaceId recent_workspace(WorkspaceId slot, WorkspaceId fallback) const noexcept;
    bool reconcile_outputs();
    bool set_focused_output(std::string_view id);
    bool focus_on_output(std::string_view id, bool restore_workspace_focus = false);
    bool relocate_window(WindowId id, WorkspaceId workspace, WorkspaceLayout *prepared = nullptr,
                         bool preserve_drag = false);
    void raise_subtree(WindowId id);
    void remember_focus(WindowId id, WorkspaceId workspace);
    void promote_seat_focus() noexcept;
    void forget_focus(WindowId id);
    void set_focus(std::optional<WindowId> id, bool remember = true,
                   std::optional<Direction> direction = {});
    void restore_focus();
    bool eligible(WindowId id, WorkspaceId workspace) const;
    bool is_visible(WindowId id) const;
    bool is_pinned(WindowId id) const;
    bool is_always_on_top(WindowId id) const;
    bool is_tiled(WindowId id, const Window &window) const;
    bool has_fixed_size(WindowId id, const Window &window) const;
    bool has_tile_ancestor(WindowId id) const;
    bool unclipped_move(WindowId id) const;
    std::optional<WindowId> local_focus(std::string_view output, WorkspaceId workspace) const;
    std::optional<WindowId> fullscreen_ancestor(WindowId id) const;
    std::optional<WindowId> fullscreen_on(std::string_view output) const;
    WindowRect geometry(WindowId id, const Window &window) const;
    void place_floating(WindowId id, WindowRect area, std::int64_t x, std::int64_t y,
                        bool allow_overhang);
    void position_window(WindowId id, Window &window);
    WorkspaceLayout &layout_for(WindowId id);
    void update_layout_area(WorkspaceId id);
    void update_layout_areas();
    std::optional<WindowId> layout_focus(WorkspaceId id) const;
    void attach_tile(WindowId id);
    void remove_tile(WindowId id);
    void restore_after_removal(std::optional<WindowId> preferred, WorkspaceId workspace);
    void reveal(WindowId id, std::optional<Direction> direction = {});
    void cancel_active_move();

    State state_;
    bool tiling_;
    bool float_fixed_size_ = true;
    bool track_keyboard_focus_ = false;
    bool allow_edge_drag_ = false;
    LayoutSettings layout_settings_;
    std::map<OutputId, Output, std::less<>> outputs_;
    std::map<WorkspaceId, Workspace> workspaces_;
    std::map<WindowId, Window> windows_;
    std::optional<std::string_view> focused_output_;
    std::optional<std::string_view> primary_output_;
    WorkspaceId next_slot_ = 0;
    WorkspaceId disconnected_workspace_ = 1;
    // While the scratchpad is shown: the monitor showing it and the workspace
    // it covers there.
    std::optional<std::string_view> scratchpad_output_;
    std::optional<WorkspaceId> scratchpad_restore_;
    // Moves made while monitors come and go keep each window's return_output.
    bool migrating_ = false;
    std::optional<WindowId> focused_window_;
    std::optional<WindowId> seat_focus_window_;
    std::optional<FocusCycle> cycle_;
    std::optional<TileMove> tile_move_;
    std::optional<FloatingMove> floating_move_;
    std::uint64_t sequence_ = 0;
};

} // namespace seaside
#endif
