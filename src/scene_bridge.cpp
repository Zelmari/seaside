#include "scene_bridge.hpp"

#include "animation.hpp"
#include "automation_seat_visibility.hpp"
#include "background_effect.hpp"
#include "cursor_generation.hpp"
#include "layer_scene.hpp"
#include "lock_scene.hpp"
#include "popup_grab.hpp"
#include "popup_scene.hpp"
#include "scene_blur.hpp"
#include "scene_blur_gles.hpp"
#include "window_capture.hpp"
#include "window_corners.hpp"
#include "wlr_compat.hpp"
#include "wlr_input_method_compat.hpp"
#include "wlr_scene_compat.hpp"
#include "wlroots_bridge.hpp"
#include "workspace_launch.hpp"

#include <algorithm>
#include <drm_fourcc.h>
#include <glib.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <math.h>
#include <memory>
#include <new>
#include <png.h>
#include <span>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/ioctl.h>
#include <time.h>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wayland-server-core.h>
#include <xf86drm.h>

extern "C" {
#include <wlr/backend/drm.h>
#include <wlr/backend/headless.h>
#include <wlr/config.h>
#include <wlr/version.h>
#if WLR_HAS_GLES2_RENDERER
#include <GLES2/gl2.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#endif
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_xdg_toplevel_icon_v1.h>
#include <wlr/util/edges.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
}

static_assert(std::is_standard_layout_v<wlr_scene_node>);
static_assert(std::is_standard_layout_v<wlr_xdg_popup>);
static_assert(std::is_standard_layout_v<wlr_xdg_toplevel_icon_v1_buffer>);

struct SceneListener {
    wl_listener listener;
    seaside_scene_bridge *scene;

    void connect(wl_signal &signal, seaside_scene_bridge &owner,
                 void (*notify)(wl_listener *, void *) noexcept) noexcept {
        scene = &owner;
        listener.notify = notify;
        wl_signal_add(&signal, &listener);
    }

    static seaside_scene_bridge *owner(wl_listener *listener) noexcept {
        return reinterpret_cast<SceneListener *>(listener)->scene;
    }
};
static_assert(std::is_standard_layout_v<SceneListener>);

struct seaside_scene_bridge {
    struct wl_display *display;
    struct wlr_scene *scene;
    struct wlr_scene_tree *backgrounds, *windows, *drag_icons, *decorations;
    struct wlr_scene_tree *input_popups;
    struct wlr_buffer *wallpaper;
    struct wlr_xdg_shell *shell;
    struct wlr_xdg_activation_v1 *activation;
    SceneListener new_decoration;
    SceneListener set_icon, icon_manager_destroy;
    struct wlr_tearing_control_manager_v1 *tearing;
    struct wlr_content_type_manager_v1 *content_type;
    struct seaside_window_capture *capture;
    struct seaside_layer_scene *layers;
    double cursor_x, cursor_y;
    bool cursor_known;
    struct wl_list views;
    std::unordered_map<uint64_t, struct scene_view *> views_by_id;
    struct wl_list popups;
    struct wl_list input_popup_views;
    struct wl_list outputs;
    SceneListener new_toplevel;
    SceneListener new_popup;
    SceneListener shell_destroy;
    SceneListener activation_destroy, request_activation;
    struct seaside_scene_snapshot snapshot;
    seaside_scene_window_fn window;
    void *window_data;
    seaside::SceneAppearanceObserver *appearance;
    struct scene_view *focused_view;
    pid_t watched_pid;
    seaside_scene_focus_fn focus;
    void *focus_data;
    bool attached;
    bool titlebars;
    uint32_t active_border_color, inactive_border_color;
    // Logical pixels; 0 keeps windows square.
    int corner_radius;
    struct corner_image {
        seaside::CornerShape shape;
        uint32_t rgb;
        struct wlr_buffer *buffer;
    };
    // Borders of the same look share their corner pieces.
    std::vector<corner_image> corner_images;
    bool direct_scanout, night_light;
    enum seaside_tearing_mode tearing_mode;
    int temperature_kelvin;
    double blur_strength;
    int blur_passes;
    struct wl_event_source *blur_check;
    struct wl_list blur_surfaces;
    SceneListener blur_new_surface, blur_compositor_destroy;
    seaside_scene_failure_fn on_failure;
    void *on_failure_data;
    seaside_scene_frame_fn frame_observer;
    void *frame_observer_data;
    seaside_scene_before_frame_fn before_frame;
    void *before_frame_data;
    struct wlr_seat *input_seat;
    SceneListener input_seat_destroy;
    seaside_scene_input_flush_fn input_flush;
    void *input_flush_data;
    seaside_scene_adaptive_sync_fn adaptive_sync_done;
    void *adaptive_sync_data;
    struct wl_event_source *parting_frames;
    seaside_scene_is_xwayland_fn is_xwayland;
    void *is_xwayland_data;
    // Set while the session is locked. The desktop's own tree is then off.
    std::unique_ptr<seaside::LockScene> lock;
    seaside_scene_lock_fn lock_changed;
    void *lock_changed_data;
    struct seaside_scene_animations animations;
    // Something animates: frames keep coming until it ends.
    bool animating;
    std::vector<std::unique_ptr<struct closing_window>> closing;
    std::vector<std::pair<struct seaside_scene_rect, int>> workspace_switches;
};

struct window_projection {
    double scale_x, scale_y;
    int x, y;
};

// Keep wlroots' commit-driven subsurface geometry in its own branch. During a
// projection only the display branch is visible; both use the same scene root.
struct projection_branches {
    struct wlr_scene_tree *native, *display;
};

struct scene_view {
    struct seaside_scene_bridge *owner;
    struct wlr_xdg_toplevel *toplevel;
    struct wlr_xdg_toplevel_icon_v1 *pending_icon;
    std::string icon_name, icon_png_base64;
    uint64_t icon_revision;
    bool icon_dirty;
    struct wlr_xdg_toplevel_decoration_v1 *decoration;
    struct wl_listener request_decoration, decoration_destroy;
    struct seaside_window_source *capture;
    struct wlr_scene_tree *tree;
    struct wlr_scene_tree *xdg_tree, *popup_tree;
    struct projection_branches branches;
    // Null if it could not be allocated.
    struct seaside_blur_host *blur;
    struct wlr_scene_rect *fullscreen_background;
    struct wlr_scene_rect *borders[4];
    // Rounded border corners, above the content so their soft inner edge
    // covers its cut. The images are borrowed from the scene's cache.
    struct wlr_scene_buffer *corners[4];
    struct wlr_buffer *corner_images[4];
    struct wl_list link;
    struct wl_listener commit;
    struct wl_listener map;
    struct wl_listener unmap;
    // Runs before the scene hides the surface, to copy its last frame.
    struct wl_listener closing_unmap;
    struct wl_listener destroy;
    struct wl_listener request_maximize;
    struct wl_listener request_fullscreen;
    struct wl_listener request_move;
    struct wl_listener request_resize;
    struct wl_listener set_parent;
    struct wl_listener set_title, set_app_id;
    struct seaside_scene_window_placement placement;
    struct window_projection projection;
    struct wlr_box source_clip;
    struct wlr_box resize_clip;
    struct wl_list projected_surfaces, popups;
    uint64_t id;
    uint32_t restore_serial, size_configure_serial;
    unsigned parting_frames;
    bool mapped;
    bool suspendable;
    // Animation. The placement stays the layout's; visual is drawn instead
    // while animating. A hiding window is no longer placed but still drawn.
    seaside::animation::Track track;
    struct seaside_scene_window_placement visual, hidden_base;
    float alpha, applied_alpha;
    bool animating, hiding, sliding, revealed;
};
static_assert(std::is_standard_layout_v<scene_view>);

// What is drawn for a view: its placement, or the animation's frame.
static const struct seaside_scene_window_placement &drawn(const struct scene_view *view) {
    return view->animating ? view->visual : view->placement;
}

static void start_closing(struct scene_view *view);
static void stop_view_animation(struct scene_view *view);
static void apply_view_alpha(struct scene_view *view);
static void advance_animations(struct seaside_scene_bridge *scene);
static void finish_animations(struct seaside_scene_bridge *scene);

// A closed window's last frame, kept while it fades out.
struct closing_window {
    struct piece {
        struct wlr_scene_node *node;
        double x, y, width, height;
        float color[4];
    };
    struct wlr_scene_tree *tree;
    seaside::animation::Track track;
    seaside::animation::Box base;
    std::vector<piece> pieces;
};

struct scene_popup {
    struct scene_view *view;
    struct wlr_xdg_popup *popup;
    struct seaside_popup_focus focus;
    struct wlr_scene_tree *tree;
    struct wlr_scene_tree *surface_tree;
    struct projection_branches branches;
    struct wlr_box source_clip;
    struct wl_list link, owner_link;
    struct wl_listener commit;
    struct wl_listener reposition;
    struct wl_listener destroy;
    struct wl_listener tree_destroy;
    bool awaiting_background_map;
};
static_assert(std::is_standard_layout_v<scene_popup>);

enum class LutRequest { clean, pending, retry };

// The hardware cursor as KMS last received it. wlroots puts the cursor plane
// in every atomic commit, and the kernel rejects an asynchronous flip whose
// cursor plane properties changed.
struct cursor_plane {
    uint64_t generation;
    const struct wlr_texture *texture;
    int x, y;
    int32_t hotspot_x, hotspot_y;
    bool operator==(const cursor_plane &) const = default;
};

// Buffer attributes whose change makes a driver reject an asynchronous flip,
// as amdgpu does for a new pitch or modifier.
struct flip_layout {
    bool scanout;
    uint32_t format;
    uint64_t modifier;
    uint32_t stride;
    int width, height;
    bool operator==(const flip_layout &) const = default;
};

// Asynchronous presentation for the current tearing candidate. A rejected
// flip falls back to a synchronized commit of the same buffer in the same
// frame. Consecutive clean rejections back off. The back-off belongs to the
// output: a change of candidate clears only tried and failures, and only a
// success or an output reconfiguration clears the back-off itself.
struct tearing_attempts {
    bool tried;
    struct flip_layout layout; // of the last attempt
    unsigned failures;
    uint64_t backoff_ns, retry_after_ns;
};

/* Time-based state for wlroots' scanout-format feedback debounce; see
 * settle_feedback. Seaside reads and writes the scene output's private
 * dmabuf_feedback_debounce counter, whose settled value is
 * DMABUF_FEEDBACK_DEBOUNCE_FRAMES in types/scene/wlr_scene.c. Both are
 * internals of the vendored release: recheck them when it changes. */
static_assert(WLR_VERSION_NUM == ((0 << 16) | (20 << 8) | 2),
              "Recheck DMABUF_FEEDBACK_DEBOUNCE_FRAMES and wlr_scene_output's private "
              "dmabuf_feedback_debounce counter for this wlroots release");
constexpr uint8_t feedback_settled_frames = 30;
static_assert(sizeof(wlr_scene_output::WLR_PRIVATE.dmabuf_feedback_debounce) == 1,
              "wlroots changed the scene's feedback debounce counter");
// Into scanout: after 30 frames or 100 ms, whichever comes first, so a game
// settles at least as fast as before. Out of it: after 500 ms, at least 30
// frames, so a brief overlay at a high refresh rate does not flip a format.
constexpr uint64_t feedback_enter_ns = 100'000'000;
constexpr uint64_t feedback_leave_ns = 500'000'000;
constexpr uint64_t feedback_frame_cap_ns = feedback_leave_ns / feedback_settled_frames;
struct feedback_debounce {
    uint64_t last_ns;
    uint64_t progress_ns;
    unsigned progress_frames;
    bool scanout;
};

struct scene_output {
    struct seaside_scene_bridge *owner;
    struct wlr_scene_output *viewport;
    struct wlr_scene_buffer *wallpaper, *banner;
    struct wl_list link;
    struct wl_listener frame;
    struct wl_listener destroy;
    struct wl_listener commit;
    struct wl_listener present;
    struct wl_event_source *repaint;
    int width, height;
    int banner_width, banner_height, banner_logical_height;
    bool banner_fullscreen;
    float scale;
    struct seaside_scene_render_status render_status;
    uint32_t pending_commit;
    const char *pending_mode, *pending_fallback;
    bool pending_tearing, pending_forced;
    struct wlr_drm_syncobj_timeline *unsubmitted_scanout;
    struct wlr_drm_syncobj_timeline *composition_timeline;
    // The buffer of the last composed commit, kept so a frame with no damage
    // can show it again without rendering. The front_ fields record the
    // inputs other than damage that decided what that build rendered, and
    // why it was composed.
    struct wlr_buffer *front;
    const char *front_fallback;
    struct wl_array frame_consumers;
    uint64_t unsubmitted_point;
    uint64_t tearing_window;
    struct tearing_attempts tearing;
    struct cursor_plane committed_cursor;
    bool retry_composed, retry_frame;
    bool blur_active, front_blur;
    LutRequest lut_request;
    int front_render_locks;
    // An adaptive-sync change waiting for the next buffer commit.
    LutRequest sync_request;
    bool sync_enabled;
    struct feedback_debounce feedback;
};
static_assert(std::is_standard_layout_v<scene_output>);

struct scene_input_popup {
    struct seaside_scene_bridge *scene;
    struct wlr_input_popup_surface_v2 *role;
    struct wlr_surface *focus;
    struct wlr_scene_tree *tree;
    struct wl_list link;
    struct wl_listener destroy, tree_destroy, commit, focus_destroy;
    struct wlr_box cursor, last_relative;
    bool has_cursor, sent_rectangle;
};
static_assert(std::is_standard_layout_v<scene_input_popup>);

static void update_input_popups(struct seaside_scene_bridge *scene);

struct scene_image {
    struct wlr_buffer base;
    const uint8_t *pixels;
    seaside_scene_image_release_fn release;
    void *owner;
};
static_assert(std::is_standard_layout_v<scene_image>);

struct blur_surface {
    struct seaside_scene_bridge *scene;
    struct wlr_surface *source;
    struct wl_list link;
    struct wl_listener commit, unmap, destroy;
};
static_assert(std::is_standard_layout_v<blur_surface>);

static bool blur_outdated(struct scene_output *output);

static void check_blur(void *data) noexcept {
    auto *scene = static_cast<seaside_scene_bridge *>(data);
    scene->blur_check = nullptr;
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        // A frame that is due brings the blur up to date by itself. Ask for it
        // again, because nothing else does after the monitor refused it twice.
        struct wlr_output *handle = output->viewport->output;
        if (handle->enabled && (handle->needs_frame || blur_outdated(output))) {
            wlr_output_schedule_frame(handle);
        }
    }
}

// Call after a change that the scene may not see as damage: content hidden
// below an opaque window can still shine into a blur next to it, and a new
// blur region changes no content at all. Everything that changes before the
// event loop goes idle is checked once.
static void blur_may_change(struct seaside_scene_bridge *scene) {
    if (scene->blur_strength > 0 && !scene->blur_check) {
        scene->blur_check =
            wl_event_loop_add_idle(wl_display_get_event_loop(scene->display), check_blur, scene);
    }
}

static void damage_native_viewport(struct wlr_scene *scene, struct wlr_surface *surface);

static void watched_surface_commit(struct wl_listener *listener, void *) noexcept {
    struct blur_surface *surface = wl_container_of(listener, surface, commit);
    damage_native_viewport(surface->scene->scene, surface->source);
    blur_may_change(surface->scene);
}

static void blur_surface_unmap(struct wl_listener *listener, void *) noexcept {
    struct blur_surface *surface = wl_container_of(listener, surface, unmap);
    blur_may_change(surface->scene);
}

static void remove_blur_surface(struct blur_surface *surface) {
    wl_list_remove(&surface->link);
    wl_list_remove(&surface->commit.link);
    wl_list_remove(&surface->unmap.link);
    wl_list_remove(&surface->destroy.link);
    free(surface);
}

static void blur_surface_destroy(struct wl_listener *listener, void *) noexcept {
    struct blur_surface *surface = wl_container_of(listener, surface, destroy);
    blur_may_change(surface->scene);
    remove_blur_surface(surface);
}

static void watch_surface(struct seaside_scene_bridge *scene, struct wlr_surface *surface) {
    struct blur_surface *watched = static_cast<blur_surface *>(calloc(1, sizeof(*watched)));
    if (!watched) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    watched->scene = scene;
    watched->source = surface;
    watched->commit.notify = watched_surface_commit;
    watched->unmap.notify = blur_surface_unmap;
    watched->destroy.notify = blur_surface_destroy;
    wl_list_insert(&scene->blur_surfaces, &watched->link);
    wl_signal_add(&surface->events.commit, &watched->commit);
    wl_signal_add(&surface->events.unmap, &watched->unmap);
    wl_signal_add(&surface->events.destroy, &watched->destroy);
}

static void blur_new_surface(struct wl_listener *listener, void *data) noexcept {
    watch_surface(SceneListener::owner(listener), static_cast<wlr_surface *>(data));
}

static void remove_blur_watches(struct seaside_scene_bridge *scene) {
    wl_list_remove(&scene->blur_new_surface.listener.link);
    wl_list_init(&scene->blur_new_surface.listener.link);
    wl_list_remove(&scene->blur_compositor_destroy.listener.link);
    wl_list_init(&scene->blur_compositor_destroy.listener.link);
    struct blur_surface *surface, *next;
    wl_list_for_each_safe(surface, next, &scene->blur_surfaces, link) {
        remove_blur_surface(surface);
    }
}

static void blur_compositor_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    auto *scene = SceneListener::owner(listener);
    remove_blur_watches(scene);
}

static void destroy_scene_image(struct wlr_buffer *base) noexcept {
    struct scene_image *image = wl_container_of(base, image, base);
    wlr_buffer_finish(base);
    image->release(image->owner);
    free(image);
}

static bool scene_image_data(struct wlr_buffer *base, uint32_t flags, void **data, uint32_t *format,
                             size_t *stride) noexcept {
    struct scene_image *image = wl_container_of(base, image, base);
    if (flags != WLR_BUFFER_DATA_PTR_ACCESS_READ) {
        return false;
    }
    *data = (void *)image->pixels;
    *format = DRM_FORMAT_XRGB8888;
    *stride = (size_t)base->width * 4;
    return true;
}

static void end_scene_image_data(struct wlr_buffer *base) noexcept {
    (void)base;
}

static const struct wlr_buffer_impl scene_image_impl = {
    .destroy = destroy_scene_image,
    .get_dmabuf = nullptr,
    .get_shm = nullptr,
    .begin_data_ptr_access = scene_image_data,
    .end_data_ptr_access = end_scene_image_data,
};

struct wlr_buffer *seaside_scene_create_image(int width, int height, const uint8_t *pixels,
                                              seaside_scene_image_release_fn release, void *owner) {
    struct scene_image *image = static_cast<scene_image *>(calloc(1, sizeof(*image)));
    if (!image) {
        return nullptr;
    }
    image->pixels = pixels;
    image->release = release;
    image->owner = owner;
    wlr_buffer_init(&image->base, &scene_image_impl, width, height);
    return &image->base;
}

void seaside_scene_drop_image(struct wlr_buffer *buffer) {
    if (buffer) {
        wlr_buffer_drop(buffer);
    }
}

static struct scene_view *find_view(const struct seaside_scene_bridge *scene, uint64_t id) {
    if (!scene || !id) {
        return nullptr;
    }
    const auto view = scene->views_by_id.find(id);
    return view == scene->views_by_id.end() ? nullptr : view->second;
}

static struct scene_view *toplevel_view(const struct seaside_scene_bridge *scene,
                                        const struct wlr_xdg_toplevel *toplevel) {
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        if (view->toplevel == toplevel) {
            return view;
        }
    }
    return nullptr;
}

static struct scene_popup *surface_popup(const struct seaside_scene_bridge *scene,
                                         const struct wlr_surface *surface) {
    struct scene_popup *popup;
    wl_list_for_each(popup, &scene->popups, link) {
        if (popup->popup->base->surface == surface) {
            return popup;
        }
    }
    return nullptr;
}

static int clamp_coordinate(int64_t value) {
    return (int)(value < INT_MIN ? INT_MIN : value > INT_MAX ? INT_MAX : value);
}

/* Clip in layout coordinates first so very distant scrolling columns do not
 * create oversized surface-local coordinates or off-output scene rectangles. */
static struct wlr_box intersection(struct seaside_scene_rect clip, int64_t x, int64_t y,
                                   int64_t width, int64_t height) {
    int64_t right = x + width, bottom = y + height;
    const int64_t clip_right = (int64_t)clip.x + clip.width;
    const int64_t clip_bottom = (int64_t)clip.y + clip.height;
    x = x > clip.x ? x : clip.x;
    y = y > clip.y ? y : clip.y;
    right = right < clip_right ? right : clip_right;
    bottom = bottom < clip_bottom ? bottom : clip_bottom;
    if (right <= x || bottom <= y) {
        return wlr_box{};
    }
    return wlr_box{clamp_coordinate(x), clamp_coordinate(y), (int)(right - x), (int)(bottom - y)};
}

static bool has_viewport(struct seaside_scene_rect rect) {
    return rect.width > 0 && rect.height > 0;
}

static int clamp_rounded_coordinate(double value) {
    return (int)fmax(INT_MIN, fmin(INT_MAX, value));
}

static bool is_projected(const struct scene_view *view) {
    return view->projection.scale_x > 0;
}

static void update_window_projection(struct scene_view *view) {
    const struct seaside_scene_window_placement &placement = drawn(view);
    const struct seaside_scene_rect box = placement.geometry;
    const struct wlr_box source = view->toplevel->base->geometry;
    view->projection = window_projection{};
    if ((!placement.fullscreen && !placement.fit_resize_buffer) || !has_viewport(box) ||
        wlr_box_empty(&source) || (box.width == source.width && box.height == source.height)) {
        return;
    }

    int width = box.width, height = box.height;
    if (placement.fullscreen && !placement.stretch_fullscreen) {
        const int64_t width_by_height = (int64_t)width * source.height;
        const int64_t height_by_width = (int64_t)height * source.width;
        if (width_by_height > height_by_width) {
            width = (int)fmax(1, round((double)height_by_width / source.height));
        } else {
            height = (int)fmax(1, round((double)width_by_height / source.width));
        }
    }
    view->projection = window_projection{
        .scale_x = (double)width / source.width,
        .scale_y = (double)height / source.height,
        .x = (box.width - width) / 2,
        .y = (box.height - height) / 2,
    };
}

/* Source geometry is relative to the window's own XDG geometry, regardless
 * of the current placement or the crop for a particular surface. */
static void view_source_position(const struct scene_view *view, double *x, double *y) {
    *x -= drawn(view).geometry.x;
    *y -= drawn(view).geometry.y;
    if (is_projected(view)) {
        *x = (*x - view->projection.x) / view->projection.scale_x;
        *y = (*y - view->projection.y) / view->projection.scale_y;
    }
}

static void source_node_position(const struct scene_view *view, const struct wlr_scene_node *node,
                                 int64_t *x, int64_t *y) {
    *x = 0;
    *y = 0;
    /* Native XDG/subsurface trees and popup anchors stay in source space. */
    while (node != &view->tree->node && !(view->popup_tree && node == &view->popup_tree->node)) {
        *x += node->x;
        *y += node->y;
        node = &node->parent->node;
    }
}

static void clip_toplevel(struct scene_view *view) {
    const struct seaside_scene_window_placement *placement = &drawn(view);
    const struct seaside_scene_rect viewport = placement->clip;
    const struct seaside_scene_rect box = placement->geometry;
    const struct wlr_box geometry = view->toplevel->base->geometry;
    view->source_clip = wlr_box{};
    view->resize_clip = wlr_box{};
    if (placement->fullscreen && has_viewport(box) && !wlr_box_empty(&geometry)) {
        view->source_clip = wlr_box{0, 0, geometry.width, geometry.height};
        wlr_scene_subsurface_tree_set_clip(&view->xdg_tree->node,
                                           is_projected(view) ? nullptr : &geometry);
        wlr_scene_node_set_enabled(&view->xdg_tree->node, true);
        return;
    }
    if (!has_viewport(viewport)) {
        wlr_scene_subsurface_tree_set_clip(&view->xdg_tree->node, nullptr);
        wlr_scene_node_set_enabled(&view->xdg_tree->node, !placement->tiled);
        return;
    }
    struct wlr_box clip = placement->tiled
                              ? intersection(viewport, box.x, box.y, box.width, box.height)
                              : wlr_box{viewport.x, viewport.y, viewport.width, viewport.height};
    if (clip.width <= 0 || clip.height <= 0) {
        wlr_scene_node_set_enabled(&view->xdg_tree->node, false);
        return;
    }
    const int64_t source_x = (int64_t)clip.x - box.x, source_y = (int64_t)clip.y - box.y;
    if (is_projected(view)) {
        /* Crop after scaling. Integer source-space clipping would otherwise
         * underfill or bleed past a partly visible scrolling tile. */
        view->resize_clip = wlr_box{clamp_coordinate(source_x), clamp_coordinate(source_y),
                                    clip.width, clip.height};
        if (placement->tiled) {
            view->source_clip = wlr_box{0, 0, geometry.width, geometry.height};
        }
        wlr_scene_subsurface_tree_set_clip(&view->xdg_tree->node, nullptr);
        wlr_scene_node_set_enabled(&view->xdg_tree->node, true);
        return;
    }
    view->source_clip =
        wlr_box{clamp_coordinate(source_x), clamp_coordinate(source_y), clip.width, clip.height};
    clip.x = clamp_coordinate(source_x + geometry.x);
    clip.y = clamp_coordinate(source_y + geometry.y);
    wlr_scene_subsurface_tree_set_clip(&view->xdg_tree->node, &clip);
    wlr_scene_node_set_enabled(&view->xdg_tree->node, true);
}

static void clip_view_popups(struct scene_view *view);
static void project_view_surfaces(struct scene_view *view);

struct projected_surface {
    struct scene_view *view;
    struct wlr_scene_surface *scene_surface;
    struct wlr_scene_buffer *display;
    uint32_t commit_seq;
    struct wlr_fbox source;
    int width, height;
    struct wl_listener commit, destroy, display_destroy, outputs, sample, frame;
    struct wlr_output *feedback_output;
    bool sent_feedback;
    struct wl_list link, order;
};
static_assert(std::is_standard_layout_v<projected_surface>);

static void projected_surface_coords(const struct projected_surface *projected, double *x,
                                     double *y) {
    *x = projected->source.x + *x * projected->source.width / projected->width;
    *y = projected->source.y + *y * projected->source.height / projected->height;
}

static bool projected_point_accepts_input(struct wlr_scene_buffer *buffer, double *x,
                                          double *y) noexcept {
    const struct projected_surface *projected =
        static_cast<const projected_surface *>(buffer->node.data);
    projected_surface_coords(projected, x, y);
    return wlr_surface_point_accepts_input(projected->scene_surface->surface, *x, *y);
}

static wlr_scene_surface *buffer_scene_surface(wlr_scene_buffer *buffer) {
    return buffer->point_accepts_input == projected_point_accepts_input
               ? static_cast<projected_surface *>(buffer->node.data)->scene_surface
               : wlr_scene_surface_try_from_buffer(buffer);
}

struct wlr_surface *seaside_scene_buffer_surface(struct wlr_scene_buffer *buffer) {
    const auto *surface = buffer_scene_surface(buffer);
    return surface ? surface->surface : nullptr;
}

