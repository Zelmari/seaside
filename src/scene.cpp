#include "scene.hpp"

#include "work_queue.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <new>
#include <type_traits>
#include <wayland-server-core.h>

namespace seaside {

namespace {
void release_pixels(void *data) {
    delete static_cast<Wallpaper *>(data);
}

std::string banner_text(const Diagnostic &error) {
    std::string text = "Configuration error";
    if (!error.path.empty()) {
        text += " in ";
        text.append(error.path, 0, 4096);
    }
    if (error.line) {
        text += ':';
        text += std::to_string(error.line);
    }
    text += '\n';
    if (!error.field.empty()) {
        text.append(error.field, 0, 1024);
        text += ": ";
    }
    text.append(error.message, 0, 4096);
    return text;
}
} // namespace

struct Scene::Appearance final : SceneAppearanceObserver {
    struct Viewport {
        int width;
        float scale;
        std::uint64_t revision;
        bool pending = true;
    };

    Appearance(wl_display *display, seaside_scene_bridge *bridge)
        : loop(wl_display_get_event_loop(display)), bridge(bridge) {
        display_destroy.listener.notify = on_display_destroy;
        display_destroy.owner = this;
        wl_display_add_destroy_listener(display, &display_destroy.listener);
    }

    ~Appearance() { wl_list_remove(&display_destroy.listener.link); }

    static void on_display_destroy(wl_listener *listener, void *) noexcept {
        auto &appearance = *reinterpret_cast<DisplayListener *>(listener)->owner;
        appearance.rasterizer.reset();
        appearance.loop = nullptr;
        wl_list_remove(&listener->link);
        wl_list_init(&listener->link);
    }

    void viewport_changed(wlr_output *output, int width, float scale) noexcept override try {
        if (width == 0) {
            viewports.erase(output);
        } else {
            viewports.insert_or_assign(output, Viewport{width, scale, ++revision});
            rasterize_next();
        }
    } catch (...) {
        std::fputs("seaside: could not prepare config error banner viewport\n", stderr);
    }

    void set_error(std::string text) {
        if (message == text) {
            return;
        }
        message = std::move(text);
        refresh_banners();
    }

    void refresh_banners() {
        ++revision;
        for (auto &[output, viewport] : viewports) {
            viewport.revision = revision;
            viewport.pending = !message.empty();
            if (message.empty()) {
                seaside_scene_set_banner(bridge, output, nullptr, 0);
            }
        }
        rasterize_next();
    }

    void rasterize_next() {
        if (!loop || busy || message.empty()) {
            return;
        }
        auto next =
            std::ranges::find_if(viewports, [](const auto &item) { return item.second.pending; });
        if (next == viewports.end()) {
            return;
        }
        if (!rasterizer) {
            auto worker = WorkQueue::create(
                loop, {.workers = 1, .max_tasks = 2, .max_retained_bytes = 32 * 1024 * 1024});
            if (!worker) {
                std::fputs("seaside: could not create config error banner worker\n", stderr);
                return;
            }
            rasterizer = std::move(*worker);
        }
        auto &[output, viewport] = *next;
        viewport.pending = false;
        auto queued = rasterizer->submit(
            0, lifetime, max_config_banner_bytes,
            [text = message, width = viewport.width, scale = viewport.scale,
             dark = dark_appearance](std::stop_token stop) {
                if (stop.stop_requested()) {
                    return WorkResult{.value = {}, .error = WorkError::cancelled};
                }
                auto image = render_config_banner(text, width, scale, dark);
                const auto bytes = image ? image->pixels.size() : 0;
                return WorkResult{.value = std::move(image), .retained_bytes = bytes};
            },
            [this, output, ticket = viewport.revision](WorkResult result) {
                busy = false;
                const auto found = viewports.find(output);
                if (found != viewports.end() && found->second.revision == ticket) {
                    auto image =
                        std::static_pointer_cast<const PixelImage>(std::move(result.value));
                    const int height = image ? image->logical_height : 0;
                    auto buffer = Scene::prepare_wallpaper(std::move(image));
                    if (buffer && height) {
                        seaside_scene_set_banner(bridge, output, buffer->release(), height);
                    } else {
                        std::fputs("seaside: could not render config error banner\n", stderr);
                    }
                }
                rasterize_next();
            });
        busy = queued.has_value();
        if (!busy) {
            viewport.pending = true;
            std::fputs("seaside: could not queue config error banner\n", stderr);
        }
    }

