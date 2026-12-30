#ifndef SEASIDE_SCENE_HPP
#define SEASIDE_SCENE_HPP

#include "render_assets.hpp"
#include "scene_bridge.hpp"

#include <cstdint>
#include <expected>
#include <memory>

namespace seaside {

enum class SceneError { invalid_arguments, allocation, output_attachment };
struct SceneImageRelease {
    void operator()(wlr_buffer *buffer) const noexcept;
};
using SceneImage = std::unique_ptr<wlr_buffer, SceneImageRelease>;

// XDG and scene mechanism. Handles and callbacks belong to the display thread.
// Keep the owner alive until dispatch stops or the display is destroyed: the
// shell global itself is display-owned. Destruction after display teardown is safe.
class Scene final {
  public:
    static std::expected<std::unique_ptr<Scene>, SceneError>
    create(wl_display *display, wlr_compositor *compositor = nullptr) noexcept;
    ~Scene() noexcept;
    Scene(const Scene &) = delete;
    Scene &operator=(const Scene &) = delete;

    std::expected<void, SceneError> add_output(wlr_output *output) noexcept;
    bool place_output(wlr_output *output, int x, int y) noexcept;
    // Stops drawing the output but keeps its global until remove_output.
    void detach_output(wlr_output *output) noexcept;
    void remove_output(wlr_output *output) noexcept;
    // Replaces the desktop with a plain colour and the lock screen's surfaces.
    bool lock(seaside_scene_lock_fn changed, void *data) noexcept;
    void unlock() noexcept;
    // Stays locked but stops calling back.
    void lock_unwatch() noexcept;
    // Whether no output still shows a frame from before the lock.
    bool lock_covers() const noexcept;
    void lock_retry() noexcept;
    void lock_blank(bool (*blank)(wlr_output *output, void *data), void *data) noexcept;
    void lock_abandoned(bool abandoned) noexcept;
    bool add_lock_surface(wlr_session_lock_surface_v1 *surface) noexcept;
    wlr_surface *lock_keyboard(double x, double y) const noexcept;
    // Attach once the compositor exists, before dispatching client surfaces.
    void watch_surfaces(wlr_compositor *compositor) noexcept;
    void set_linux_dmabuf(wlr_linux_dmabuf_v1 *dmabuf) noexcept;
    void set_titlebars(bool visible) noexcept;
    void set_border_colors(std::uint32_t active, std::uint32_t inactive) noexcept;
    void set_corner_radius(int radius) noexcept;
    void set_dark_appearance(bool dark) noexcept;
    void set_render_policy(bool direct_scanout, seaside_tearing_mode tearing, bool night_light,
                           int temperature_kelvin) noexcept;
    void set_blur(bool enabled, double strength, int passes) noexcept;
    void set_animations(const seaside_scene_animations &animations) noexcept;
    void begin_workspace_switch(seaside_scene_rect output, int direction) noexcept;
    void end_workspace_switch() noexcept;
    bool animating() const noexcept;
    void set_failure_handler(seaside_scene_failure_fn callback, void *data) noexcept;
    void set_frame_observer(seaside_scene_frame_fn callback, void *data) noexcept;
    void set_before_frame(seaside_scene_before_frame_fn callback, void *data) noexcept;
    // False when the output is disabled and cannot deliver the frame.
    bool schedule_frame(wlr_output *output) noexcept;
    void set_input_flush(wlr_seat *seat, seaside_scene_input_flush_fn flush, void *data) noexcept;
    void set_xwayland(seaside_scene_is_xwayland_fn is_xwayland, void *data) noexcept;
    void set_adaptive_sync_handler(seaside_scene_adaptive_sync_fn callback, void *data) noexcept;
    bool request_adaptive_sync(wlr_output *output, bool enabled) noexcept;
    void cancel_adaptive_sync(wlr_output *output) noexcept;
    bool adaptive_sync_pending(wlr_output *output) const noexcept;
    wl_event_loop *event_loop() const noexcept;
    seaside_scene_render_status render_status(wlr_output *output) const noexcept;
    static std::expected<SceneImage, SceneError> prepare_wallpaper(Wallpaper wallpaper) noexcept;
    void set_wallpaper(SceneImage image) noexcept;
    void set_config_error(const std::optional<Diagnostic> &error) noexcept;
    seaside_scene_snapshot snapshot() const noexcept;
    void set_window_handler(seaside_scene_window_fn handler, void *data) noexcept;
    void set_layer_handler(seaside_layer_output_fn focused_output, seaside_layer_changed_fn changed,
                           seaside_layer_hidden_fn hidden, void *data) noexcept;
    seaside_scene_rect layer_work_area(wlr_output *output, seaside_scene_rect bounds,
                                       bool fullscreen) noexcept;
    void set_overlays_over_fullscreen(bool shown) noexcept;
    void dismiss_unfocused_grabs(wlr_surface *target) noexcept;
    void select_layer(wlr_surface *surface) noexcept;
    wlr_surface *layer_keyboard_focus(wlr_output *focused_output) noexcept;
    wlr_output *visible_output(wlr_surface *surface) const noexcept;
    bool enable_window_capture(wlr_allocator *allocator, wlr_renderer *renderer,
                               wlr_ext_image_copy_capture_manager_v1 *copy) noexcept;
    bool window_capture_client_ready(pid_t pid, uid_t uid) const noexcept;
    std::optional<seaside_window_capture_info> window_capture_info(std::uint64_t id) const noexcept;
    std::optional<std::uint64_t> window_capture_frame_id(std::uint64_t id) const noexcept;
    void capture_pointer(double x, double y) noexcept;
    void place_window(std::uint64_t id, const seaside_scene_window_placement &placement) noexcept;
    std::uint32_t configure_tiled_window(std::uint64_t id, seaside_scene_rect geometry) noexcept;
    bool window_size_pending(std::uint64_t id) const noexcept;
    bool settled_floating_window(std::uint64_t id) const noexcept;
    seaside_scene_rect window_content_geometry(std::uint64_t id) const noexcept;
    void set_fit_resize_buffer(std::uint64_t id, bool fit) noexcept;
    void set_window_activated(std::uint64_t id, bool activated) noexcept;
    wlr_surface *window_surface(std::uint64_t id) noexcept;
    bool close_window(std::uint64_t id) noexcept;
    seaside_scene_size_limits window_size_limits(std::uint64_t id) noexcept;
    seaside_scene_window_metadata window_metadata(std::uint64_t id) noexcept;
    pid_t window_pid(std::uint64_t id) noexcept;
    void publish_window_text(std::uint64_t id) noexcept;
    bool window_at(double x, double y, seaside_scene_target &target) noexcept;
    bool pointer_content(wlr_surface *surface, seaside_pointer_content &content) noexcept;
    void set_drag_icon(wlr_drag_icon *icon) noexcept;
    void move_drag_icon(int x, int y) noexcept;
    void set_input_popup(wlr_input_popup_surface_v2 *popup, wlr_surface *focus,
                         const wlr_box *cursor) noexcept;
    bool watch_client(pid_t pid, seaside_scene_focus_fn focus, void *data) noexcept;
    void clear_client_watch() noexcept;

  private:
    struct Appearance;
    struct BridgeRelease {
        void operator()(seaside_scene_bridge *bridge) const noexcept;
    };

    Scene() noexcept;
    std::unique_ptr<seaside_scene_bridge, BridgeRelease> bridge_;
    std::unique_ptr<Appearance> appearance_;
};

} // namespace seaside

#endif