static void projected_display_destroy(struct wl_listener *listener, void *) noexcept {
    struct projected_surface *projected = wl_container_of(listener, projected, display_destroy);
    // The native scene-surface handles visibility and presentation protocols
    // for the display node. Send suspension before disconnecting the relay.
    wlr_scene_node_set_enabled(&projected->display->node, false);
    projected->scene_surface->buffer->node.data = nullptr;
    wl_list_remove(&projected->outputs.link);
    wl_list_remove(&projected->sample.link);
    wl_list_remove(&projected->frame.link);
    wl_list_remove(&projected->commit.link);
    wl_list_remove(&projected->destroy.link);
    wl_list_remove(&projected->display_destroy.link);
    wl_list_remove(&projected->link);
    free(projected);
}

static void projected_node_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct projected_surface *projected = wl_container_of(listener, projected, destroy);
    wlr_scene_node_destroy(&projected->display->node);
}

static void projected_surface_commit(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct projected_surface *projected = wl_container_of(listener, projected, commit);
    project_view_surfaces(projected->view);
}

static void update_projected_feedback(struct projected_surface *p, struct wlr_scene_output *output,
                                      bool direct_scanout);

static void projected_outputs(struct wl_listener *listener, void *data) noexcept {
    struct projected_surface *p = wl_container_of(listener, p, outputs);
    wl_signal_emit_mutable(&p->scene_surface->buffer->events.outputs_update, data);
    p->sent_feedback = false;
    if (p->feedback_output &&
        (!p->display->primary_output || p->display->primary_output->output != p->feedback_output)) {
        auto *dmabuf = p->view->owner->scene->linux_dmabuf_v1;
        if (dmabuf) {
            wlr_linux_dmabuf_v1_set_surface_feedback(dmabuf, p->scene_surface->surface, nullptr);
        }
        p->feedback_output = nullptr;
    }
    auto *primary = p->display->primary_output;
    if (primary && !primary->WLR_PRIVATE.dmabuf_feedback_debounce) {
        update_projected_feedback(p, primary, false);
    }
}

static bool send_buffer_feedback(struct projected_surface *p, struct wlr_renderer *renderer,
                                 struct wlr_output *scanout) {
    auto *surface = p->scene_surface->surface;
    auto *dmabuf = p->view->owner->scene->linux_dmabuf_v1;
    wlr_linux_dmabuf_feedback_v1_init_options options{};
    options.main_renderer = renderer;
    options.scanout_primary_output = scanout;
    wlr_linux_dmabuf_feedback_v1 feedback{};
    if (!wlr_linux_dmabuf_feedback_v1_init_with_options(&feedback, &options)) {
        return false;
    }
    const bool sent = wlr_linux_dmabuf_v1_set_surface_feedback(dmabuf, surface, &feedback);
    wlr_linux_dmabuf_feedback_v1_finish(&feedback);
    return sent;
}

static void update_projected_feedback(struct projected_surface *p, struct wlr_scene_output *output,
                                      bool direct_scanout) {
    if (!p->view->owner->scene->linux_dmabuf_v1 || !output || !output->output ||
        output != p->display->primary_output) {
        return;
    }
    // wlroots 0.20's scene learns candidate status even when the current
    // client format fails scanout. Use its settled recommendation, which
    // settle_feedback paces by time, so that such a client can switch formats
    // and transient overlays don't flap it.
    const auto frames = output->WLR_PRIVATE.dmabuf_feedback_debounce;
    if (frames < feedback_settled_frames && (frames > 0 || direct_scanout)) {
        return;
    }
    auto *scanout = frames >= feedback_settled_frames ? output->output : nullptr;
    if (!p->sent_feedback || p->feedback_output != scanout) {
        p->sent_feedback = send_buffer_feedback(p, output->output->renderer, scanout);
        p->feedback_output = scanout;
    }
}

static struct wlr_output *pacing_output(struct wlr_surface *surface) {
    struct wlr_output *fastest = nullptr;
    wlr_surface_output *entered;
    wl_list_for_each(entered, &surface->current_outputs, link) {
        if (!entered->WLR_PRIVATE.suspended &&
            (!fastest || entered->output->refresh > fastest->refresh)) {
            fastest = entered->output;
        }
    }
    return fastest;
}

static void projected_sample(struct wl_listener *listener, void *data) noexcept {
    struct projected_surface *p = wl_container_of(listener, p, sample);
    const auto *event = static_cast<wlr_scene_output_sample_event *>(data);
    auto *surface = p->scene_surface->surface;
    if (event->output->output == pacing_output(surface)) {
        if (event->direct_scanout) {
            wlr_presentation_surface_scanned_out_on_output(surface, event->output->output);
        } else {
            wlr_presentation_surface_textured_on_output(surface, event->output->output);
        }
    }
    update_projected_feedback(p, event->output, event->direct_scanout);
}

static void restore_native_feedback(struct projected_surface *p) {
    auto *scene = p->view->owner->scene;
    if (!scene->linux_dmabuf_v1) {
        return;
    }
    p->feedback_output = nullptr;
    // The native node's feedback cache survived while it was hidden. Restore
    // what that cache represents before it resumes suppressing duplicates.
    const auto &cached = p->scene_surface->buffer->WLR_PRIVATE.prev_feedback_options;
    wlr_scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        if (cached.main_renderer && cached.main_renderer == output->output->renderer &&
            (!cached.scanout_primary_output || cached.scanout_primary_output == output->output)) {
            send_buffer_feedback(p, cached.main_renderer, cached.scanout_primary_output);
            return;
        }
    }
    wlr_linux_dmabuf_v1_set_surface_feedback(scene->linux_dmabuf_v1, p->scene_surface->surface,
                                             nullptr);
}

static void projected_frame(struct wl_listener *listener, void *data) noexcept {
    struct projected_surface *p = wl_container_of(listener, p, frame);
    wl_signal_emit_mutable(&p->scene_surface->buffer->events.frame_done, data);
}

static void fail(struct seaside_scene_bridge *scene) {
    scene->snapshot.failed = true;
    if (scene->on_failure) {
        scene->on_failure(scene->on_failure_data);
    }
}

static struct projected_surface *get_projected_surface(struct scene_view *view,
                                                       struct wlr_scene_surface *surface,
                                                       struct wlr_scene_tree *parent) {
    struct wlr_scene_buffer *buffer = surface->buffer;
    if (buffer->node.data) {
        return static_cast<projected_surface *>(buffer->node.data);
    }
    struct projected_surface *projected =
        static_cast<projected_surface *>(calloc(1, sizeof(*projected)));
    if (!projected || !(projected->display = wlr_scene_buffer_create(parent, nullptr))) {
        free(projected);
        fail(view->owner);
        return nullptr;
    }
    projected->view = view;
    projected->scene_surface = surface;
    projected->feedback_output = buffer->WLR_PRIVATE.prev_feedback_options.scanout_primary_output;
    projected->commit_seq = surface->surface->current.seq - 1;
    projected->outputs.notify = projected_outputs;
    projected->sample.notify = projected_sample;
    projected->frame.notify = projected_frame;
    wl_signal_add(&projected->display->events.outputs_update, &projected->outputs);
    wl_signal_add(&projected->display->events.output_sample, &projected->sample);
    wl_signal_add(&projected->display->events.frame_done, &projected->frame);
    projected->commit.notify = projected_surface_commit;
    projected->destroy.notify = projected_node_destroy;
    projected->display_destroy.notify = projected_display_destroy;
    wl_signal_add(&projected->display->node.events.destroy, &projected->display_destroy);
    wl_list_init(&projected->commit.link);
    if (surface->surface != view->toplevel->base->surface &&
        !surface_popup(view->owner, surface->surface)) {
        wl_signal_add(&surface->surface->events.commit, &projected->commit);
    }
    wl_signal_add(&buffer->node.events.destroy, &projected->destroy);
    wl_list_insert(&view->projected_surfaces, &projected->link);
    buffer->node.data = projected;
    projected->display->node.data = projected;
    projected->display->point_accepts_input = projected_point_accepts_input;
    return projected;
}

static struct wlr_fbox cropped_source(struct wlr_surface *surface, const struct wlr_fbox *crop) {
    struct wlr_fbox source;
    wlr_surface_get_buffer_source_box(surface, &source);
    if (crop->x == 0 && crop->y == 0 && crop->width == surface->current.width &&
        crop->height == surface->current.height) {
        return source;
    }
    const enum wl_output_transform transform = surface->current.transform;
    int width = surface->current.buffer_width, height = surface->current.buffer_height;
    wlr_fbox_transform(&source, &source, transform, width, height);
    wlr_output_transform_coords(transform, &width, &height);
    source.x += crop->x * source.width / surface->current.width;
    source.y += crop->y * source.height / surface->current.height;
    source.width *= crop->width / surface->current.width;
    source.height *= crop->height / surface->current.height;
    wlr_fbox_transform(&source, &source, wlr_output_transform_invert(transform), width, height);
    source.x = fmax(0, source.x);
    source.y = fmax(0, source.y);
    return source;
}

static void clip_projected_destination(struct wlr_box *destination, struct wlr_fbox *source,
                                       const struct wlr_box *clip) {
    if (!clip || wlr_box_empty(destination)) {
        return;
    }
    const struct wlr_box original = *destination;
    const struct seaside_scene_rect viewport = {clip->x, clip->y, clip->width, clip->height};
    *destination = intersection(viewport, original.x, original.y, original.width, original.height);
    if (wlr_box_empty(destination)) {
        return;
    }
    const double scale_x = source->width / original.width;
    const double scale_y = source->height / original.height;
    source->x += ((double)destination->x - original.x) * scale_x;
    source->y += ((double)destination->y - original.y) * scale_y;
    source->width = destination->width * scale_x;
    source->height = destination->height * scale_y;
}

static void update_projected_geometry(struct projected_surface *projected,
                                      const struct wlr_box &clip,
                                      const struct wlr_box *destination_clip, int64_t x, int64_t y,
                                      int64_t origin_x, int64_t origin_y, bool enabled) {
    auto *surface = projected->scene_surface->surface;
    auto *buffer = projected->display;
    const int width = surface->current.width, height = surface->current.height;
    struct seaside_scene_rect viewport = {clip.x, clip.y, clip.width, clip.height};
    struct wlr_box visible = !wlr_box_empty(&clip)
                                 ? intersection(viewport, x, y, width, height)
                                 : wlr_box{clamp_coordinate(x), clamp_coordinate(y), width, height};
    if (wlr_box_empty(&visible)) {
        projected->width = 0;
        projected->height = 0;
        wlr_scene_node_set_enabled(&buffer->node, false);
        return;
    }

    const struct wlr_box pixels = {clamp_coordinate((int64_t)visible.x - x),
                                   clamp_coordinate((int64_t)visible.y - y), visible.width,
                                   visible.height};
    wlr_fbox crop{static_cast<double>(pixels.x), static_cast<double>(pixels.y),
                  static_cast<double>(pixels.width), static_cast<double>(pixels.height)};
    struct wlr_box destination = visible;
    pixman_region32_t opaque;
    pixman_region32_init(&opaque);
    const struct window_projection mapping = projected->view->projection;
    destination.x = clamp_rounded_coordinate(mapping.x + round(visible.x * mapping.scale_x));
    destination.y = clamp_rounded_coordinate(mapping.y + round(visible.y * mapping.scale_y));
    destination.width = clamp_rounded_coordinate(
        mapping.x + round(((double)visible.x + visible.width) * mapping.scale_x) - destination.x);
    destination.height = clamp_rounded_coordinate(
        mapping.y + round(((double)visible.y + visible.height) * mapping.scale_y) - destination.y);
    clip_projected_destination(&destination, &crop, destination_clip);
    projected->source = crop;
    projected->width = destination.width;
    projected->height = destination.height;
    /* Fractional projection can put a filtering footprint across an
     * opaque-region edge. Only mark a wholly opaque crop as opaque. */
    const pixman_box32_t limits = {clamp_rounded_coordinate(floor(crop.x)),
                                   clamp_rounded_coordinate(floor(crop.y)),
                                   clamp_rounded_coordinate(ceil(crop.x + crop.width)),
                                   clamp_rounded_coordinate(ceil(crop.y + crop.height))};
    if (pixman_region32_contains_rectangle(&surface->opaque_region, &limits) == PIXMAN_REGION_IN &&
        !wlr_box_empty(&destination)) {
        pixman_region32_union_rect(&opaque, &opaque, 0, 0, destination.width, destination.height);
    }

    const bool visible_pixels = !wlr_box_empty(&destination);
    if (visible_pixels) {
        const struct wlr_fbox source = cropped_source(surface, &crop);
        wlr_scene_buffer_set_source_box(buffer, &source);
        wlr_scene_buffer_set_opaque_region(buffer, &opaque);
        wlr_scene_buffer_set_dest_size(buffer, destination.width, destination.height);
        wlr_scene_node_set_position(&buffer->node, clamp_coordinate(destination.x - origin_x),
                                    clamp_coordinate(destination.y - origin_y));
    }
    wlr_scene_node_set_enabled(&buffer->node, enabled && visible_pixels);
    pixman_region32_fini(&opaque);
}

// wlroots 0.20 intersects buffer damage with an integer pixman rectangle.
// For a crop, retain the final fractional texel and the filter footprint on
// either side. Work in the output's transformed pixel space, as for cursor
// damage; the scene output maps that region to its buffer and damage history.
static void damage_scene_crop(struct wlr_scene *scene, struct wlr_scene_buffer *display,
                              struct wlr_surface *surface) {
    const int width = surface->current.buffer_width, height = surface->current.buffer_height;
    const wlr_fbox full{0, 0, static_cast<double>(width), static_cast<double>(height)};
    int lx, ly;
    if (wlr_fbox_empty(&display->src_box) || wlr_fbox_equal(&display->src_box, &full) ||
        !display->primary_output || !pixman_region32_not_empty(&surface->buffer_damage) ||
        !wlr_scene_node_coords(&display->node, &lx, &ly)) {
        return;
    }
    wlr_fbox crop;
    wlr_fbox_transform(&crop, &display->src_box, display->transform, width, height);
    pixman_region32_t oriented;
    pixman_region32_init(&oriented);
    wlr_region_transform(&oriented, &surface->buffer_damage, display->transform, width, height);
    int count;
    const auto *rects = pixman_region32_rectangles(&oriented, &count);
    wlr_scene_output *viewport;
    wl_list_for_each(viewport, &scene->outputs, link) {
        auto *output = viewport->output;
        int ow, oh;
        wlr_output_transformed_resolution(output, &ow, &oh);
        const double left = round((static_cast<double>(lx) - viewport->x) * output->scale);
        const double top = round((static_cast<double>(ly) - viewport->y) * output->scale);
        const double right =
            round((static_cast<double>(lx) + display->dst_width - viewport->x) * output->scale);
        const double bottom =
            round((static_cast<double>(ly) + display->dst_height - viewport->y) * output->scale);
        const double sx = (right - left) / crop.width, sy = (bottom - top) / crop.height;
        pixman_region32_t damage;
        pixman_region32_init(&damage);
        for (int i = 0; i < count; ++i) {
            const auto &r = rects[i];
            // Pixman rounds both the crop origin and its extent. Allow for
            // their combined one-texel shift and half a texel of filtering.
            constexpr double footprint = 1.5;
            const double x1 = fmax(0, fmax(left, floor(left + (r.x1 - footprint - crop.x) * sx)));
            const double y1 = fmax(0, fmax(top, floor(top + (r.y1 - footprint - crop.y) * sy)));
            const double x2 = fmin(ow, fmin(right, ceil(left + (r.x2 + footprint - crop.x) * sx)));
            const double y2 = fmin(oh, fmin(bottom, ceil(top + (r.y2 + footprint - crop.y) * sy)));
            if (x2 > x1 && y2 > y1) {
                pixman_region32_union_rect(&damage, &damage, static_cast<int>(x1),
                                           static_cast<int>(y1), static_cast<unsigned>(x2 - x1),
                                           static_cast<unsigned>(y2 - y1));
            }
        }
        if (pixman_region32_not_empty(&damage)) {
            pixman_region32_t visible;
            pixman_region32_init(&visible);
            pixman_region32_copy(&visible, &display->node.WLR_PRIVATE.visible);
            pixman_region32_translate(&visible, -viewport->x, -viewport->y);
            wlr_region_scale(&visible, &visible, output->scale);
            pixman_region32_intersect(&damage, &damage, &visible);
            pixman_region32_fini(&visible);
        }
        if (pixman_region32_not_empty(&damage)) {
            wlr_output_event_damage event{output, &damage};
            wl_signal_emit_mutable(&output->events.damage, &event);
        }
        pixman_region32_fini(&damage);
    }
    pixman_region32_fini(&oriented);
}

static void damage_native_viewport(struct wlr_scene *scene, struct wlr_surface *surface) {
    const auto &viewport = surface->current.viewport;
    if ((!viewport.has_src && !viewport.has_dst) ||
        !pixman_region32_not_empty(&surface->buffer_damage)) {
        return;
    }
    // Only a viewport can cut within a texel, and the scene's own damage can
    // miss the last one then. Use the scene's effective crop;
    // damage_scene_crop skips empty and full-buffer sources.
    struct Context {
        wlr_scene *scene;
        wlr_surface *surface;
    } context{scene, surface};
    wlr_scene_node_for_each_buffer(
        &scene->tree.node,
        [](wlr_scene_buffer *buffer, int, int, void *data) {
            const auto &ctx = *static_cast<Context *>(data);
            auto *native = wlr_scene_surface_try_from_buffer(buffer);
            if (native && native->surface == ctx.surface) {
                damage_scene_crop(ctx.scene, buffer, ctx.surface);
            }
        },
        &context);
}

static void update_projected_buffer(struct projected_surface *p) {
    auto *surface = p->scene_surface->surface;
    auto *native = p->scene_surface->buffer;
    auto *buffer = p->display;
    wlr_scene_buffer_set_transform(buffer, native->transform);
    wlr_scene_buffer_set_opacity(buffer, native->opacity);
    wlr_scene_buffer_set_transfer_function(buffer, native->transfer_function);
    wlr_scene_buffer_set_primaries(buffer, native->primaries);
    wlr_scene_buffer_set_color_encoding(buffer, native->color_encoding);
    wlr_scene_buffer_set_color_range(buffer, native->color_range);

    if (surface->current.seq == p->commit_seq) {
        return;
    }
    p->commit_seq = surface->current.seq;
    const bool attach = (surface->current.committed & WLR_SURFACE_STATE_BUFFER) != 0;
    if (surface->buffer && (attach || pixman_region32_not_empty(&surface->buffer_damage) ||
                            &surface->buffer->base != buffer->buffer)) {
        wlr_scene_buffer_set_buffer_options options{};
        options.damage = &surface->buffer_damage;
        if (auto *sync = seaside_wlr_attachment_sync(surface)) {
            options.wait_timeline = sync->acquire_timeline;
            options.wait_point = sync->acquire_point;
        }
        wlr_scene_buffer_set_buffer_with_options(buffer, &surface->buffer->base, &options);
        damage_scene_crop(p->view->owner->scene, buffer, surface);
    } else if (!surface->buffer) {
        wlr_scene_buffer_set_buffer(buffer, nullptr);
    }

    if (buffer->primary_output && !wl_list_empty(&surface->current.frame_callback_list)) {
        // Use the same pacing output as the scene-surface frame_done handler.
        if (auto *fastest = pacing_output(surface)) {
            wlr_output_schedule_frame(fastest);
        }
    }
}

struct projection_walk {
    struct scene_view *view;
    struct wlr_scene_tree *display;
    struct wlr_box clip;
    const struct wlr_box *destination_clip;
    int64_t origin_x, origin_y;
    struct wl_list order;
    struct wlr_surface *root;
    struct projected_surface *anchor;
};

static void project_surface_tree(struct projection_walk &walk, struct wlr_scene_node *node,
                                 int64_t x, int64_t y, bool enabled) {
    enabled = enabled && node->enabled;
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        auto *surface = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
        auto *p = get_projected_surface(walk.view, surface, walk.display);
        if (p) {
            wl_list_insert(walk.order.prev, &p->order);
            if (surface->surface == walk.root) {
                walk.anchor = p;
            }
            update_projected_geometry(p, walk.clip, walk.destination_clip, x, y, walk.origin_x,
                                      walk.origin_y, enabled);
            update_projected_buffer(p);
        }
    } else if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_node *child;
        wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
            project_surface_tree(walk, child, x + node->x, y + node->y, enabled);
        }
    }
}

static void project_tree(struct scene_view *view, struct projection_branches &branches,
                         struct wlr_box clip, const struct wlr_box *destination_clip,
                         struct wlr_surface *surface) {
    if (!is_projected(view)) {
        if (branches.display) {
            wlr_scene_node *child;
            wl_list_for_each(child, &branches.display->children, link) {
                restore_native_feedback(static_cast<projected_surface *>(child->data));
            }
            wlr_scene_node_destroy(&branches.display->node);
            branches.display = nullptr;
            wlr_scene_node_set_enabled(&branches.native->node, true);
        }
        return;
    }
    auto *root = branches.native->node.parent;
    if (!branches.display) {
        branches.display = wlr_scene_tree_create(root);
        if (!branches.display) {
            fail(view->owner);
            return;
        }
        wlr_scene_node_set_enabled(&branches.native->node, false);
    }
    projection_walk walk{view, branches.display, clip,   destination_clip, 0, 0,
                         {},   surface,          nullptr};
    wl_list_init(&walk.order);
    source_node_position(view, &root->node, &walk.origin_x, &walk.origin_y);
    struct wlr_scene_node *child;
    wl_list_for_each(child, &branches.native->children, link) {
        project_surface_tree(walk, child, walk.origin_x, walk.origin_y, true);
    }
    // Keep the root fixed. Moving the root above a small child would damage
    // the entire root when the client only restacked the child.
    if (walk.anchor) {
        auto *p = walk.anchor;
        auto *neighbor = p;
        for (auto *link = p->order.prev; link != &walk.order; link = link->prev) {
            p = wl_container_of(link, p, order);
            wlr_scene_node_place_below(&p->display->node, &neighbor->display->node);
            neighbor = p;
        }
        p = neighbor = walk.anchor;
        for (auto *link = p->order.next; link != &walk.order; link = link->next) {
            p = wl_container_of(link, p, order);
            wlr_scene_node_place_above(&p->display->node, &neighbor->display->node);
            neighbor = p;
        }
    }
}

static void project_view_surfaces(struct scene_view *view) {
    if (!is_projected(view) && !view->branches.display) {
        return;
    }
    const struct wlr_box *resize_clip =
        wlr_box_empty(&view->resize_clip) ? nullptr : &view->resize_clip;
    project_tree(view, view->branches, view->source_clip, resize_clip,
                 view->toplevel->base->surface);
    struct scene_popup *popup;
    wl_list_for_each(popup, &view->popups, owner_link) {
        project_tree(view, popup->branches, popup->source_clip, nullptr,
                     popup->popup->base->surface);
    }
}

static void project_view_content(struct scene_view *view) {
    update_window_projection(view);
    clip_toplevel(view);
    clip_view_popups(view);
    project_view_surfaces(view);
}

static bool view_presented(const struct scene_view *view) {
    return view->placement.visible &&
           (!view->placement.tiled || has_viewport(view->placement.clip));
}

static uint64_t emit_window(struct scene_view *view, enum seaside_scene_window_event_kind kind,
                            bool enabled, bool ordinary_commit) {
    struct seaside_scene_bridge *scene = view->owner;
    if (!scene->window || (!view->id && kind != SEASIDE_WINDOW_CREATED)) {
        return 0;
    }
    struct scene_view *parent = toplevel_view(scene, view->toplevel->parent);
    struct wlr_box box = view->toplevel->base->geometry;
    const struct seaside_scene_window_event event = {
        .kind = kind,
        .id = view->id,
        .parent = parent ? parent->id : 0,
        .geometry = {box.x, box.y, box.width, box.height},
        .enabled = enabled,
        .ordinary_commit = ordinary_commit,
        .seat_client = nullptr,
        .serial = kind == SEASIDE_WINDOW_MAPPED || kind == SEASIDE_WINDOW_COMMITTED
                      ? view->toplevel->base->current.configure_serial
                      : 0,
        .resize_edges = 0,
        .client = wl_resource_get_client(view->toplevel->resource),
    };
    return scene->window(scene->window_data, &event);
}

static void end_focus(struct seaside_scene_bridge *scene, bool deactivate) {
    struct scene_view *view = scene->focused_view;
    if (!view) {
        return;
    }
    scene->focused_view = nullptr;
    if (deactivate && view->toplevel->base->initialized) {
        wlr_xdg_toplevel_set_activated(view->toplevel, false);
    }
    scene->focus(scene->focus_data, nullptr);
}

static bool capture_window_cursor(void *data, double pixel_scale_x, double pixel_scale_y,
                                  struct wlr_render_texture_options *texture) noexcept {
    struct scene_view *view = static_cast<scene_view *>(data);
    struct seaside_scene_bridge *scene = view->owner;
    struct seaside_scene_target hit = {};
    if (!scene->cursor_known || !view->placement.visible ||
        !seaside_scene_window_at(scene, scene->cursor_x, scene->cursor_y, &hit) ||
        hit.id != view->id) {
        return false;
    }

    struct scene_output *viewport;
    wl_list_for_each(viewport, &scene->outputs, link) {
        const struct wlr_output *output = viewport->viewport->output;
        const struct wlr_output_cursor *cursor = output->hardware_cursor;
        const double local_x = scene->cursor_x - viewport->viewport->x;
        const double local_y = scene->cursor_y - viewport->viewport->y;
        if (!cursor || !cursor->enabled || !cursor->visible || !cursor->texture || local_x < 0 ||
            local_y < 0 || local_x >= viewport->width || local_y >= viewport->height) {
            continue;
        }
        double x = scene->cursor_x - (double)cursor->hotspot_x / output->scale;
        double y = scene->cursor_y - (double)cursor->hotspot_y / output->scale;
        view_source_position(view, &x, &y);
        const double scale_x = output->scale * (is_projected(view) ? view->projection.scale_x : 1);
        const double scale_y = output->scale * (is_projected(view) ? view->projection.scale_y : 1);
        *texture = {};
        texture->texture = cursor->texture;
        texture->src_box = cursor->src_box;
        texture->dst_box = {
            clamp_rounded_coordinate(floor(x * pixel_scale_x)),
            clamp_rounded_coordinate(floor(y * pixel_scale_y)),
            clamp_rounded_coordinate(ceil(cursor->width * pixel_scale_x / scale_x)),
            clamp_rounded_coordinate(ceil(cursor->height * pixel_scale_y / scale_y))};
        texture->transform = wlr_output_transform_invert(cursor->transform);
        return true;
    }
    return false;
}

static void consider_focus(struct scene_view *view) {
    struct seaside_scene_bridge *scene = view->owner;
    if (scene->watched_pid == 0 || scene->focused_view) {
        return;
    }
    pid_t pid = 0;
    wl_client_get_credentials(wl_resource_get_client(view->toplevel->resource), &pid, nullptr,
                              nullptr);
    if (pid != scene->watched_pid) {
        return;
    }
    scene->focused_view = view;
    wlr_xdg_toplevel_set_activated(view->toplevel, true);
    scene->focus(scene->focus_data, view->toplevel->base->surface);
}

static bool configure_applied(const struct scene_view *view, uint32_t requested) {
    const uint32_t serial = view->toplevel->base->current.configure_serial;
    return !requested || (serial && (uint32_t)(serial - requested) < UINT32_C(0x80000000));
}

static bool ordinary_buffer(const struct scene_view *view) {
    const struct wlr_xdg_toplevel_state *state = &view->toplevel->current;
    return !state->maximized && !state->fullscreen && !state->tiled &&
           configure_applied(view, view->restore_serial);
}