    wl_event_loop *loop;
    seaside_scene_bridge *bridge;
    struct DisplayListener {
        wl_listener listener{};
        Appearance *owner;
    } display_destroy;
    static_assert(std::is_standard_layout_v<DisplayListener>);
    std::map<wlr_output *, Viewport> viewports;
    std::string message;
    std::uint64_t revision = 0;
    bool busy = false;
    bool dark_appearance = true;
    std::shared_ptr<WorkLifetime> lifetime = std::make_shared<WorkLifetime>();
    std::unique_ptr<WorkQueue> rasterizer;
};

Scene::Scene() noexcept = default;

void Scene::BridgeRelease::operator()(seaside_scene_bridge *bridge) const noexcept {
    seaside_scene_destroy(bridge);
}

void SceneImageRelease::operator()(wlr_buffer *buffer) const noexcept {
    seaside_scene_drop_image(buffer);
}

std::expected<std::unique_ptr<Scene>, SceneError>
Scene::create(wl_display *display, wlr_compositor *compositor) noexcept {
    if (!display) {
        return std::unexpected(SceneError::invalid_arguments);
    }
    std::unique_ptr<Scene> owner(new (std::nothrow) Scene());
    if (!owner) {
        return std::unexpected(SceneError::allocation);
    }
    owner->bridge_.reset(seaside_scene_create(display));
    if (!owner->bridge_) {
        return std::unexpected(SceneError::allocation);
    }
    try {
        owner->appearance_ = std::make_unique<Appearance>(display, owner->bridge_.get());
    } catch (...) {
        return std::unexpected(SceneError::allocation);
    }
    set_scene_appearance_observer(owner->bridge_.get(), owner->appearance_.get());
    owner->watch_surfaces(compositor);
    return owner;
}

Scene::~Scene() noexcept {
    set_scene_appearance_observer(bridge_.get(), nullptr);
}

std::expected<void, SceneError> Scene::add_output(wlr_output *output) noexcept {
    if (!output) {
        return std::unexpected(SceneError::invalid_arguments);
    }
    if (!seaside_scene_add_output(bridge_.get(), output)) {
        return std::unexpected(SceneError::output_attachment);
    }
    return {};
}

seaside_scene_snapshot Scene::snapshot() const noexcept {
    return seaside_scene_get_snapshot(bridge_.get());
}

bool Scene::place_output(wlr_output *output, int x, int y) noexcept {
    return seaside_scene_place_output(bridge_.get(), output, x, y);
}

void Scene::detach_output(wlr_output *output) noexcept {
    seaside_scene_detach_output(bridge_.get(), output);
}

void Scene::remove_output(wlr_output *output) noexcept {
    seaside_scene_remove_output(bridge_.get(), output);
}

void Scene::set_layer_handler(seaside_layer_output_fn focused_output,
                              seaside_layer_changed_fn changed, seaside_layer_hidden_fn hidden,
                              void *data) noexcept {
    seaside_scene_set_layer_handler(bridge_.get(), focused_output, changed, hidden, data);
}

seaside_scene_rect Scene::layer_work_area(wlr_output *output, seaside_scene_rect bounds,
                                          bool fullscreen) noexcept {
    return seaside_scene_layer_work_area(bridge_.get(), output, bounds, fullscreen);
}

void Scene::set_overlays_over_fullscreen(bool shown) noexcept {
    seaside_scene_set_overlays_over_fullscreen(bridge_.get(), shown);
}

void Scene::dismiss_unfocused_grabs(wlr_surface *target) noexcept {
    seaside_scene_dismiss_unfocused_grabs(bridge_.get(), target);
}

void Scene::select_layer(wlr_surface *surface) noexcept {
    seaside_scene_select_layer(bridge_.get(), surface);
}

wlr_surface *Scene::layer_keyboard_focus(wlr_output *focused_output) noexcept {
    return seaside_scene_layer_keyboard_focus(bridge_.get(), focused_output);
}

wlr_output *Scene::visible_output(wlr_surface *surface) const noexcept {
    return seaside_scene_visible_output(bridge_.get(), surface);
}

bool Scene::lock(seaside_scene_lock_fn changed, void *data) noexcept {
    return seaside_scene_lock(bridge_.get(), changed, data);
}

void Scene::unlock() noexcept {
    seaside_scene_unlock(bridge_.get());
}

void Scene::lock_unwatch() noexcept {
    seaside_scene_lock_unwatch(bridge_.get());
}

bool Scene::lock_covers() const noexcept {
    return seaside_scene_lock_covers(bridge_.get());
}

void Scene::lock_retry() noexcept {
    seaside_scene_lock_retry(bridge_.get());
}

void Scene::lock_blank(bool (*blank)(wlr_output *output, void *data), void *data) noexcept {
    seaside_scene_lock_blank(bridge_.get(), blank, data);
}

void Scene::lock_abandoned(bool abandoned) noexcept {
    seaside_scene_lock_abandoned(bridge_.get(), abandoned);
}

bool Scene::add_lock_surface(wlr_session_lock_surface_v1 *surface) noexcept {
    return seaside_scene_add_lock_surface(bridge_.get(), surface);
}

wlr_surface *Scene::lock_keyboard(double x, double y) const noexcept {
    return seaside_scene_lock_keyboard(bridge_.get(), x, y);
}

void Scene::watch_surfaces(wlr_compositor *compositor) noexcept {
    seaside_scene_watch_surfaces(bridge_.get(), compositor);
}

void Scene::set_linux_dmabuf(wlr_linux_dmabuf_v1 *dmabuf) noexcept {
    seaside_scene_set_linux_dmabuf(bridge_.get(), dmabuf);
}

void Scene::set_titlebars(bool visible) noexcept {
    seaside_scene_set_titlebars(bridge_.get(), visible);
}

void Scene::set_border_colors(std::uint32_t active, std::uint32_t inactive) noexcept {
    seaside_scene_set_border_colors(bridge_.get(), active, inactive);
}

void Scene::set_corner_radius(int radius) noexcept {
    seaside_scene_set_corner_radius(bridge_.get(), radius);
}

void Scene::set_dark_appearance(bool dark) noexcept try {
    if (dark != appearance_->dark_appearance) {
        appearance_->dark_appearance = dark;
        appearance_->refresh_banners();
    }
} catch (...) {
    std::fputs("seaside: could not update the config banner palette\n", stderr);
}

void Scene::set_render_policy(bool direct_scanout, seaside_tearing_mode tearing, bool night_light,
                              int temperature_kelvin) noexcept {
    seaside_scene_set_render_policy(bridge_.get(), direct_scanout, tearing, night_light,
                                    temperature_kelvin);
}

void Scene::set_animations(const seaside_scene_animations &animations) noexcept {
    seaside_scene_set_animations(bridge_.get(), &animations);
}

void Scene::begin_workspace_switch(seaside_scene_rect output, int direction) noexcept {
    seaside_scene_begin_workspace_switch(bridge_.get(), output, direction);
}

void Scene::end_workspace_switch() noexcept {
    seaside_scene_end_workspace_switch(bridge_.get());
}

bool Scene::animating() const noexcept {
    return seaside_scene_animating(bridge_.get());
}

void Scene::set_blur(bool enabled, double strength, int passes) noexcept {
    seaside_scene_set_blur(bridge_.get(), enabled, strength, passes);
}

void Scene::set_failure_handler(seaside_scene_failure_fn callback, void *data) noexcept {
    seaside_scene_set_failure_handler(bridge_.get(), callback, data);
}

void Scene::set_frame_observer(seaside_scene_frame_fn callback, void *data) noexcept {
    seaside_scene_set_frame_observer(bridge_.get(), callback, data);
}

void Scene::set_before_frame(seaside_scene_before_frame_fn callback, void *data) noexcept {
    seaside_scene_set_before_frame(bridge_.get(), callback, data);
}

bool Scene::schedule_frame(wlr_output *output) noexcept {
    return seaside_scene_schedule_frame(output);
}

void Scene::set_input_flush(wlr_seat *seat, seaside_scene_input_flush_fn flush,
                            void *data) noexcept {
    seaside_scene_set_input_flush(bridge_.get(), seat, flush, data);
}

void Scene::set_xwayland(seaside_scene_is_xwayland_fn is_xwayland, void *data) noexcept {
    seaside_scene_set_xwayland(bridge_.get(), is_xwayland, data);
}

void Scene::set_adaptive_sync_handler(seaside_scene_adaptive_sync_fn callback,
                                      void *data) noexcept {
    seaside_scene_set_adaptive_sync_handler(bridge_.get(), callback, data);
}

bool Scene::request_adaptive_sync(wlr_output *output, bool enabled) noexcept {
    return seaside_scene_request_adaptive_sync(bridge_.get(), output, enabled);
}

void Scene::cancel_adaptive_sync(wlr_output *output) noexcept {
    seaside_scene_cancel_adaptive_sync(bridge_.get(), output);
}

bool Scene::adaptive_sync_pending(wlr_output *output) const noexcept {
    return seaside_scene_adaptive_sync_pending(bridge_.get(), output);
}

wl_event_loop *Scene::event_loop() const noexcept {
    return seaside_scene_event_loop(bridge_.get());
}

seaside_scene_render_status Scene::render_status(wlr_output *output) const noexcept {
    return seaside_scene_get_render_status(bridge_.get(), output);
}

std::expected<SceneImage, SceneError> Scene::prepare_wallpaper(Wallpaper wallpaper) noexcept {
    if (!wallpaper) {
        return SceneImage{};
    }
    if (wallpaper->width <= 0 || wallpaper->height <= 0 ||
        static_cast<std::uint64_t>(wallpaper->width) * wallpaper->height * 4 !=
            wallpaper->pixels.size()) {
        return std::unexpected(SceneError::invalid_arguments);
    }
    std::unique_ptr<Wallpaper> owner(new (std::nothrow) Wallpaper(std::move(wallpaper)));
    if (!owner) {
        return std::unexpected(SceneError::allocation);
    }
    SceneImage image(seaside_scene_create_image(
        (*owner)->width, (*owner)->height, (*owner)->pixels.data(), release_pixels, owner.get()));
    if (!image) {
        return std::unexpected(SceneError::allocation);
    }
    (void)owner.release();
    return image;
}

void Scene::set_wallpaper(SceneImage image) noexcept {
    seaside_scene_set_wallpaper(bridge_.get(), image.release());
}

void Scene::set_config_error(const std::optional<Diagnostic> &error) noexcept {
    try {
        appearance_->set_error(error ? banner_text(*error) : std::string{});
    } catch (...) {
        std::fputs("seaside: could not prepare config error banner\n", stderr);
    }
}

void Scene::set_window_handler(seaside_scene_window_fn handler, void *data) noexcept {
    seaside_scene_set_window_handler(bridge_.get(), handler, data);
}

bool Scene::enable_window_capture(wlr_allocator *allocator, wlr_renderer *renderer,
                                  wlr_ext_image_copy_capture_manager_v1 *copy) noexcept {
    return seaside_scene_enable_window_capture(bridge_.get(), allocator, renderer, copy);
}

bool Scene::window_capture_client_ready(pid_t pid, uid_t uid) const noexcept {
    return seaside_scene_window_capture_client_ready(bridge_.get(), pid, uid);
}

std::optional<seaside_window_capture_info>
Scene::window_capture_info(std::uint64_t id) const noexcept {
    seaside_window_capture_info info{};
    if (!seaside_scene_get_window_capture_info(bridge_.get(), id, &info))
        return {};
    return info;
}

std::optional<std::uint64_t> Scene::window_capture_frame_id(std::uint64_t id) const noexcept {
    const auto info = window_capture_info(id);
    return info ? std::optional{info->frame_id} : std::nullopt;
}

void Scene::capture_pointer(double x, double y) noexcept {
    seaside_scene_capture_pointer(bridge_.get(), x, y);
}

void Scene::place_window(std::uint64_t id,
                         const seaside_scene_window_placement &placement) noexcept {
    seaside_scene_place_window(bridge_.get(), id, &placement);
}

std::uint32_t Scene::configure_tiled_window(std::uint64_t id,
                                            seaside_scene_rect geometry) noexcept {
    return seaside_scene_configure_tiled_window(bridge_.get(), id, geometry);
}

bool Scene::window_size_pending(std::uint64_t id) const noexcept {
    return seaside_scene_window_size_pending(bridge_.get(), id);
}

bool Scene::settled_floating_window(std::uint64_t id) const noexcept {
    return seaside_scene_settled_floating_window(bridge_.get(), id);
}

seaside_scene_rect Scene::window_content_geometry(std::uint64_t id) const noexcept {
    return seaside_scene_window_content_geometry(bridge_.get(), id);
}

void Scene::set_fit_resize_buffer(std::uint64_t id, bool fit) noexcept {
    seaside_scene_set_fit_resize_buffer(bridge_.get(), id, fit);
}

void Scene::set_window_activated(std::uint64_t id, bool activated) noexcept {
    seaside_scene_set_window_activated(bridge_.get(), id, activated);
}

wlr_surface *Scene::window_surface(std::uint64_t id) noexcept {
    return seaside_scene_window_surface(bridge_.get(), id);
}

bool Scene::close_window(std::uint64_t id) noexcept {
    return seaside_scene_close_window(bridge_.get(), id);
}

seaside_scene_size_limits Scene::window_size_limits(std::uint64_t id) noexcept {
    return seaside_scene_window_size_limits(bridge_.get(), id);
}

void Scene::publish_window_text(std::uint64_t id) noexcept {
    seaside_scene_publish_window_text(bridge_.get(), id);
}

seaside_scene_window_metadata Scene::window_metadata(std::uint64_t id) noexcept {
    return seaside_scene_get_window_metadata(bridge_.get(), id);
}

pid_t Scene::window_pid(std::uint64_t id) noexcept {
    return seaside_scene_window_pid(bridge_.get(), id);
}

bool Scene::window_at(double x, double y, seaside_scene_target &target) noexcept {
    return seaside_scene_window_at(bridge_.get(), x, y, &target);
}

bool Scene::pointer_content(wlr_surface *surface, seaside_pointer_content &content) noexcept {
    return seaside_scene_pointer_content(bridge_.get(), surface, &content);
}

void Scene::set_drag_icon(wlr_drag_icon *icon) noexcept {
    seaside_scene_set_drag_icon(bridge_.get(), icon);
}

void Scene::move_drag_icon(int x, int y) noexcept {
    seaside_scene_move_drag_icon(bridge_.get(), x, y);
}

void Scene::set_input_popup(wlr_input_popup_surface_v2 *popup, wlr_surface *focus,
                            const wlr_box *cursor) noexcept {
    seaside_scene_set_input_popup(bridge_.get(), popup, focus, cursor);
}

bool Scene::watch_client(pid_t pid, seaside_scene_focus_fn focus, void *data) noexcept {
    return seaside_scene_watch_client(bridge_.get(), pid, focus, data);
}

void Scene::clear_client_watch() noexcept {
    seaside_scene_clear_client_watch(bridge_.get());
}

} // namespace seaside
