#include "desktop.hpp"
#include "tty_input.hpp"
#include "workspace_launch.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <linux/input-event-codes.h>
#include <tuple>
#include <utility>
#include <wayland-server-core.h>

namespace seaside {
namespace {
constexpr int opening_timeout_ms = 90;

seaside_scene_rect to_scene(WindowRect rect) noexcept {
    return {rect.x, rect.y, rect.width, rect.height};
}

WindowRect from_scene(seaside_scene_rect rect) noexcept {
    return {rect.x, rect.y, rect.width, rect.height};
}

int motion_delta(double delta) noexcept {
    return static_cast<int>(std::clamp(std::trunc(delta), double{std::numeric_limits<int>::min()},
                                       double{std::numeric_limits<int>::max()}));
}

bool same_size(WindowRect first, WindowRect second) noexcept {
    return first.width == second.width && first.height == second.height;
}

bool valid_size(WindowRect rect) noexcept {
    return rect.width > 0 && rect.height > 0;
}

bool includes_serial(std::uint32_t committed, std::uint32_t requested) noexcept {
    return requested == 0 || (committed && committed - requested < 0x80000000U);
}

constexpr std::array resize_edges{std::pair{Direction::left, SEASIDE_RESIZE_LEFT},
                                  std::pair{Direction::right, SEASIDE_RESIZE_RIGHT},
                                  std::pair{Direction::up, SEASIDE_RESIZE_TOP},
                                  std::pair{Direction::down, SEASIDE_RESIZE_BOTTOM}};

std::uint32_t resize_edges_at(WindowRect box, double x, double y) noexcept {
    const auto near_edge = [](double fraction, std::uint32_t near, std::uint32_t far) {
        return fraction < 0.25 ? near : fraction > 0.75 ? far : 0U;
    };
    return near_edge((x - box.x) / box.width, SEASIDE_RESIZE_LEFT, SEASIDE_RESIZE_RIGHT) |
           near_edge((y - box.y) / box.height, SEASIDE_RESIZE_TOP, SEASIDE_RESIZE_BOTTOM);
}

std::uint32_t resize_edges_toward(int dx, int dy, std::uint32_t available) noexcept {
    const auto pick = [available](int delta, std::uint32_t near, std::uint32_t far) {
        const auto preferred = delta < 0 ? near : far;
        return available & preferred ? preferred : available & (near | far);
    };
    const auto horizontal = std::abs(std::int64_t{dx});
    const auto vertical = std::abs(std::int64_t{dy});
    std::uint32_t edges = 0;
    if (dx && horizontal * 2 >= vertical) {
        edges |= pick(dx, SEASIDE_RESIZE_LEFT, SEASIDE_RESIZE_RIGHT);
    }
    if (dy && vertical * 2 >= horizontal) {
        edges |= pick(dy, SEASIDE_RESIZE_TOP, SEASIDE_RESIZE_BOTTOM);
    }
    return edges;
}

seaside_scene_animations scene_animations(const Config::Animations &animations) {
    const auto duration = [&](std::optional<std::uint32_t> ms) {
        return ms.value_or(animations.duration_ms);
    };
    seaside_scene_animations result{};
    result.enabled = animations.enabled;
    result.speed = animations.speed;
    result.window_ms = duration(animations.window_ms);
    result.layout_ms = duration(animations.layout_ms);
    result.workspace_ms = duration(animations.workspace_ms);
    switch (animations.curve) {
    case AnimationCurve::linear:
        result.curve = SEASIDE_ANIMATION_LINEAR;
        break;
    case AnimationCurve::ease_out_cubic:
        result.curve = SEASIDE_ANIMATION_EASE_OUT_CUBIC;
        break;
    case AnimationCurve::ease_out_quint:
        result.curve = SEASIDE_ANIMATION_EASE_OUT_QUINT;
        break;
    case AnimationCurve::ease_out_expo:
        result.curve = SEASIDE_ANIMATION_EASE_OUT_EXPO;
        break;
    }
    switch (animations.workspace) {
    case WorkspaceAnimation::slide:
        result.workspace = SEASIDE_WORKSPACE_SLIDE;
        break;
    case WorkspaceAnimation::slide_vertical:
        result.workspace = SEASIDE_WORKSPACE_SLIDE_VERTICAL;
        break;
    case WorkspaceAnimation::fade:
        result.workspace = SEASIDE_WORKSPACE_FADE;
        break;
    }
    return result;
}
} // namespace

Desktop::Desktop(Scene &scene, const Config &config)
    : scene_(scene), windows_(config, /*track_keyboard_focus=*/true), bindings_(config.keybinds),
      fullscreen_aspect_(config.render.fullscreen_aspect) {
    scene_.set_titlebars(config.window.titlebars);
    border_ = config.window;
    color_scheme_ = config.appearance.color_scheme;
    apply_border_colors();
    scene_.set_corner_radius(config.window.corner_radius);
    scene_.set_dark_appearance(config.appearance.color_scheme == ColorScheme::dark);
    scene_.set_overlays_over_fullscreen(config.render.overlays_over_fullscreen);
    scene_.set_animations(scene_animations(config.animations));
    scene_.set_window_handler(on_window, this);
    scene_.set_layer_handler(
        [](void *self) { return static_cast<Desktop *>(self)->focused_output_handle(); },
        on_layer_changed,
        [](void *self, wlr_surface *root) {
            if (auto *input = static_cast<Desktop *>(self)->input_) {
                input->cancel_drag_from(root);
            }
        },
        this);
}

Desktop::OpeningWindow::~OpeningWindow() {
    if (deadline) {
        wl_event_source_remove(deadline);
    }
}

Desktop::~Desktop() noexcept {
    if (frame_paced_resize_) {
        scene_.set_before_frame(nullptr, nullptr);
    }
    scene_.set_window_handler(nullptr, nullptr);
    scene_.set_layer_handler(nullptr, nullptr, nullptr, nullptr);
}

void Desktop::set_input(TtyInput *input) noexcept {
    if (input_ && input_ != input) {
        // Release the client-owned popup roles while their seat still exists.
        scene_.dismiss_unfocused_grabs(nullptr);
    }
    input_ = input;
}

void Desktop::enable_frame_paced_resize() noexcept {
    frame_paced_resize_ = true;
    scene_.set_before_frame(before_output_frame, this);
}

wlr_output *Desktop::window_output_handle(WindowId id) const noexcept {
    const auto *window = windows_.state().window(id);
    return window ? workspace_output_handle(window->home_workspace) : nullptr;
}

std::optional<WorkspaceId> Desktop::workspace_on(std::string_view output,
                                                 WorkspaceId number) const noexcept {
    if (!windows_.output_bounds(output)) {
        return {};
    }
    return windows_.workspace_on(output, number);
}

std::optional<std::string_view> Desktop::monitor_target(const Action &action) const noexcept {
    if (!action.text.empty()) {
        if (!windows_.output_bounds(action.text)) {
            return {};
        }
        // The stored key, which outlives the action.
        return windows_.state().output(action.text)->id;
    }
    if (action.direction != Direction::none) {
        return windows_.output_in(action.direction);
    }
    return windows_.next_output(static_cast<int>(action.argument));
}

wlr_output *Desktop::workspace_output_handle(WorkspaceId id) const noexcept {
    const auto output = windows_.workspace_output(id);
    const auto found = std::ranges::find_if(
        outputs_, [&](const auto &entry) { return entry.second.id == output; });
    return found == outputs_.end() ? nullptr : found->first;
}

// Ask every enabled output that shows the window, before or after its next
// projection, for a frame. A move can cross onto an output faster than the
// one it belongs to, and that output may be the only one still producing frames.
bool Desktop::schedule_window_frames(WindowId id) {
    const auto overlaps = [](WindowRect a, WindowRect b) {
        return std::int64_t{a.x} < std::int64_t{b.x} + b.width &&
               std::int64_t{b.x} < std::int64_t{a.x} + a.width &&
               std::int64_t{a.y} < std::int64_t{b.y} + b.height &&
               std::int64_t{b.y} < std::int64_t{a.y} + a.height;
    };
    const auto geometry = windows_.view(id).geometry;
    const auto shown = presented_.find(id);
    bool scheduled = false;
    for (const auto &[handle, record] : outputs_) {
        const auto bounds = windows_.output_bounds(record.id);
        if (bounds &&
            (overlaps(*bounds, geometry) ||
             (shown != presented_.end() && overlaps(*bounds, shown->second.geometry))) &&
            scene_.schedule_frame(handle)) {
            scheduled = true;
        }
    }
    return scheduled;
}

bool Desktop::add_output(wlr_output *output, std::string_view id, WindowRect bounds) noexcept try {
    auto [record, inserted] = outputs_.try_emplace(output, Output{std::string(id), bounds});
    if (!inserted) {
        return false;
    }
    if (!scene_.add_output(output) || !scene_.place_output(output, bounds.x, bounds.y)) {
        scene_.remove_output(output);
        outputs_.erase(record);
        return false;
    }
    if (!windows_.add_output(record->second.id, bounds, bounds)) {
        scene_.remove_output(output);
        outputs_.erase(record);
        cancel_drag();
        return false;
    }
    discard_drag();
    project_all();
    return true;
} catch (...) {
    fail();
    return false;
}

void Desktop::remove_output(wlr_output *output) noexcept try {
    auto record = outputs_.find(output);
    if (record != outputs_.end()) {
        discard_drag();
        if (const auto shown = windows_.state().output(record->second.id)->shown) {
            finish_opening(*shown);
        }
        scene_.detach_output(output);
        if (!windows_.remove_output(record->second.id)) {
            fail();
        }
        outputs_.erase(record);
        // The window list tells taskbars which windows left the output. They
        // can only be told while its global exists.
        project();
        scene_.remove_output(output);
    }
} catch (...) {
    fail();
}

bool Desktop::update_output(wlr_output *output, WindowRect bounds) noexcept try {
    const auto found = outputs_.find(output);
    if (found == outputs_.end()) {
        return false;
    }
    if (!scene_.place_output(output, bounds.x, bounds.y)) {
        cancel_drag();
        return false;
    }
    const auto work = from_scene(scene_.layer_work_area(output, to_scene(bounds),
                                                        windows_.has_fullscreen(found->second.id)));
    if (!windows_.update_output(found->second.id, bounds, work)) {
        cancel_drag();
        return false;
    }
    found->second.work = work;
    discard_drag();
    if (const auto shown = windows_.state().output(found->second.id)->shown) {
        finish_opening(*shown);
    }
    project();
    return true;
} catch (...) {
    fail();
    return false;
}

void Desktop::fail() noexcept {
    failed_ = true;
    if (failure_) {
        failure_();
    }
}

void Desktop::set_primary_output(std::string_view id) noexcept try {
    if (windows_.primary_output() == id) {
        return;
    }
    if (!windows_.set_primary_output(id)) {
        cancel_drag();
        fail();
        return;
    }
    discard_drag();
    scene_.select_layer(nullptr);
    project_all();
} catch (...) {
    fail();
}

void Desktop::set_palette(std::shared_ptr<const Palette> palette) noexcept {
    palette_ = std::move(palette);
    apply_border_colors();
}

void Desktop::apply_border_colors() noexcept {
    scene_.set_border_colors(resolve_color(border_.active_border_color, border_.active_border_role,
                                           palette_.get(), color_scheme_),
                             resolve_color(border_.inactive_border_color,
                                           border_.inactive_border_role, palette_.get(),
                                           color_scheme_));
}

void Desktop::apply_config(const Config &config) noexcept try {
    auto bindings = config.keybinds;
    if (config.window.allow_edge_drag != windows_.allow_edge_drag()) {
        discard_drag();
    }
    if (bindings != bindings_) {
        discard_drag();
        finish_focus_cycle();
        bindings_.swap(bindings);
    }
    fullscreen_aspect_ = config.render.fullscreen_aspect;
    scene_.set_titlebars(config.window.titlebars);
    border_ = config.window;
    color_scheme_ = config.appearance.color_scheme;
    apply_border_colors();
    scene_.set_corner_radius(config.window.corner_radius);
    scene_.set_dark_appearance(config.appearance.color_scheme == ColorScheme::dark);
    scene_.set_overlays_over_fullscreen(config.render.overlays_over_fullscreen);
    scene_.set_animations(scene_animations(config.animations));
    if (windows_.apply_layout_config(config)) {
        opening_.clear();
    }
    project();
} catch (...) {
    fail();
}

wlr_output *Desktop::focused_output_handle() const noexcept {
    const auto focused = windows_.focused_output();
    for (const auto &[handle, output] : outputs_) {
        if (output.id == focused) {
            return handle;
        }
    }
    return nullptr;
}

WindowRect Desktop::output_bounds(wlr_output *output) const noexcept {
    const auto entry = outputs_.find(output);
    return entry == outputs_.end()
               ? WindowRect{}
               : windows_.output_bounds(entry->second.id).value_or(WindowRect{});
}

bool Desktop::fullscreen_inhibits_idle(wlr_output *output) const noexcept {
    const auto entry = outputs_.find(output);
    return entry != outputs_.end() && entry->second.fullscreen;
}

std::vector<WindowId> Desktop::visible_windows(wlr_output *output) const {
    std::vector<WindowId> shown;
    for (const auto &[id, window] : windows_.state().windows()) {
        if (windows_.view(id).visible && window_output_handle(id) == output) {
            shown.push_back(id);
        }
    }
    return shown;
}

void Desktop::on_layer_changed(void *self, bool work_area_changed) noexcept {
    auto &desktop = *static_cast<Desktop *>(self);
    try {
        if (work_area_changed) {
            desktop.project();
        } else {
            desktop.refresh_layer_focus();
        }
    } catch (...) {
        desktop.fail();
    }
}

// A shown layer appeared, disappeared or changed its keyboard mode without
// changing any work area. Window placement is unchanged, so update only what
// depends on the layers: seat focus, the focused window's activation and the
// pointer target.
void Desktop::refresh_layer_focus() {
    const WindowId focused = seat_focus_candidate();
    auto *layer_focus = scene_.layer_keyboard_focus(focused_output_handle());
    if (focused) {
        scene_.set_window_activated(focused, !layer_focus);
    }
    update_keyboard_focus(layer_focus, focused);
    if (input_) {
        input_->refresh_pointer();
    }
    if (projected_) {
        projected_();
    }
}

WindowId Desktop::seat_focus_candidate() const {
    WindowId focused = windows_.focused_window().value_or(0);
    if (const auto workspace = windows_.focused_workspace();
        focused && workspace && opening_.contains(*workspace) && !presented_.contains(focused)) {
        const auto shown = presented_.find(keyboard_window_.value_or(0));
        focused =
            shown != presented_.end() && shown->second.workspace == *workspace ? shown->first : 0;
    }
    return focused;
}

void Desktop::project_focus(std::optional<WindowId> previous) {
    if (previous && previous == keyboard_window_ && !drag_ && opening_.empty() &&
        fitting_.empty() && !(input_ && input_->has_focus_grab()) &&
        windows_.ordinary_focus_pair(*previous) && scene_.settled_floating_window(*previous) &&
        scene_.settled_floating_window(*windows_.focused_window())) {
        project(0, *windows_.focused_window(), *previous);
    } else {
        project();
    }
}

void Desktop::project_all() {
    opening_.clear();
    project();
}

void Desktop::project(WindowId resize, WindowId root, WindowId previous_focus) {
    // A real workspace switch, move or hot-unplug can supersede a target.
    // Do not let its timer hold the workspace now shown on that output.
    if (std::erase_if(opening_, [&](const auto &entry) {
            const auto &[workspace, target] = entry;
            const auto *window = windows_.state().window(target.id);
            const auto view = windows_.view(target.id);
            return !window || window->home_workspace != workspace || !view.visible ||
                   !view.tile_layout || !same_size(view.geometry, target.geometry);
        })) {
        root = 0;
    }
    if (drag_) {
        const auto view = windows_.view(drag_->window);
        if (!view.visible || view.maximized || view.fullscreen || (drag_->client && view.tiled) ||
            (drag_->resize && drag_->tiled != view.tile_layout)) {
            root = 0;
            discard_drag();
        }
    }
    for (auto &[handle, record] : outputs_) {
        const auto bounds = windows_.output_bounds(record.id);
        if (!bounds) {
            continue;
        }
        const auto shown = windows_.state().output(record.id)->shown;
        if (shown && opening_.contains(*shown)) {
            const auto work = scene_.layer_work_area(handle, to_scene(*bounds), record.fullscreen);
            if (from_scene(work) == record.work) {
                continue;
            }
            // A layer has actually changed the bounds of this pending layout.
            finish_opening(*shown);
            root = 0;
        }
        record.fullscreen = windows_.has_fullscreen(record.id);
        const auto work =
            from_scene(scene_.layer_work_area(handle, to_scene(*bounds), record.fullscreen));
        if (record.work != work) {
            root = 0;
            discard_drag();
            if (!windows_.update_output(record.id, *bounds, work)) {
                fail();
                continue;
            }
            record.work = work;
        }
    }
    for (auto &[handle, record] : outputs_) {
        const auto bounds = windows_.output_bounds(record.id);
        const auto shown =
            bounds ? windows_.state().output(record.id)->shown : std::optional<WorkspaceId>{};
        if (shown && record.shown && *shown != *record.shown) {
            scene_.begin_workspace_switch(to_scene(*bounds), *shown > *record.shown ? 1 : -1);
        }
        record.shown = shown;
    }
    const WindowId focused = seat_focus_candidate();
    const auto *resized = windows_.state().window(resize);
    const auto *dragged =
        drag_ && drag_->started && drag_->resize ? windows_.state().window(drag_->window) : nullptr;
    auto *layer_focus = scene_.layer_keyboard_focus(focused_output_handle());
    const auto place = [&](const WindowState &state) {
        place_window(state, !layer_focus && focused == state.id, resized, dragged);
    };
    if (root && previous_focus && !layer_focus) {
        const auto [first, second] = std::minmax(root, previous_focus);
        place(*windows_.state().window(first));
        place(*windows_.state().window(second));
    } else if (root && !previous_focus && !(resize && windows_.view(resize).tiled)) {
        // Visit the affected subtrees in the same order as a full placement. Dialogs
        // share their parent's home even when the family is pinned on another workspace.
        const auto home = windows_.state().window(root)->home_workspace;
        for (const auto id : windows_.state().workspace(home)->windows) {
            if (id == root || windows_.is_descendant(id, root)) {
                place(*windows_.state().window(id));
            }
        }
    } else {
        for (const auto &[id, state] : windows_.state().windows()) {
            place(state);
        }
    }
    scene_.end_workspace_switch();
    update_keyboard_focus(layer_focus, focused);
    if (input_) {
        input_->refresh_pointer();
    }
    if (projected_) {
        projected_();
    }
}

void Desktop::project_window(WindowId id, bool resize, bool geometry_only) {
    if (!opening_.empty()) {
        if (const auto shown = presented_.find(id);
            shown != presented_.end() && finish_opening(shown->second.workspace)) {
            geometry_only = false;
        }
        if (const auto *state = windows_.state().window(id);
            state && finish_opening(state->home_workspace)) {
            geometry_only = false;
        }
    }
    project(resize ? id : 0, geometry_only ? id : 0);
}

void Desktop::place_hidden_workspace(WorkspaceId workspace) {
    // Refresh mapped neighbors after a reflow without publishing a foreground opening
    // or changing activation for a pinned family displayed on another workspace.
    for (const auto id : windows_.state().workspace(workspace)->windows) {
        const auto *state = windows_.state().window(id);
        if (state->mapped && windows_.background_window(id)) {
            place_window(*state, false);
        }
    }
}

void Desktop::place_window(const WindowState &state, bool activated, const WindowState *resized,
                           const WindowState *dragged) {
    const WindowId id = state.id;
    const auto output = windows_.window_output(id);
    const auto workspace = output ? windows_.state().output(*output)->shown : std::nullopt;
    const auto shown = presented_.find(id);
    if (workspace && opening_.contains(*workspace) && !windows_.background_window(id) &&
        (shown == presented_.end() || shown->second.workspace == *workspace)) {
        // Preserve the entire old placement (including clipping and stacking),
        // but move activation with the seat. Windows migrated here during
        // unplug must first leave their old output's scene.
        scene_.set_window_activated(id, activated);
        return;
    }
    const auto view = windows_.view(id);
    // An initialized toplevel can still be drawing its first buffer while
    // another map changes the layout. Keep its predicted configure tiled.
    const auto preview =
        state.initialized && !state.mapped ? windows_.initial_tile_geometry(id) : std::nullopt;
    auto geometry = preview.value_or(view.geometry);
    // On its first transition out of tiling the client may have no saved
    // ordinary size. Keep it in place while asking it for that size.
    const bool choose_floating_size = view.visible && !view.tile_layout && !valid_size(geometry);
    if (choose_floating_size) {
        if (shown != presented_.end()) {
            geometry = shown->second.geometry;
        } else {
            // A fullscreen shortcut or tiling toggle can arrive before
            // the first tile placement has been presented.
            const auto content = scene_.window_content_geometry(id);
            geometry.x = motion_delta(static_cast<double>(geometry.x) - content.width / 2);
            geometry.y = motion_delta(static_cast<double>(geometry.y) - content.height / 2);
            geometry.width = content.width;
            geometry.height = content.height;
        }
    }
    if (resized && view.visible &&
        (resized == &state ||
         (view.tile_layout && state.home_workspace == resized->home_workspace)) &&
        (shown == presented_.end() || !same_size(geometry, shown->second.geometry))) {
        fitting_.insert(id);
    }
    if (fitting_.contains(id)) {
        // The current buffer can match again before a superseded resize
        // finishes. Keep fitting through the new tile-size configure.
        const bool changing_tile_size =
            view.tile_layout &&
            ((shown != presented_.end() && !same_size(shown->second.geometry, geometry)) ||
             scene_.window_size_pending(id));
        if (view.maximized || view.fullscreen ||
            (!changing_tile_size &&
             same_size(geometry, from_scene(scene_.window_content_geometry(id))))) {
            fitting_.erase(id);
        }
    }
    const bool fitted = view.visible && fitting_.contains(id);
    scene_.place_window(
        id,
        {
            .geometry = to_scene(geometry),
            .output = output ? to_scene(windows_.output_bounds(*output).value_or(WindowRect{}))
                             : seaside_scene_rect{},
            .clip = to_scene(view.clip),
            .stacking = view.stacking,
            .border_width = view.border_width,
            .visible = view.visible,
            .activated = activated,
            .maximized = view.maximized,
            .fullscreen = view.fullscreen,
            .stretch_fullscreen = fullscreen_aspect_ == FullscreenAspect::stretch,
            .tiled = view.tile_layout || preview.has_value(),
            .resize = resized == &state,
            .resizing = dragged == &state,
            .fit_resize_buffer = fitted,
            .unconstrained_restore = choose_floating_size,
            .interactive_resize =
                dragged && (dragged == &state || (fitted && view.tile_layout &&
                                                  state.home_workspace == dragged->home_workspace)),
            .unclipped_move = view.unclipped_move,
            // The pointer moves or resizes windows without animation.
            .instant = drag_ && drag_->started,
        });
    if (view.visible) {
        presented_[id] = {geometry, *workspace};
    } else {
        presented_.erase(id);
        fitting_.erase(id);
    }
}

void Desktop::update_keyboard_focus(wlr_surface *layer_focus, WindowId focused) noexcept {
    auto *surface = layer_focus ? layer_focus : scene_.window_surface(focused);
    keyboard_window_ = surface && !layer_focus ? std::optional{focused} : std::nullopt;
    windows_.record_seat_focus(keyboard_window_);
    if (input_) {
        scene_.dismiss_unfocused_grabs(surface);
        input_->set_focus(surface);
    }
}

bool Desktop::stage_opening(WindowId id) {
    const auto workspace = windows_.state().window(id)->home_workspace;
    const auto geometry = windows_.view(id).geometry;
    const auto serial = scene_.configure_tiled_window(id, to_scene(geometry));
    const auto pending = opening_.find(workspace);
    const bool was_waiting = pending != opening_.end() && pending->second.id == id;
    const bool ready = same_size(geometry, from_scene(scene_.window_content_geometry(id))) &&
                       (!was_waiting || !scene_.window_size_pending(id));
    bool has_previous_tile = false;
    for (const auto candidate : windows_.state().workspace(workspace)->windows) {
        const auto tile = windows_.view(candidate);
        if (!tile.visible || !tile.tile_layout || !valid_size(tile.geometry)) {
            continue;
        }
        if (!ready && candidate != id) {
            scene_.configure_tiled_window(candidate, to_scene(tile.geometry));
        }
        if (const auto shown = presented_.find(candidate); shown != presented_.end()) {
            has_previous_tile = true;
            if (same_size(shown->second.geometry, tile.geometry)) {
                continue;
            }
            // A neighbor may redraw either before or after publication. Fit
            // its buffer to whichever layout is currently on screen.
            if (!ready) {
                scene_.set_fit_resize_buffer(candidate, true);
            }
        }
        fitting_.insert(candidate);
    }
    // Only the latest newcomer can hold this workspace. Other mapped tiles
    // already have usable buffers, including a superseded slow newcomer.
    if (!has_previous_tile || ready) {
        finish_opening(workspace);
        return false;
    }
    auto [record, inserted] = opening_.try_emplace(workspace, *this, workspace);
    auto &target = record->second;
    if (inserted) {
        target.deadline =
            wl_event_loop_add_timer(scene_.event_loop(), on_opening_deadline, &target);
        if (!target.deadline ||
            wl_event_source_timer_update(target.deadline, opening_timeout_ms) < 0) {
            opening_.erase(record);
            return false;
        }
    }
    // Superseding the target on this workspace does not extend its deadline.
    target.id = id;
    target.geometry = geometry;
    target.serial = serial;
    return true;
}

bool Desktop::finish_opening(WorkspaceId workspace) {
    return opening_.erase(workspace) != 0;
}

int Desktop::on_opening_deadline(void *self) noexcept {
    auto &target = *static_cast<OpeningWindow *>(self);
    auto &desktop = target.desktop;
    try {
        desktop.finish_opening(target.workspace);
        desktop.project();
    } catch (...) {
        desktop.fail();
    }
    return 0;
}

bool Desktop::update_size_limits(WindowId id) {
    const auto limits = scene_.window_size_limits(id);
    return windows_.set_size_limits(id, limits.min_width, limits.min_height, limits.max_width,
                                    limits.max_height);
}

bool Desktop::discard_drag() {
    const auto drag = std::exchange(drag_, std::nullopt);
    if (!drag || !drag->started) {
        return false;
    }
    if (!drag->resize) {
        windows_.cancel_move(drag->window);
    }
    return true;
}

void Desktop::cancel_drag() noexcept try {
    const auto id = drag_ ? drag_->window : 0;
    if (discard_drag()) {
        project_window(id);
    }
} catch (...) {
    fail();
}

std::uint64_t Desktop::on_window(void *self, const seaside_scene_window_event *event) noexcept {
    auto &desktop = *static_cast<Desktop *>(self);
    try {
        return desktop.window_event(*event);
    } catch (...) {
        desktop.fail();
        return 0;
    }
}

void Desktop::publish_metadata(WindowId id) {
    scene_.publish_window_text(id);
    if (metadata_) {
        metadata_(id);
    }
}

std::uint64_t Desktop::window_event(const seaside_scene_window_event &event) {
    const auto parent = event.parent ? std::optional{event.parent} : std::nullopt;
    const auto launch = workspace_client(event.client);
    const auto *entry = windows_.state().window(event.id);
    const bool hidden = launch && windows_.background_window(event.id);
    const bool quiet = launch && (hidden || !entry || !entry->mapped);
    const auto publish_background = [this] {
        if (projected_) {
            projected_();
        }
    };
    switch (event.kind) {
    case SEASIDE_WINDOW_CREATED: {
        const auto id = windows_.create_window(parent, launch);
        if (!id) {
            return 0;
        }
        if (projected_) {
            projected_();
        }
        return *id;
    }
    case SEASIDE_WINDOW_INITIAL_COMMIT:
        update_size_limits(event.id);
        windows_.initialize_window(event.id);
        if (const auto geometry = windows_.initial_tile_geometry(event.id)) {
            scene_.configure_tiled_window(event.id, to_scene(*geometry));
        } else if (hidden) {
            place_window(*entry, false);
        } else if (!launch && opening_.empty()) {
            project();
        }
        return 0;
    case SEASIDE_WINDOW_MAPPED: {
        if (launch && !hidden) {
            finish_workspace_launch(event.client,
                                    std::unexpected(WorkspaceLaunchError::workspace_visible));
            wl_client_post_implementation_error(event.client, "Background workspace is visible");
            return 0;
        }
        update_size_limits(event.id);
        const bool mapped =
            windows_.map_window(event.id, from_scene(event.geometry), event.ordinary_commit);
        if (hidden) {
            place_hidden_workspace(entry->home_workspace);
            publish_background();
            return mapped ? event.id : 0;
        }
        const auto view = windows_.view(event.id);
        if (view.visible && view.tile_layout && valid_size(view.geometry)) {
            if (!stage_opening(event.id)) {
                project();
            }
            return 0;
        }
        break;
    }
    case SEASIDE_WINDOW_POPUP_PRESENTING:
        return hidden ? event.id : 0;
    case SEASIDE_WINDOW_UNMAPPED:
    case SEASIDE_WINDOW_DESTROYED: {
        const auto *window = windows_.state().window(event.id);
        if (!window) {
            return 0;
        }
        const auto workspace = window->home_workspace;
        if (drag_ && drag_->window == event.id) {
            discard_drag();
        }
        presented_.erase(event.id);
        fitting_.erase(event.id);
        metadata_limiter_.forget(event.id);
        if (event.kind == SEASIDE_WINDOW_DESTROYED) {
            windows_.destroy_window(event.id);
        } else {
            windows_.unmap_window(event.id);
        }
        if (quiet) {
            if (hidden) {
                place_hidden_workspace(workspace);
            }
            publish_background();
            return 0;
        }
        if (const auto pending = opening_.find(workspace); pending != opening_.end()) {
            if (pending->second.id == event.id) {
                finish_opening(workspace);
            } else {
                stage_opening(pending->second.id);
            }
        }
        project();
        return 0;
    }
    case SEASIDE_WINDOW_COMMITTED: {
        const bool limits_changed = update_size_limits(event.id);
        if (quiet) {
            if (event.ordinary_commit) {
                windows_.commit_geometry(event.id, from_scene(event.geometry));
            }
            if (hidden && limits_changed) {
                place_hidden_workspace(entry->home_workspace);
            }
            return 0;
        }
        const auto current = windows_.view(event.id);
        const auto shown = presented_.find(event.id);
        const bool matches_placement =
            shown != presented_.end() &&
            same_size(shown->second.geometry, from_scene(event.geometry));
        // A tile can return to its original size before the client draws an
        // intervening configure. Fit that late buffer for as long as it is shown.
        if (shown != presented_.end() && current.tile_layout && !matches_placement &&
            scene_.window_size_pending(event.id) && fitting_.insert(event.id).second) {
            scene_.set_fit_resize_buffer(event.id, true);
        }
        if (const auto pending = opening_.find(entry->home_workspace);
            pending != opening_.end() && !limits_changed && current.tile_layout) {
            const auto &target = pending->second;
            if (target.id == event.id && includes_serial(event.serial, target.serial) &&
                same_size(from_scene(event.geometry), target.geometry)) {
                finish_opening(entry->home_workspace);
                project();
            } else if (input_ && fitting_.contains(event.id)) {
                input_->refresh_pointer();
            }
            return 0;
        }
        const bool was_fitting = fitting_.contains(event.id);
        if (was_fitting && matches_placement &&
            (!current.tile_layout || !scene_.window_size_pending(event.id))) {
            fitting_.erase(event.id);
            scene_.set_fit_resize_buffer(event.id, false);
        }
        if (!event.ordinary_commit || current.tile_layout || current.maximized ||
            current.fullscreen ||
            (drag_ && drag_->window == event.id && drag_->resize && drag_->started) ||
            (current.tiled && drag_ && drag_->started && !drag_->resize &&
             drag_->window == event.id) ||
            (current.geometry.width == event.geometry.width &&
             current.geometry.height == event.geometry.height)) {
            if (limits_changed) {
                project_window(event.id);
            } else if (input_ && (current.fullscreen || was_fitting)) {
                input_->refresh_pointer_after_commit(scene_.window_surface(event.id));
            }
            return 0;
        }
        windows_.commit_geometry(event.id, from_scene(event.geometry));
        break;
    }
    case SEASIDE_WINDOW_PARENT_CHANGED: {
        if (!entry || (quiet && parent && !windows_.background_window(*parent))) {
            return 0;
        }
        if (drag_ && drag_->window == event.id) {
            discard_drag();
        }
        const auto previous = entry->home_workspace;
        windows_.set_parent(event.id, parent, quiet);
        if (hidden && entry->home_workspace != previous) {
            place_hidden_workspace(previous);
        }
        break;
    }
    case SEASIDE_WINDOW_MAXIMIZE_REQUESTED:
        if (drag_ && drag_->window == event.id) {
            discard_drag();
        }
        windows_.set_maximized(event.id, event.enabled, quiet);
        break;
    case SEASIDE_WINDOW_ATTENTION_REQUESTED:
        if (const auto *window = windows_.state().window(event.id);
            !launch && window && window->mapped && keyboard_window_ != event.id) {
            windows_.request_attention(event.id);
            if (attention_) {
                attention_(event.id, window->home_workspace);
            }
        }
        return 0;
    case SEASIDE_WINDOW_METADATA_CHANGED:
        if (entry && entry->mapped) {
            metadata_limiter_.changed(scene_.event_loop(), event.id);
        }
        return 0;
    case SEASIDE_WINDOW_FULLSCREEN_REQUESTED:
        if (drag_ && drag_->window == event.id) {
            discard_drag();
        }
        windows_.set_fullscreen(event.id, event.enabled, quiet);
        break;
    case SEASIDE_WINDOW_MOVE_REQUESTED:
    case SEASIDE_WINDOW_RESIZE_REQUESTED:
        if (!begin_client_drag(event)) {
            return 0;
        }
        break;
    }
    if (quiet) {
        if (hidden) {
            place_hidden_workspace(entry->home_workspace);
            if (!entry->mapped) {
                place_window(*entry, false);
            }
        }
        publish_background();
    } else {
        project_window(event.id, event.kind == SEASIDE_WINDOW_RESIZE_REQUESTED);
    }
    return 0;
}

bool Desktop::begin_client_drag(const seaside_scene_window_event &event) {
    if (locked_ || !input_ || drag_ || !pointer_ || keyboard_window_ != event.id) {
        return false;
    }
    const auto view = windows_.view(event.id);
    const bool resize = event.kind == SEASIDE_WINDOW_RESIZE_REQUESTED;
    if (!view.visible || view.tiled || view.maximized || view.fullscreen ||
        (resize && !event.resize_edges)) {
        return false;
    }
    const auto button = input_->begin_client_gesture(event.seat_client,
                                                     scene_.window_surface(event.id), event.serial);
    if (!button) {
        return false;
    }
    drag_ = Drag{.window = event.id,
                 .button = button,
                 .resize = resize,
                 .x = pointer_->x,
                 .y = pointer_->y,
                 .started = resize,
                 .client = true,
                 .resize_edges_locked = resize,
                 .resize_edges = event.resize_edges,
                 .initial_geometry = view.geometry};
    return true;
}

ResizeResult Desktop::resize(WindowId id, Direction direction, int distance) {
    if (distance <= 0) {
        return ResizeResult::invalid;
    }
    if (windows_.view(id).tile_layout) {
        return windows_.resize_window(id, direction, distance) ? ResizeResult::changed
                                                               : ResizeResult::invalid;
    }
    switch (direction) {
    case Direction::left:
        return windows_.resize_window_by(id, -distance, 0);
    case Direction::right:
        return windows_.resize_window_by(id, distance, 0);
    case Direction::up:
        return windows_.resize_window_by(id, 0, -distance);
    case Direction::down:
        return windows_.resize_window_by(id, 0, distance);
    case Direction::none:
        return ResizeResult::invalid;
    }
    return ResizeResult::invalid;
}

bool Desktop::action(const Action &action, std::uint8_t modifiers) noexcept {
    if (action.kind == ActionKind::night_light || action.kind == ActionKind::adaptive_sync ||
        action.kind == ActionKind::exit || action.kind == ActionKind::exec) {
        return false;
    }
    (void)dispatch(action, modifiers);
    return true;
}

std::expected<bool, DesktopActionError> Desktop::dispatch(const Action &action,
                                                          std::uint8_t modifiers,
                                                          std::optional<WindowId> target) noexcept
    try {
    using Error = DesktopActionError;
    if (locked_) {
        return std::unexpected(Error::locked);
    }
    const auto focused = windows_.focused_window();
    const auto focused_output = windows_.focused_output();
    const auto id = target.value_or(keyboard_window_.value_or(0));
    const auto before = windows_.view(id);
    const auto current_workspace = windows_.focused_workspace();
    const auto *entry = windows_.state().window(id);
    auto require_window = [&]() -> std::expected<void, Error> {
        if (!entry) {
            return std::unexpected(target ? Error::not_found : Error::no_target);
        }
        if (!entry->mapped) {
            return std::unexpected(Error::invalid_state);
        }
        return {};
    };
    const bool had_drag = drag_.has_value();
    WindowId resized = 0;
    bool changed = false;
    if (action.kind != ActionKind::cycle_focus_mru &&
        action.kind != ActionKind::toggle_window_always_on_top) {
        finish_focus_cycle();
    }
    switch (action.kind) {
    case ActionKind::focus:
        if (!windows_.focus_direction(action.direction)) {
            return std::unexpected(Error::no_target);
        }
        changed = focused != windows_.focused_window();
        break;
    case ActionKind::cycle_focus_mru:
        if (!windows_.cycle_focus(modifiers != 0)) {
            return std::unexpected(Error::no_target);
        }
        cycle_modifiers_ = modifiers;
        if (input_ && modifiers) {
            input_->set_focus_cycle(true);
        }
        discard_drag();
        changed = true;
        break;
    case ActionKind::workspace: {
        if (action.argument <= 0 || action.argument > workspace_count) {
            return std::unexpected(Error::invalid_state);
        }
        if (!current_workspace) {
            return std::unexpected(Error::no_target);
        }
        // The number counts on the focused monitor unless the action names one.
        const auto destination = workspace_on(action.text.empty() ? *windows_.focused_output()
                                                                  : std::string_view(action.text),
                                              static_cast<WorkspaceId>(action.argument));
        if (!destination) {
            return std::unexpected(Error::not_found);
        }
        if (current_workspace == destination) {
            return false;
        }
        discard_drag();
        changed = windows_.select_workspace(*destination);
        break;
    }
    case ActionKind::focus_monitor: {
        const auto output = monitor_target(action);
        if (!output) {
            return std::unexpected(action.text.empty() ? Error::no_target : Error::not_found);
        }
        if (windows_.focused_output() == output) {
            return false;
        }
        discard_drag();
        changed = windows_.focus_output(*output);
        break;
    }
    case ActionKind::toggle_scratchpad:
        if (!windows_.focused_output()) {
            return std::unexpected(Error::no_target);
        }
        discard_drag();
        changed = windows_.toggle_scratchpad();
        break;
    case ActionKind::toggle_window_always_on_top:
        if (const auto valid = require_window(); !valid) {
            return std::unexpected(valid.error());
        }
        changed = windows_.toggle_always_on_top(id);
        break;
    case ActionKind::night_light:
    case ActionKind::adaptive_sync:
    case ActionKind::media_play_pause:
    case ActionKind::media_previous:
    case ActionKind::media_next:
    case ActionKind::exit:
    case ActionKind::exec:
        return std::unexpected(Error::invalid_state);
    default: {
        if (const auto valid = require_window(); !valid) {
            return std::unexpected(valid.error());
        }
        if (action.kind == ActionKind::close_window) {
            if (!scene_.close_window(id)) {
                return std::unexpected(Error::invalid_state);
            }
            return false;
        }
        const bool restore_drag = discard_drag();
        // Only a started move/resize has placed a preview or sent a resizing configure.
        // Projecting an armed drag's cancellation would publish unrelated pending openings.
        const auto reject = [&] {
            if (restore_drag) {
                project();
            }
            return std::unexpected(Error::invalid_state);
        };
        switch (action.kind) {
        case ActionKind::move_to_workspace: {
            if (action.argument <= 0 || action.argument > workspace_count) {
                return reject();
            }
            // The number counts on the window's own monitor unless the action names one.
            const auto output = action.text.empty() ? windows_.window_output(id)
                                                    : std::optional<std::string_view>(action.text);
            const auto found =
                output ? workspace_on(*output, static_cast<WorkspaceId>(action.argument))
                       : std::nullopt;
            if (!found) {
                if (restore_drag) {
                    project();
                }
                return std::unexpected(output ? Error::not_found : Error::invalid_state);
            }
            const auto destination = *found;
            const bool would_change = entry->home_workspace != destination || id != focused ||
                                      current_workspace != destination;
            if (!windows_.move_to_workspace(id, destination)) {
                return reject();
            }
            changed = would_change;
            break;
        }
        case ActionKind::move_to_monitor: {
            const auto output = monitor_target(action);
            if (!output) {
                if (restore_drag) {
                    project();
                }
                return std::unexpected(action.text.empty() ? Error::no_target : Error::not_found);
            }
            if (windows_.window_output(id) == output &&
                entry->home_workspace != scratchpad_workspace) {
                if (restore_drag) {
                    project_window(id);
                }
                return false;
            }
            if (!windows_.move_to_output(id, *output)) {
                return reject();
            }
            changed = true;
            break;
        }
        case ActionKind::move_to_scratchpad:
            if (entry->home_workspace == scratchpad_workspace) {
                if (restore_drag) {
                    project_window(id);
                }
                return false;
            }
            changed = windows_.move_to_scratchpad(id);
            break;
        case ActionKind::toggle_window_pin:
            changed = windows_.toggle_pin(id);
            break;
        case ActionKind::toggle_window_tiling:
            changed = windows_.toggle_tiling(id);
            break;
        case ActionKind::toggle_window_maximize:
            changed = windows_.set_maximized(id, !before.maximized);
            break;
        case ActionKind::toggle_window_fullscreen:
            changed = windows_.set_fullscreen(id, !before.fullscreen);
            break;
        case ActionKind::move_window:
            if (!windows_.move_window(id, action.direction)) {
                return reject();
            }
            changed = before.tile_layout || windows_.view(id).geometry != before.geometry;
            break;
        case ActionKind::resize_window: {
            const auto result = resize(id, action.direction, static_cast<int>(action.argument));
            if (result == ResizeResult::invalid) {
                return reject();
            }
            changed = result == ResizeResult::changed;
            if (!changed && !restore_drag) {
                return false;
            }
            resized = changed ? id : 0;
            break;
        }
        case ActionKind::swap_window:
            changed = windows_.swap_window(id, action.direction);
            break;
        default:
            break;
        }
        if (!changed && action.kind != ActionKind::move_to_workspace &&
            action.kind != ActionKind::move_window && action.kind != ActionKind::resize_window) {
            return reject();
        }
        break;
    }
    }
    const bool focus_changed = focused != windows_.focused_window() ||
                               focused_output != windows_.focused_output() ||
                               current_workspace != windows_.focused_workspace() ||
                               (action.kind == ActionKind::cycle_focus_mru && changed);
    if (focus_changed) {
        scene_.select_layer(nullptr);
    }
    if (!had_drag && opening_.empty() &&
        (action.kind == ActionKind::focus || action.kind == ActionKind::cycle_focus_mru)) {
        project_focus(focused);
    } else {
        const auto subject = focus_changed && !resized ? windows_.focused_window().value_or(0) : id;
        project_window(subject, resized != 0, resized && !had_drag && !focus_changed);
    }
    return changed;
} catch (...) {
    fail();
    return std::unexpected(DesktopActionError::invalid_state);
}

std::expected<bool, DesktopActionError> Desktop::focus_window(WindowId id) noexcept try {
    if (locked_) {
        return std::unexpected(DesktopActionError::locked);
    }
    const auto *window = windows_.state().window(id);
    if (!window) {
        return std::unexpected(DesktopActionError::not_found);
    }
    if (!window->mapped) {
        return std::unexpected(DesktopActionError::invalid_state);
    }
    const auto focus = [this] {
        return std::tuple{windows_.focused_window(), windows_.focused_output(),
                          windows_.focused_workspace(), keyboard_window_};
    };
    const auto previous = focus();
    finish_focus_cycle();
    const bool restore_drag = discard_drag();
    if (!windows_.focus_window(id)) {
        if (restore_drag) {
            project();
        }
        return std::unexpected(DesktopActionError::invalid_state);
    }
    scene_.select_layer(nullptr);
    project_window(id);
    return focus() != previous;
} catch (...) {
    fail();
    return std::unexpected(DesktopActionError::invalid_state);
}

std::expected<bool, DesktopActionError> Desktop::set_window_maximized(WindowId id,
                                                                      bool on) noexcept {
    const auto *window = windows_.state().window(id);
    if (!locked_ && window && window->mapped && windows_.window_flags(id).maximized == on) {
        return false;
    }
    Action action{};
    action.kind = ActionKind::toggle_window_maximize;
    return dispatch(action, 0, id);
}

std::expected<bool, DesktopActionError> Desktop::set_window_fullscreen(WindowId id,
                                                                       bool on) noexcept {
    const auto *window = windows_.state().window(id);
    if (!locked_ && window && window->mapped && windows_.window_flags(id).fullscreen == on) {
        return false;
    }
    Action action{};
    action.kind = ActionKind::toggle_window_fullscreen;
    return dispatch(action, 0, id);
}

std::expected<bool, DesktopActionError>
Desktop::move_background_window(WindowId id, WorkspaceId workspace) noexcept try {
    if (locked_) {
        return std::unexpected(DesktopActionError::locked);
    }
    const auto *window = windows_.state().window(id);
    if (!window) {
        return std::unexpected(DesktopActionError::not_found);
    }
    const auto previous = window->home_workspace;
    if (!windows_.move_background_window(id, workspace)) {
        return std::unexpected(DesktopActionError::invalid_state);
    }
    if (previous == workspace) {
        return false;
    }
    place_hidden_workspace(previous);
    place_hidden_workspace(workspace);
    if (projected_) {
        projected_();
    }
    return true;
} catch (...) {
    fail();
    return std::unexpected(DesktopActionError::invalid_state);
}

void Desktop::set_locked(bool locked) noexcept try {
    if (locked) {
        cancel_drag();
        finish_focus_cycle();
    }
    locked_ = locked;
    // Menus close on both changes. An app can open one while it is hidden, and
    // it would then stay open without the grab that closes it.
    scene_.dismiss_unfocused_grabs(nullptr);
    if (!locked) {
        refresh_layer_focus();
        if (input_) {
            // A fullscreen game gets its locked pointer back.
            input_->set_focus_cycle(false, true);
        }
    }
} catch (...) {
    failed_ = true;
}

void Desktop::modifiers_changed(std::uint8_t modifiers) noexcept {
    if ((modifiers & cycle_modifiers_) != cycle_modifiers_) {
        finish_focus_cycle(true);
    }
}

void Desktop::finish_focus_cycle(bool committed) noexcept try {
    const bool was_held = std::exchange(cycle_modifiers_, 0) != 0;
    const bool selected = windows_.focus_cycle_active();
    windows_.finish_focus_cycle();
    if (input_ && was_held) {
        input_->set_focus_cycle(false, committed && selected);
    }
} catch (...) {
    fail();
}

bool Desktop::button(WindowId id, std::uint32_t button, bool pressed, std::uint8_t modifiers,
                     double x, double y) noexcept try {
    if (std::isfinite(x) && std::isfinite(y)) {
        pointer_ = PointerPosition{x, y};
    }
    if (locked_) {
        return false;
    }
    if (!pressed) {
        if (drag_ && drag_->button == button) {
            if (const auto last = std::exchange(drag_->pending, std::nullopt)) {
                apply_drag_motion(last->x, last->y);
            }
        }
        if (drag_ && drag_->button == button) {
            const auto drag = *drag_;
            drag_.reset();
            if (drag.started && !drag.resize) {
                windows_.finish_move(drag.window, x, y);
            }
            if (drag.started) {
                project_window(drag.window);
            }
        }
        return false;
    }
    if (drag_) {
        return false;
    }
    const auto previous = windows_.focused_window();
    if (id) {
        scene_.select_layer(nullptr);
        windows_.click(id);
    } else {
        seaside_scene_target target{};
        if (scene_.window_at(x, y, target)) {
            scene_.select_layer(target.surface);
        } else {
            scene_.select_layer(nullptr);
        }
        windows_.focus_output_at(x, y);
    }
    if (id && (button == BTN_LEFT || button == BTN_RIGHT) && std::isfinite(x) && std::isfinite(y)) {
        const auto chord =
            button == BTN_LEFT ? ChordKind::mouse_left_drag : ChordKind::mouse_right_drag;
        const auto binding = bindings_.find({modifiers, chord, 0});
        const auto view = windows_.view(id);
        if (binding != bindings_.end() && view.visible && !view.maximized && !view.fullscreen) {
            const bool resize = binding->second.kind == ActionKind::resize_window;
            if (!resize || valid_size(view.geometry)) {
                std::uint32_t available = 0;
                for (const auto &[direction, edge] : resize_edges) {
                    if (!view.tile_layout || windows_.has_tile_resize_edge(id, direction)) {
                        available |= edge;
                    }
                }
                const auto edges = resize ? resize_edges_at(view.geometry, x, y) : 0U;
                drag_ = Drag{.window = id,
                             .button = button,
                             .resize = resize,
                             .x = x,
                             .y = y,
                             .tiled = view.tile_layout,
                             .resize_edges_locked = edges != 0,
                             .available_resize_edges = available,
                             .resize_edges = edges & available,
                             .initial_geometry = view.geometry};
            }
        }
    }
    if (id) {
        project_focus(previous);
    } else {
        project();
    }
    return drag_.has_value();
} catch (...) {
    fail();
    return false;
}

std::pair<int, int> Desktop::Drag::delta(double target_x, double target_y) const noexcept {
    const bool horizontal =
        !resize_edges || (resize_edges & (SEASIDE_RESIZE_LEFT | SEASIDE_RESIZE_RIGHT));
    const bool vertical =
        !resize_edges || (resize_edges & (SEASIDE_RESIZE_TOP | SEASIDE_RESIZE_BOTTOM));
    return {horizontal ? motion_delta(target_x - x) : 0, vertical ? motion_delta(target_y - y) : 0};
}

void Desktop::motion(double x, double y) noexcept try {
    if (!std::isfinite(x) || !std::isfinite(y)) {
        return;
    }
    if (pointer_) {
        pointer_ = PointerPosition{x, y};
    }
    if (!drag_) {
        return;
    }
    if (drag_->resize) {
        if (!drag_->resize_edges_locked) {
            const auto [dx, dy] = drag_->delta(x, y);
            drag_->resize_edges = resize_edges_toward(dx, dy, drag_->available_resize_edges);
            drag_->resize_edges_locked = drag_->resize_edges != 0;
        }
        if (!drag_->resize_edges) {
            return;
        }
    }
    if (frame_paced_resize_ && drag_->resize) {
        if (auto *output = window_output_handle(drag_->window)) {
            if (drag_->pending) {
                // The pointer can return to the applied target before this frame.
                drag_->pending = PointerPosition{x, y};
            } else if (drag_->delta(x, y) != drag_->applied_edge_delta) {
                drag_->pending = PointerPosition{x, y};
                scene_.schedule_frame(output);
            }
            return;
        }
    }
    apply_drag_motion(x, y, frame_paced_resize_);
} catch (...) {
    fail();
}

void Desktop::before_output_frame(void *self, wlr_output *output) noexcept {
    auto &desktop = *static_cast<Desktop *>(self);
    try {
        if (!desktop.drag_) {
            return;
        }
        if (desktop.drag_->pending &&
            desktop.window_output_handle(desktop.drag_->window) == output) {
            const auto latest = *std::exchange(desktop.drag_->pending, std::nullopt);
            desktop.apply_drag_motion(latest.x, latest.y);
        } else if (std::exchange(desktop.drag_->move_pending, false)) {
            // The first output to frame projects the move for every output.
            desktop.project_window(desktop.drag_->window, false,
                                   !desktop.windows_.focus_cycle_active());
        }
    } catch (...) {
        desktop.fail();
    }
}

void Desktop::apply_drag_motion(double x, double y, bool paced_move) {
    const auto [dx, dy] = drag_->delta(x, y);
    const WindowId id = drag_->window;
    if (drag_->resize) {
        const auto edges = drag_->resize_edges;
        if (!edges) {
            return;
        }
        const auto horizontal = edges & SEASIDE_RESIZE_LEFT    ? Direction::left
                                : edges & SEASIDE_RESIZE_RIGHT ? Direction::right
                                                               : Direction::none;
        const auto vertical = edges & SEASIDE_RESIZE_TOP      ? Direction::up
                              : edges & SEASIDE_RESIZE_BOTTOM ? Direction::down
                                                              : Direction::none;
        drag_->applied_edge_delta = {dx, dy};
        const bool changed =
            drag_->tiled ? windows_.resize_tile_edges(id, drag_->initial_geometry, horizontal, dx,
                                                      vertical, dy)
                         : windows_.resize_floating(
                               id, drag_->initial_geometry,
                               horizontal != Direction::none ? std::optional{dx} : std::nullopt,
                               vertical != Direction::none ? std::optional{dy} : std::nullopt,
                               horizontal == Direction::left, vertical == Direction::up);
        if (changed) {
            drag_->started = true;
            project_window(id, true, true);
        }
        return;
    }
    if (!dx && !dy) {
        return;
    }
    drag_->x += dx;
    drag_->y += dy;
    const bool continuing = drag_->started && !windows_.focus_cycle_active();
    if (!drag_->started) {
        if (!windows_.begin_move(id)) {
            discard_drag();
            return;
        }
        drag_->started = true;
    }
    if (windows_.move_window_by(id, dx, dy)) {
        // Detachment reflows the layout and starting an edge preview changes its layer.
        // Between that placement and drop/cancel, only this subtree follows the pointer.
        // The model takes every report, so clamping and the drop point are unchanged;
        // the scene and the published state follow once per output frame.
        // With no enabled output to frame it, project at once.
        if (paced_move && continuing && schedule_window_frames(id)) {
            drag_->move_pending = true;
        } else {
            drag_->move_pending = false;
            project_window(id, false, continuing);
        }
    }
}

} // namespace seaside