static void request_placed_size(struct scene_view *view, bool managed, bool restoring) {
    const struct seaside_scene_window_placement *placement = &view->placement;
    const struct seaside_scene_rect box = placement->geometry;
    struct wlr_xdg_toplevel *toplevel = view->toplevel;
    /* A client that mapped straight into a managed state may have no saved
     * floating size. Zero lets that client choose its new size. */
    const bool unconstrained = restoring && placement->unconstrained_restore;
    const int width = !unconstrained && box.width > 0 ? box.width : 0;
    const int height = !unconstrained && box.height > 0 ? box.height : 0;
    if (width == toplevel->scheduled.width && height == toplevel->scheduled.height && !restoring) {
        return;
    }
    if (placement->interactive_resize && !configure_applied(view, view->size_configure_serial)) {
        return;
    }
    view->size_configure_serial = wlr_xdg_toplevel_set_size(toplevel, width, height);
    if (!managed) {
        view->restore_serial = view->size_configure_serial;
    }
}

static void view_map(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, map);
    if (!view->mapped) {
        view->mapped = true;
        view->owner->snapshot.mapped_toplevels++;
        view->owner->snapshot.map_events++;
    }
    auto *client = wl_resource_get_client(view->toplevel->resource);
    const bool scoped = seaside::workspace_client(client).has_value();
    // This comes first, so the window has its identifier when it is announced.
    if (view->owner->capture && !view->capture && (view->id || !scoped)) {
        view->capture = seaside_window_capture_map(view->owner->capture, view->toplevel,
                                                   view->id ? view_presented(view)
                                                            : !wl_list_empty(&view->owner->outputs),
                                                   capture_window_cursor, view);
    }
    if (view->id) {
        const auto allowed = emit_window(view, SEASIDE_WINDOW_MAPPED, false, ordinary_buffer(view));
        if (scoped && !allowed) {
            seaside_window_capture_unmap(view->capture);
            view->capture = nullptr;
            return;
        }
    } else if (scoped) {
        return;
    } else {
        wlr_scene_node_set_enabled(&view->tree->node, true);
        consider_focus(view);
    }
    if (scoped) {
        seaside::finish_workspace_launch(client, view->id);
    }
}

static void place_popup_tree(struct scene_view *view) {
    if (!view->popup_tree) {
        return;
    }
    struct wlr_scene_node *node = &view->popup_tree->node;
    const bool active = view->mapped && view->placement.visible && view->placement.activated;
    // Menus of the active view can cross a neighboring tile. Keep their local
    // coordinate system and leave the toplevel and other windows in place.
    wlr_scene_node_reparent(node, active ? view->owner->windows : view->tree);
    wlr_scene_node_set_position(node, active ? view->tree->node.x : 0,
                                active ? view->tree->node.y : 0);
}

static void drop_window_blur(struct scene_view *view) {
    if (view->blur) {
        seaside_scene_blur_destroy(&view->blur->blur);
    }
}

static void view_unmap(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, unmap);
    stop_view_animation(view);
    apply_view_alpha(view);
    view->revealed = false;
    drop_window_blur(view);
    seaside_window_capture_unmap(view->capture);
    view->capture = nullptr;
    if (view->mapped) {
        view->mapped = false;
        view->owner->snapshot.mapped_toplevels--;
        view->owner->snapshot.unmap_events++;
    }
    wlr_scene_node_set_enabled(&view->tree->node, false);
    view->placement = seaside_scene_window_placement{};
    place_popup_tree(view);
    project_view_content(view);
    view->restore_serial = 0;
    view->size_configure_serial = 0;
    emit_window(view, SEASIDE_WINDOW_UNMAPPED, false, false);
    if (view->owner->focused_view == view) {
        // Unmap resets the XDG configure sequence. The next initial commit
        // will establish inactive state before another map can take focus.
        end_focus(view->owner, false);
    }
}

static void view_closing_unmap(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, closing_unmap);
    start_closing(view);
}

static void configure_decoration(struct scene_view *view) {
    struct wlr_xdg_toplevel_decoration_v1 *decoration = view->decoration;
    if (!decoration || !view->toplevel->base->initialized) {
        return;
    }
    const enum wlr_xdg_toplevel_decoration_v1_mode mode =
        view->owner->titlebars ? WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                               : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    // Wait for the previous mode to be acknowledged before reversing it. wlroots
    // omits a mode from a configure if it matches the last acknowledged mode.
    if (decoration->scheduled_mode != mode &&
        (view->toplevel->base->initial_commit ||
         decoration->scheduled_mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE ||
         decoration->pending.mode == decoration->scheduled_mode)) {
        wlr_xdg_toplevel_decoration_v1_set_mode(decoration, mode);
    }
}

static void request_decoration(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, request_decoration);
    configure_decoration(view);
}

static void detach_decoration(struct scene_view *view) {
    if (view->decoration) {
        wl_list_remove(&view->request_decoration.link);
        wl_list_remove(&view->decoration_destroy.link);
        view->decoration = nullptr;
    }
}

static void decoration_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, decoration_destroy);
    detach_decoration(view);
}

static void new_decoration(struct wl_listener *listener, void *data) noexcept {
    auto *scene = SceneListener::owner(listener);
    struct wlr_xdg_toplevel_decoration_v1 *decoration =
        static_cast<wlr_xdg_toplevel_decoration_v1 *>(data);
    struct scene_view *view = toplevel_view(scene, decoration->toplevel);
    if (!view) {
        return;
    }
    view->decoration = decoration;
    view->request_decoration.notify = request_decoration;
    view->decoration_destroy.notify = decoration_destroy;
    wl_signal_add(&decoration->events.request_mode, &view->request_decoration);
    wl_signal_add(&decoration->events.destroy, &view->decoration_destroy);
    configure_decoration(view);
}

enum { window_icon_size = 64 };

static bool copy_icon_pixels(struct wlr_buffer *buffer, int size, uint8_t *rgba) {
    void *pixels;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &pixels, &format,
                                          &stride)) {
        return false;
    }
    const bool alpha = format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_ABGR8888;
    const bool swapped = format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888;
    const bool supported =
        (alpha || format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_XBGR8888) &&
        stride / sizeof(uint32_t) >= (size_t)buffer->width;
    if (supported) {
        for (int y = 0; y < size; ++y) {
            const size_t source_y = (size_t)y * (size_t)buffer->height / (size_t)size;
            const uint8_t *row = (const uint8_t *)pixels + source_y * stride;
            for (int x = 0; x < size; ++x) {
                const size_t source_x = (size_t)x * (size_t)buffer->width / (size_t)size;
                uint32_t pixel;
                memcpy(&pixel, row + source_x * sizeof(pixel), sizeof(pixel));
                const unsigned a = alpha ? pixel >> 24 : 255;
                const unsigned channels[] = {
                    (pixel >> (swapped ? 0 : 16)) & 255,
                    (pixel >> 8) & 255,
                    (pixel >> (swapped ? 16 : 0)) & 255,
                };
                for (size_t channel = 0; channel < 3; ++channel) {
                    // Wayland SHM pixels use premultiplied alpha. PNG stores straight alpha.
                    const unsigned value = a ? (channels[channel] * 255 + a / 2) / a : 0;
                    *rgba++ = value < 255 ? value : 255;
                }
                *rgba++ = a;
            }
        }
    }
    wlr_buffer_end_data_ptr_access(buffer);
    return supported;
}

static std::string encode_icon(const struct wlr_xdg_toplevel_icon_v1 *icon) {
    struct wlr_xdg_toplevel_icon_v1_buffer *entry;
    uint8_t pixels[window_icon_size * window_icon_size * 4];
    int size = 0;
    wl_list_for_each(entry, &icon->buffers, link) {
        const int width = entry->buffer->width;
        const int candidate = width < window_icon_size ? width : window_icon_size;
        if (candidate > size && copy_icon_pixels(entry->buffer, candidate, pixels)) {
            size = candidate;
        }
    }
    if (!size) {
        return {};
    }
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = static_cast<png_uint_32>(size);
    image.height = static_cast<png_uint_32>(size);
    image.format = PNG_FORMAT_RGBA;
    png_alloc_size_t length = 0;
    std::unique_ptr<char, decltype(&g_free)> encoded{nullptr, g_free};
    if (png_image_write_to_memory(&image, nullptr, &length, 0, pixels, 0, nullptr)) {
        void *png = malloc(length);
        if (png && png_image_write_to_memory(&image, png, &length, 0, pixels, 0, nullptr)) {
            encoded.reset(g_base64_encode(static_cast<const guchar *>(png), length));
        }
        free(png);
    }
    png_image_free(&image);
    return encoded ? std::string{encoded.get()} : std::string{};
}

static void apply_icon(struct scene_view *view) noexcept {
    if (!view->icon_dirty) {
        return;
    }
    view->icon_dirty = false;
    const auto old_name = std::exchange(view->icon_name, {});
    const auto old_png = std::exchange(view->icon_png_base64, {});
    struct wlr_xdg_toplevel_icon_v1 *icon = view->pending_icon;
    if (icon) {
        try {
            if (icon->name && *icon->name && !strchr(icon->name, '/') &&
                strcmp(icon->name, ".") != 0 && strcmp(icon->name, "..") != 0 &&
                strlen(icon->name) <= 255) {
                view->icon_name = icon->name;
            }
            view->icon_png_base64 = encode_icon(icon);
        } catch (...) {
            fputs("seaside: could not prepare window icon\n", stderr);
        }
        wlr_xdg_toplevel_icon_v1_unref(icon);
        view->pending_icon = nullptr;
    }
    if (view->icon_name != old_name || view->icon_png_base64 != old_png) {
        ++view->icon_revision;
        emit_window(view, SEASIDE_WINDOW_METADATA_CHANGED, false, false);
    }
}

static void set_icon(struct wl_listener *listener, void *data) noexcept {
    auto *scene = SceneListener::owner(listener);
    const struct wlr_xdg_toplevel_icon_manager_v1_set_icon_event *event =
        static_cast<const wlr_xdg_toplevel_icon_manager_v1_set_icon_event *>(data);
    struct scene_view *view = toplevel_view(scene, event->toplevel);
    if (view) {
        if (view->pending_icon) {
            wlr_xdg_toplevel_icon_v1_unref(view->pending_icon);
        }
        view->pending_icon = event->icon ? wlr_xdg_toplevel_icon_v1_ref(event->icon) : nullptr;
        view->icon_dirty = true;
    }
}

static void remove_icon_manager_watch(struct seaside_scene_bridge *scene) {
    wl_list_remove(&scene->set_icon.listener.link);
    wl_list_init(&scene->set_icon.listener.link);
    wl_list_remove(&scene->icon_manager_destroy.listener.link);
    wl_list_init(&scene->icon_manager_destroy.listener.link);
}

static void icon_manager_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    auto *scene = SceneListener::owner(listener);
    remove_icon_manager_watch(scene);
}

static void view_commit(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, commit);
    seaside_window_capture_commit(view->capture);
    apply_icon(view);
    configure_decoration(view);
    if (view->toplevel->base->initial_commit) {
        uint32_t capabilities = view->id ? WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
                                               WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN
                                         : 0;
        wlr_xdg_toplevel_set_wm_capabilities(view->toplevel, capabilities);
        view->size_configure_serial = wlr_xdg_toplevel_set_size(view->toplevel, 0, 0);
        wlr_xdg_toplevel_set_activated(view->toplevel, false);
        emit_window(view, SEASIDE_WINDOW_INITIAL_COMMIT, false, false);
        view->owner->snapshot.initial_configures++;
    }
    if (wlr_surface_has_buffer(view->toplevel->base->surface)) {
        view->owner->snapshot.buffer_commits++;
        /* The client's last tiled or special size may arrive after a request
         * to restore its ordinary floating geometry. */
        const bool ordinary = ordinary_buffer(view);
        if (ordinary) {
            view->restore_serial = 0;
        }
        if (drawn(view).fullscreen || drawn(view).fit_resize_buffer) {
            project_view_content(view);
        } else {
            clip_toplevel(view);
        }
        if (view->placement.interactive_resize && has_viewport(view->placement.geometry)) {
            request_placed_size(view, view->placement.tiled, false);
        }
        emit_window(view, SEASIDE_WINDOW_COMMITTED, false, ordinary);
    }
}

static void view_request_maximize(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, request_maximize);
    emit_window(view, SEASIDE_WINDOW_MAXIMIZE_REQUESTED, view->toplevel->requested.maximized,
                false);
    /* XDG requires a configure even when the requested state stays the same. */
    if (view->toplevel->base->initialized) {
        wlr_xdg_surface_schedule_configure(view->toplevel->base);
    }
}

static void view_request_fullscreen(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, request_fullscreen);
    emit_window(view, SEASIDE_WINDOW_FULLSCREEN_REQUESTED, view->toplevel->requested.fullscreen,
                false);
    if (view->toplevel->base->initialized) {
        wlr_xdg_surface_schedule_configure(view->toplevel->base);
    }
}

static void view_request_gesture(struct scene_view *view, enum seaside_scene_window_event_kind kind,
                                 struct wlr_seat_client *seat, uint32_t serial, uint32_t edges) {
    if (view->mapped && view->id && view->owner->window) {
        const struct seaside_scene_window_event event = {
            .kind = kind,
            .id = view->id,
            .parent = 0,
            .geometry = {},
            .enabled = false,
            .ordinary_commit = false,
            .seat_client = seat,
            .serial = serial,
            .resize_edges = edges,
            .client = wl_resource_get_client(view->toplevel->resource),
        };
        view->owner->window(view->owner->window_data, &event);
    }
}

static void view_request_move(struct wl_listener *listener, void *data) noexcept {
    struct scene_view *view = wl_container_of(listener, view, request_move);
    const struct wlr_xdg_toplevel_move_event *event =
        static_cast<const wlr_xdg_toplevel_move_event *>(data);
    view_request_gesture(view, SEASIDE_WINDOW_MOVE_REQUESTED, event->seat, event->serial, 0);
}

static void view_request_resize(struct wl_listener *listener, void *data) noexcept {
    struct scene_view *view = wl_container_of(listener, view, request_resize);
    const struct wlr_xdg_toplevel_resize_event *event =
        static_cast<const wlr_xdg_toplevel_resize_event *>(data);
    view_request_gesture(view, SEASIDE_WINDOW_RESIZE_REQUESTED, event->seat, event->serial,
                         event->edges);
}

static void view_set_parent(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, set_parent);
    emit_window(view, SEASIDE_WINDOW_PARENT_CHANGED, false, false);
}

static void view_set_title(struct wl_listener *listener, void *) noexcept {
    struct scene_view *view = wl_container_of(listener, view, set_title);
    emit_window(view, SEASIDE_WINDOW_METADATA_CHANGED, false, false);
}

static void view_set_app_id(struct wl_listener *listener, void *) noexcept {
    struct scene_view *view = wl_container_of(listener, view, set_app_id);
    emit_window(view, SEASIDE_WINDOW_METADATA_CHANGED, false, false);
}

static void destroy_view(struct scene_view *view) {
    view->toplevel->base->data = nullptr;
    drop_window_blur(view);
    if (view->pending_icon) {
        wlr_xdg_toplevel_icon_v1_unref(view->pending_icon);
    }
    detach_decoration(view);
    seaside_window_capture_unmap(view->capture);
    if (view->owner->focused_view == view) {
        end_focus(view->owner, false);
    }
    if (view->mapped) {
        view->owner->snapshot.mapped_toplevels--;
    }
    view->owner->snapshot.live_toplevels--;
    view->owner->snapshot.destroyed_toplevels++;
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->closing_unmap.link);
    wl_list_remove(&view->destroy.link);
    wl_list_remove(&view->request_maximize.link);
    wl_list_remove(&view->request_fullscreen.link);
    wl_list_remove(&view->request_move.link);
    wl_list_remove(&view->request_resize.link);
    wl_list_remove(&view->set_parent.link);
    wl_list_remove(&view->set_title.link);
    wl_list_remove(&view->set_app_id.link);
    wl_list_remove(&view->link);
    if (view->id) {
        view->owner->views_by_id.erase(view->id);
    }
    wlr_scene_node_set_enabled(&view->tree->node, false);
    if (view->popup_tree) {
        wlr_scene_node_reparent(&view->popup_tree->node, view->tree);
    }
    emit_window(view, SEASIDE_WINDOW_DESTROYED, false, false);
    wlr_scene_node_destroy(&view->tree->node);
    delete view;
}

static void view_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_view *view = wl_container_of(listener, view, destroy);
    destroy_view(view);
}

static void new_toplevel(struct wl_listener *listener, void *data) noexcept {
    auto *scene = SceneListener::owner(listener);
    struct wlr_xdg_toplevel *toplevel = static_cast<wlr_xdg_toplevel *>(data);
    auto *view = new (std::nothrow) scene_view{};
    if (!view) {
        fail(scene);
        wl_client_post_no_memory(wl_resource_get_client(toplevel->resource));
        return;
    }
    view->owner = scene;
    view->toplevel = toplevel;
    view->alpha = view->applied_alpha = 1;
    if (scene->is_xwayland &&
        toplevel->base->client->shell->version >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION) {
        pid_t pid = 0;
        wl_client_get_credentials(wl_resource_get_client(toplevel->resource), &pid, nullptr,
                                  nullptr);
        view->suspendable = scene->is_xwayland(scene->is_xwayland_data, pid);
    }
    wl_list_init(&view->projected_surfaces);
    wl_list_init(&view->popups);
    view->tree = wlr_scene_tree_create(scene->windows);
    if (view->tree) {
        view->xdg_tree = wlr_scene_tree_create(view->tree);
    }
    if (view->xdg_tree) {
        view->branches.native = wlr_scene_tree_create(view->xdg_tree);
    }
    // Before the scene's own listener, which hides the surface on unmap.
    view->closing_unmap.notify = view_closing_unmap;
    wl_signal_add(&toplevel->base->surface->events.unmap, &view->closing_unmap);
    if (!view->tree || !view->xdg_tree || !view->branches.native ||
        !wlr_scene_xdg_surface_create(view->branches.native, toplevel->base)) {
        wl_list_remove(&view->closing_unmap.link);
        if (view->tree) {
            wlr_scene_node_destroy(&view->tree->node);
        }
        delete view;
        fail(scene);
        wl_client_post_no_memory(wl_resource_get_client(toplevel->resource));
        return;
    }
    view->tree->node.data = view;
    view->blur = seaside_blur_host_add(view->tree, view->xdg_tree, view);
    toplevel->base->data = view;
    wlr_scene_node_set_enabled(&view->tree->node, false);
    view->commit.notify = view_commit;
    view->map.notify = view_map;
    view->unmap.notify = view_unmap;
    view->destroy.notify = view_destroy;
    view->request_maximize.notify = view_request_maximize;
    view->request_fullscreen.notify = view_request_fullscreen;
    view->request_move.notify = view_request_move;
    view->request_resize.notify = view_request_resize;
    view->set_parent.notify = view_set_parent;
    view->set_title.notify = view_set_title;
    view->set_app_id.notify = view_set_app_id;
    wl_signal_add(&toplevel->base->surface->events.commit, &view->commit);
    wl_signal_add(&toplevel->base->surface->events.map, &view->map);
    wl_signal_add(&toplevel->base->surface->events.unmap, &view->unmap);
    wl_signal_add(&toplevel->events.destroy, &view->destroy);
    wl_signal_add(&toplevel->events.request_maximize, &view->request_maximize);
    wl_signal_add(&toplevel->events.request_fullscreen, &view->request_fullscreen);
    wl_signal_add(&toplevel->events.request_move, &view->request_move);
    wl_signal_add(&toplevel->events.request_resize, &view->request_resize);
    wl_signal_add(&toplevel->events.set_parent, &view->set_parent);
    wl_signal_add(&toplevel->events.set_title, &view->set_title);
    wl_signal_add(&toplevel->events.set_app_id, &view->set_app_id);
    wl_list_insert(&scene->views, &view->link);
    view->id = emit_window(view, SEASIDE_WINDOW_CREATED, false, false);
    bool indexed = false;
    if (view->id) {
        try {
            scene->views_by_id.insert_or_assign(view->id, view);
            indexed = true;
        } catch (...) {
            // The registered surface still owns its listeners until its destroy event.
        }
    }
    if (!indexed && scene->window) {
        fail(scene);
        wl_client_post_no_memory(wl_resource_get_client(toplevel->resource));
    }
    scene->snapshot.live_toplevels++;
}

static struct wlr_box view_source_viewport(const struct scene_view *view,
                                           struct seaside_scene_rect viewport) {
    double left = viewport.x, top = viewport.y;
    double right = (double)viewport.x + viewport.width,
           bottom = (double)viewport.y + viewport.height;
    view_source_position(view, &left, &top);
    view_source_position(view, &right, &bottom);
    /* Round towards the viewport so scaling an attached popup cannot put it
     * on a neighboring output. */
    return wlr_box{clamp_rounded_coordinate(ceil(left)), clamp_rounded_coordinate(ceil(top)),
                   clamp_rounded_coordinate(floor(right) - ceil(left)),
                   clamp_rounded_coordinate(floor(bottom) - ceil(top))};
}

static void unconstrain_popup(struct scene_popup *popup) {
    const struct scene_view *view = popup->view;
    struct wlr_box bounds = view_source_viewport(view, view->placement.output);
    if (!wlr_box_empty(&bounds)) {
        bounds.x = clamp_coordinate((int64_t)bounds.x + view->toplevel->base->geometry.x);
        bounds.y = clamp_coordinate((int64_t)bounds.y + view->toplevel->base->geometry.y);
        wlr_xdg_popup_unconstrain_from_box(popup->popup, &bounds);
    }
}

static void clip_popup(struct scene_popup *popup) {
    struct scene_view *view = popup->view;
    const struct seaside_scene_rect viewport =
        view->placement.fullscreen ? view->placement.output : view->placement.clip;
    struct wlr_scene_node *node = &popup->surface_tree->node;
    popup->source_clip = view_source_viewport(view, viewport);
    if (is_projected(view) || !has_viewport(viewport)) {
        wlr_scene_subsurface_tree_set_clip(node, nullptr);
        return;
    }
    int64_t x, y;
    source_node_position(view, node, &x, &y);
    const struct wlr_box clip = {clamp_coordinate((int64_t)popup->source_clip.x - x),
                                 clamp_coordinate((int64_t)popup->source_clip.y - y),
                                 popup->source_clip.width, popup->source_clip.height};
    wlr_scene_subsurface_tree_set_clip(node, &clip);
}

static void clip_view_popups(struct scene_view *view) {
    struct scene_popup *popup;
    wl_list_for_each(popup, &view->popups, owner_link) {
        clip_popup(popup);
    }
}

static void popup_commit(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_popup *popup = wl_container_of(listener, popup, commit);
    if (popup->awaiting_background_map) {
        if (!emit_window(popup->view, SEASIDE_WINDOW_POPUP_PRESENTING, false, false)) {
            wlr_xdg_popup_destroy(popup->popup);
            return;
        }
        if (wlr_surface_has_buffer(popup->popup->base->surface)) {
            popup->awaiting_background_map = false;
            wlr_scene_node_set_enabled(&popup->tree->node, true);
        }
    }
    if (popup->popup->base->initial_commit) {
        unconstrain_popup(popup);
        wlr_xdg_surface_schedule_configure(popup->popup->base);
    }
    seaside::place_committed_popup(popup, popup->popup, popup->view->popups, clip_popup);
    project_view_surfaces(popup->view);
}

static void popup_reposition(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_popup *popup = wl_container_of(listener, popup, reposition);
    unconstrain_popup(popup);
}

static void popup_tree_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_popup *popup = wl_container_of(listener, popup, tree_destroy);
    seaside_popup_focus_finish(&popup->focus);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->reposition.link);
    wl_list_remove(&popup->destroy.link);
    wl_list_remove(&popup->tree_destroy.link);
    wl_list_remove(&popup->link);
    wl_list_remove(&popup->owner_link);
    free(popup);
}

static void popup_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_popup *popup = wl_container_of(listener, popup, destroy);
    wlr_scene_node_destroy(&popup->tree->node);
}

static void new_popup(struct wl_listener *listener, void *data) noexcept {
    auto *scene = SceneListener::owner(listener);
    struct wlr_xdg_popup *xdg = static_cast<wlr_xdg_popup *>(data);
    if (!xdg->parent) {
        // A layer-shell popup receives its parent via zwlr_layer_surface.get_popup.
        return;
    }
    if (seaside_layer_scene_add_popup(scene->layers, xdg)) {
        return;
    }
    if (!scene->window) {
        wlr_xdg_popup_destroy(xdg);
        return;
    }
    struct scene_view *view =
        toplevel_view(scene, wlr_xdg_toplevel_try_from_wlr_surface(xdg->parent));
    /* Keep ancestor movement in the scene hierarchy while giving every XDG
     * surface its own local viewport clip. A popup can extend beyond its tile. */
    if (view && !view->popup_tree) {
        view->popup_tree = wlr_scene_tree_create(view->tree);
        if (!view->popup_tree) {
            wl_client_post_no_memory(wl_resource_get_client(xdg->resource));
            wlr_xdg_popup_destroy(xdg);
            return;
        }
        view->popup_tree->node.data = view;
        place_popup_tree(view);
    }
    struct wlr_scene_tree *parent_tree = view ? view->popup_tree : nullptr;
    if (!parent_tree) {
        struct scene_popup *parent = surface_popup(scene, xdg->parent);
        if (parent) {
            view = parent->view;
            parent_tree = parent->tree;
        }
    }
    if (!parent_tree) {
        wlr_xdg_popup_destroy(xdg);
        return;
    }
    struct scene_popup *popup = static_cast<scene_popup *>(calloc(1, sizeof(*popup)));
    if (popup) {
        popup->tree = wlr_scene_tree_create(parent_tree);
        if (popup->tree) {
            popup->surface_tree = wlr_scene_tree_create(popup->tree);
        }
        if (popup->surface_tree) {
            popup->branches.native = wlr_scene_tree_create(popup->surface_tree);
        }
    }
    if (!popup || !popup->branches.native ||
        !wlr_scene_subsurface_tree_create(popup->branches.native, xdg->base->surface)) {
        if (popup && popup->tree) {
            wlr_scene_node_destroy(&popup->tree->node);
        }
        free(popup);
        wl_client_post_no_memory(wl_resource_get_client(xdg->resource));
        wlr_xdg_popup_destroy(xdg);
        return;
    }
    seaside_blur_host_add(popup->tree, popup->surface_tree);
    popup->view = view;
    popup->popup = xdg;
    popup->awaiting_background_map =
        seaside::workspace_client(wl_resource_get_client(xdg->resource)).has_value();
    if (popup->awaiting_background_map) {
        wlr_scene_node_set_enabled(&popup->tree->node, false);
    }
    seaside_popup_focus_init(&popup->focus, xdg);
    popup->commit.notify = popup_commit;
    popup->reposition.notify = popup_reposition;
    popup->destroy.notify = popup_destroy;
    popup->tree_destroy.notify = popup_tree_destroy;
    wl_list_insert(&scene->popups, &popup->link);
    wl_list_insert(&view->popups, &popup->owner_link);
    wl_signal_add(&xdg->base->surface->events.commit, &popup->commit);
    wl_signal_add(&xdg->events.reposition, &popup->reposition);
    wl_signal_add(&xdg->events.destroy, &popup->destroy);
    wl_signal_add(&popup->tree->node.events.destroy, &popup->tree_destroy);
}

static struct scene_output *find_output(const struct seaside_scene_bridge *scene,
                                        const struct wlr_output *output) {
    struct scene_output *view;
    wl_list_for_each(view, &scene->outputs, link) {
        if (view->viewport->output == output) {
            return view;
        }
    }
    return nullptr;
}

