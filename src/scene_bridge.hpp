#ifndef SEASIDE_SCENE_BRIDGE_H
#define SEASIDE_SCENE_BRIDGE_H

#include "cursor_layout.hpp"
#include "tearing_mode.hpp"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct wl_display;
struct wl_event_loop;
struct wlr_allocator;
struct wlr_buffer;
struct wlr_box;
struct wlr_compositor;
struct wlr_drag_icon;
struct wlr_ext_image_copy_capture_manager_v1;
struct wlr_input_popup_surface_v2;
struct wlr_linux_dmabuf_v1;
struct wlr_output;
struct wlr_renderer;
struct wlr_seat;
struct wlr_seat_client;
struct wlr_session_lock_surface_v1;
struct wlr_surface;
struct seaside_scene_bridge;

typedef void (*seaside_scene_focus_fn)(void *data, struct wlr_surface *surface);
typedef void (*seaside_scene_image_release_fn)(void *data);
typedef struct wlr_output *(*seaside_layer_output_fn)(void *data);
/* work_area_changed is false when only the shown layers changed: a layer
 * without a reservation appeared, disappeared or changed its keyboard mode. */
typedef void (*seaside_layer_changed_fn)(void *data, bool work_area_changed);
typedef void (*seaside_layer_hidden_fn)(void *data, struct wlr_surface *root);

struct seaside_scene_rect {
    int x, y, width, height;
};

enum seaside_output_support {
    SEASIDE_OUTPUT_UNKNOWN,
    SEASIDE_OUTPUT_UNSUPPORTED,
    SEASIDE_OUTPUT_SUPPORTED
};

struct seaside_scene_render_status {
    enum seaside_output_support tearing, night_light;
    bool tearing_applied, night_light_applied;
    /* The applied tearing was forced by SEASIDE_TEARING_ALWAYS: the window
       did not ask for it. */
    bool tearing_forced;
    const char *tearing_reason, *night_light_reason;
    const char *backend, *frame_state, *presentation_mode, *fallback_reason;
};

struct seaside_scene_frame_observation {
    const char *event;
    const char *presentation_mode;
    uint32_t commit_seq;
    bool succeeded;
    bool tearing;
    /* Monotonic presentation feedback. Zero means unavailable. */
    uint64_t presentation_ns;
    /* A commit that showed the previous composed buffer again because the
     * frame had no damage. No render pass ran for it. */
    bool reused;
};

typedef void (*seaside_scene_frame_fn)(void *data, struct wlr_output *output,
                                       const struct seaside_scene_frame_observation *observation);
typedef void (*seaside_scene_before_frame_fn)(void *data, struct wlr_output *output);
/* Reports an adaptive-sync request that rode a buffer commit, or that a
 * composed retry also failed. Runs inside the output frame handler. */
typedef void (*seaside_scene_adaptive_sync_fn)(void *data, struct wlr_output *output, bool applied);

enum seaside_scene_window_event_kind {
    SEASIDE_WINDOW_CREATED,
    SEASIDE_WINDOW_INITIAL_COMMIT,
    SEASIDE_WINDOW_MAPPED,
    SEASIDE_WINDOW_POPUP_PRESENTING,
    SEASIDE_WINDOW_UNMAPPED,
    SEASIDE_WINDOW_DESTROYED,
    SEASIDE_WINDOW_COMMITTED,
    SEASIDE_WINDOW_PARENT_CHANGED,
    SEASIDE_WINDOW_METADATA_CHANGED,
    SEASIDE_WINDOW_MAXIMIZE_REQUESTED,
    SEASIDE_WINDOW_FULLSCREEN_REQUESTED,
    SEASIDE_WINDOW_ATTENTION_REQUESTED,
    SEASIDE_WINDOW_MOVE_REQUESTED,
    SEASIDE_WINDOW_RESIZE_REQUESTED,
};

enum seaside_scene_resize_edge {
    SEASIDE_RESIZE_TOP = 1,
    SEASIDE_RESIZE_BOTTOM = 2,
    SEASIDE_RESIZE_LEFT = 4,
    SEASIDE_RESIZE_RIGHT = 8,
};