static void fit_wallpaper(struct scene_output *view) {
    const struct wlr_buffer *image = view->owner->wallpaper;
    if (!image || view->width <= 0 || view->height <= 0) {
        wlr_scene_node_set_enabled(&view->wallpaper->node, false);
        return;
    }
    const double output_ratio = (double)view->width / view->height;
    wlr_fbox crop{0, 0, static_cast<double>(image->width), static_cast<double>(image->height)};
    if (crop.width / crop.height > output_ratio) {
        crop.width = crop.height * output_ratio;
        crop.x = (image->width - crop.width) / 2;
    } else {
        crop.height = crop.width / output_ratio;
        crop.y = (image->height - crop.height) / 2;
    }
    wlr_scene_buffer_set_source_box(view->wallpaper, &crop);
    wlr_scene_buffer_set_dest_size(view->wallpaper, view->width, view->height);
    wlr_scene_node_set_enabled(&view->wallpaper->node, true);
}

static void fit_banner(struct scene_output *view, bool project_now) {
    int height = 0;
    if (view->banner_logical_height > 0 && view->width > 0 && view->height > 1) {
        height = view->banner_logical_height < view->height ? view->banner_logical_height
                                                            : view->height - 1;
    }
    const bool visible = height > 0 && !view->banner_fullscreen;
    wlr_scene_node_set_enabled(&view->banner->node, visible);
    if (visible) {
        const struct wlr_fbox crop = {
            .x = 0,
            .y = 0,
            .width = static_cast<double>(view->banner_width),
            .height = (double)view->banner_height * height / view->banner_logical_height,
        };
        wlr_scene_buffer_set_source_box(view->banner, &crop);
        wlr_scene_buffer_set_dest_size(view->banner, view->width, height);
    }
    seaside_layer_scene_reserve_top(view->owner->layers, view->viewport->output, height,
                                    project_now);
}

static void update_output_appearance(struct scene_output *view) {
    struct wlr_output *output = view->viewport->output;
    int width = 0, height = 0;
    if (output->enabled) {
        wlr_output_effective_resolution(output, &width, &height);
        seaside_layer_scene_update_output(
            view->owner->layers, output,
            seaside_scene_rect{view->viewport->x, view->viewport->y, width, height});
    }
    const bool reraster = view->width != width || view->scale != output->scale;
    view->width = width;
    view->height = height;
    view->scale = output->scale;
    wlr_scene_node_set_position(&view->wallpaper->node, view->viewport->x, view->viewport->y);
    wlr_scene_node_set_position(&view->banner->node, view->viewport->x, view->viewport->y);
    fit_wallpaper(view);
    if (reraster) {
        // The old banner size belongs to another viewport. Drop it before
        // moving or stretching it into the new geometry.
        wlr_scene_buffer_set_buffer(view->banner, nullptr);
        view->banner_logical_height = 0;
        if (view->owner->appearance) {
            view->owner->appearance->viewport_changed(output, width, output->scale);
        }
    }
    fit_banner(view, false);
    if (view->owner->lock) {
        view->owner->lock->update_output(output, view->viewport->x, view->viewport->y);
    }
}

// What the output displays: the desktop or, while locked, only the lock scene.
// Null means that nothing may be drawn.
static struct wlr_scene_output *shown(const struct scene_output *view) {
    const auto &lock = view->owner->lock;
    return lock ? lock->viewport(view->viewport->output) : view->viewport;
}

static void notify_lock_changed(const struct seaside_scene_bridge *scene) {
    if (scene->lock && scene->lock_changed) {
        scene->lock_changed(scene->lock_changed_data);
    }
}

static void damage_whole_output(struct wlr_output *output) {
    int width = 0, height = 0;
    wlr_output_transformed_resolution(output, &width, &height);
    pixman_region32_t whole;
    pixman_region32_init_rect(&whole, 0, 0, static_cast<unsigned>(width),
                              static_cast<unsigned>(height));
    wlr_output_event_damage event{output, &whole};
    wl_signal_emit_mutable(&output->events.damage, &event);
    pixman_region32_fini(&whole);
    wlr_output_schedule_frame(output);
}

// Visits everything that can blur from the bottom of the scene to the top. The
// visitor may add nodes to the tree it is given.
template <typename Visit>
static void for_each_blur_host(wlr_scene_tree *tree, Visit visit, bool shown = true) {
    shown = shown && tree->node.enabled;
    auto *host = seaside_blur_host_find(tree);
    const auto *content = host ? host->content : nullptr;
    if (host) {
        visit(tree, *host, shown);
    }
    wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link) {
        if (node->type == WLR_SCENE_NODE_TREE && wlr_scene_tree_from_node(node) != content) {
            for_each_blur_host(wlr_scene_tree_from_node(node), visit, shown);
        }
    }
}

static void clear_output_blur(struct scene_output *output) {
    if (output->blur_active) {
        for_each_blur_host(
            &output->owner->scene->tree, [&](wlr_scene_tree *, seaside_blur_host &host, bool) {
                seaside_scene_blur_remove_output(host.blur, output->viewport->output);
            });
        output->blur_active = false;
    }
}

static void drop_front(struct scene_output *view) {
    wlr_buffer_unlock(view->front);
    view->front = nullptr;
}

static cursor_plane cursor_plane_of(struct wlr_output *output) {
    const struct wlr_output_cursor *cursor = output->hardware_cursor;
    // The generation counts every image set through Seaside, so an image
    // replaced and restored between two commits is seen even when its new
    // texture reuses the old address. The texture catches images set
    // directly through wlroots.
    const uint64_t generation = seaside_output_cursor_generation(output);
    if (!cursor || !cursor->enabled || !cursor->visible || !cursor->texture) {
        return {generation, nullptr, 0, 0, 0, 0};
    }
    return {generation,     cursor->texture,   (int)cursor->x,
            (int)cursor->y, cursor->hotspot_x, cursor->hotspot_y};
}

static void output_commit(struct wl_listener *listener, void *data) noexcept {
    struct scene_output *view = wl_container_of(listener, view, commit);
    const struct wlr_output_event_commit *event =
        static_cast<const wlr_output_event_commit *>(data);
    // Defensive: no reachable commit needs this. Enable, mode and render
    // format commits attach a new swapchain buffer, enable, mode, transform
    // and scale damage the whole scene output, and a build after an image
    // description commit renders the same pixels. Keep the invariant local.
    if (event->state->committed & (WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE |
                                   WLR_OUTPUT_STATE_RENDER_FORMAT | WLR_OUTPUT_STATE_TRANSFORM |
                                   WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_IMAGE_DESCRIPTION)) {
        drop_front(view);
    }
    view->committed_cursor = cursor_plane_of(view->viewport->output);
    if (event->state->committed &
        (WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED |
         WLR_OUTPUT_STATE_RENDER_FORMAT | WLR_OUTPUT_STATE_TRANSFORM | WLR_OUTPUT_STATE_SCALE)) {
        // A new configuration may accept what the old one rejected.
        view->tearing_window = 0;
        view->tearing = {};
    }
    if ((event->state->committed & WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED) &&
        event->state->adaptive_sync_enabled == view->sync_enabled) {
        view->sync_request = LutRequest::clean;
    }
    if (event->state->committed & (WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE |
                                   WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM)) {
        clear_output_blur(view);
        update_output_appearance(view);
        if (view->owner->night_light || view->render_status.night_light_applied) {
            view->lut_request = LutRequest::pending;
            wlr_output_schedule_frame(view->viewport->output);
        }
        notify_lock_changed(view->owner);
    }
}

static void output_present(struct wl_listener *listener, void *data) noexcept {
    struct scene_output *view = wl_container_of(listener, view, present);
    const struct wlr_output_event_present *event =
        static_cast<const wlr_output_event_present *>(data);
    if (view->owner->lock) {
        view->owner->lock->frame_presented(view->viewport->output, *event);
        notify_lock_changed(view->owner);
    }
    if (!view->pending_mode || event->commit_seq != view->pending_commit) {
        return;
    }
    if (event->presented) {
        view->render_status.presentation_mode = view->pending_mode;
        view->render_status.fallback_reason = view->pending_fallback;
        view->render_status.tearing_applied =
            view->pending_tearing && !(event->flags & WLR_OUTPUT_PRESENT_VSYNC);
        view->render_status.tearing_forced =
            view->render_status.tearing_applied && view->pending_forced;
        if (view->unsubmitted_scanout) {
            // A replacement flip has retired earlier scanout buffers. Only
            // now can the point for an unsubmitted buffer be signalled safely.
            wlr_drm_syncobj_timeline_signal(view->unsubmitted_scanout, view->unsubmitted_point);
            wlr_drm_syncobj_timeline_unref(view->unsubmitted_scanout);
            view->unsubmitted_scanout = nullptr;
        }
    }
    if (view->owner->frame_observer) {
        const seaside_scene_frame_observation observation{
            .event = "present",
            .presentation_mode = view->pending_mode,
            .commit_seq = event->commit_seq,
            .succeeded = event->presented,
            .tearing = event->presented && view->render_status.tearing_applied,
            .presentation_ns =
                event->presented && event->when.tv_sec >= 0 && event->when.tv_nsec >= 0
                    ? (uint64_t)event->when.tv_sec * 1000000000 + (uint64_t)event->when.tv_nsec
                    : 0,
            .reused = false,
        };
        view->owner->frame_observer(view->owner->frame_observer_data, view->viewport->output,
                                    &observation);
    }
    view->pending_mode = nullptr;
}

static bool env_enabled(const char *name) {
    const char *value = getenv(name);
    return value && strcmp(value, "1") == 0;
}

static bool drm_uses_atomic(int fd) {
    // Repeat the interface choice wlroots made for this device. It enabled
    // the atomic client cap on this same fd unless told not to or refused,
    // so asking again changes nothing and gets the same answer.
    if (env_enabled("WLR_DRM_FORCE_LIBLIFTOFF")) {
        return true;
    }
    return !env_enabled("WLR_DRM_NO_ATOMIC") && drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0;
}

static enum seaside_output_support tearing_support(struct wlr_output *output) {
    if (!wlr_output_is_drm(output)) {
        return SEASIDE_OUTPUT_UNSUPPORTED;
    }
    // wlroots refuses every tearing commit unless the cap for the interface
    // it uses is set: the atomic one on atomic KMS, the legacy one otherwise.
    const int fd = wlr_backend_get_drm_fd(output->backend);
    uint64_t cap = 0;
    const bool known =
        drmGetCap(fd,
                  drm_uses_atomic(fd) ? DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP : DRM_CAP_ASYNC_PAGE_FLIP,
                  &cap) == 0;
    return known && cap == 1 ? SEASIDE_OUTPUT_SUPPORTED : SEASIDE_OUTPUT_UNSUPPORTED;
}

static void find_async_hint(struct wlr_surface *surface, int, int, void *data) noexcept {
    auto *found = static_cast<std::pair<struct wlr_tearing_control_manager_v1 *, bool> *>(data);
    found->second |= surface->mapped &&
                     wlr_tearing_control_manager_v1_surface_hint_from_surface(
                         found->first, surface) == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC;
}

static bool view_requests_async(const struct seaside_scene_bridge *scene,
                                const struct scene_view *view) {
    // Wine's Wayland driver presents Vulkan on a subsurface, so look at the
    // whole surface tree for the hint, not just the root.
    std::pair<struct wlr_tearing_control_manager_v1 *, bool> found{scene->tearing, false};
    wlr_surface_for_each_surface(view->toplevel->base->surface, find_async_hint, &found);
    return found.second;
}

static void find_media_content(struct wlr_surface *surface, int, int, void *data) noexcept {
    auto *found = static_cast<std::pair<struct wlr_content_type_manager_v1 *, bool> *>(data);
    if (surface->mapped) {
        const auto type = wlr_surface_get_content_type_v1(found->first, surface);
        found->second |=
            type == WP_CONTENT_TYPE_V1_TYPE_VIDEO || type == WP_CONTENT_TYPE_V1_TYPE_PHOTO;
    }
}

// Video and photo content keeps its frames whole even when tearing is forced:
// a player paces its own frames, so presenting them early gains nothing.
static bool view_shows_media(const struct seaside_scene_bridge *scene,
                             const struct scene_view *view) {
    std::pair<struct wlr_content_type_manager_v1 *, bool> found{scene->content_type, false};
    wlr_surface_for_each_surface(view->toplevel->base->surface, find_media_content, &found);
    return found.second;
}

static void find_drag_icon(struct wlr_scene_buffer *buffer, int, int, void *data) noexcept {
    auto *found = static_cast<std::pair<const struct wlr_scene_output *, bool> *>(data);
    found->second |= (buffer->WLR_PRIVATE.active_outputs >> found->first->WLR_PRIVATE.index) & 1;
}

static bool drag_icon_on(const struct seaside_scene_bridge *scene,
                         const struct wlr_scene_output *output) {
    std::pair<const struct wlr_scene_output *, bool> found{output, false};
    wlr_scene_node_for_each_buffer(&scene->drag_icons->node, find_drag_icon, &found);
    return found.second;
}

// The window to present asynchronously, or 0. *forced is set when only
// SEASIDE_TEARING_ALWAYS makes it a candidate: the window did not ask.
static uint64_t tearing_candidate(const struct scene_output *output, bool *forced) {
    const struct seaside_scene_bridge *scene = output->owner;
    *forced = false;
    // The kernel rejects a changed VRR_ENABLED in an asynchronous flip.
    if (scene->tearing_mode == SEASIDE_TEARING_OFF || output->lut_request != LutRequest::clean ||
        output->sync_request != LutRequest::clean ||
        output->render_status.tearing == SEASIDE_OUTPUT_UNSUPPORTED ||
        output->banner->node.enabled || drag_icon_on(scene, output->viewport) ||
        seaside_layer_scene_has_overlay(scene->layers, output->viewport->output) ||
        output->viewport->output->attach_render_locks > (scene->direct_scanout ? 0 : 1)) {
        return 0;
    }
    const struct scene_view *top = nullptr, *view;
    wl_list_for_each(view, &scene->views, link) {
        if (view->mapped && view->placement.visible &&
            view->placement.output.x == output->viewport->x &&
            view->placement.output.y == output->viewport->y &&
            (!top || view->placement.stacking > top->placement.stacking)) {
            top = view;
        }
    }
    if (!top || !top->placement.fullscreen) {
        return 0;
    }
    if (view_requests_async(scene, top)) {
        return top->id;
    }
    if (scene->tearing_mode == SEASIDE_TEARING_ALWAYS && !view_shows_media(scene, top)) {
        *forced = true;
        return top->id;
    }
    return 0;
}

static struct wlr_color_transform *night_light_transform(size_t size, int kelvin) {
    // Approximate black-body RGB gains relative to the compositor's neutral
    // 6500 K white, using representative wavelengths and SDR encoding.
    const double wavelengths[] = {610e-9, 550e-9, 460e-9};
    double gains[3], peak = 0;
    for (size_t channel = 0; channel < 3; ++channel) {
        const double c2 = 0.01438776877 / wavelengths[channel];
        gains[channel] = expm1(c2 / 6500) / expm1(c2 / kelvin);
        peak = fmax(peak, gains[channel]);
    }
    uint16_t *ramp = static_cast<uint16_t *>(malloc(3 * size * sizeof(*ramp)));
    if (!ramp) {
        return nullptr;
    }
    for (size_t channel = 0; channel < 3; ++channel) {
        const double gain = pow(gains[channel] / peak, 1.0 / 2.2);
        for (size_t i = 0; i < size; ++i) {
            ramp[channel * size + i] =
                (uint16_t)lround(gain * UINT16_MAX * (double)i / (double)(size - 1));
        }
    }
    struct wlr_color_transform *transform =
        wlr_color_transform_init_lut_3x1d(size, ramp, ramp + size, ramp + 2 * size);
    free(ramp);
    return transform;
}

static bool prepare_night_light(struct scene_output *view, struct wlr_output_state *state) {
    if (view->lut_request == LutRequest::clean) {
        return false;
    }
    view->lut_request = LutRequest::clean;
    const struct seaside_scene_bridge *scene = view->owner;
    const size_t size = wlr_output_get_gamma_size(view->viewport->output);
    if (size < 2 || size > UINT16_MAX + 1u) {
        view->render_status.night_light_reason = "no usable hardware gamma LUT";
        return false;
    }
    if (!scene->night_light && !view->render_status.night_light_applied) {
        view->render_status.night_light_reason = nullptr;
        return false;
    }
    struct wlr_color_transform *transform =
        scene->night_light ? night_light_transform(size, scene->temperature_kelvin) : nullptr;
    if (scene->night_light && !transform) {
        view->render_status.night_light_reason = "could not allocate hardware gamma LUT";
        return false;
    }
    // This state goes directly to KMS. The scene's color transform option
    // would render a GPU pass, which is outside the hardware-only policy.
    wlr_output_state_set_color_transform(state, transform);
    wlr_color_transform_unref(transform);
    return true;
}

static bool prepare_adaptive_sync(struct scene_output *view, struct wlr_output_state *state) {
    if (view->sync_request == LutRequest::clean) {
        return false;
    }
    const struct wlr_output *output = view->viewport->output;
    if ((output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) == view->sync_enabled) {
        view->sync_request = LutRequest::clean;
        return false;
    }
    // Riding a buffer commit keeps the KMS commit non-blocking. A commit
    // without a buffer would block the event loop for a refresh or two.
    wlr_output_state_set_adaptive_sync_enabled(state, view->sync_enabled);
    return true;
}

static void adaptive_sync_done(struct scene_output *view, bool applied) {
    const struct seaside_scene_bridge *scene = view->owner;
    if (scene->adaptive_sync_done) {
        scene->adaptive_sync_done(scene->adaptive_sync_data, view->viewport->output, applied);
    }
}

// The window inside its border, in layout coordinates.
static struct wlr_box window_box(const struct scene_view *view) {
    struct wlr_box box = {view->tree->node.x, view->tree->node.y,
                          view->toplevel->base->geometry.width,
                          view->toplevel->base->geometry.height};
    if (has_viewport(drawn(view).geometry)) {
        box.width = drawn(view).geometry.width;
        box.height = drawn(view).geometry.height;
    }
    return box;
}

// Boxes that touch still touch afterwards. Without memory nothing is left.
static void scale_region(pixman_region32_t *region, const wlr_fbox &source, const wlr_box &target) {
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(region, &count);
    std::vector<pixman_box32_t> scaled;
    try {
        scaled.reserve(count);
    } catch (const std::bad_alloc &) {
        count = 0;
    }
    const double x = target.width / source.width, y = target.height / source.height;
    for (const auto &box : std::span(boxes, count)) {
        const pixman_box32_t edges{target.x + (int)lround((box.x1 - source.x) * x),
                                   target.y + (int)lround((box.y1 - source.y) * y),
                                   target.x + (int)lround((box.x2 - source.x) * x),
                                   target.y + (int)lround((box.y2 - source.y) * y)};
        if (edges.x1 < edges.x2 && edges.y1 < edges.y2) {
            scaled.push_back(edges);
        }
    }
    pixman_region32_fini(region);
    if (!pixman_region32_init_rects(region, scaled.data(), (int)scaled.size())) {
        pixman_region32_init(region);
    }
}

// Adds the parts of a tree where its surfaces ask for blur, in layout coordinates.
static void collect_blur_requests(wlr_scene_node *node, pixman_region32_t *area) {
    int x, y;
    if (!node->enabled) {
        return;
    }
    if (node->type == WLR_SCENE_NODE_TREE) {
        wlr_scene_node *child;
        wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
            collect_blur_requests(child, area);
        }
        return;
    }
    if (node->type != WLR_SCENE_NODE_BUFFER || !wlr_scene_node_coords(node, &x, &y)) {
        return;
    }
    auto *buffer = wlr_scene_buffer_from_node(node);
    const auto *surface = seaside_scene_buffer_surface(buffer);
    const auto *region = surface ? seaside::background_blur_region(surface) : nullptr;
    const int width = buffer->dst_width, height = buffer->dst_height;
    if (!region || width <= 0 || height <= 0) {
        return;
    }
    // The part of the surface this node shows. An unscaled node starts where
    // its clip does.
    wlr_fbox source{(double)node->x, (double)node->y, (double)width, (double)height};
    if (buffer->point_accepts_input == projected_point_accepts_input) {
        source = static_cast<projected_surface *>(node->data)->source;
    }
    if (wlr_fbox_empty(&source)) {
        return;
    }
    pixman_region32_t shown;
    pixman_region32_init(&shown);
    const int left = (int)floor(source.x), top = (int)floor(source.y);
    pixman_region32_intersect_rect(&shown, region, left, top,
                                   (int)ceil(source.x + source.width) - left,
                                   (int)ceil(source.y + source.height) - top);
    if (source.width == width && source.height == height) {
        pixman_region32_translate(&shown, x - left, y - top);
    } else {
        scale_region(&shown, source, {x, y, width, height});
    }
    pixman_region32_intersect_rect(&shown, &shown, x, y, width, height);
    pixman_region32_union(area, area, &shown);
    pixman_region32_fini(&shown);
}

// Whether the client decides about blur itself. Its choice counts even where
// nothing of it is on the screen.
static bool chooses_blur(const scene_view *view) {
    bool chosen = false;
    wlr_surface_for_each_surface(
        view->toplevel->base->surface,
        [](wlr_surface *surface, int, int, void *data) noexcept {
            *static_cast<bool *>(data) |= seaside::background_blur_region(surface) != nullptr;
        },
        &chosen);
    return chosen;
}

// Where to blur behind a window, bar or menu, in layout coordinates.
static void collect_blur_area(const seaside_blur_host &host, pixman_region32_t *area) {
    const auto *view = static_cast<const scene_view *>(host.window);
    if (view &&
        ((view->id && !view->placement.visible) || view->placement.fullscreen || !view->mapped)) {
        return;
    }
    collect_blur_requests(&host.content->node, area);
    if (view && !pixman_region32_not_empty(area) && !chooses_blur(view)) {
        // A window that doesn't choose gets blur wherever it is see-through.
        // Its shadow and invisible resize edges lie outside this box.
        const struct wlr_box window = window_box(view);
        pixman_region32_union_rect(area, area, window.x, window.y, window.width, window.height);
    }
}

// Visits what can blur on an output, with its area and the request to draw it.
// Going up, everything samples the blur of what lies below it.
template <typename Visit> static void for_each_blur_request(scene_output *output, Visit visit) {
    struct seaside_scene_bridge *scene = output->owner;
    for_each_blur_host(&scene->scene->tree,
                       [&](wlr_scene_tree *tree, seaside_blur_host &host, bool shown) {
                           pixman_region32_t area;
                           pixman_region32_init(&area);
                           if (shown) {
                               collect_blur_area(host, &area);
                           }
                           visit(host, seaside_blur_request{
                                           .stack = &scene->scene->tree,
                                           .window = tree,
                                           .content = host.content,
                                           .area = &area,
                                           .output = output->viewport->output,
                                           .viewport = {output->viewport->x, output->viewport->y,
                                                        output->width, output->height},
                                           .strength = scene->blur_strength,
                                           .passes = scene->blur_passes,
                                       });
                           pixman_region32_fini(&area);
                       });
}

static bool blur_outdated(struct scene_output *output) {
    bool outdated = false;
    for_each_blur_request(
        output, [&](const seaside_blur_host &host, const seaside_blur_request &request) {
            outdated = outdated || seaside_scene_blur_outdated(host.blur, request);
        });
    return outdated;
}

static bool prepare_blur(struct scene_output *output) {
    bool applied = false;
    if (output->owner->blur_strength > 0) {
        for_each_blur_request(output,
                              [&](seaside_blur_host &host, const seaside_blur_request &request) {
                                  applied |= seaside_scene_blur_update(&host.blur, request);
                              });
    }
    return applied;
}

// Sample listeners live for one synchronous scene build. Native nodes can
// also sample an attachment after leaving projection, including after a
// protocol-object destroy. Pacing is separate from release accounting.
struct frame_consumer {
    struct wl_listener sample;
    struct wlr_scene_buffer *buffer;
    struct wlr_linux_drm_syncobj_surface_v1_state *sync;
    bool sampled;
    bool gles_read;
};

struct frame_consumers {
    struct wl_array *items;
    bool failed;
};

static void mark_sampled(struct wl_listener *listener, void *data) noexcept {
    frame_consumer *item = wl_container_of(listener, item, sample);
    item->sampled = true;
#if WLR_HAS_GLES2_RENDERER
    const auto &event = *static_cast<wlr_scene_output_sample_event *>(data);
    auto *output = event.output->output;
    if (!event.direct_scanout && wlr_renderer_is_gles2(output->renderer)) {
        // GLES has already issued this draw, but the pass hasn't exported
        // its fence yet. Retain the merger even if that export later fails.
        item->gles_read = true;
        if (!event.release_timeline ||
            !wlr_linux_drm_syncobj_v1_state_add_release_point(
                item->sync, event.release_timeline, event.release_point, output->event_loop)) {
            glFinish(); // output_sample runs inside the renderer's current pass
        }
    }
#else
    (void)data;
#endif
}

static void prepare_frame_consumer(struct wlr_scene_buffer *buffer, int, int, void *data) noexcept {
    auto &consumers = *static_cast<frame_consumers *>(data);
    auto *surface = seaside_scene_buffer_surface(buffer);
    auto *sync = surface ? seaside_wlr_attachment_sync(surface) : nullptr;
    if (!sync || !buffer->buffer) {
        return;
    }
    if (!sync->WLR_PRIVATE.release_merger || !surface->buffer ||
        buffer->buffer != &surface->buffer->base) {
        consumers.failed = true;
        return;
    }
    // wlroots may have reconfigured a native node from a newly created,
    // empty syncobj object. Restore the attachment's actual acquire fence.
    if (buffer->WLR_PRIVATE.wait_timeline != sync->acquire_timeline ||
        buffer->WLR_PRIVATE.wait_point != sync->acquire_point) {
        auto *wait = wlr_drm_syncobj_timeline_ref(sync->acquire_timeline);
        wlr_drm_syncobj_timeline_unref(buffer->WLR_PRIVATE.wait_timeline);
        buffer->WLR_PRIVATE.wait_timeline = wait;
        buffer->WLR_PRIVATE.wait_point = sync->acquire_point;
    }
    auto *item =
        static_cast<frame_consumer *>(wl_array_add(consumers.items, sizeof(frame_consumer)));
    if (!item) {
        consumers.failed = true;
        return;
    }
    *item = {.sample = {.link = {}, .notify = mark_sampled},
             .buffer = buffer,
             .sync = sync,
             .sampled = false,
             .gles_read = false};
}

#if WLR_HAS_GLES2_RENDERER
static void finish_failed_gles_pass(struct wlr_scene_output *scene_output) {
    // submit() restored its caller's context, possibly EGL_NO_CONTEXT.
    // Drain the context that issued the draws before signaling the missing
    // render point. On EGL failure leave the read queued: a later fence in
    // this same renderer timeline also orders the failed pass's commands.
    auto *egl = wlr_gles2_renderer_get_egl(scene_output->output->renderer);
    const EGLDisplay display = wlr_egl_get_display(egl);
    const EGLDisplay previous = eglGetCurrentDisplay();
    const EGLContext context = eglGetCurrentContext();
    const EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
    if (eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, wlr_egl_get_context(egl))) {
        glFinish();
        if (glGetError() == GL_NO_ERROR) {
            wlr_drm_syncobj_timeline_signal(scene_output->WLR_PRIVATE.in_timeline,
                                            scene_output->WLR_PRIVATE.in_point);
        }
        eglMakeCurrent(previous == EGL_NO_DISPLAY ? display : previous, draw, read, context);
    }
}
#endif

static bool wait_for_render(struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
    int result;
    do {
        result = drmSyncobjTimelineWait(timeline->drm_fd, &timeline->handle, &point, 1, INT64_MAX,
                                        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr);
    } while (result == -EINTR);
    return result == 0;
}