struct seaside_scene_window_event {
    enum seaside_scene_window_event_kind kind;
    uint64_t id, parent;
    struct seaside_scene_rect geometry;
    bool enabled;
    bool ordinary_commit;
    struct wlr_seat_client *seat_client;
    /* The XDG configure for a map/commit, or the input serial for a gesture. */
    uint32_t serial;
    uint32_t resize_edges;
    struct wl_client *client;
};

/* CREATED returns the logical ID. For a scoped launch, MAPPED and
 * POPUP_PRESENTING return that ID when background presentation is allowed. */
typedef uint64_t (*seaside_scene_window_fn)(void *data,
                                            const struct seaside_scene_window_event *event);

struct seaside_scene_window_placement {
    struct seaside_scene_rect geometry, output, clip;
    uint64_t stacking;
    int border_width;
    bool visible, activated, maximized, fullscreen, stretch_fullscreen, tiled, resize, resizing;
    bool fit_resize_buffer;
    bool unconstrained_restore;
    bool interactive_resize;
    bool unclipped_move;
    /* Show the new geometry at once, as while the pointer drags a window. */
    bool instant;
};

struct seaside_scene_target {
    struct wlr_surface *surface;
    uint64_t id;
    double sx, sy;
    /* Input: ignore the layers above the windows. */
    bool below_layers = false;
};

struct seaside_scene_size_limits {
    int min_width, min_height, max_width, max_height;
};

struct seaside_scene_window_metadata {
    const char *app_id, *title;
    const char *icon_name, *icon_png_base64;
    /* Counts icon changes. */
    uint64_t icon_revision;
    /* Names the window in ext_foreign_toplevel_list_v1. Null while unmapped. */
    const char *identifier;
};

struct seaside_scene_snapshot {
    size_t live_toplevels;
    size_t mapped_toplevels;
    size_t outputs;
    uint64_t initial_configures;
    uint64_t buffer_commits;
    uint64_t map_events;
    uint64_t unmap_events;
    uint64_t destroyed_toplevels;
    uint64_t window_placements;
    uint64_t layer_arranges;
    uint64_t frames;
    uint64_t failed_frames;
    bool failed;
};

void seaside_scene_set_linux_dmabuf(struct seaside_scene_bridge *scene,
                                    struct wlr_linux_dmabuf_v1 *dmabuf);
void seaside_scene_watch_surfaces(struct seaside_scene_bridge *scene,
                                  struct wlr_compositor *compositor);
void seaside_scene_set_titlebars(struct seaside_scene_bridge *scene, bool visible);
void seaside_scene_set_border_colors(struct seaside_scene_bridge *scene, uint32_t active,
                                     uint32_t inactive);
/* Rounds the corners of ordinary windows and their borders, in logical
 * pixels. 0 keeps them square. Fullscreen and maximized windows stay square. */
void seaside_scene_set_corner_radius(struct seaside_scene_bridge *scene, int radius);
void seaside_scene_set_render_policy(struct seaside_scene_bridge *scene, bool direct_scanout,
                                     enum seaside_tearing_mode tearing, bool night_light,
                                     int temperature_kelvin);
enum seaside_scene_animation_curve {
    SEASIDE_ANIMATION_LINEAR,
    SEASIDE_ANIMATION_EASE_OUT_CUBIC,
    SEASIDE_ANIMATION_EASE_OUT_QUINT,
    SEASIDE_ANIMATION_EASE_OUT_EXPO,
};

enum seaside_scene_workspace_animation {
    SEASIDE_WORKSPACE_SLIDE,
    SEASIDE_WORKSPACE_SLIDE_VERTICAL,
    SEASIDE_WORKSPACE_FADE,
};

/* Durations in milliseconds before the speed multiplier. Zero turns that
 * kind off. Only the drawing animates: input, focus and layout do not wait. */
struct seaside_scene_animations {
    bool enabled;
    double speed;
    uint32_t window_ms, layout_ms, workspace_ms;
    enum seaside_scene_animation_curve curve;
    enum seaside_scene_workspace_animation workspace;
};