static bool fence_implicit_output(struct wlr_output_state *state) {
    // The scene rendered with explicit synchronization into a compositor
    // buffer. Hand the write fence to an implicit-only backend on every plane.
    wlr_dmabuf_attributes attrs{};
    auto *timeline = state->wait_timeline;
    const auto point = state->wait_point;
    bool imported = false;
    if (wlr_buffer_get_dmabuf(state->buffer, &attrs)) {
        int fd = wlr_drm_syncobj_timeline_export_sync_file(timeline, point);
        if (fd >= 0) {
            dma_buf_import_sync_file fence{DMA_BUF_SYNC_WRITE, fd};
            imported = true;
            for (int i = 0; i < attrs.n_planes; ++i) {
                imported &= ioctl(attrs.fd[i], DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &fence) == 0;
            }
            close(fd);
        }
    }
    const bool ready = imported || wait_for_render(timeline, point);
    state->committed &= ~(WLR_OUTPUT_STATE_WAIT_TIMELINE | WLR_OUTPUT_STATE_SIGNAL_TIMELINE);
    wlr_drm_syncobj_timeline_unref(state->wait_timeline);
    wlr_drm_syncobj_timeline_unref(state->signal_timeline);
    state->wait_timeline = state->signal_timeline = nullptr;
    return ready;
}

static void refresh_composition_feedback(struct wlr_scene_buffer *buffer, int, int,
                                         void *data) noexcept {
    if (buffer->point_accepts_input == projected_point_accepts_input) {
        update_projected_feedback(static_cast<projected_surface *>(buffer->node.data),
                                  static_cast<wlr_scene_output *>(data), false);
    }
}

static uint64_t monotonic_ns() {
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0
               ? (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec
               : 0;
}

// State a driver will not change in an asynchronous flip.
constexpr uint32_t synchronized_state =
    WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED |
    WLR_OUTPUT_STATE_COLOR_TRANSFORM | WLR_OUTPUT_STATE_RENDER_FORMAT |
    WLR_OUTPUT_STATE_IMAGE_DESCRIPTION;
constexpr unsigned tearing_failure_limit = 3;
// Distinct from "backend has no asynchronous page flips", which is reported
// when the device lacks the capability and tearing is never attempted.
constexpr const char *tearing_rejected = "backend rejected asynchronous presentation";
constexpr const char *tearing_backing_off =
    "backend rejected asynchronous presentation; retrying after a back-off";
constexpr uint64_t tearing_backoff_min_ns = 250000000, tearing_backoff_max_ns = 8000000000;

static flip_layout flip_layout_of(struct wlr_buffer *buffer, bool scanout) {
    flip_layout layout{scanout, 0, 0, 0, buffer->width, buffer->height};
    struct wlr_dmabuf_attributes attributes{};
    if (wlr_buffer_get_dmabuf(buffer, &attributes)) {
        layout.format = attributes.format;
        layout.modifier = attributes.modifier;
        layout.stride = attributes.stride[0];
    }
    return layout;
}

static void accept_async(struct scene_output *view, const flip_layout &layout) {
    view->tearing = {
        .tried = true, .layout = layout, .failures = 0, .backoff_ns = 0, .retry_after_ns = 0};
    view->render_status.tearing = SEASIDE_OUTPUT_SUPPORTED;
    view->render_status.tearing_reason = nullptr;
}

static void reject_async(struct scene_output *view, const flip_layout &layout, uint64_t now) {
    struct tearing_attempts &tearing = view->tearing;
    // The first attempt for a candidate, and the first after a switch of
    // render path or buffer layout, may fail for reasons that pass at once.
    const bool transient = !tearing.tried || layout != tearing.layout;
    tearing.tried = true;
    tearing.layout = layout;
    view->render_status.tearing_reason = tearing_rejected;
    // Once a back-off is in force, every rejection until the next success
    // re-arms it, even for a new candidate. Candidates come and go with
    // overlays, drag icons and render locks; without this each return would
    // cost several rejected commits on a driver that never accepts one.
    const bool backed_off = tearing.backoff_ns != 0;
    if (!backed_off && (transient || ++tearing.failures < tearing_failure_limit)) {
        return;
    }
    tearing.backoff_ns =
        std::clamp(tearing.backoff_ns * 2, tearing_backoff_min_ns, tearing_backoff_max_ns);
    tearing.retry_after_ns = now + tearing.backoff_ns;
}

static void observe_commit(const struct scene_output *view, const struct wlr_output_state *state,
                           bool scanout, bool committed, bool async, bool reused = false) {
    if (!view->owner->frame_observer) {
        return;
    }
    struct wlr_output *output = view->viewport->output;
    const seaside_scene_frame_observation observation{
        .event = "commit",
        .presentation_mode = state->buffer ? (scanout ? "scanout" : "composed") : nullptr,
        .commit_seq = committed ? output->commit_seq : 0,
        .succeeded = committed,
        .tearing = async,
        .presentation_ns = 0,
        .reused = reused,
    };
    view->owner->frame_observer(view->owner->frame_observer_data, output, &observation);
}

// Follow the output's tearing candidate across frames. True while a back-off
// after rejected asynchronous flips holds this candidate to synchronized ones.
static bool track_tearing_candidate(struct scene_output *view, uint64_t candidate, uint64_t now) {
    if (candidate != view->tearing_window) {
        view->tearing_window = candidate;
        view->tearing.tried = false;
        view->tearing.failures = 0;
        if (now >= view->tearing.retry_after_ns) {
            view->render_status.tearing_reason = nullptr;
        }
    }
    const bool backing_off = candidate && now < view->tearing.retry_after_ns;
    if (backing_off) {
        view->render_status.tearing_reason = tearing_backing_off;
    } else if (view->render_status.tearing_reason == tearing_backing_off) {
        view->render_status.tearing_reason = tearing_rejected;
    }
    return backing_off;
}

static const char *composed_fallback(const struct scene_output *view, bool blur) {
    return view->retry_composed           ? "scanout commit rejected"
           : blur                         ? "backdrop blur requires composition"
           : !view->owner->direct_scanout ? "direct scanout disabled"
           : !wlr_output_is_direct_scanout_allowed(view->viewport->output)
               ? "output requires composition"
               : "scene or buffer not eligible for scanout";
}

// A composed build renders only the damage, into a buffer that holds earlier
// frames, and wlroots rotates the damage ring's history only when it renders.
// With no damage, and every other input to the build unchanged since the last
// composed commit, the build would reproduce that commit's buffer, so it can
// be committed again without rendering. Damage added in between goes to the
// ring's current region, which must be empty here, so the ring stays correct.
// A tearing candidate's frame is reused too: a frame without damage shows
// nothing new, so it is never an asynchronous flip, built or reused.
static bool front_reusable(struct scene_output *view, bool blur, int render_locks) {
    struct wlr_scene_output *scene_output = shown(view);
    struct wlr_output *output = scene_output->output;
    auto &internal = scene_output->WLR_PRIVATE;
    return view->front && output->needs_frame && output->swapchain &&
           wlr_swapchain_has_buffer(output->swapchain, view->front) &&
           pixman_region32_empty(&internal.pending_commit_damage) &&
           pixman_region32_empty(&scene_output->damage_ring.current) &&
           // A gamma or color transform change makes the build damage the
           // whole output, and a scanout-to-composition transition is still
           // counting down to its composition format feedback.
           !internal.gamma_lut_changed &&
           internal.gamma_lut_color_transform == internal.prev_gamma_lut_color_transform &&
           !internal.prev_supplied_color_transform && internal.dmabuf_feedback_debounce == 0 &&
           scene_output->scene->WLR_PRIVATE.debug_damage_option == WLR_SCENE_DEBUG_DAMAGE_NONE &&
           view->lut_request == LutRequest::clean && !view->retry_composed && !view->retry_frame &&
           // A pending adaptive-sync change rides the next built commit.
           view->sync_request == LutRequest::clean &&
           // Locks and blur decide between scanout and composition. A visible
           // software cursor also blocks scanout, but it appears, moves and
           // disappears only with damage, and so does a software-cursor lock
           // that hides the hardware cursor.
           render_locks == view->front_render_locks && blur == view->front_blur;
}

static bool commit_front(struct scene_output *view, bool blur) {
    struct wlr_scene_output *scene_output = shown(view);
    struct wlr_output *output = scene_output->output;
    auto &internal = scene_output->WLR_PRIVATE;
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_buffer(&state, view->front);
    pixman_region32_t none;
    pixman_region32_init(&none);
    wlr_output_state_set_damage(&state, &none);
    pixman_region32_fini(&none);
    if (internal.in_timeline) {
        // The buffer finished rendering before its first commit. Give the
        // backend a fresh release point as a build would, with nothing to wait on.
        wlr_output_state_set_signal_timeline(&state, internal.out_timeline, ++internal.out_point);
    }
    // A reused frame has no damage, so even a tearing candidate's is
    // synchronized. Follow the candidate as a build would, so reuse neither
    // resets nor counts against its asynchronous attempts.
    bool forced = false;
    track_tearing_candidate(view, blur || view->owner->lock ? 0 : tearing_candidate(view, &forced),
                            monotonic_ns());
    const bool committed = wlr_output_commit_state(output, &state);
    observe_commit(view, &state, false, committed, false, true);
    wlr_output_state_finish(&state);
    if (!committed) {
        // Handle it as a rejected composed frame: the next frame renders.
        drop_front(view);
        view->retry_frame = true;
        wlr_output_schedule_frame(output);
        return false;
    }
    view->pending_commit = output->commit_seq;
    view->pending_mode = "composed";
    view->pending_tearing = view->pending_forced = false;
    // The reason recorded with the buffer: after a rejected scanout the
    // retry flag that explains it is already clear.
    view->pending_fallback = view->front_fallback;
    return true;
}

/* wlroots debounces scanout-format feedback by counting frames, 30 of them
 * (DMABUF_FEEDBACK_DEBOUNCE_FRAMES in types/scene/wlr_scene.c). That is 500 ms
 * at 60 Hz but 83 ms at 360 Hz, so at high refresh rates a brief overlay flips
 * a fullscreen client's buffer format and back. Keep the counter's meaning,
 * 0 for settled composition, 30 for settled scanout and anything between for
 * no change, but decide the change here. Frames that disagree with the
 * settled state advance a change, by one frame and by their duration capped
 * at one 60 Hz frame; frames that agree take it back. Entering scanout takes
 * 30 frames or 100 ms; leaving it takes 500 ms. */
static void settle_feedback(struct scene_output *view, uint8_t before) {
    auto &counter = view->viewport->WLR_PRIVATE.dmabuf_feedback_debounce;
    // The scene moved the counter up for a scanout candidate and down
    // otherwise, saturating at 0 and 30.
    const bool candidate =
        counter > before || (counter == before && before == feedback_settled_frames);
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return;
    }
    const uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
    auto &debounce = view->feedback;
    const uint64_t elapsed = std::min(now_ns - debounce.last_ns, feedback_frame_cap_ns);
    debounce.last_ns = now_ns;
    if (candidate != debounce.scanout) {
        debounce.progress_ns += elapsed;
        ++debounce.progress_frames;
        const bool settled = candidate ? debounce.progress_frames >= feedback_settled_frames ||
                                             debounce.progress_ns >= feedback_enter_ns
                                       : debounce.progress_ns >= feedback_leave_ns;
        if (settled) {
            debounce.scanout = candidate;
            debounce.progress_ns = 0;
            debounce.progress_frames = 0;
        }
    } else {
        debounce.progress_ns -= std::min(debounce.progress_ns, elapsed);
        debounce.progress_frames -= std::min(debounce.progress_frames, 1u);
    }
    const bool changing = debounce.progress_ns || debounce.progress_frames;
    counter = changing           ? feedback_settled_frames / 2
              : debounce.scanout ? feedback_settled_frames
                                 : 0;
}

static bool commit_frame(struct scene_output *view) {
    struct wlr_scene_output *scene_output = shown(view);
    if (!scene_output) {
        return false;
    }
    const bool locked = view->owner->lock != nullptr;
    struct wlr_output *output = scene_output->output;
    if (!wlr_scene_output_needs_frame(scene_output) && view->lut_request == LutRequest::clean &&
        view->sync_request == LutRequest::clean) {
        return true;
    }

    view->frame_consumers.size = 0;
    frame_consumers consumers{&view->frame_consumers, false};
    if (seaside_wlr_has_explicit_attachments()) {
        wlr_scene_output_for_each_buffer(scene_output, prepare_frame_consumer, &consumers);
    }
    std::span samples(static_cast<frame_consumer *>(view->frame_consumers.data),
                      view->frame_consumers.size / sizeof(frame_consumer));
    const bool implicit_output = !samples.empty() && !scene_output->WLR_PRIVATE.in_timeline;
    if (implicit_output && !view->composition_timeline) {
        view->composition_timeline =
            wlr_drm_syncobj_timeline_create(wlr_renderer_get_drm_fd(output->renderer));
    }
    if (consumers.failed || (implicit_output && !view->composition_timeline)) {
        return false;
    }
    const bool blur = view->blur_active = !locked && prepare_blur(view);
    const bool render_locked = blur || implicit_output;
    // Count this frame's own lock too: it decides scanout eligibility as well.
    const int render_locks = output->attach_render_locks + (render_locked ? 1 : 0);
    if (front_reusable(view, blur, render_locks)) {
        return commit_front(view, blur);
    }
    // Let the swapchain hand the front buffer back for this build, as it
    // would without reuse. A successful composed commit records a new one.
    drop_front(view);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    const bool retry_lut = view->lut_request == LutRequest::retry;
    const bool retry_sync = view->sync_request == LutRequest::retry;
    if (render_locked) {
        wlr_output_lock_attach_render(output, true);
    }
    const auto debounce = scene_output->WLR_PRIVATE.dmabuf_feedback_debounce;
    auto *backend_release = scene_output->WLR_PRIVATE.out_timeline;
    if (implicit_output) {
        // wlroots 0.20 supplies in_timeline to the render pass and expects
        // an out_timeline alongside it. No backend signal is submitted here.
        scene_output->WLR_PRIVATE.in_timeline = scene_output->WLR_PRIVATE.out_timeline =
            view->composition_timeline;
    }
    for (auto &item : samples) {
        wl_signal_add(&item.buffer->events.output_sample, &item.sample);
    }
    wlr_scene_output_state_options options{};
    options.force_composition = locked || view->retry_composed || retry_lut || retry_sync;
    bool built = wlr_scene_output_build_state(scene_output, &state, &options);
#if WLR_HAS_GLES2_RENDERER
    if (!built && std::ranges::any_of(samples, &frame_consumer::gles_read)) {
        finish_failed_gles_pass(scene_output);
    }
#endif
    for (auto &item : samples) {
        wl_list_remove(&item.sample.link);
    }
    if (implicit_output) {
        scene_output->WLR_PRIVATE.in_timeline = nullptr;
        scene_output->WLR_PRIVATE.out_timeline = backend_release;
    }
    if (render_locked) {
        wlr_output_lock_attach_render(output, false);
    }
    const bool scanout =
        built && state.buffer &&
        (!output->swapchain || !wlr_swapchain_has_buffer(output->swapchain, state.buffer));
    if (built && !locked) {
        settle_feedback(view, debounce);
    }
    if (built && debounce && !scene_output->WLR_PRIVATE.dmabuf_feedback_debounce &&
        view->owner->scene->linux_dmabuf_v1) {
        wlr_scene_output_for_each_buffer(scene_output, refresh_composition_feedback, scene_output);
    }
    if (built && state.buffer && !samples.empty()) {
        auto *release = scanout ? state.signal_timeline : state.wait_timeline;
        const auto point = scanout ? state.signal_point : state.wait_point;
        for (const auto &item : samples) {
            if (item.sampled && !item.gles_read &&
                (!release || !wlr_linux_drm_syncobj_v1_state_add_release_point(
                                 item.sync, release, point, output->event_loop))) {
                // Scanout hasn't been submitted; composition already has.
                built = !scanout && release && wait_for_render(release, point);
                break;
            }
        }
        if (implicit_output && built) {
            built = fence_implicit_output(&state);
        }
    }
    if (built && state.buffer && !scanout && !state.wait_timeline &&
        (locked || seaside_blur_uses_cpu_gles(output->renderer))) {
        // Until its drawing is done, the buffer still holds an old picture. A
        // virtual display would keep that one until the next frame. While
        // locked it could be the desktop, so don't rely on any driver there.
        built = seaside_blur_finish_gles(output->renderer) || !locked;
    }
    // An undamaged frame shows nothing new, so tearing it gains nothing.
    const bool damaged =
        !(state.committed & WLR_OUTPUT_STATE_DAMAGE) || pixman_region32_not_empty(&state.damage);
    const wlr_box identity{0, 0, state.buffer ? state.buffer->width : 0,
                           state.buffer ? state.buffer->height : 0};
    if (scanout && (!wlr_fbox_empty(&state.buffer_src_box) ||
                    (!wlr_box_empty(&state.buffer_dst_box) &&
                     !wlr_box_equal(&state.buffer_dst_box, &identity)))) {
        // Scene damage is in output pixels. KMS FB_DAMAGE_CLIPS is in source
        // framebuffer pixels; omit the optional hint on a mapped scanout.
        // Only change this submitted state, never the scene's damage history.
        state.committed &= ~WLR_OUTPUT_STATE_DAMAGE;
    }
    const uint64_t now = monotonic_ns();
    bool async = false, forced = false;
    if (built && state.buffer) {
        const uint64_t candidate = blur || locked ? 0 : tearing_candidate(view, &forced);
        const bool backing_off = track_tearing_candidate(view, candidate, now);
        // A changed cursor plane cannot ride an asynchronous flip. Deferring
        // the cursor instead would stall it: tearing has no vsynced frames.
        async = candidate && !backing_off && damaged &&
                cursor_plane_of(output) == view->committed_cursor;
    }
    const bool lut = built && prepare_night_light(view, &state);
    const bool sync = built && state.buffer && prepare_adaptive_sync(view, &state);
    // The kernel rejects an asynchronous flip that also changes these.
    async = async && !(state.committed & synchronized_state);
    state.tearing_page_flip = async;
    bool committed = built && wlr_output_commit_state(output, &state);
    if (async) {
        const flip_layout layout = flip_layout_of(state.buffer, scanout);
        if (committed) {
            accept_async(view, layout);
        } else {
            // A rejected asynchronous flip fails in atomic check with no side
            // effects. Present the same buffer synchronized in this frame
            // rather than render it again on the next one.
            observe_commit(view, &state, scanout, false, true);
            state.tearing_page_flip = async = false;
            committed = wlr_output_commit_state(output, &state);
            // When the synchronized commit fails too, the state itself was
            // bad. Do not count that against asynchronous presentation.
            if (committed) {
                reject_async(view, layout, now);
            }
        }
    }
    observe_commit(view, &state, scanout, committed, async);
    // Never reuse a client buffer: a scanout commit without a new release
    // point would let the client write into the buffer on screen.
    if (committed && state.buffer && !scanout) {
        view->front = wlr_buffer_lock(state.buffer);
        view->front_render_locks = render_locks;
        view->front_blur = blur;
        view->front_fallback = composed_fallback(view, blur);
    }
    if (!committed && scanout && state.signal_timeline) {
        wlr_drm_syncobj_timeline_unref(view->unsubmitted_scanout);
        view->unsubmitted_scanout = wlr_drm_syncobj_timeline_ref(state.signal_timeline);
        view->unsubmitted_point = state.signal_point;
    }
    if (committed) {
        if (lut) {
            view->render_status.night_light_reason = nullptr;
            view->render_status.night_light_applied = view->owner->night_light;
        }
        if (sync) {
            view->sync_request = LutRequest::clean;
        }
        if (state.buffer) {
            if (locked) {
                view->owner->lock->frame_committed(output, output->commit_seq);
            }
            view->pending_commit = output->commit_seq;
            view->pending_mode = scanout ? "scanout" : "composed";
            view->pending_tearing = async;
            view->pending_forced = async && forced;
            view->pending_fallback = scanout ? nullptr : composed_fallback(view, blur);
        }
        view->retry_composed = view->retry_frame = false;
    } else if (lut || sync) {
        // A combined commit cannot distinguish a bad scanout buffer from a
        // rejected LUT or adaptive-sync change. Try the same state once on a
        // synchronized composed frame.
        view->retry_composed |= scanout;
        if (lut && !retry_lut) {
            view->lut_request = LutRequest::retry;
        } else if (lut) {
            view->render_status.night_light_reason = "backend rejected hardware gamma LUT";
            fprintf(stderr, "seaside: %s: %s\n", output->name,
                    view->render_status.night_light_reason);
        }
        if (sync && !retry_sync) {
            view->sync_request = LutRequest::retry;
        } else if (sync) {
            // The owner falls back to a standalone commit outside the frame.
            view->sync_request = LutRequest::clean;
        }
        wlr_output_schedule_frame(output);
    } else if (scanout) {
        view->retry_composed = true;
        wlr_output_schedule_frame(output);
    } else if (!view->retry_frame) {
        view->retry_frame = true;
        wlr_output_schedule_frame(output);
    }
    wlr_output_state_finish(&state);
    if (sync && (committed || retry_sync)) {
        adaptive_sync_done(view, committed);
    }
    return committed;
}

static void output_repaint(void *data) noexcept {
    auto *output = static_cast<scene_output *>(data);
    output->repaint = nullptr;
    const struct wlr_output *handle = output->viewport->output;
    // An out-of-band commit since the frame event leaves another frame event
    // pending; a commit now would fail on the busy flip and latch tearing off.
    if (!handle->enabled || handle->frame_pending) {
        return;
    }
    // Write input queued in this iteration before spending the frame's CPU
    // time. With no input pending this writes nothing, so presentation events
    // queued before the frame still share one write with its frame callbacks.
    if (output->owner->input_flush) {
        output->owner->input_flush(output->owner->input_flush_data);
    }
    if (output->owner->before_frame) {
        output->owner->before_frame(output->owner->before_frame_data, output->viewport->output);
    }
    update_input_popups(output->owner);
    advance_animations(output->owner);
    if (!commit_frame(output)) {
        output->owner->snapshot.failed_frames++;
        return;
    }
    output->owner->snapshot.frames++;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        wlr_scene_output_send_frame_done(shown(output), &now);
    } else {
        fail(output->owner);
    }
}

static void output_frame(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_output *output = wl_container_of(listener, output, frame);
    if (output->repaint) {
        return;
    }
    // Repaint once the current dispatch has run every ready fd source. A
    // page flip and the libinput fd can share an epoll batch in either order;
    // input read in that batch then reaches the frame and its clients first.
    // wlroots emits idle-scheduled frames from an idle source, and idle
    // sources added during idle dispatch still run in the same iteration.
    output->repaint =
        wl_event_loop_add_idle(output->viewport->output->event_loop, output_repaint, output);
    if (!output->repaint) {
        output_repaint(output);
    }
}

static void output_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_output *output = wl_container_of(listener, output, destroy);
    struct seaside_scene_bridge *scene = output->owner;
    clear_output_blur(output);
    if (scene->lock) {
        scene->lock->remove_output(output->viewport->output);
        notify_lock_changed(scene);
    }
    if (scene->layers) {
        seaside_layer_scene_remove_output(scene->layers, output->viewport->output);
    }
    output->owner->snapshot.outputs--;
    if (output->repaint) {
        wl_event_source_remove(output->repaint);
    }
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->destroy.link);
    wl_list_remove(&output->commit.link);
    wl_list_remove(&output->present.link);
    wl_list_remove(&output->link);
    wlr_scene_node_destroy(&output->wallpaper->node);
    wlr_scene_node_destroy(&output->banner->node);
    wlr_drm_syncobj_timeline_unref(output->unsubmitted_scanout);
    wlr_drm_syncobj_timeline_unref(output->composition_timeline);
    drop_front(output);
    wl_array_release(&output->frame_consumers);
    // A window that a bar covered may have entered the output only now. If the
    // output is being destroyed, it no longer notices that by itself.
    wlr_scene_node_for_each_buffer(
        &scene->scene->tree.node,
        [](wlr_scene_buffer *buffer, int, int, void *handle) {
            if (auto *surface = wlr_scene_surface_try_from_buffer(buffer)) {
                wlr_surface_send_leave(surface->surface, static_cast<wlr_output *>(handle));
            }
        },
        output->viewport->output);
    if (scene->appearance) {
        scene->appearance->viewport_changed(output->viewport->output, 0, 0);
    }
    delete output;
}

static void detach(struct seaside_scene_bridge *scene) {
    if (!scene->attached) {
        return;
    }
    finish_animations(scene);
    end_focus(scene, false);
    scene->lock.reset();
    remove_blur_watches(scene);
    if (scene->blur_check) {
        wl_event_source_remove(scene->blur_check);
        scene->blur_check = nullptr;
    }
    remove_icon_manager_watch(scene);
    scene->window = nullptr;
    scene->window_data = nullptr;
    scene->watched_pid = 0;
    scene->focus = nullptr;
    scene->focus_data = nullptr;
    wl_list_remove(&scene->new_toplevel.listener.link);
    wl_list_remove(&scene->new_popup.listener.link);
    wl_list_remove(&scene->new_decoration.listener.link);
    wl_list_remove(&scene->shell_destroy.listener.link);
    if (scene->activation) {
        wl_list_remove(&scene->request_activation.listener.link);
        wl_list_remove(&scene->activation_destroy.listener.link);
        scene->activation = nullptr;
    }
    struct scene_view *view, *next_view;
    wl_list_for_each_safe(view, next_view, &scene->views, link) {
        destroy_view(view);
    }
    seaside_window_capture_destroy(scene->capture);
    scene->capture = nullptr;
    seaside_layer_scene_destroy(scene->layers);
    scene->layers = nullptr;
    while (!wl_list_empty(&scene->outputs)) {
        struct scene_output *output = wl_container_of(scene->outputs.next, output, link);
        wlr_scene_output_destroy(output->viewport);
    }
    seaside_scene_drop_image(scene->wallpaper);
    scene->wallpaper = nullptr;
    if (scene->parting_frames) {
        wl_event_source_remove(scene->parting_frames);
        scene->parting_frames = nullptr;
    }
    wlr_scene_node_destroy(&scene->scene->tree.node);
    scene->scene = nullptr;
    scene->shell = nullptr;
    scene->attached = false;
}

static void shell_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    auto *scene = SceneListener::owner(listener);
    detach(scene);
}

static void activation_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    auto *scene = SceneListener::owner(listener);
    wl_list_remove(&scene->request_activation.listener.link);
    wl_list_remove(&scene->activation_destroy.listener.link);
    scene->activation = nullptr;
}

static wlr_scene_surface *scanout_transform_surface(wlr_scene_buffer *buffer) noexcept {
    auto *surface = buffer_scene_surface(buffer);
    auto *root = surface ? wlr_surface_get_root_surface(surface->surface) : nullptr;
    auto *toplevel = root ? wlr_xdg_toplevel_try_from_wlr_surface(root) : nullptr;
    const auto *view = toplevel ? static_cast<scene_view *>(toplevel->base->data) : nullptr;
    if (!view || !view->owner->direct_scanout || !view->mapped || !view->placement.visible) {
        return nullptr;
    }
    const auto &box = view->placement.geometry;
    const auto &output = view->placement.output;
    const bool covers_output = box.x == output.x && box.y == output.y &&
                               box.width == output.width && box.height == output.height;
    return view->placement.fullscreen || covers_output ? surface : nullptr;
}

static void request_activation(struct wl_listener *listener, void *data) noexcept {
    auto *scene = SceneListener::owner(listener);
    const struct wlr_xdg_activation_v1_request_activate_event *request =
        static_cast<const wlr_xdg_activation_v1_request_activate_event *>(data);
    if (scene->lock || (request->token->seat && seaside::AutomationSeatVisibility::private_global(
                                                    request->token->seat->global))) {
        return;
    }
    struct wlr_surface *root = wlr_surface_get_root_surface(request->surface);
    struct scene_view *view =
        root ? toplevel_view(scene, wlr_xdg_toplevel_try_from_wlr_surface(root)) : nullptr;
    if (view && view->mapped && !view->placement.activated) {
        emit_window(view, SEASIDE_WINDOW_ATTENTION_REQUESTED, true, false);
    }
}

struct seaside_scene_bridge *seaside_scene_create(struct wl_display *display) {
    if (!display) {
        return nullptr;
    }
    std::unique_ptr<seaside_scene_bridge> owner{new (std::nothrow) seaside_scene_bridge{}};
    if (!owner) {
        return nullptr;
    }
    auto *scene = owner.get();
    scene->display = display;
    scene->direct_scanout = true;
    scene->titlebars = true;
    scene->active_border_color = 0xbfbfbf;
    scene->inactive_border_color = 0x595959;
    scene->temperature_kelvin = 4500;
    scene->animations = {
        false, 1, 180, 180, 180, SEASIDE_ANIMATION_EASE_OUT_CUBIC, SEASIDE_WORKSPACE_SLIDE};
    wl_list_init(&scene->views);
    wl_list_init(&scene->popups);
    wl_list_init(&scene->input_popup_views);
    wl_list_init(&scene->outputs);
    wl_list_init(&scene->blur_surfaces);
    wl_list_init(&scene->blur_new_surface.listener.link);
    wl_list_init(&scene->blur_compositor_destroy.listener.link);
    wl_list_init(&scene->input_seat_destroy.listener.link);
    scene->scene = wlr_scene_create();
    if (!scene->scene) {
        return nullptr;
    }
    scene->scene->scanout_transform_surface = scanout_transform_surface;
    scene->backgrounds = wlr_scene_tree_create(&scene->scene->tree);
    scene->windows = wlr_scene_tree_create(&scene->scene->tree);
    scene->drag_icons = wlr_scene_tree_create(&scene->scene->tree);
    scene->input_popups = wlr_scene_tree_create(&scene->scene->tree);
    scene->decorations = wlr_scene_tree_create(&scene->scene->tree);
    if (!scene->backgrounds || !scene->windows || !scene->drag_icons || !scene->input_popups ||
        !scene->decorations) {
        wlr_scene_node_destroy(&scene->scene->tree.node);
        return nullptr;
    }
    scene->shell = wlr_xdg_shell_create(display, 7);
    if (!scene->shell) {
        wlr_scene_node_destroy(&scene->scene->tree.node);
        return nullptr;
    }
    scene->activation = wlr_xdg_activation_v1_create(display);
    struct wlr_xdg_decoration_manager_v1 *decoration_manager =
        wlr_xdg_decoration_manager_v1_create(display);
    struct wlr_xdg_toplevel_icon_manager_v1 *icon_manager =
        wlr_xdg_toplevel_icon_manager_v1_create(display, 1);
    scene->tearing = wlr_tearing_control_manager_v1_create(display, 1);
    scene->content_type = wlr_content_type_manager_v1_create(display, 1);
    scene->layers = seaside_layer_scene_create(
        display, scene->windows, scene->drag_icons,
        [](void *data) { blur_may_change(static_cast<seaside_scene_bridge *>(data)); }, scene);
    if (!scene->activation || !decoration_manager || !icon_manager || !scene->tearing ||
        !scene->content_type || !scene->layers) {
        seaside_layer_scene_destroy(scene->layers);
        wlr_scene_node_destroy(&scene->scene->tree.node);
        return nullptr;
    }
    wlr_scene_node_place_below(&scene->input_popups->node, &scene->drag_icons->node);

    scene->new_toplevel.connect(scene->shell->events.new_toplevel, *scene, new_toplevel);
    scene->new_popup.connect(scene->shell->events.new_popup, *scene, new_popup);
    scene->new_decoration.connect(decoration_manager->events.new_toplevel_decoration, *scene,
                                  new_decoration);
    int icon_sizes[] = {32, window_icon_size};
    wlr_xdg_toplevel_icon_manager_v1_set_sizes(icon_manager, icon_sizes, 2);
    scene->set_icon.connect(icon_manager->events.set_icon, *scene, set_icon);
    scene->icon_manager_destroy.connect(icon_manager->events.destroy, *scene, icon_manager_destroy);
    scene->shell_destroy.connect(scene->shell->events.destroy, *scene, shell_destroy);
    scene->activation_destroy.connect(scene->activation->events.destroy, *scene,
                                      activation_destroy);
    scene->request_activation.connect(scene->activation->events.request_activate, *scene,
                                      request_activation);
    scene->attached = true;
    return owner.release();
}

void seaside_scene_watch_surfaces(struct seaside_scene_bridge *scene,
                                  struct wlr_compositor *compositor) {
    if (!scene || !scene->attached || !compositor ||
        !wl_list_empty(&scene->blur_new_surface.listener.link)) {
        return;
    }
    scene->blur_new_surface.connect(compositor->events.new_surface, *scene, blur_new_surface);
    scene->blur_compositor_destroy.connect(compositor->events.destroy, *scene,
                                           blur_compositor_destroy);
    // The compositor can already have surfaces, including ones without a
    // role or scene node. Attach those too, once, on the display thread.
    struct Existing {
        seaside_scene_bridge *scene;
        wlr_compositor *compositor;
    } existing{scene, compositor};
    wl_client *client;
    wl_client_for_each(client, wl_display_get_client_list(scene->display)) {
        wl_client_for_each_resource(
            client,
            [](wl_resource *resource, void *data) {
                if (wl_resource_get_interface(resource) == &wl_surface_interface) {
                    auto *surface = wlr_surface_from_resource(resource);
                    auto &context = *static_cast<Existing *>(data);
                    if (surface && surface->compositor == context.compositor) {
                        watch_surface(context.scene, surface);
                    }
                }
                return WL_ITERATOR_CONTINUE;
            },
            &existing);
    }
}

void seaside_scene_set_linux_dmabuf(struct seaside_scene_bridge *scene,
                                    struct wlr_linux_dmabuf_v1 *dmabuf) {
    if (dmabuf) {
        wlr_scene_set_linux_dmabuf_v1(scene->scene, dmabuf);
    }
}

void seaside_scene_set_titlebars(struct seaside_scene_bridge *scene, bool visible) {
    if (!scene || !scene->attached || scene->titlebars == visible) {
        return;
    }
    scene->titlebars = visible;
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        configure_decoration(view);
    }
}

void seaside_scene_set_border_colors(struct seaside_scene_bridge *scene, uint32_t active,
                                     uint32_t inactive) {
    scene->active_border_color = active;
    scene->inactive_border_color = inactive;
}

static void project_borders(struct scene_view *view);

void seaside_scene_set_corner_radius(struct seaside_scene_bridge *scene, int radius) {
    radius = std::max(radius, 0);
    if (scene->corner_radius == radius) {
        return;
    }
    scene->corner_radius = radius;
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        // The content shape changes, and with it what lies behind it.
        drop_window_blur(view);
        project_borders(view);
    }
    blur_may_change(scene);
}

void seaside_scene_set_render_policy(struct seaside_scene_bridge *scene, bool direct_scanout,
                                     enum seaside_tearing_mode tearing, bool night_light,
                                     int temperature_kelvin) {
    const bool color_changed = scene->night_light != night_light ||
                               (night_light && scene->temperature_kelvin != temperature_kelvin);
    const bool redraw =
        color_changed || scene->tearing_mode != tearing || scene->direct_scanout != direct_scanout;
    scene->direct_scanout = direct_scanout;
    scene->tearing_mode = tearing;
    scene->night_light = night_light;
    scene->temperature_kelvin = temperature_kelvin;
    if (redraw) {
        struct scene_output *view;
        wl_list_for_each(view, &scene->outputs, link) {
            if (color_changed) {
                view->lut_request = LutRequest::pending;
            }
            // Scanout eligibility can change without damage.
            drop_front(view);
            view->tearing_window = 0;
            view->render_status.tearing_reason = nullptr;
            wlr_output_schedule_frame(view->viewport->output);
        }
    }
}

void seaside_scene_set_blur(struct seaside_scene_bridge *scene, bool enabled, double strength,
                            int passes) {
    if (!scene || !scene->attached) {
        return;
    }
    const double effective = enabled && isfinite(strength) ? fmin(1, fmax(0, strength)) : 0;
    if (scene->blur_strength == effective && scene->blur_passes == passes) {
        return;
    }
    scene->blur_strength = effective;
    scene->blur_passes = passes;
    if (effective == 0) {
        for_each_blur_host(&scene->scene->tree,
                           [](wlr_scene_tree *, seaside_blur_host &host, bool) {
                               seaside_scene_blur_destroy(&host.blur);
                           });
    }
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        drop_front(output);
        wlr_output_schedule_frame(output->viewport->output);
    }
}

void seaside_scene_set_failure_handler(struct seaside_scene_bridge *scene,
                                       seaside_scene_failure_fn callback, void *data) {
    scene->on_failure = callback;
    scene->on_failure_data = data;
}

void seaside_scene_set_frame_observer(struct seaside_scene_bridge *scene,
                                      seaside_scene_frame_fn callback, void *data) {
    scene->frame_observer = callback;
    scene->frame_observer_data = data;
}

void seaside_scene_set_xwayland(struct seaside_scene_bridge *scene,
                                seaside_scene_is_xwayland_fn is_xwayland, void *data) {
    scene->is_xwayland = is_xwayland;
    scene->is_xwayland_data = data;
}

void seaside_scene_set_adaptive_sync_handler(struct seaside_scene_bridge *scene,
                                             seaside_scene_adaptive_sync_fn callback, void *data) {
    scene->adaptive_sync_done = callback;
    scene->adaptive_sync_data = data;
}

bool seaside_scene_request_adaptive_sync(struct seaside_scene_bridge *scene,
                                         struct wlr_output *output, bool enabled) {
    struct scene_output *view = output ? find_output(scene, output) : nullptr;
    if (!view || !output->enabled) {
        return false;
    }
    view->sync_enabled = enabled;
    if ((output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) == enabled) {
        view->sync_request = LutRequest::clean;
        return true;
    }
    if (view->sync_request == LutRequest::clean) {
        view->sync_request = LutRequest::pending;
    }
    wlr_output_schedule_frame(output);
    return true;
}

void seaside_scene_cancel_adaptive_sync(struct seaside_scene_bridge *scene,
                                        struct wlr_output *output) {
    struct scene_output *view = output ? find_output(scene, output) : nullptr;
    if (view) {
        view->sync_request = LutRequest::clean;
    }
}

bool seaside_scene_adaptive_sync_pending(const struct seaside_scene_bridge *scene,
                                         struct wlr_output *output) {
    const struct scene_output *view = output ? find_output(scene, output) : nullptr;
    return view && view->sync_request != LutRequest::clean;
}

void seaside_scene_set_before_frame(struct seaside_scene_bridge *scene,
                                    seaside_scene_before_frame_fn callback, void *data) {
    scene->before_frame = callback;
    scene->before_frame_data = data;
}

static void input_seat_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    seaside_scene_set_input_flush(SceneListener::owner(listener), nullptr, nullptr, nullptr);
}

void seaside_scene_set_input_flush(struct seaside_scene_bridge *scene, struct wlr_seat *seat,
                                   seaside_scene_input_flush_fn flush, void *data) {
    wl_list_remove(&scene->input_seat_destroy.listener.link);
    wl_list_init(&scene->input_seat_destroy.listener.link);
    scene->input_seat = flush ? seat : nullptr;
    scene->input_flush = seat ? flush : nullptr;
    scene->input_flush_data = seat && flush ? data : nullptr;
    if (scene->input_seat) {
        scene->input_seat_destroy.connect(seat->events.destroy, *scene, input_seat_destroy);
    }
}

bool seaside_scene_schedule_frame(struct wlr_output *output) {
    if (!output || !output->enabled) {
        return false;
    }
    wlr_output_schedule_frame(output);
    return true;
}

struct wl_event_loop *seaside_scene_event_loop(const struct seaside_scene_bridge *scene) {
    return wl_display_get_event_loop(scene->display);
}

struct seaside_scene_render_status
seaside_scene_get_render_status(const struct seaside_scene_bridge *scene,
                                struct wlr_output *output) {
    const struct scene_output *view = output ? find_output(scene, output) : nullptr;
    if (!view || !output->enabled) {
        seaside_scene_render_status inactive{};
        inactive.frame_state = "inactive";
        inactive.presentation_mode = "unknown";
        return inactive;
    }
    const struct wlr_scene_output *current = shown(view);
    struct seaside_scene_render_status status = view->render_status;
    status.backend = wlr_output_is_drm(output)        ? "drm"
                     : wlr_output_is_headless(output) ? "headless"
                                                      : nullptr;
    status.frame_state = output->frame_pending ? "waiting_for_present"
                         : current && wlr_scene_output_needs_frame(shown(view)) ? "scheduled"
                                                                                : "idle";
    const size_t gamma_size = wlr_output_get_gamma_size(output);
    status.night_light = gamma_size >= 2 && gamma_size <= UINT16_MAX + 1u
                             ? SEASIDE_OUTPUT_SUPPORTED
                             : SEASIDE_OUTPUT_UNSUPPORTED;
    if (status.night_light == SEASIDE_OUTPUT_UNSUPPORTED) {
        status.night_light_reason = "no usable hardware gamma LUT";
    }
    if (status.tearing == SEASIDE_OUTPUT_UNSUPPORTED) {
        status.tearing_reason = "backend has no asynchronous page flips";
    } else if (status.tearing_reason == tearing_backing_off &&
               monotonic_ns() >= view->tearing.retry_after_ns) {
        // The back-off has run out; the next frame will try again.
        status.tearing_reason = tearing_rejected;
    }
    return status;
}

void seaside_scene_set_drag_icon(struct seaside_scene_bridge *scene, struct wlr_drag_icon *icon) {
    if (scene && scene->attached && icon) {
        wlr_scene_drag_icon_create(scene->drag_icons, icon);
    }
}

void seaside_scene_move_drag_icon(struct seaside_scene_bridge *scene, int x, int y) {
    if (scene && scene->attached && !wl_list_empty(&scene->drag_icons->children)) {
        wlr_scene_node_set_position(&scene->drag_icons->node, x, y);
    }
}

static void drop_corner_images(struct seaside_scene_bridge *scene);

void seaside_scene_destroy(struct seaside_scene_bridge *scene) {
    if (scene) {
        seaside_scene_set_input_flush(scene, nullptr, nullptr, nullptr);
        detach(scene);
        drop_corner_images(scene);
        delete scene;
    }
}

bool seaside_scene_add_output(struct seaside_scene_bridge *scene, struct wlr_output *output) {
    if (!scene || !scene->attached || !output || !output->enabled ||
        wlr_scene_get_scene_output(scene->scene, output)) {
        return false;
    }
    struct scene_output *view = new (std::nothrow) scene_output{};
    if (!view) {
        return false;
    }
    view->owner = scene;
    view->viewport = wlr_scene_output_create(scene->scene, output);
    wl_array_init(&view->frame_consumers);
    if (!view->viewport) {
        delete view;
        return false;
    }
    view->wallpaper = wlr_scene_buffer_create(scene->backgrounds, scene->wallpaper);
    view->banner = wlr_scene_buffer_create(scene->decorations, nullptr);
    int width, height;
    wlr_output_effective_resolution(output, &width, &height);
    if (!view->wallpaper || !view->banner ||
        (scene->lock && !scene->lock->add_output(output, 0, 0)) ||
        !seaside_layer_scene_add_output(scene->layers, output,
                                        seaside_scene_rect{0, 0, width, height})) {
        if (view->wallpaper) {
            wlr_scene_node_destroy(&view->wallpaper->node);
        }
        if (view->banner) {
            wlr_scene_node_destroy(&view->banner->node);
        }
        if (scene->lock) {
            scene->lock->remove_output(output);
        }
        wlr_scene_output_destroy(view->viewport);
        delete view;
        return false;
    }
    seaside_scene_blur_mark_image(view->wallpaper,
                                  scene->wallpaper && scene->wallpaper->impl == &scene_image_impl);
    view->frame.notify = output_frame;
    view->destroy.notify = output_destroy;
    view->commit.notify = output_commit;
    view->present.notify = output_present;
    view->render_status.tearing = tearing_support(output);
    view->render_status.presentation_mode = "unknown";
    view->lut_request = scene->night_light ? LutRequest::pending : LutRequest::clean;
    wl_signal_add(&output->events.frame, &view->frame);
    wl_signal_add(&view->viewport->events.destroy, &view->destroy);
    wl_signal_add(&output->events.commit, &view->commit);
    wl_signal_add(&output->events.present, &view->present);
    wl_list_insert(&scene->outputs, &view->link);
    scene->snapshot.outputs++;
    update_output_appearance(view);
    wlr_output_schedule_frame(output);
    return true;
}

bool seaside_scene_place_output(struct seaside_scene_bridge *scene, struct wlr_output *output,
                                int x, int y) {
    if (!scene || !scene->attached || !output) {
        return false;
    }
    struct scene_output *view = find_output(scene, output);
    if (!view) {
        return false;
    }
    if (view->viewport->x != x || view->viewport->y != y) {
        clear_output_blur(view);
    }
    wlr_scene_output_set_position(view->viewport, x, y);
    update_output_appearance(view);
    wlr_output_create_global(output, scene->display);
    return output->global != nullptr;
}

void seaside_scene_set_wallpaper(struct seaside_scene_bridge *scene, struct wlr_buffer *buffer) {
    if (!scene || !scene->attached) {
        seaside_scene_drop_image(buffer);
        return;
    }
    struct wlr_buffer *previous = scene->wallpaper;
    scene->wallpaper = buffer;
    struct scene_output *view;
    wl_list_for_each(view, &scene->outputs, link) {
        wlr_scene_buffer_set_buffer(view->wallpaper, buffer);
        seaside_scene_blur_mark_image(view->wallpaper, buffer && buffer->impl == &scene_image_impl);
        fit_wallpaper(view);
    }
    seaside_scene_drop_image(previous);
}

void seaside_scene_set_banner(struct seaside_scene_bridge *scene, struct wlr_output *output,
                              struct wlr_buffer *buffer, int logical_height) {
    if (scene && scene->attached) {
        struct scene_output *view = find_output(scene, output);
        if (view) {
            view->banner_width = buffer ? buffer->width : 0;
            view->banner_height = buffer ? buffer->height : 0;
            view->banner_logical_height = buffer ? logical_height : 0;
            wlr_scene_buffer_set_buffer(view->banner, buffer);
            fit_banner(view, true);
        }
    }
    seaside_scene_drop_image(buffer);
}

void seaside::set_scene_appearance_observer(seaside_scene_bridge *scene,
                                            SceneAppearanceObserver *observer) noexcept {
    if (scene && scene->attached) {
        scene->appearance = observer;
    }
}

void seaside_scene_detach_output(struct seaside_scene_bridge *scene, struct wlr_output *output) {
    if (!scene || !scene->attached || !output) {
        return;
    }
    struct wlr_scene_output *viewport = wlr_scene_get_scene_output(scene->scene, output);
    if (viewport) {
        wlr_scene_output_destroy(viewport);
    }
}

void seaside_scene_remove_output(struct seaside_scene_bridge *scene, struct wlr_output *output) {
    if (!scene || !scene->attached || !output) {
        return;
    }
    seaside_scene_detach_output(scene, output);
    wlr_output_destroy_global(output);
}

void seaside_scene_set_window_handler(struct seaside_scene_bridge *scene,
                                      seaside_scene_window_fn handler, void *data) {
    if (scene && scene->attached) {
        scene->window = handler;
        scene->window_data = data;
    }
}

void seaside_scene_set_layer_handler(struct seaside_scene_bridge *scene,
                                     seaside_layer_output_fn focused_output,
                                     seaside_layer_changed_fn changed,
                                     seaside_layer_hidden_fn hidden, void *data) {
    if (scene && scene->attached) {
        seaside_layer_scene_set_handler(scene->layers, focused_output, changed, hidden, data);
    }
}

struct seaside_scene_rect seaside_scene_layer_work_area(struct seaside_scene_bridge *scene,
                                                        struct wlr_output *output,
                                                        struct seaside_scene_rect bounds,
                                                        bool fullscreen) {
    if (!scene || !scene->attached) {
        return bounds;
    }
    seaside_layer_scene_update_output(scene->layers, output, bounds);
    struct scene_output *view = find_output(scene, output);
    if (view && view->banner_fullscreen != fullscreen) {
        view->banner_fullscreen = fullscreen;
        fit_banner(view, false);
    }
    return seaside_layer_scene_work_area(scene->layers, output, fullscreen);
}

void seaside_scene_set_overlays_over_fullscreen(struct seaside_scene_bridge *scene, bool shown) {
    if (scene && scene->attached) {
        seaside_layer_scene_set_overlays_over_fullscreen(scene->layers, shown);
    }
}

void seaside_scene_dismiss_unfocused_grabs(struct seaside_scene_bridge *scene,
                                           struct wlr_surface *target) {
    if (scene && scene->attached) {
        seaside_popup_dismiss_unfocused(scene->shell, target);
    }
}

void seaside_scene_select_layer(struct seaside_scene_bridge *scene, struct wlr_surface *surface) {
    if (scene && scene->attached) {
        seaside_layer_scene_select(scene->layers, surface);
    }
}

struct wlr_surface *seaside_scene_layer_keyboard_focus(struct seaside_scene_bridge *scene,
                                                       struct wlr_output *focused_output) {
    return scene && scene->attached
               ? seaside_layer_scene_keyboard_focus(scene->layers, focused_output)
               : nullptr;
}

bool seaside_scene_enable_window_capture(struct seaside_scene_bridge *scene,
                                         struct wlr_allocator *allocator,
                                         struct wlr_renderer *renderer,
                                         struct wlr_ext_image_copy_capture_manager_v1 *copy) {
    if (!scene || !scene->attached || scene->capture) {
        return false;
    }
    scene->capture = seaside_window_capture_create(scene->display, allocator, renderer, copy);
    seaside_window_capture_pause(scene->capture, scene->lock != nullptr);
    return scene->capture != nullptr;
}

bool seaside_scene_window_capture_client_ready(const struct seaside_scene_bridge *scene, pid_t pid,
                                               uid_t uid) {
    return scene && seaside_window_capture_client_ready(scene->capture, pid, uid);
}

bool seaside_scene_get_window_capture_info(const struct seaside_scene_bridge *scene, uint64_t id,
                                           struct seaside_window_capture_info *info) {
    const auto *view = find_view(scene, id);
    return view && view->mapped && seaside_window_capture_get_info(view->capture, info);
}

void seaside_scene_capture_pointer(struct seaside_scene_bridge *scene, double x, double y) {
    if (scene && scene->capture) {
        scene->cursor_known = isfinite(x) && isfinite(y);
        scene->cursor_x = x;
        scene->cursor_y = y;
        seaside_window_capture_cursor_changed(scene->capture);
    }
}

static bool below(const struct scene_view *left, const struct scene_view *right) {
    if (left->placement.stacking != right->placement.stacking) {
        return left->placement.stacking < right->placement.stacking;
    }
    return left->id < right->id;
}

static void restack_view(struct scene_view *view) {
    struct scene_view *previous = nullptr;
    struct scene_view *other;
    wl_list_for_each(other, &view->owner->views, link) {
        if (other->placement.visible && below(other, view) &&
            (!previous || below(previous, other))) {
            previous = other;
        }
    }
    if (previous) {
        wlr_scene_node_place_above(&view->tree->node, &previous->tree->node);
    } else {
        wlr_scene_node_lower_to_bottom(&view->tree->node);
    }
}

static void project_border(struct scene_view *view, size_t side, struct wlr_box bounds) {
    struct wlr_scene_rect *border = view->borders[side];
    if (bounds.width <= 0 || bounds.height <= 0) {
        if (border) {
            wlr_scene_node_set_enabled(&border->node, false);
        }
        return;
    }
    const uint32_t rgb = view->placement.activated ? view->owner->active_border_color
                                                   : view->owner->inactive_border_color;
    // Premultiplied, faded with the window.
    const float a = view->animating ? view->alpha : 1;
    const float color[4] = {a * (float)((rgb >> 16) & 0xff) / 255.f,
                            a * (float)((rgb >> 8) & 0xff) / 255.f, a * (float)(rgb & 0xff) / 255.f,
                            a};
    if (!border) {
        border = wlr_scene_rect_create(view->tree, bounds.width, bounds.height, color);
        if (!border) {
            fail(view->owner);
            return;
        }
        view->borders[side] = border;
        wlr_scene_node_place_below(&border->node, &view->xdg_tree->node);
    } else {
        wlr_scene_rect_set_color(border, color);
    }
    const struct seaside_scene_rect box = drawn(view).geometry;
    wlr_scene_node_set_position(&border->node, clamp_coordinate((int64_t)bounds.x - box.x),
                                clamp_coordinate((int64_t)bounds.y - box.y));
    wlr_scene_rect_set_size(border, bounds.width, bounds.height);
    wlr_scene_node_set_enabled(&border->node, true);
}

static struct wlr_box border_bounds(const struct seaside_scene_window_placement *placement,
                                    struct seaside_scene_rect clip, int64_t x, int64_t y,
                                    int64_t width, int64_t height) {
    if (placement->unclipped_move) {
        return wlr_box{clamp_coordinate(x), clamp_coordinate(y), clamp_coordinate(width),
                       clamp_coordinate(height)};
    }
    return intersection(clip, x, y, width, height);
}

static void drop_corner_images(struct seaside_scene_bridge *scene) {
    for (auto &image : scene->corner_images) {
        wlr_buffer_drop(image.buffer);
    }
    scene->corner_images.clear();
}

static struct wlr_buffer *corner_image(struct seaside_scene_bridge *scene,
                                       const seaside::CornerShape &shape, uint32_t rgb) {
    for (const auto &image : scene->corner_images) {
        if (image.shape == shape && image.rgb == rgb) {
            return image.buffer;
        }
    }
    // Two colours, four corners and a few scales. More means stale sizes.
    constexpr size_t cache_limit = 64;
    if (scene->corner_images.size() >= cache_limit) {
        drop_corner_images(scene);
    }
    struct wlr_buffer *buffer = seaside::create_corner_buffer(shape, rgb);
    if (!buffer) {
        return nullptr;
    }
    try {
        scene->corner_images.push_back({shape, rgb, buffer});
    } catch (...) {
        wlr_buffer_drop(buffer);
        return nullptr;
    }
    return buffer;
}

static bool ignore_corner_input(struct wlr_scene_buffer *, double *, double *) {
    return false;
}

// The scale of the output that shows most of the window, for crisp corners.
static float view_scale(const struct scene_view *view) {
    const struct seaside_scene_rect box = view->placement.geometry;
    float scale = 0;
    int64_t best = -1;
    const struct scene_output *output;
    wl_list_for_each(output, &view->owner->outputs, link) {
        int width, height;
        wlr_output_effective_resolution(output->viewport->output, &width, &height);
        const struct wlr_box shared = intersection(
            seaside_scene_rect{output->viewport->x, output->viewport->y, width, height}, box.x,
            box.y, box.width, box.height);
        const int64_t area = (int64_t)shared.width * shared.height;
        if (area > best) {
            best = area;
            scale = output->viewport->output->scale;
        }
    }
    return scale > 0 ? scale : 1;
}