void seaside_scene_set_animations(struct seaside_scene_bridge *scene,
                                  const struct seaside_scene_animations *animations);
/* Brackets the placements for a workspace switch on one output. direction is
 * positive when the new workspace follows the old one. */
void seaside_scene_begin_workspace_switch(struct seaside_scene_bridge *scene,
                                          struct seaside_scene_rect output, int direction);
void seaside_scene_end_workspace_switch(struct seaside_scene_bridge *scene);
/* Whether any window is still animating. */
bool seaside_scene_animating(const struct seaside_scene_bridge *scene);
void seaside_scene_set_blur(struct seaside_scene_bridge *scene, bool enabled, double strength,
                            int passes);
typedef void (*seaside_scene_failure_fn)(void *data);
/* The snapshot now reports a failure. Called in the middle of the failed
 * operation, so the callback must not use the scene. */
void seaside_scene_set_failure_handler(struct seaside_scene_bridge *scene,
                                       seaside_scene_failure_fn callback, void *data);
void seaside_scene_set_frame_observer(struct seaside_scene_bridge *scene,
                                      seaside_scene_frame_fn callback, void *data);
void seaside_scene_set_before_frame(struct seaside_scene_bridge *scene,
                                    seaside_scene_before_frame_fn callback, void *data);
bool seaside_scene_schedule_frame(struct wlr_output *output);
typedef void (*seaside_scene_input_flush_fn)(void *data);
/* Each repaint first calls flush, which writes input already queued for the
 * seat's clients. The scene forgets both when the seat is destroyed. */
void seaside_scene_set_input_flush(struct seaside_scene_bridge *scene, struct wlr_seat *seat,
                                   seaside_scene_input_flush_fn flush, void *data);
typedef bool (*seaside_scene_is_xwayland_fn)(void *data, pid_t client);
/* Hidden windows of the client this names get the "suspended" state. The X11
 * bridge needs it to deactivate hidden games. Others do not get it, because
 * toolkits may stop drawing a window that is still captured or automated. */
void seaside_scene_set_xwayland(struct seaside_scene_bridge *scene,
                                seaside_scene_is_xwayland_fn is_xwayland, void *data);
void seaside_scene_set_adaptive_sync_handler(struct seaside_scene_bridge *scene,
                                             seaside_scene_adaptive_sync_fn callback, void *data);
/* Apply adaptive sync on the output's next buffer commit, which stays a
 * non-blocking page flip. That commit is never an asynchronous flip. False
 * means the scene does not present this output. */
bool seaside_scene_request_adaptive_sync(struct seaside_scene_bridge *scene,
                                         struct wlr_output *output, bool enabled);
void seaside_scene_cancel_adaptive_sync(struct seaside_scene_bridge *scene,
                                        struct wlr_output *output);
bool seaside_scene_adaptive_sync_pending(const struct seaside_scene_bridge *scene,
                                         struct wlr_output *output);
struct wl_event_loop *seaside_scene_event_loop(const struct seaside_scene_bridge *scene);
struct seaside_scene_render_status
seaside_scene_get_render_status(const struct seaside_scene_bridge *scene,
                                struct wlr_output *output);

struct seaside_scene_bridge *seaside_scene_create(struct wl_display *display);
void seaside_scene_destroy(struct seaside_scene_bridge *scene);
/* The borrowed icon removes its own scene node on destruction. Drag icons
 * are rendered above windows and are excluded from pointer hit-testing. */
void seaside_scene_set_drag_icon(struct seaside_scene_bridge *scene, struct wlr_drag_icon *icon);
void seaside_scene_move_drag_icon(struct seaside_scene_bridge *scene, int x, int y);
void seaside_scene_set_input_popup(struct seaside_scene_bridge *scene,
                                   struct wlr_input_popup_surface_v2 *popup,
                                   struct wlr_surface *focus, const struct wlr_box *cursor);
/* Output mode, renderer initialization and cursor policy belong to the caller.
 * This owns only the scene viewport and its frame/destroy listeners. */
bool seaside_scene_add_output(struct seaside_scene_bridge *scene, struct wlr_output *output);
bool seaside_scene_place_output(struct seaside_scene_bridge *scene, struct wlr_output *output,
                                int x, int y);
/* Stops drawing the output but keeps its global, so clients can still be told
 * what leaves it. Follow with seaside_scene_remove_output. */
void seaside_scene_detach_output(struct seaside_scene_bridge *scene, struct wlr_output *output);
void seaside_scene_remove_output(struct seaside_scene_bridge *scene, struct wlr_output *output);

/* While locked, every output shows a plain colour with the lock screen's
 * surfaces on top, and nothing else can be drawn or hit. A new output starts
 * that way. The callback runs when seaside_scene_lock_covers may have changed;
 * it must not call back into the scene. False changes nothing. */
typedef void (*seaside_scene_lock_fn)(void *data);
bool seaside_scene_lock(struct seaside_scene_bridge *scene, seaside_scene_lock_fn changed,
                        void *data);
void seaside_scene_unlock(struct seaside_scene_bridge *scene);
/* Stays locked but stops calling back. */
void seaside_scene_lock_unwatch(struct seaside_scene_bridge *scene);
/* Whether every output is dark or has shown a frame drawn after the lock. */
bool seaside_scene_lock_covers(const struct seaside_scene_bridge *scene);
/* Draws again where a frame was lost or refused. */
void seaside_scene_lock_retry(struct seaside_scene_bridge *scene);
/* For monitors that show the desktop and take no new frame. The function returns
 * whether it made one dark, and must not remove it. */
void seaside_scene_lock_blank(struct seaside_scene_bridge *scene,
                              bool (*blank)(struct wlr_output *output, void *data), void *data);
/* The lock screen has gone, so only the plain colour is left. */
void seaside_scene_lock_abandoned(struct seaside_scene_bridge *scene, bool abandoned);
bool seaside_scene_add_lock_surface(struct seaside_scene_bridge *scene,
                                    struct wlr_session_lock_surface_v1 *surface);
/* The lock surface that takes the keyboard, preferably the one at the point. */
struct wlr_surface *seaside_scene_lock_keyboard(const struct seaside_scene_bridge *scene, double x,
                                                double y);
struct seaside_scene_snapshot seaside_scene_get_snapshot(const struct seaside_scene_bridge *scene);

/* Successful creation holds the supplied pixel owner until the last scene
 * reference is released. Drop the producer reference or transfer it to the
 * wallpaper or banner setter. Pixels stay immutable until release. */
struct wlr_buffer *seaside_scene_create_image(int width, int height, const uint8_t *pixels,
                                              seaside_scene_image_release_fn release, void *owner);
void seaside_scene_drop_image(struct wlr_buffer *buffer);
void seaside_scene_set_wallpaper(struct seaside_scene_bridge *scene, struct wlr_buffer *buffer);
void seaside_scene_set_banner(struct seaside_scene_bridge *scene, struct wlr_output *output,
                              struct wlr_buffer *buffer, int logical_height);
void seaside_scene_set_window_handler(struct seaside_scene_bridge *scene,
                                      seaside_scene_window_fn handler, void *data);
void seaside_scene_set_layer_handler(struct seaside_scene_bridge *scene,
                                     seaside_layer_output_fn focused_output,
                                     seaside_layer_changed_fn changed,
                                     seaside_layer_hidden_fn hidden, void *data);
struct seaside_scene_rect seaside_scene_layer_work_area(struct seaside_scene_bridge *scene,
                                                        struct wlr_output *output,
                                                        struct seaside_scene_rect bounds,
                                                        bool fullscreen);
/* Whether the overlay layer stays visible above a fullscreen window. */
void seaside_scene_set_overlays_over_fullscreen(struct seaside_scene_bridge *scene, bool shown);
void seaside_scene_dismiss_unfocused_grabs(struct seaside_scene_bridge *scene,
                                           struct wlr_surface *target);
void seaside_scene_select_layer(struct seaside_scene_bridge *scene, struct wlr_surface *surface);
struct wlr_surface *seaside_scene_layer_keyboard_focus(struct seaside_scene_bridge *scene,
                                                       struct wlr_output *focused_output);