static void project_corner(struct scene_view *view, size_t corner, struct wlr_box piece,
                           struct wlr_box bounds, const seaside::CornerShape &shape, uint32_t rgb) {
    struct wlr_scene_buffer *node = view->corners[corner];
    if (bounds.width <= 0 || bounds.height <= 0) {
        if (node) {
            wlr_scene_node_set_enabled(&node->node, false);
        }
        return;
    }
    struct wlr_buffer *image = corner_image(view->owner, shape, rgb);
    if (!image) {
        if (node) {
            wlr_scene_node_set_enabled(&node->node, false);
        }
        fail(view->owner);
        return;
    }
    if (!node) {
        node = wlr_scene_buffer_create(view->tree, nullptr);
        if (!node) {
            fail(view->owner);
            return;
        }
        node->point_accepts_input = ignore_corner_input;
        view->corners[corner] = node;
        wlr_scene_node_place_above(&node->node, &view->xdg_tree->node);
    }
    if (view->corner_images[corner] != image) {
        view->corner_images[corner] = image;
        wlr_scene_buffer_set_buffer(node, image);
        seaside_scene_blur_mark_image(node, true);
    }
    const double scale = shape.scale;
    const struct wlr_fbox source{(bounds.x - piece.x) * scale, (bounds.y - piece.y) * scale,
                                 bounds.width * scale, bounds.height * scale};
    wlr_scene_buffer_set_source_box(node, &source);
    wlr_scene_buffer_set_dest_size(node, bounds.width, bounds.height);
    const struct seaside_scene_rect box = view->placement.geometry;
    wlr_scene_node_set_position(&node->node, clamp_coordinate((int64_t)bounds.x - box.x),
                                clamp_coordinate((int64_t)bounds.y - box.y));
    wlr_scene_node_set_enabled(&node->node, true);
}

static void hide_corners(struct scene_view *view) {
    for (auto *corner : view->corners) {
        if (corner) {
            wlr_scene_node_set_enabled(&corner->node, false);
        }
    }
}

// Rounded corners for ordinary windows. Fullscreen and maximized ones fill
// the screen and stay square.
static int view_corner_radius(const struct scene_view *view, int border) {
    const struct seaside_scene_window_placement *placement = &view->placement;
    const struct seaside_scene_rect box = placement->geometry;
    if (view->owner->corner_radius <= 0 || placement->fullscreen || placement->maximized ||
        !has_viewport(box)) {
        return 0;
    }
    const int64_t limit = (std::min<int64_t>(box.width, box.height) + 2 * (int64_t)border) / 2;
    return (int)std::min<int64_t>(view->owner->corner_radius, limit);
}

static void project_borders(struct scene_view *view) {
    const struct seaside_scene_window_placement *placement = &drawn(view);
    const struct seaside_scene_rect clip =
        placement->tiled || has_viewport(placement->clip) ? placement->clip : placement->output;
    const struct seaside_scene_rect box = placement->geometry;
    const int64_t width = placement->border_width > 0 ? placement->border_width : 0;
    const int radius = view_corner_radius(view, (int)width);
    // The content inside the border follows the inner curve.
    const struct wlr_box content{-view->xdg_tree->node.x, -view->xdg_tree->node.y, box.width,
                                 box.height};
    const auto cut = seaside::content_corner(radius, (int)width);
    wlr_scene_tree_set_rounded_clip(view->xdg_tree, &content, cut.radius, cut.margin);
    if (width <= 0 || !has_viewport(box) || (!placement->unclipped_move && !has_viewport(clip))) {
        for (size_t side = 0; side < sizeof(view->borders) / sizeof(view->borders[0]); ++side) {
            project_border(view, side, wlr_box{});
        }
        hide_corners(view);
        return;
    }
    const int64_t left = (int64_t)box.x - width;
    const int64_t top = (int64_t)box.y - width;
    const int64_t right = (int64_t)box.x + box.width;
    const int64_t bottom = (int64_t)box.y + box.height;
    const int64_t span = box.width + 2 * width;
    const int64_t height = box.height + 2 * width;
    // Straight sides stop where the corner pieces start.
    const int64_t inset = radius;
    project_border(view, 0,
                   border_bounds(placement, clip, left + inset, top, span - 2 * inset, width));
    project_border(view, 1,
                   border_bounds(placement, clip, left + inset, bottom, span - 2 * inset, width));
    project_border(view, 2,
                   border_bounds(placement, clip, left, top + inset, width, height - 2 * inset));
    project_border(view, 3,
                   border_bounds(placement, clip, right, top + inset, width, height - 2 * inset));
    if (radius <= 0) {
        hide_corners(view);
        return;
    }
    const uint32_t rgb = placement->activated ? view->owner->active_border_color
                                              : view->owner->inactive_border_color;
    const float scale = view_scale(view);
    const int64_t far_x = left + span - radius, far_y = top + height - radius;
    const struct {
        seaside::WindowCorner corner;
        int64_t x, y;
    } pieces[4] = {
        {seaside::WindowCorner::top_left, left, top},
        {seaside::WindowCorner::top_right, far_x, top},
        {seaside::WindowCorner::bottom_left, left, far_y},
        {seaside::WindowCorner::bottom_right, far_x, far_y},
    };
    for (size_t i = 0; i < 4; ++i) {
        const seaside::CornerShape shape{radius, (int)width, scale, pieces[i].corner};
        const struct wlr_box piece{clamp_coordinate(pieces[i].x), clamp_coordinate(pieces[i].y),
                                   radius, radius};
        project_corner(view, i, piece,
                       border_bounds(placement, clip, pieces[i].x, pieces[i].y, radius, radius),
                       shape, rgb);
    }
}

// A game that waits for a frame callback before each frame stops on the first
// frame after its window is hidden, with the focus loss still unread. It would
// not pause, mute or slow down until shown again. Send hidden windows a few
// more callbacks, enough to read their events, and then none.
constexpr unsigned parting_frame_count = 4;
constexpr int parting_frame_ms = 16;

static int send_parting_frames(void *data) noexcept {
    auto *scene = static_cast<seaside_scene_bridge *>(data);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    bool more = false;
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        if (!view->parting_frames) {
            continue;
        }
        more |= --view->parting_frames > 0;
        wlr_xdg_surface_for_each_surface(
            view->toplevel->base,
            [](struct wlr_surface *surface, int, int, void *when) {
                if (!pacing_output(surface)) {
                    wlr_surface_send_frame_done(surface, static_cast<const timespec *>(when));
                }
            },
            &now);
    }
    if (more) {
        wl_event_source_timer_update(scene->parting_frames, parting_frame_ms);
    }
    return 0;
}

static void start_parting_frames(struct scene_view *view) {
    auto *scene = view->owner;
    if (!scene->parting_frames) {
        scene->parting_frames = wl_event_loop_add_timer(wl_display_get_event_loop(scene->display),
                                                        send_parting_frames, scene);
    }
    if (scene->parting_frames &&
        wl_event_source_timer_update(scene->parting_frames, parting_frame_ms) == 0) {
        view->parting_frames = parting_frame_count;
    }
}

// Animations change only what is drawn. The layout, input regions given to
// clients and configures all follow the placement at once.
namespace anim = seaside::animation;

static anim::Box to_box(struct seaside_scene_rect rect) {
    return {(double)rect.x, (double)rect.y, (double)rect.width, (double)rect.height};
}

static struct seaside_scene_rect to_rect(const anim::Box &box) {
    const double right = box.x + box.width, bottom = box.y + box.height;
    const int x = clamp_rounded_coordinate(round(box.x)),
              y = clamp_rounded_coordinate(round(box.y));
    return {x, y, (int)fmax(1, round(right) - x), (int)fmax(1, round(bottom) - y)};
}

static anim::Curve animation_curve(const struct seaside_scene_bridge *scene) {
    switch (scene->animations.curve) {
    case SEASIDE_ANIMATION_LINEAR:
        return anim::Curve::linear;
    case SEASIDE_ANIMATION_EASE_OUT_QUINT:
        return anim::Curve::ease_out_quint;
    case SEASIDE_ANIMATION_EASE_OUT_EXPO:
        return anim::Curve::ease_out_expo;
    case SEASIDE_ANIMATION_EASE_OUT_CUBIC:
        break;
    }
    return anim::Curve::ease_out_cubic;
}

static uint64_t animation_duration(const struct seaside_scene_bridge *scene, uint32_t ms) {
    return scene->animations.enabled && !scene->lock
               ? anim::scaled_duration(ms, scene->animations.speed)
               : 0;
}

// Opening and closing windows start or end at this size.
constexpr double reveal_scale = 0.9;

static void find_game_content(struct wlr_surface *surface, int, int, void *data) noexcept {
    auto *found = static_cast<std::pair<struct wlr_content_type_manager_v1 *, bool> *>(data);
    found->second |=
        surface->mapped && found->first &&
        wlr_surface_get_content_type_v1(found->first, surface) == WP_CONTENT_TYPE_V1_TYPE_GAME;
}

// Fullscreen games keep their surface as presented: no scaling, no fading.
static bool fullscreen_game(const struct scene_view *view,
                            const struct seaside_scene_window_placement &previous) {
    if (!view->placement.fullscreen && !previous.fullscreen) {
        return false;
    }
    std::pair<struct wlr_content_type_manager_v1 *, bool> found{view->owner->content_type, false};
    wlr_surface_for_each_surface(view->toplevel->base->surface, find_game_content, &found);
    return found.second || view_requests_async(view->owner, view);
}

static void apply_view_alpha(struct scene_view *view) {
    const float alpha = view->animating ? view->alpha : 1;
    if (alpha == view->applied_alpha) {
        return;
    }
    view->applied_alpha = alpha;
    // Disabled native branches too: projected copies take their opacity.
    const auto walk = [alpha](auto &self, struct wlr_scene_node *node) -> void {
        if (node->type == WLR_SCENE_NODE_BUFFER) {
            // Keep a client's own alpha multiplier, as the scene applies it.
            auto *buffer = wlr_scene_buffer_from_node(node);
            const auto *surface = buffer_scene_surface(buffer);
            const auto *modifier =
                surface ? wlr_alpha_modifier_v1_get_surface_state(surface->surface) : nullptr;
            wlr_scene_buffer_set_opacity(buffer,
                                         modifier ? alpha * (float)modifier->multiplier : alpha);
        } else if (node->type == WLR_SCENE_NODE_TREE) {
            struct wlr_scene_node *child;
            wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
                self(self, child);
            }
        }
    };
    walk(walk, &view->xdg_tree->node);
    if (view->popup_tree) {
        walk(walk, &view->popup_tree->node);
    }
}

// Draws the view as drawn() describes it.
static void project_view(struct scene_view *view) {
    const struct seaside_scene_window_placement &shown = drawn(view);
    wlr_scene_node_set_position(&view->tree->node, shown.geometry.x, shown.geometry.y);
    place_popup_tree(view);
    project_view_content(view);
    project_borders(view);
    wlr_scene_node_set_enabled(&view->tree->node, view->mapped && shown.visible);
    if (view->fullscreen_background) {
        wlr_scene_node_set_enabled(&view->fullscreen_background->node, shown.fullscreen);
        if (shown.fullscreen) {
            wlr_scene_rect_set_size(view->fullscreen_background, shown.geometry.width,
                                    shown.geometry.height);
        }
    }
    apply_view_alpha(view);
}

static bool overlaps_output(const struct scene_output *output, const anim::Box &box) {
    const double x = output->viewport->x, y = output->viewport->y;
    return box.x < x + output->width && box.x + box.width > x && box.y < y + output->height &&
           box.y + box.height > y;
}

// Frames for the outputs that show something animating.
static void schedule_animation_frames(struct seaside_scene_bridge *scene) {
    const uint64_t now = monotonic_ns();
    bool any = false;
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        bool shown = false;
        struct scene_view *view;
        wl_list_for_each(view, &scene->views, link) {
            if (view->animating && (overlaps_output(output, view->track.sample(now).box) ||
                                    overlaps_output(output, view->track.target().box))) {
                shown = true;
                break;
            }
        }
        for (const auto &closing : scene->closing) {
            shown = shown || overlaps_output(output, closing->base);
        }
        if (shown) {
            wlr_output_schedule_frame(output->viewport->output);
            any = true;
        }
    }
    // Something off screen still needs frames to end.
    if (!any) {
        wl_list_for_each(output, &scene->outputs, link) {
            wlr_output_schedule_frame(output->viewport->output);
        }
    }
}

static void update_visual(struct scene_view *view, uint64_t now) {
    const anim::Visual frame = view->track.sample(now);
    struct seaside_scene_window_placement visual =
        view->hiding ? view->hidden_base : view->placement;
    // The buffer is scaled into the frame's box, never reconfigured.
    visual.geometry = to_rect(frame.box);
    visual.visible = true;
    visual.fullscreen = false;
    visual.fit_resize_buffer = true;
    // A sliding window stays on its own output.
    if (view->sliding && !has_viewport(visual.clip)) {
        visual.clip = visual.output;
    }
    view->visual = visual;
    view->alpha = (float)fmin(1, fmax(0, frame.alpha));
}

static void stop_view_animation(struct scene_view *view) {
    view->track.stop();
    view->animating = false;
    view->hiding = false;
    view->sliding = false;
    view->alpha = 1;
}

static void start_view_animation(struct scene_view *view, const anim::Visual &from,
                                 const anim::Visual &to, uint64_t now, uint64_t duration) {
    view->track.start(from, to, now, duration, animation_curve(view->owner));
    if (!view->track.active()) {
        stop_view_animation(view);
        return;
    }
    view->animating = true;
    update_visual(view, now);
    view->owner->animating = true;
    schedule_animation_frames(view->owner);
}

static const std::pair<struct seaside_scene_rect, int> *
workspace_switch_on(const struct seaside_scene_bridge *scene, struct seaside_scene_rect output) {
    for (const auto &entry : scene->workspace_switches) {
        if (has_viewport(output) && entry.first.x == output.x && entry.first.y == output.y &&
            entry.first.width == output.width && entry.first.height == output.height) {
            return &entry;
        }
    }
    return nullptr;
}

static bool same_rect(struct seaside_scene_rect a, struct seaside_scene_rect b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

// Decides how a new placement is shown. previous is the last placement.
static void animate_placement(struct scene_view *view,
                              const struct seaside_scene_window_placement &previous) {
    struct seaside_scene_bridge *scene = view->owner;
    const struct seaside_scene_window_placement &next = view->placement;
    const auto &config = scene->animations;
    const bool revealed = view->revealed;
    if (next.visible && view->mapped) {
        view->revealed = true;
    }
    if (!view->mapped || animation_duration(scene, 1000) == 0 || next.instant || next.resizing ||
        next.interactive_resize || fullscreen_game(view, previous)) {
        stop_view_animation(view);
        return;
    }
    const uint64_t now = monotonic_ns();
    const anim::Visual current =
        view->animating ? view->track.sample(now) : anim::Visual{to_box(previous.geometry), 1};
    const auto *switched =
        previous.visible != next.visible
            ? workspace_switch_on(scene, next.visible ? next.output : previous.output)
            : nullptr;
    const uint64_t slide = animation_duration(scene, config.workspace_ms);
    if (switched && slide && has_viewport(next.visible ? next.geometry : previous.geometry)) {
        const struct seaside_scene_rect output = switched->first;
        const bool vertical = config.workspace == SEASIDE_WORKSPACE_SLIDE_VERTICAL;
        const bool fade = config.workspace == SEASIDE_WORKSPACE_FADE;
        const double distance =
            (double)switched->second * (vertical ? output.height : output.width);
        const auto shifted = [&](anim::Box box, double by) {
            (vertical ? box.y : box.x) += by;
            return box;
        };
        view->sliding = true;
        if (next.visible) {
            const anim::Box box = to_box(next.geometry);
            const anim::Visual from =
                view->hiding
                    ? current
                    : (fade ? anim::Visual{box, 0} : anim::Visual{shifted(box, distance), 1});
            view->hiding = false;
            start_view_animation(view, from, {box, 1}, now, slide);
        } else {
            if (!view->hiding) {
                view->hidden_base = previous;
            }
            const anim::Box box = to_box(view->hidden_base.geometry);
            view->hiding = true;
            start_view_animation(
                view, current,
                fade ? anim::Visual{box, 0} : anim::Visual{shifted(box, -distance), 1}, now, slide);
        }
        return;
    }
    // Shown for the first time since it mapped, other than by a switch.
    if (next.visible && !revealed) {
        if (next.fullscreen || !has_viewport(next.geometry)) {
            stop_view_animation(view);
            return;
        }
        const anim::Box box = to_box(next.geometry);
        view->hiding = false;
        view->sliding = false;
        start_view_animation(view, {anim::scaled(box, reveal_scale), 0}, {box, 1}, now,
                             animation_duration(scene, config.window_ms));
        return;
    }
    if (!next.visible) {
        // A hidden window can be placed again while it slides out.
        if (!(view->hiding && !previous.visible)) {
            stop_view_animation(view);
        }
        return;
    }
    if (!previous.visible && !view->hiding) {
        stop_view_animation(view);
        return;
    }
    if (!same_rect(previous.geometry, next.geometry) && has_viewport(previous.geometry) &&
        has_viewport(next.geometry)) {
        view->hiding = false;
        view->sliding = false;
        start_view_animation(view, current, {to_box(next.geometry), 1}, now,
                             animation_duration(scene, config.layout_ms));
    } else if (view->animating) {
        update_visual(view, now);
    }
}

static void destroy_closing(std::unique_ptr<closing_window> &closing) {
    wlr_scene_node_destroy(&closing->tree->node);
    closing.reset();
}

static void draw_closing(closing_window &closing, const anim::Visual &frame) {
    const double sx = closing.base.width > 0 ? frame.box.width / closing.base.width : 1;
    const double sy = closing.base.height > 0 ? frame.box.height / closing.base.height : 1;
    wlr_scene_node_set_position(&closing.tree->node, clamp_rounded_coordinate(round(frame.box.x)),
                                clamp_rounded_coordinate(round(frame.box.y)));
    const float alpha = (float)fmin(1, fmax(0, frame.alpha));
    for (const auto &piece : closing.pieces) {
        const int x = clamp_rounded_coordinate(round(piece.x * sx));
        const int y = clamp_rounded_coordinate(round(piece.y * sy));
        const int width = (int)fmax(1, round((piece.x + piece.width) * sx) - x);
        const int height = (int)fmax(1, round((piece.y + piece.height) * sy) - y);
        wlr_scene_node_set_position(piece.node, x, y);
        if (piece.node->type == WLR_SCENE_NODE_BUFFER) {
            auto *buffer = wlr_scene_buffer_from_node(piece.node);
            wlr_scene_buffer_set_dest_size(buffer, width, height);
            wlr_scene_buffer_set_opacity(buffer, alpha);
        } else {
            auto *rect = wlr_scene_rect_from_node(piece.node);
            const float color[4] = {piece.color[0] * alpha, piece.color[1] * alpha,
                                    piece.color[2] * alpha, piece.color[3] * alpha};
            wlr_scene_rect_set_size(rect, width, height);
            wlr_scene_rect_set_color(rect, color);
        }
    }
}

// Keeps the last frame of a closing window: the buffers stay locked by the
// copies until the fade ends.
static void start_closing(struct scene_view *view) {
    struct seaside_scene_bridge *scene = view->owner;
    const uint64_t duration = animation_duration(scene, scene->animations.window_ms);
    const struct seaside_scene_rect box = drawn(view).geometry;
    if (!duration || !view->mapped || view->hiding || !view->tree->node.enabled ||
        !drawn(view).visible || !has_viewport(box) || fullscreen_game(view, view->placement)) {
        return;
    }
    std::unique_ptr<closing_window> closing;
    try {
        closing = std::make_unique<closing_window>();
        closing->tree = wlr_scene_tree_create(scene->windows);
        if (!closing->tree) {
            return;
        }
        wlr_scene_node_place_above(&closing->tree->node, &view->tree->node);
        closing->base = to_box(box);
        const auto copy = [&](auto &self, struct wlr_scene_node *node, int x, int y) -> void {
            if (!node->enabled) {
                return;
            }
            x += node->x;
            y += node->y;
            if (node->type == WLR_SCENE_NODE_TREE) {
                struct wlr_scene_node *child;
                wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
                    self(self, child, x, y);
                }
            } else if (node->type == WLR_SCENE_NODE_BUFFER) {
                auto *source = wlr_scene_buffer_from_node(node);
                // Blur patches show what was behind the window: leave them.
                if (!source->buffer || !buffer_scene_surface(source)) {
                    return;
                }
                auto *buffer = wlr_scene_buffer_create(closing->tree, source->buffer);
                if (!buffer) {
                    return;
                }
                wlr_scene_buffer_set_source_box(buffer, &source->src_box);
                wlr_scene_buffer_set_transform(buffer, source->transform);
                const int width = source->dst_width ? source->dst_width : source->buffer->width;
                const int height = source->dst_height ? source->dst_height : source->buffer->height;
                closing->pieces.push_back(
                    {&buffer->node, (double)x, (double)y, (double)width, (double)height, {}});
            } else if (node->type == WLR_SCENE_NODE_RECT) {
                auto *source = wlr_scene_rect_from_node(node);
                auto *rect = wlr_scene_rect_create(closing->tree, source->width, source->height,
                                                   source->color);
                if (!rect) {
                    return;
                }
                // Colours are premultiplied, and already faded while animating.
                const float faded = view->animating && view->alpha > 0 ? view->alpha : 1;
                closing->pieces.push_back({&rect->node,
                                           (double)x,
                                           (double)y,
                                           (double)source->width,
                                           (double)source->height,
                                           {source->color[0] / faded, source->color[1] / faded,
                                            source->color[2] / faded, source->color[3] / faded}});
            }
        };
        // Positions relative to the window box.
        copy(copy, &view->tree->node, -view->tree->node.x, -view->tree->node.y);
        const anim::Visual from{closing->base, view->animating ? view->alpha : 1};
        closing->track.start(from, {anim::scaled(closing->base, reveal_scale), 0}, monotonic_ns(),
                             duration, animation_curve(scene));
        draw_closing(*closing, from);
        scene->closing.push_back(std::move(closing));
    } catch (...) {
        if (closing && closing->tree) {
            wlr_scene_node_destroy(&closing->tree->node);
        }
        return;
    }
    scene->animating = true;
    schedule_animation_frames(scene);
}

// Draws the current frame of every animation and ends the finished ones.
static void advance_animations(struct seaside_scene_bridge *scene) {
    if (!scene->animating) {
        return;
    }
    const uint64_t now = monotonic_ns();
    bool more = false;
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        if (!view->animating) {
            continue;
        }
        if (view->track.running(now)) {
            update_visual(view, now);
            more = true;
        } else {
            stop_view_animation(view);
        }
        drop_window_blur(view);
        project_view(view);
    }
    for (auto &closing : scene->closing) {
        if (closing->track.running(now)) {
            draw_closing(*closing, closing->track.sample(now));
            more = true;
        } else {
            destroy_closing(closing);
        }
    }
    std::erase(scene->closing, nullptr);
    blur_may_change(scene);
    scene->animating = more;
    if (more) {
        schedule_animation_frames(scene);
    }
}

// Shows every window as placed, at once.
static void finish_animations(struct seaside_scene_bridge *scene) {
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        if (view->animating) {
            stop_view_animation(view);
            project_view(view);
        }
    }
    for (auto &closing : scene->closing) {
        destroy_closing(closing);
    }
    scene->closing.clear();
    scene->animating = false;
}

void seaside_scene_set_animations(struct seaside_scene_bridge *scene,
                                  const struct seaside_scene_animations *animations) {
    if (!scene || !animations) {
        return;
    }
    scene->animations = *animations;
    if (!animations->enabled) {
        finish_animations(scene);
    }
}

void seaside_scene_begin_workspace_switch(struct seaside_scene_bridge *scene,
                                          struct seaside_scene_rect output, int direction) {
    if (!scene || !direction || !has_viewport(output)) {
        return;
    }
    try {
        scene->workspace_switches.emplace_back(output, direction > 0 ? 1 : -1);
    } catch (...) {
        // Without the record the switch is shown at once.
    }
}

void seaside_scene_end_workspace_switch(struct seaside_scene_bridge *scene) {
    if (scene) {
        scene->workspace_switches.clear();
    }
}

bool seaside_scene_animating(const struct seaside_scene_bridge *scene) {
    return scene && scene->animating;
}

void seaside_scene_place_window(struct seaside_scene_bridge *scene, uint64_t id,
                                const struct seaside_scene_window_placement *placement) {
    struct scene_view *view = find_view(scene, id);
    if (!view) {
        return;
    }
    struct seaside_scene_window_placement previous = view->placement;
    ++scene->snapshot.window_placements;
    view->placement = *placement;
    const bool was_drawn = view->animating;
    animate_placement(view, previous);
    const struct seaside_scene_rect box = placement->geometry;
    if (previous.geometry.x != box.x || previous.geometry.y != box.y ||
        previous.geometry.width != box.width || previous.geometry.height != box.height ||
        previous.fullscreen != placement->fullscreen || previous.visible != placement->visible ||
        was_drawn || view->animating) {
        // Patches are clipped to their output and positioned relative to this
        // tree. Rebuild them before drawing at the new location.
        drop_window_blur(view);
    }
    /* Keep the background opaque throughout the fullscreen transition and
     * behind any letterboxing, pillarboxing or transparent content. */
    if (placement->fullscreen && !view->fullscreen_background) {
        const float black[4] = {0, 0, 0, 1};
        // New children start at the top. Give the backdrop its area only
        // after lowering it so it never hides the client during creation.
        view->fullscreen_background = wlr_scene_rect_create(view->tree, 0, 0, black);
        if (!view->fullscreen_background) {
            fail(scene);
        } else {
            wlr_scene_node_lower_to_bottom(&view->fullscreen_background->node);
        }
    }
    project_view(view);
    seaside_window_capture_presented(view->capture, view_presented(view));
    if (placement->visible && (!previous.visible || placement->stacking != previous.stacking)) {
        restack_view(view);
    }
    if (previous.geometry.x != box.x || previous.geometry.y != box.y ||
        previous.geometry.width != box.width || previous.geometry.height != box.height ||
        previous.visible != placement->visible || previous.stacking != placement->stacking ||
        previous.fullscreen != placement->fullscreen ||
        previous.stretch_fullscreen != placement->stretch_fullscreen ||
        previous.fit_resize_buffer != placement->fit_resize_buffer) {
        blur_may_change(scene);
        seaside_window_capture_cursor_changed(scene->capture);
    }
    struct wlr_xdg_toplevel *toplevel = view->toplevel;
    if (previous.visible && !placement->visible) {
        while (!wl_list_empty(&toplevel->base->popups)) {
            struct wlr_xdg_popup *popup = wl_container_of(toplevel->base->popups.next, popup, link);
            wlr_xdg_popup_destroy(popup);
        }
        if (view->mapped) {
            start_parting_frames(view);
        }
    } else if (placement->visible) {
        view->parting_frames = 0;
    }
    if (!toplevel->base->initialized) {
        return;
    }
    const bool maximized = placement->maximized && !placement->fullscreen;
    const bool managed = maximized || placement->fullscreen || placement->tiled;
    if (toplevel->scheduled.maximized != maximized) {
        wlr_xdg_toplevel_set_maximized(toplevel, maximized);
    }
    if (toplevel->scheduled.fullscreen != placement->fullscreen) {
        wlr_xdg_toplevel_set_fullscreen(toplevel, placement->fullscreen);
    }
    if (toplevel->scheduled.activated != placement->activated) {
        wlr_xdg_toplevel_set_activated(toplevel, placement->activated);
    }
    if (view->suspendable && toplevel->scheduled.suspended == placement->visible) {
        const struct wlr_box size = toplevel->base->geometry;
        const bool resized =
            size.width != toplevel->scheduled.width || size.height != toplevel->scheduled.height;
        if (!managed && !placement->interactive_resize && resized &&
            configure_applied(view, view->size_configure_serial)) {
            // Every configure repeats the last requested size, but a floating
            // window may have resized itself since. Zero lets it keep its size.
            wlr_xdg_toplevel_set_size(toplevel, 0, 0);
        }
        wlr_xdg_toplevel_set_suspended(toplevel, !placement->visible);
    }
    const bool was_configured_tiled = toplevel->scheduled.tiled != 0;
    const uint32_t tiled =
        placement->tiled ? WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT : 0;
    if (toplevel->scheduled.tiled != tiled) {
        wlr_xdg_toplevel_set_tiled(toplevel, tiled);
    }
    if (toplevel->scheduled.resizing != placement->resizing) {
        wlr_xdg_toplevel_set_resizing(toplevel, placement->resizing);
    }
    const bool restoring =
        !managed &&
        (previous.maximized || previous.fullscreen || previous.tiled || was_configured_tiled ||
         (placement->unconstrained_restore &&
          (toplevel->scheduled.width || toplevel->scheduled.height)));
    const struct wlr_box content = toplevel->base->geometry;
    const bool unchanged_floating_grab = !managed && !previous.interactive_resize &&
                                         placement->interactive_resize &&
                                         content.width == box.width && content.height == box.height;
    if (restoring || (has_viewport(box) && !unchanged_floating_grab &&
                      (managed || placement->resize || previous.interactive_resize))) {
        request_placed_size(view, managed, restoring);
    }
}