struct wlr_output *seaside_scene_visible_output(const struct seaside_scene_bridge *scene,
                                                struct wlr_surface *surface);
/* Install the selected-window protocols before dispatching client maps. */
bool seaside_scene_enable_window_capture(struct seaside_scene_bridge *scene,
                                         struct wlr_allocator *allocator,
                                         struct wlr_renderer *renderer,
                                         struct wlr_ext_image_copy_capture_manager_v1 *copy);
bool seaside_scene_window_capture_client_ready(const struct seaside_scene_bridge *scene, pid_t pid,
                                               uid_t uid);
struct seaside_window_capture_info {
    const char *identifier;
    uint64_t frame_id;
    struct seaside_scene_rect surface;
    int width, height;
};
bool seaside_scene_get_window_capture_info(const struct seaside_scene_bridge *scene, uint64_t id,
                                           struct seaside_window_capture_info *info);
void seaside_scene_capture_pointer(struct seaside_scene_bridge *scene, double x, double y);
void seaside_scene_place_window(struct seaside_scene_bridge *scene, uint64_t id,
                                const struct seaside_scene_window_placement *placement);
uint32_t seaside_scene_configure_tiled_window(struct seaside_scene_bridge *scene, uint64_t id,
                                              struct seaside_scene_rect geometry);
bool seaside_scene_window_size_pending(const struct seaside_scene_bridge *scene, uint64_t id);
bool seaside_scene_settled_floating_window(const struct seaside_scene_bridge *scene, uint64_t id);
struct seaside_scene_rect
seaside_scene_window_content_geometry(const struct seaside_scene_bridge *scene, uint64_t id);
void seaside_scene_set_fit_resize_buffer(struct seaside_scene_bridge *scene, uint64_t id, bool fit);
void seaside_scene_set_window_activated(struct seaside_scene_bridge *scene, uint64_t id,
                                        bool activated);
struct wlr_surface *seaside_scene_window_surface(struct seaside_scene_bridge *scene, uint64_t id);
bool seaside_scene_close_window(struct seaside_scene_bridge *scene, uint64_t id);
struct seaside_scene_size_limits
seaside_scene_window_size_limits(struct seaside_scene_bridge *scene, uint64_t id);
/* Borrowed toplevel strings are valid until the next Wayland dispatch. */
struct seaside_scene_window_metadata
seaside_scene_get_window_metadata(struct seaside_scene_bridge *scene, uint64_t id);
/* The process of the window's client, or 0. */
pid_t seaside_scene_window_pid(struct seaside_scene_bridge *scene, uint64_t id);
/* Tells clients that list capturable windows about a new title or app ID.
 * The scene leaves this to the window handler, which can group fast changes. */
void seaside_scene_publish_window_text(struct seaside_scene_bridge *scene, uint64_t id);
/* Set target->surface to resolve an implicit grab or constrained surface. */
bool seaside_scene_window_at(struct seaside_scene_bridge *scene, double x, double y,
                             struct seaside_scene_target *target);
bool seaside_scene_pointer_content(struct seaside_scene_bridge *scene, struct wlr_surface *surface,
                                   struct seaside_pointer_content *content);
/* Watch future maps from one owned client process. The focus callback gets a
 * borrowed mapped surface, then NULL when focus ends. Callbacks run on the
 * display owner thread and must return without reentering this API, destroying
 * the scene or throwing. Clear the watch before reaping the child or
 * releasing the callback target. */
bool seaside_scene_watch_client(struct seaside_scene_bridge *scene, pid_t pid,
                                seaside_scene_focus_fn focus, void *data);
void seaside_scene_clear_client_watch(struct seaside_scene_bridge *scene);

namespace seaside {

class SceneAppearanceObserver {
  public:
    // Width zero reports removal or a viewport no longer eligible to draw.
    virtual void viewport_changed(wlr_output *output, int width, float scale) noexcept = 0;

  protected:
    ~SceneAppearanceObserver() = default;
};

// The observer is borrowed through its last viewport notification.
void set_scene_appearance_observer(seaside_scene_bridge *scene,
                                   SceneAppearanceObserver *observer) noexcept;

} // namespace seaside

#endif