uint32_t seaside_scene_configure_tiled_window(struct seaside_scene_bridge *scene, uint64_t id,
                                              struct seaside_scene_rect geometry) {
    struct scene_view *view = find_view(scene, id);
    if (!view || !view->toplevel->base->initialized || !has_viewport(geometry)) {
        return 0;
    }
    struct wlr_xdg_toplevel *toplevel = view->toplevel;
    const uint32_t tiled = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
    if (toplevel->scheduled.tiled != tiled) {
        view->size_configure_serial = wlr_xdg_toplevel_set_tiled(toplevel, tiled);
    }
    if (toplevel->scheduled.width != geometry.width ||
        toplevel->scheduled.height != geometry.height) {
        view->size_configure_serial =
            wlr_xdg_toplevel_set_size(toplevel, geometry.width, geometry.height);
    }
    return view->size_configure_serial;
}

bool seaside_scene_window_size_pending(const struct seaside_scene_bridge *scene, uint64_t id) {
    const struct scene_view *view = find_view(scene, id);
    return view && !configure_applied(view, view->size_configure_serial);
}

bool seaside_scene_settled_floating_window(const struct seaside_scene_bridge *scene, uint64_t id) {
    const auto *view = find_view(scene, id);
    return view && view->mapped && view->placement.visible && !view->restore_serial &&
           !view->placement.unconstrained_restore && !view->placement.fit_resize_buffer &&
           !view->placement.interactive_resize && ordinary_buffer(view);
}

struct seaside_scene_rect
seaside_scene_window_content_geometry(const struct seaside_scene_bridge *scene, uint64_t id) {
    const struct scene_view *view = find_view(scene, id);
    if (!view || !view->mapped) {
        return seaside_scene_rect{};
    }
    const struct wlr_box box = view->toplevel->base->geometry;
    return seaside_scene_rect{box.x, box.y, box.width, box.height};
}

void seaside_scene_set_fit_resize_buffer(struct seaside_scene_bridge *scene, uint64_t id,
                                         bool fit) {
    struct scene_view *view = find_view(scene, id);
    if (view && view->placement.fit_resize_buffer != fit) {
        view->placement.fit_resize_buffer = fit;
        project_view_content(view);
        seaside_window_capture_cursor_changed(scene->capture);
    }
}

void seaside_scene_set_window_activated(struct seaside_scene_bridge *scene, uint64_t id,
                                        bool activated) {
    auto *view = find_view(scene, id);
    if (view && view->mapped && view->placement.activated != activated) {
        view->placement.activated = activated;
        place_popup_tree(view);
        project_borders(view);
        wlr_xdg_toplevel_set_activated(view->toplevel, activated);
    }
}

struct wlr_surface *seaside_scene_window_surface(struct seaside_scene_bridge *scene, uint64_t id) {
    struct scene_view *view = find_view(scene, id);
    return view && view->mapped ? view->toplevel->base->surface : nullptr;
}

bool seaside_scene_close_window(struct seaside_scene_bridge *scene, uint64_t id) {
    struct scene_view *view = find_view(scene, id);
    if (!view || !view->mapped) {
        return false;
    }
    wlr_xdg_toplevel_send_close(view->toplevel);
    return true;
}

struct seaside_scene_size_limits
seaside_scene_window_size_limits(struct seaside_scene_bridge *scene, uint64_t id) {
    struct scene_view *view = find_view(scene, id);
    if (!view) {
        return seaside_scene_size_limits{};
    }
    const struct wlr_xdg_toplevel_state *current = &view->toplevel->current;
    return seaside_scene_size_limits{current->min_width, current->min_height, current->max_width,
                                     current->max_height};
}

struct seaside_scene_window_metadata
seaside_scene_get_window_metadata(struct seaside_scene_bridge *scene, uint64_t id) {
    struct scene_view *view = find_view(scene, id);
    if (!view) {
        return seaside_scene_window_metadata{};
    }
    return seaside_scene_window_metadata{
        .app_id = view->toplevel->app_id,
        .title = view->toplevel->title,
        .icon_name = view->icon_name.empty() ? nullptr : view->icon_name.c_str(),
        .icon_png_base64 = view->icon_png_base64.empty() ? nullptr : view->icon_png_base64.c_str(),
        .icon_revision = view->icon_revision,
        .identifier = seaside_window_capture_identifier(view->capture),
    };
}

pid_t seaside_scene_window_pid(struct seaside_scene_bridge *scene, uint64_t id) {
    struct scene_view *view = find_view(scene, id);
    if (!view || !view->toplevel->base->client) {
        return 0;
    }
    pid_t pid = 0;
    wl_client_get_credentials(view->toplevel->base->client->client, &pid, nullptr, nullptr);
    return pid;
}

void seaside_scene_publish_window_text(struct seaside_scene_bridge *scene, uint64_t id) {
    if (struct scene_view *view = find_view(scene, id)) {
        seaside_window_capture_update_text(view->capture);
    }
}

static struct scene_view *node_view(struct seaside_scene_bridge *scene,
                                    struct wlr_scene_node *node) {
    while (node->parent && node->parent != scene->windows) {
        node = &node->parent->node;
    }
    return node->parent ? static_cast<scene_view *>(node->data) : nullptr;
}

// The next frame of every output shares nothing with the last one.
static void replace_picture(struct seaside_scene_bridge *scene) {
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        clear_output_blur(output);
        drop_front(output);
        output->retry_composed = output->retry_frame = false;
        output->tearing_window = 0;
        output->tearing = {};
        damage_whole_output(output->viewport->output);
    }
}

bool seaside_scene_lock(struct seaside_scene_bridge *scene, seaside_scene_lock_fn changed,
                        void *data) {
    if (!scene || !scene->attached || scene->lock || !changed) {
        return false;
    }
    auto lock = seaside::LockScene::create();
    if (!lock) {
        return false;
    }
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        if (!lock->add_output(output->viewport->output, output->viewport->x, output->viewport->y)) {
            return false;
        }
    }
    finish_animations(scene);
    scene->lock_changed = changed;
    scene->lock_changed_data = data;
    scene->lock = std::move(lock);
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        if (view->mapped && view->placement.visible) {
            start_parting_frames(view);
        }
    }
    seaside_window_capture_pause(scene->capture, true);
    // Only the lock scene is drawn from here on. Switching the desktop off as
    // well means that even a mistake there would draw nothing.
    wlr_scene_node_set_enabled(&scene->scene->tree.node, false);
    replace_picture(scene);
    return true;
}

void seaside_scene_lock_unwatch(struct seaside_scene_bridge *scene) {
    if (scene) {
        scene->lock_changed = nullptr;
        scene->lock_changed_data = nullptr;
    }
}

void seaside_scene_unlock(struct seaside_scene_bridge *scene) {
    if (!scene || !scene->attached || !scene->lock) {
        return;
    }
    scene->lock.reset();
    wlr_scene_node_set_enabled(&scene->scene->tree.node, true);
    seaside_window_capture_pause(scene->capture, false);
    struct scene_view *view;
    wl_list_for_each(view, &scene->views, link) {
        seaside_window_capture_resume(view->capture);
    }
    replace_picture(scene);
}

bool seaside_scene_lock_covers(const struct seaside_scene_bridge *scene) {
    return scene && scene->attached && scene->lock && scene->lock->covers_every_output();
}

void seaside_scene_lock_retry(struct seaside_scene_bridge *scene) {
    if (scene && scene->attached && scene->lock) {
        struct scene_output *output;
        wl_list_for_each(output, &scene->outputs, link) {
            if (output->viewport->output->enabled) {
                damage_whole_output(output->viewport->output);
            }
        }
    }
}

void seaside_scene_lock_blank(struct seaside_scene_bridge *scene,
                              bool (*blank)(struct wlr_output *output, void *data), void *data) {
    if (scene && scene->attached && scene->lock && blank) {
        scene->lock->blank_uncovered(blank, data);
    }
}

void seaside_scene_lock_abandoned(struct seaside_scene_bridge *scene, bool abandoned) {
    if (scene && scene->attached && scene->lock) {
        scene->lock->set_abandoned(abandoned);
    }
}

bool seaside_scene_add_lock_surface(struct seaside_scene_bridge *scene,
                                    struct wlr_session_lock_surface_v1 *surface) {
    return scene && scene->attached && scene->lock && surface && scene->lock->add_surface(surface);
}

struct wlr_surface *seaside_scene_lock_keyboard(const struct seaside_scene_bridge *scene, double x,
                                                double y) {
    if (!scene || !scene->attached || !scene->lock) {
        return nullptr;
    }
    const struct wlr_output *preferred = nullptr;
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        const double local_x = x - output->viewport->x, local_y = y - output->viewport->y;
        if (local_x >= 0 && local_y >= 0 && local_x < output->width && local_y < output->height) {
            preferred = output->viewport->output;
        }
    }
    return scene->lock->keyboard_surface(preferred);
}

struct wlr_output *seaside_scene_visible_output(const struct seaside_scene_bridge *scene,
                                                struct wlr_surface *surface) {
    if (!scene || !scene->attached || !surface || !surface->mapped) {
        return nullptr;
    }
    if (scene->lock) {
        return scene->lock->surface_output(surface);
    }
    struct wlr_output *layer_output = seaside_layer_scene_visible_output(scene->layers, surface);
    if (layer_output) {
        return layer_output;
    }

    struct wlr_surface *root = wlr_surface_get_root_surface(surface);
    if (!root || !root->mapped) {
        return nullptr;
    }
    struct scene_popup *popup = surface_popup(scene, root);
    struct scene_view *view =
        popup ? popup->view : toplevel_view(scene, wlr_xdg_toplevel_try_from_wlr_surface(root));
    if (!view || !view->mapped || !view->placement.visible ||
        !has_viewport(view->placement.output)) {
        return nullptr;
    }
    struct wlr_scene_tree *tree = popup ? popup->surface_tree : view->tree;
    if (!seaside_scene_surface_intersects(tree, surface, view->placement.output)) {
        return nullptr;
    }
    struct scene_output *output;
    wl_list_for_each(output, &scene->outputs, link) {
        if (output->viewport->x == view->placement.output.x &&
            output->viewport->y == view->placement.output.y) {
            return output->viewport->output;
        }
    }
    return nullptr;
}

struct exact_target {
    struct seaside_scene_target *target;
    double x, y;
    bool found;
};

bool seaside_scene_pointer_content(struct seaside_scene_bridge *scene, struct wlr_surface *surface,
                                   struct seaside_pointer_content *content) {
    if (!scene || !scene->attached || !surface || !surface->mapped) {
        return false;
    }
    *content = {{}, 1, 1, false, false};
    if (scene->lock) {
        const struct scene_output *output =
            find_output(scene, scene->lock->surface_output(surface));
        if (!output) {
            return false;
        }
        content->bounds = {output->viewport->x, output->viewport->y, output->width, output->height};
        return true;
    }
    if (seaside_layer_scene_visible_output(scene->layers, surface, &content->bounds)) {
        return true;
    }
    struct wlr_surface *root = wlr_surface_get_root_surface(surface);
    if (!root || !root->mapped) {
        return false;
    }
    struct scene_popup *popup = surface_popup(scene, root);
    struct scene_view *view =
        popup ? popup->view : toplevel_view(scene, wlr_xdg_toplevel_try_from_wlr_surface(root));
    if (!view || !view->mapped || !view->placement.visible ||
        !has_viewport(view->placement.output)) {
        return false;
    }
    struct wlr_scene_tree *tree = popup ? popup->surface_tree : view->tree;
    if (!seaside_scene_surface_intersects(tree, surface, view->placement.output,
                                          &content->bounds)) {
        return false;
    }
    const struct projected_surface *projected;
    wl_list_for_each(projected, &view->projected_surfaces, link) {
        if (projected->scene_surface->surface == surface && projected->width > 0 &&
            projected->height > 0) {
            content->layout_per_surface_x = projected->width / projected->source.width;
            content->layout_per_surface_y = projected->height / projected->source.height;
            break;
        }
    }
    content->toplevel = !popup && root == surface;
    content->fullscreen = view->placement.fullscreen;
    return true;
}

// Input goes where the layout puts a window, not where its animation is.
// Maps a layout point in the placed box to the same point in the drawn box.
static void to_drawn(const struct scene_view *view, double *x, double *y) {
    if (!view->animating || view->hiding) {
        return;
    }
    const struct seaside_scene_rect placed = view->placement.geometry;
    const struct seaside_scene_rect shown = view->visual.geometry;
    if (!has_viewport(placed)) {
        return;
    }
    *x = shown.x + (*x - placed.x) * shown.width / placed.width;
    *y = shown.y + (*y - placed.y) * shown.height / placed.height;
}

// wlr_scene_node_at for the windows while some of them animate.
static struct wlr_scene_node *placed_node_at(struct seaside_scene_bridge *scene, double x, double y,
                                             double *sx, double *sy) {
    struct wlr_scene_node *child;
    wl_list_for_each_reverse(child, &scene->windows->children, link) {
        const auto *view = static_cast<const scene_view *>(child->data);
        // Closing copies have no view; hiding windows are no longer placed.
        if (!view || !child->enabled || (view->id && !view->placement.visible)) {
            continue;
        }
        double lx = x, ly = y;
        to_drawn(view, &lx, &ly);
        if (auto *node = wlr_scene_node_at(child, lx, ly, sx, sy)) {
            return node;
        }
    }
    return nullptr;
}

static void match_target(struct wlr_surface *surface, int x, int y, void *data) noexcept {
    struct exact_target *search = static_cast<exact_target *>(data);
    if (surface != search->target->surface) {
        return;
    }
    search->target->sx = search->x - x;
    search->target->sy = search->y - y;
    search->found = true;
}

static bool exact_surface_at(struct seaside_scene_bridge *scene, double x, double y,
                             struct seaside_scene_target *target) {
    struct wlr_surface *root = wlr_surface_get_root_surface(target->surface);
    if (!root || !root->mapped) {
        return false;
    }
    struct scene_popup *popup = surface_popup(scene, root);
    struct scene_view *view =
        popup ? popup->view : toplevel_view(scene, wlr_xdg_toplevel_try_from_wlr_surface(root));
    if (!view || !view->mapped || (view->id && !view->placement.visible)) {
        return false;
    }
    to_drawn(view, &x, &y);
    const struct projected_surface *projected;
    wl_list_for_each(projected, &view->projected_surfaces, link) {
        if (projected->scene_surface->surface == target->surface && projected->width > 0 &&
            projected->height > 0) {
            int lx, ly;
            wlr_scene_node_coords(&projected->display->node, &lx, &ly);
            target->sx = x - lx;
            target->sy = y - ly;
            projected_surface_coords(projected, &target->sx, &target->sy);
            target->id = view->id;
            return true;
        }
    }
    /* An implicit grab still needs surface coordinates when a viewport shift
     * clips its original target. The protocol tree gives its uncropped origin. */
    int64_t lx, ly;
    struct wlr_scene_node *node = popup ? &popup->surface_tree->node : &view->tree->node;
    source_node_position(view, node, &lx, &ly);
    view_source_position(view, &x, &y);
    const struct wlr_box geometry = popup ? wlr_box{} : view->toplevel->base->geometry;
    struct exact_target search = {.target = target,
                                  .x = x - (double)lx + geometry.x,
                                  .y = y - (double)ly + geometry.y,
                                  .found = false};
    wlr_surface_for_each_surface(root, match_target, &search);
    if (search.found) {
        target->id = view->id;
    }
    return search.found;
}

static bool regular_surface_at(struct seaside_scene_bridge *scene, double x, double y,
                               struct seaside_scene_target *target) {
    return seaside_layer_scene_position(scene->layers, x, y, target) ||
           exact_surface_at(scene, x, y, target);
}

static struct scene_output *input_popup_output(const struct scene_input_popup *popup, double x,
                                               double y) {
    struct scene_output *output;
    wl_list_for_each(output, &popup->scene->outputs, link) {
        const double local_x = x - output->viewport->x, local_y = y - output->viewport->y;
        if (local_x >= 0 && local_y >= 0 && local_x < output->width && local_y < output->height) {
            return output;
        }
    }
    return find_output(popup->scene, seaside_scene_visible_output(popup->scene, popup->focus));
}

static double clamp_popup_axis(double position, int origin, int extent, int size) {
    return fmin(fmax(position, origin), (double)origin + fmax(0, extent - size));
}

static void update_input_popup(struct scene_input_popup *popup) {
    seaside_scene_target origin{popup->focus, 0, 0, 0};
    struct seaside_scene_target step = origin;
    if (!popup->focus || !regular_surface_at(popup->scene, 0, 0, &origin) ||
        !regular_surface_at(popup->scene, 1, 1, &step)) {
        wlr_scene_node_set_enabled(&popup->tree->node, false);
        return;
    }
    const double dx = step.sx - origin.sx, dy = step.sy - origin.sy;
    if (!(dx > 0 && dy > 0)) {
        wlr_scene_node_set_enabled(&popup->tree->node, false);
        return;
    }
    const struct wlr_box cursor =
        popup->has_cursor ? popup->cursor : wlr_box{0, 0, 0, popup->focus->current.height};
    const double left = (cursor.x - origin.sx) / dx;
    const double top = (cursor.y - origin.sy) / dy;
    const double right = left + fmax(0, cursor.width) / dx;
    const double bottom = top + fmax(0, cursor.height) / dy;
    struct scene_output *output = input_popup_output(popup, (left + right) / 2, (top + bottom) / 2);
    if (!output) {
        wlr_scene_node_set_enabled(&popup->tree->node, false);
        return;
    }
    const int width = popup->role->surface->current.width;
    const int height = popup->role->surface->current.height;
    const int ox = output->viewport->x, oy = output->viewport->y;
    const double y = bottom + height <= (double)oy + output->height ? bottom : top - height;
    const int px = clamp_rounded_coordinate(clamp_popup_axis(left, ox, output->width, width));
    const int py = clamp_rounded_coordinate(clamp_popup_axis(y, oy, output->height, height));
    wlr_scene_node_set_position(&popup->tree->node, px, py);
    wlr_scene_node_set_enabled(&popup->tree->node, popup->role->surface->mapped);
    struct wlr_box relative = {
        .x = clamp_rounded_coordinate(left - px),
        .y = clamp_rounded_coordinate(top - py),
        .width = clamp_rounded_coordinate(right - left),
        .height = clamp_rounded_coordinate(bottom - top),
    };
    if (popup->has_cursor &&
        (!popup->sent_rectangle || !wlr_box_equal(&popup->last_relative, &relative))) {
        wlr_input_popup_surface_v2_send_text_input_rectangle(popup->role, &relative);
        popup->sent_rectangle = true;
        popup->last_relative = relative;
    }
}

static void update_input_popups(struct seaside_scene_bridge *scene) {
    struct scene_input_popup *popup;
    wl_list_for_each(popup, &scene->input_popup_views, link) {
        update_input_popup(popup);
    }
}

static void input_popup_commit(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_input_popup *popup = wl_container_of(listener, popup, commit);
    update_input_popup(popup);
}

static void input_popup_focus_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_input_popup *popup = wl_container_of(listener, popup, focus_destroy);
    popup->focus = nullptr;
    wl_list_remove(&popup->focus_destroy.link);
    wl_list_init(&popup->focus_destroy.link);
    update_input_popup(popup);
}

static void input_popup_tree_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_input_popup *popup = wl_container_of(listener, popup, tree_destroy);
    wl_list_remove(&popup->link);
    wl_list_remove(&popup->destroy.link);
    wl_list_remove(&popup->tree_destroy.link);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->focus_destroy.link);
    free(popup);
}

static void input_popup_destroy(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct scene_input_popup *popup = wl_container_of(listener, popup, destroy);
    wlr_scene_node_destroy(&popup->tree->node);
}

static struct scene_input_popup *find_input_popup(struct seaside_scene_bridge *scene,
                                                  struct wlr_input_popup_surface_v2 *role) {
    struct scene_input_popup *popup;
    wl_list_for_each(popup, &scene->input_popup_views, link) {
        if (popup->role == role) {
            return popup;
        }
    }
    return nullptr;
}

static struct scene_input_popup *create_input_popup(struct seaside_scene_bridge *scene,
                                                    struct wlr_input_popup_surface_v2 *role) {
    struct scene_input_popup *popup = static_cast<scene_input_popup *>(calloc(1, sizeof(*popup)));
    if (!popup) {
        return nullptr;
    }
    popup->scene = scene;
    popup->role = role;
    popup->tree = wlr_scene_tree_create(scene->input_popups);
    if (!popup->tree || !wlr_scene_subsurface_tree_create(popup->tree, role->surface)) {
        if (popup->tree) {
            wlr_scene_node_destroy(&popup->tree->node);
        }
        free(popup);
        return nullptr;
    }
    popup->destroy.notify = input_popup_destroy;
    popup->commit.notify = input_popup_commit;
    popup->tree_destroy.notify = input_popup_tree_destroy;
    popup->focus_destroy.notify = input_popup_focus_destroy;
    wl_list_init(&popup->focus_destroy.link);
    wl_list_insert(&scene->input_popup_views, &popup->link);
    wl_signal_add(&role->events.destroy, &popup->destroy);
    wl_signal_add(&role->surface->events.commit, &popup->commit);
    wl_signal_add(&popup->tree->node.events.destroy, &popup->tree_destroy);
    return popup;
}

void seaside_scene_set_input_popup(struct seaside_scene_bridge *scene,
                                   struct wlr_input_popup_surface_v2 *role,
                                   struct wlr_surface *focus, const struct wlr_box *cursor) {
    if (!scene || !scene->attached) {
        return;
    }
    struct scene_input_popup *popup = find_input_popup(scene, role);
    if (!popup && focus) {
        popup = create_input_popup(scene, role);
        if (!popup) {
            wl_client_post_no_memory(wl_resource_get_client(role->resource));
            return;
        }
    }
    if (!popup) {
        return;
    }
    if (popup->focus != focus) {
        wl_list_remove(&popup->focus_destroy.link);
        wl_list_init(&popup->focus_destroy.link);
        if (focus) {
            wl_signal_add(&focus->events.destroy, &popup->focus_destroy);
        }
        popup->focus = focus;
        popup->sent_rectangle = false;
    }
    if (!cursor) {
        popup->sent_rectangle = false;
    }
    popup->has_cursor = cursor != nullptr;
    if (cursor) {
        popup->cursor = *cursor;
    }
    update_input_popup(popup);
}

static bool input_popup_at(struct seaside_scene_bridge *scene, double x, double y,
                           struct seaside_scene_target *target) {
    if (target->surface) {
        struct wlr_surface *root = wlr_surface_get_root_surface(target->surface);
        struct wlr_input_popup_surface_v2 *role =
            root ? wlr_input_popup_surface_v2_try_from_wlr_surface(root) : nullptr;
        const struct scene_input_popup *popup = role ? find_input_popup(scene, role) : nullptr;
        if (!popup || !popup->tree->node.enabled) {
            return false;
        }
        struct exact_target search = {
            .target = target,
            .x = x - popup->tree->node.x,
            .y = y - popup->tree->node.y,
            .found = false,
        };
        wlr_surface_for_each_surface(root, match_target, &search);
        if (search.found) {
            target->id = 0;
        }
        return search.found;
    }
    struct wlr_scene_node *node =
        wlr_scene_node_at(&scene->input_popups->node, x, y, &target->sx, &target->sy);
    if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
        return false;
    }
    struct wlr_scene_surface *surface =
        wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
    if (!surface) {
        return false;
    }
    target->surface = surface->surface;
    target->id = 0;
    return true;
}

bool seaside_scene_window_at(struct seaside_scene_bridge *scene, double x, double y,
                             struct seaside_scene_target *target) {
    if (!scene || !scene->attached) {
        return false;
    }
    if (scene->lock) {
        target->id = 0;
        return scene->lock->surface_at(x, y, target->surface, target->sx, target->sy);
    }
    if (input_popup_at(scene, x, y, target)) {
        return true;
    }
    if (target->surface) {
        return regular_surface_at(scene, x, y, target);
    }
    if (!target->below_layers && seaside_layer_scene_at(scene->layers, true, x, y, target)) {
        return true;
    }
    struct wlr_scene_node *node =
        scene->animating ? placed_node_at(scene, x, y, &target->sx, &target->sy)
                         : wlr_scene_node_at(&scene->windows->node, x, y, &target->sx, &target->sy);
    if (!node) {
        return seaside_layer_scene_at(scene->layers, false, x, y, target);
    }
    struct scene_view *view = node_view(scene, node);
    if (!view || !view->mapped) {
        return false;
    }
    if (node->type == WLR_SCENE_NODE_RECT) {
        for (size_t side = 0; side < sizeof(view->borders) / sizeof(view->borders[0]); ++side) {
            if (view->borders[side] && node == &view->borders[side]->node) {
                target->id = view->id;
                return true;
            }
        }
        return false;
    }
    if (node->type != WLR_SCENE_NODE_BUFFER) {
        return false;
    }
    auto *surface = seaside_scene_buffer_surface(wlr_scene_buffer_from_node(node));
    if (!surface) {
        return false;
    }
    target->surface = surface;
    target->id = view->id;
    return true;
}

struct seaside_scene_snapshot seaside_scene_get_snapshot(const struct seaside_scene_bridge *scene) {
    if (!scene) {
        return seaside_scene_snapshot{};
    }
    struct seaside_scene_snapshot snapshot = scene->snapshot;
    snapshot.layer_arranges = seaside_layer_scene_arranges(scene->layers);
    return snapshot;
}

bool seaside_scene_watch_client(struct seaside_scene_bridge *scene, pid_t pid,
                                seaside_scene_focus_fn focus, void *data) {
    if (!scene || !scene->attached || scene->watched_pid != 0 || pid <= 0 || !focus) {
        return false;
    }
    scene->watched_pid = pid;
    scene->focus = focus;
    scene->focus_data = data;
    return true;
}

void seaside_scene_clear_client_watch(struct seaside_scene_bridge *scene) {
    if (scene) {
        end_focus(scene, true);
        scene->watched_pid = 0;
        scene->focus = nullptr;
        scene->focus_data = nullptr;
    }
}
