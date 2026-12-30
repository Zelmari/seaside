#include "window_manager.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <tuple>
#include <utility>

namespace seaside {
namespace {

enum class StackLayer : std::uint64_t {
    inactive_fullscreen,
    lowered_float,
    normal,
    raised_float,
    focused,
    fullscreen,
    drag,
    always_on_top,
};

std::uint64_t stack_order(StackLayer layer, std::uint64_t sequence) noexcept {
    constexpr auto shift = 61;
    return (static_cast<std::uint64_t>(layer) << shift) |
           (sequence & ((std::uint64_t{1} << shift) - 1));
}

int coordinate(std::int64_t value) noexcept {
    return static_cast<int>(std::clamp<std::int64_t>(value, std::numeric_limits<int>::min(),
                                                     std::numeric_limits<int>::max()));
}

std::int64_t distance_of(std::int64_t value) noexcept {
    return value < 0 ? -value : value;
}

bool valid_area(WindowRect bounds, WindowRect usable) noexcept {
    return bounds.width > 0 && bounds.height > 0 && usable.width > 0 && usable.height > 0 &&
           usable.x >= bounds.x && usable.y >= bounds.y &&
           std::int64_t{usable.x} + usable.width <= std::int64_t{bounds.x} + bounds.width &&
           std::int64_t{usable.y} + usable.height <= std::int64_t{bounds.y} + bounds.height;
}

LayoutSettings layout_settings(const Config &config) noexcept {
    return {.kind = config.window.layout,
            .insertion = config.dwindle.insertion,
            .split_ratio = config.dwindle.split_ratio,
            .default_column_width = config.scrolling.default_column_width,
            .outer_gap = config.window.gaps_outer,
            .inner_gap = config.window.gaps_inner,
            .border_width = config.window.border_width};
}

bool contains(WindowRect rectangle, double x, double y) noexcept {
    return x >= rectangle.x && y >= rectangle.y &&
           x < static_cast<double>(rectangle.x) + rectangle.width &&
           y < static_cast<double>(rectangle.y) + rectangle.height;
}

bool intersects_horizontally(WindowRect rectangle, WindowRect area) noexcept {
    return std::int64_t{rectangle.x} + rectangle.width > area.x &&
           std::int64_t{area.x} + area.width > rectangle.x;
}

int fit_position(std::int64_t position, int extent, int available) noexcept {
    return static_cast<int>(std::clamp<std::int64_t>(position, 0, std::max(0, available - extent)));
}

int fit_edge_position(std::int64_t position, int extent, int available) noexcept {
    constexpr int minimum_visible = 32;
    const int reachable = std::min({extent, available, minimum_visible});
    return static_cast<int>(
        std::clamp<std::int64_t>(position, reachable - extent, available - reachable));
}

void promote_focus(std::vector<WindowId> &history, WindowId id) {
    const auto previous = std::ranges::find(history, id);
    if (previous == history.end()) {
        history.insert(history.begin(), id);
    } else {
        std::rotate(history.begin(), previous, previous + 1);
    }
}

} // namespace

WindowManager::WindowManager(bool tiling) : tiling_(tiling) {
    // Windows can open before the first monitor, which then takes these.
    if (!add_workspaces(0)) {
        throw std::bad_alloc{};
    }
    workspaces_.try_emplace(scratchpad_workspace);
}

bool WindowManager::add_workspaces(WorkspaceId slot) {
    for (WorkspaceId number = 1; number <= workspace_count; ++number) {
        const auto id = slot_workspace(slot, number);
        if (state_.workspace(id)) {
            continue;
        }
        if (!state_.add_workspace(id)) {
            return false;
        }
        workspaces_.try_emplace(id).first->second.layout.set_settings(layout_settings_);
    }
    return true;
}

WindowManager::WindowManager(const Config &config, bool track_keyboard_focus)
    : WindowManager(config.window.tiling) {
    track_keyboard_focus_ = track_keyboard_focus;
    allow_edge_drag_ = config.window.allow_edge_drag;
    float_fixed_size_ = config.window.float_fixed_size;
    layout_settings_ = layout_settings(config);
    for (auto &[id, workspace] : workspaces_) {
        workspace.layout.set_settings(layout_settings_);
    }
}

WorkspaceLayout &WindowManager::layout_for(WindowId id) {
    return workspaces_.at(state_.window(id)->home_workspace).layout;
}

void WindowManager::update_layout_area(WorkspaceId id) {
    // Keep the last usable geometry while disconnected so tree placement and
    // scrolling widths and offsets survive output loss.
    if (const auto output = workspace_output(id)) {
        workspaces_.at(id).layout.set_area(outputs_.find(*output)->second.usable);
    }
}

void WindowManager::update_layout_areas() {
    for (const auto &[id, workspace] : workspaces_) {
        update_layout_area(id);
    }
}

std::optional<WindowId> WindowManager::layout_focus(WorkspaceId id) const {
    const auto &workspace = workspaces_.at(id);
    if (focused_workspace() == id && focused_window_ &&
        workspace.layout.contains(*focused_window_)) {
        return focused_window_;
    }
    // The currently focused floating window does not select a Dwindle split.
    // Background workspaces and scrolling strips retain their local tile focus.
    if (focused_workspace() == id && focused_window_ && layout_settings_.kind == Layout::dwindle) {
        return {};
    }
    const auto previous = std::ranges::find_if(workspace.focus_history, [&](WindowId window) {
        return workspace.layout.contains(window);
    });
    return previous == workspace.focus_history.end() ? std::nullopt : std::optional{*previous};
}

void WindowManager::attach_tile(WindowId id) {
    const auto *entry = state_.window(id);
    const auto &window = windows_.at(id);
    if (!entry->mapped || !is_tiled(id, window) || (tile_move_ && tile_move_->tile.id == id)) {
        return;
    }
    auto &layout = layout_for(id);
    if (!layout.contains(id)) {
        const TiledWindow tile{id, entry->initial_mapping_seq, window.limits};
        const auto target = layout_focus(entry->home_workspace);
        layout.add(tile, target);
        if (tile_move_ && tile_move_->workspace == entry->home_workspace) {
            tile_move_->previous.add(tile, target);
        }
    }
}

void WindowManager::remove_tile(WindowId id) {
    if (tile_move_ && tile_move_->tile.id == id) {
        cancel_active_move();
    }
    const bool removed = layout_for(id).erase(id).has_value();
    if (tile_move_ && tile_move_->workspace == state_.window(id)->home_workspace) {
        tile_move_->previous.erase(id);
    }
    if (removed && focused_window_ && focused_window_ != id) {
        reveal(*focused_window_);
    }
}

void WindowManager::restore_after_removal(std::optional<WindowId> preferred,
                                          WorkspaceId workspace) {
    if (preferred && focused_workspace() == workspace && eligible(*preferred, workspace) &&
        view(*preferred).tile_layout) {
        set_focus(preferred);
    } else {
        restore_focus();
    }
}

void WindowManager::reveal(WindowId id, std::optional<Direction> direction) {
    if (layout_settings_.kind != Layout::scrolling) {
        return;
    }
    // A floating dialog also needs its tiled parent brought into view.
    const Window *window = &windows_.at(id);
    while (!window->maximized && !window->fullscreen) {
        if (!window->parent) {
            layout_for(id).reveal(id, direction);
            return;
        }
        id = *window->parent;
        window = &windows_.at(id);
    }
}

bool WindowManager::show_workspace(std::string_view output, WorkspaceId workspace) {
    if (!state_.show_workspace(output, workspace)) {
        return false;
    }
    if (output == scratchpad_output_) {
        scratchpad_output_.reset();
        scratchpad_restore_.reset();
    }
    workspaces_.at(workspace).last_shown = ++sequence_;
    update_layout_area(workspace);
    return true;
}

WorkspaceId WindowManager::numbered_focus() const noexcept {
    const auto workspace = focused_workspace();
    return workspace == scratchpad_workspace ? scratchpad_restore_.value_or(disconnected_workspace_)
                                             : workspace.value_or(disconnected_workspace_);
}

bool WindowManager::connected(std::string_view output) const noexcept {
    const auto found = outputs_.find(output);
    return found != outputs_.end() && found->second.connected;
}

WorkspaceId WindowManager::recent_workspace(WorkspaceId slot, WorkspaceId fallback) const noexcept {
    auto recent = slot_workspace(slot, fallback);
    for (WorkspaceId number = 1; number <= workspace_count; ++number) {
        const auto id = slot_workspace(slot, number);
        if (workspaces_.at(id).last_shown > workspaces_.at(recent).last_shown) {
            recent = id;
        }
    }
    return recent;
}

bool WindowManager::reconcile_outputs() {
    if (scratchpad_output_ && !connected(*scratchpad_output_)) {
        scratchpad_output_.reset();
        scratchpad_restore_.reset();
    }
    if (!primary_output_) {
        focused_output_.reset();
        restore_focus();
        return true;
    }
    const auto primary = outputs_.find(*primary_output_);
    // Windows of a monitor that is gone wait on the same number of the
    // primary, and go back when their monitor returns, unless moved meanwhile.
    std::vector<std::pair<WindowId, WorkspaceId>> moves;
    for (auto &[id, window] : windows_) {
        const auto home = state_.window(id)->home_workspace;
        if (window.parent || home == scratchpad_workspace) {
            continue;
        }
        const auto number = workspace_number(home);
        if (window.return_output) {
            if (const auto back = outputs_.find(*window.return_output);
                back != outputs_.end() && back->second.connected) {
                window.return_output.reset();
                if (workspace_owner(home) != back->first) {
                    moves.emplace_back(id, slot_workspace(back->second.slot, number));
                }
                continue;
            }
        }
        const auto owner = workspace_owner(home);
        if (owner && !connected(*owner)) {
            if (!window.return_output) {
                window.return_output = OutputId(*owner);
            }
            moves.emplace_back(id, slot_workspace(primary->second.slot, number));
        }
    }
    migrating_ = true;
    for (const auto &[id, destination] : moves) {
        if (!relocate_window(id, destination)) {
            migrating_ = false;
            return false;
        }
    }
    migrating_ = false;
    // A new monitor shows its own most recent workspace. A first one shows the
    // number that was active before every monitor went away.
    for (const auto &[name, output] : outputs_) {
        if (output.connected && !state_.output(name)->shown &&
            !show_workspace(
                name, recent_workspace(output.slot, workspace_number(disconnected_workspace_)))) {
            return false;
        }
    }
    for (auto &[id, window] : windows_) {
        if (state_.window(id)->mapped) {
            position_window(id, window);
        }
    }
    update_layout_areas();
    const auto kept = focused_window_;
    if (!focus_on_output(focused_output_ && connected(*focused_output_) ? *focused_output_
                                                                        : primary->first,
                         true)) {
        return false;
    }
    // The keyboard stays with a window that moved and can still be seen.
    if (kept && windows_.contains(*kept) && is_visible(*kept) &&
        std::ranges::contains(moves, transient_root(*kept),
                              &std::pair<WindowId, WorkspaceId>::first)) {
        set_focused_output(*window_output(*kept));
        set_focus(kept);
    }
    return true;
}

bool WindowManager::add_output(std::string_view id, WindowRect bounds, WindowRect usable,
                               bool primary) {
    if (!valid_area(bounds, usable) || id.empty() || state_.output_count() >= 2) {
        return false;
    }
    cancel_active_move();
    auto [position, inserted] = outputs_.try_emplace(OutputId{id});
    auto &[name, output] = *position;
    if (output.connected || (inserted && next_slot_ >= workspace_slot_limit) ||
        !state_.add_output(name)) {
        if (inserted) {
            outputs_.erase(position);
        }
        return false;
    }
    if (inserted) {
        // A monitor keeps its workspaces, and their windows, while unplugged.
        output.slot = next_slot_++;
        if (!add_workspaces(output.slot)) {
            return false;
        }
    }
    for (WorkspaceId number = 1; number <= workspace_count; ++number) {
        if (!state_.assign_workspace(slot_workspace(output.slot, number), name)) {
            return false;
        }
    }
    output.bounds = bounds;
    output.usable = usable;
    output.connected = true;
    if (!primary_output_ || primary) {
        primary_output_ = name;
    }
    return reconcile_outputs();
}

bool WindowManager::remove_output(std::string_view id) {
    auto position = outputs_.find(id);
    if (position == outputs_.end() || !position->second.connected) {
        return false;
    }
    const auto previous_workspace = numbered_focus();
    cancel_active_move();
    auto &[name, output] = *position;
    if (!state_.remove_output(name)) {
        return false;
    }
    output.connected = false;
    if (primary_output_ == name) {
        const auto remaining = std::ranges::find_if(
            outputs_, [](const auto &record) { return record.second.connected; });
        primary_output_ = remaining == outputs_.end()
                              ? std::nullopt
                              : std::optional(std::string_view(remaining->first));
    }
    if (focused_output_ == name) {
        focused_output_.reset();
    }
    if (!primary_output_) {
        disconnected_workspace_ = previous_workspace;
    }
    return reconcile_outputs();
}

bool WindowManager::update_output(std::string_view id, WindowRect bounds, WindowRect usable) {
    auto found = outputs_.find(id);
    if (found == outputs_.end() || !found->second.connected || !valid_area(bounds, usable)) {
        return false;
    }
    cancel_active_move();
    found->second.bounds = bounds;
    found->second.usable = usable;
    update_layout_areas();
    if (focused_window_) {
        if (is_visible(*focused_window_)) {
            reveal(*focused_window_);
        } else {
            restore_focus();
        }
    }
    return true;
}

std::optional<std::string_view> WindowManager::focused_output() const noexcept {
    return focused_output_;
}

std::optional<WindowRect> WindowManager::output_bounds(std::string_view id) const noexcept {
    auto found = outputs_.find(id);
    if (found != outputs_.end() && found->second.connected) {
        return found->second.bounds;
    }
    return {};
}

std::optional<WorkspaceId> WindowManager::focused_workspace() const noexcept {
    return focused_output_ ? state_.output(*focused_output_)->shown : std::nullopt;
}

bool WindowManager::set_focused_output(std::string_view id) {
    auto found = outputs_.find(id);
    if (found == outputs_.end() || !found->second.connected) {
        return false;
    }
    if (focused_output_ != id) {
        cancel_active_move();
        focused_output_ = found->first;
    }
    return true;
}

bool WindowManager::focus_on_output(std::string_view id, bool restore_workspace_focus) {
    const auto previous = focused_output_;
    if (!set_focused_output(id)) {
        return false;
    }
    if (previous != focused_output_ || restore_workspace_focus) {
        restore_focus();
    }
    return true;
}

bool WindowManager::set_primary_output(std::string_view id) {
    const auto found = outputs_.find(id);
    if (found == outputs_.end() || !found->second.connected || primary_output_ == id) {
        return false;
    }
    // Only decides where windows of an unplugged monitor wait.
    primary_output_ = found->first;
    return true;
}

bool WindowManager::has_fullscreen(std::string_view id) const {
    return fullscreen_on(id).has_value();
}

bool WindowManager::focus_output(std::string_view id) {
    finish_focus_cycle();
    return focus_on_output(id);
}

bool WindowManager::focus_output_at(double x, double y) {
    if (focused_output_ && contains(outputs_.find(*focused_output_)->second.bounds, x, y)) {
        return focus_output(*focused_output_);
    }
    for (const auto &[id, output] : outputs_) {
        if (output.connected && contains(output.bounds, x, y)) {
            return focus_output(id);
        }
    }
    return false;
}

std::optional<std::string_view> WindowManager::workspace_output(WorkspaceId id) const noexcept {
    if (id == scratchpad_workspace) {
        // Hidden, it opens on the focused monitor next.
        return scratchpad_output_ ? scratchpad_output_
               : focused_output_  ? focused_output_
                                  : primary_output_;
    }
    const auto *workspace = state_.workspace(id);
    if (workspace && workspace->owner_or_last_output) {
        auto found = outputs_.find(*workspace->owner_or_last_output);
        if (found != outputs_.end() && found->second.connected) {
            return found->first;
        }
    }
    return {};
}

bool WindowManager::workspace_visible(WorkspaceId id) const noexcept {
    const auto output = workspace_output(id);
    return output && state_.output(*output)->shown == id;
}

bool WindowManager::background_window(WindowId id) const {
    const auto *window = state_.window(id);
    if (!window || workspace_visible(window->home_workspace)) {
        return false;
    }
    while (true) {
        const auto &member = windows_.at(id);
        if (member.pinned) {
            return false;
        }
        if (!member.parent) {
            return true;
        }
        id = *member.parent;
    }
}

std::optional<std::string_view> WindowManager::window_output(WindowId id) const noexcept {
    const auto *window = state_.window(id);
    return window ? workspace_output(window->home_workspace) : std::nullopt;
}

std::optional<std::string_view> WindowManager::workspace_owner(WorkspaceId id) const noexcept {
    const auto *workspace = state_.workspace(id);
    if (workspace && workspace->owner_or_last_output) {
        return *workspace->owner_or_last_output;
    }
    return {};
}

bool WindowManager::select_workspace(WorkspaceId id) {
    if (id == scratchpad_workspace) {
        return false;
    }
    const auto output = workspace_output(id);
    if (!output) {
        return false;
    }
    if (focused_workspace() != id) {
        cancel_active_move();
    }
    finish_focus_cycle();
    return show_workspace(*output, id) && focus_on_output(*output, true);
}

bool WindowManager::toggle_scratchpad() {
    if (!focused_output_) {
        return false;
    }
    cancel_active_move();
    finish_focus_cycle();
    const auto focused = *focused_output_;
    if (scratchpad_output_) {
        const auto shown_on = *scratchpad_output_;
        if (!show_workspace(shown_on, *scratchpad_restore_)) {
            return false;
        }
        // Asked for on another monitor, it moves there.
        if (shown_on != focused) {
            return show_scratchpad(focused) && focus_on_output(focused, true);
        }
        restore_focus();
        return true;
    }
    return show_scratchpad(focused) && focus_on_output(focused, true);
}

bool WindowManager::show_scratchpad(std::string_view output) {
    const auto previous = state_.output(output)->shown;
    if (!previous || previous == scratchpad_workspace || !state_.show_scratchpad(output)) {
        return false;
    }
    scratchpad_output_ = outputs_.find(output)->first;
    scratchpad_restore_ = previous;
    update_layout_area(scratchpad_workspace);
    return true;
}

std::optional<WorkspaceId> WindowManager::workspace_on(std::string_view output,
                                                       WorkspaceId number) const noexcept {
    const auto found = outputs_.find(output);
    if (found == outputs_.end() || number == 0 || number > workspace_count) {
        return {};
    }
    return slot_workspace(found->second.slot, number);
}

std::optional<std::string_view> WindowManager::output_in(Direction direction) const noexcept {
    if (!focused_output_ || direction == Direction::none) {
        return {};
    }
    const auto &from = outputs_.find(*focused_output_)->second.bounds;
    const auto end = [](std::int64_t start, int extent) { return start + extent; };
    const bool horizontal = direction == Direction::left || direction == Direction::right;
    std::optional<std::string_view> best;
    std::pair<std::int64_t, std::int64_t> best_distance{};
    for (const auto &[name, output] : outputs_) {
        const auto &box = output.bounds;
        if (!output.connected || name == *focused_output_) {
            continue;
        }
        // Only monitors wholly on that side count.
        std::int64_t gap = 0;
        switch (direction) {
        case Direction::left:
            gap = from.x - end(box.x, box.width);
            break;
        case Direction::right:
            gap = box.x - end(from.x, from.width);
            break;
        case Direction::up:
            gap = from.y - end(box.y, box.height);
            break;
        default:
            gap = box.y - end(from.y, from.height);
            break;
        }
        if (gap < 0) {
            continue;
        }
        const auto offset = horizontal ? distance_of(std::int64_t{box.y} * 2 + box.height -
                                                     (std::int64_t{from.y} * 2 + from.height))
                                       : distance_of(std::int64_t{box.x} * 2 + box.width -
                                                     (std::int64_t{from.x} * 2 + from.width));
        const std::pair distance{gap, offset};
        if (!best || distance < best_distance) {
            best = name;
            best_distance = distance;
        }
    }
    return best;
}

std::optional<std::string_view> WindowManager::next_output(int step) const noexcept {
    std::vector<std::pair<std::pair<int, int>, std::string_view>> order;
    for (const auto &[name, output] : outputs_) {
        if (output.connected) {
            order.push_back({{output.bounds.x, output.bounds.y}, name});
        }
    }
    if (!focused_output_ || order.size() < 2) {
        return {};
    }
    std::ranges::sort(order);
    const auto count = static_cast<std::int64_t>(order.size());
    const auto current = std::ranges::find(
        order, *focused_output_, &std::pair<std::pair<int, int>, std::string_view>::second);
    const auto index = ((current - order.begin() + step) % count + count) % count;
    return order[static_cast<std::size_t>(index)].second;
}

std::optional<WindowId> WindowManager::create_window(std::optional<WindowId> parent,
                                                     std::optional<WorkspaceId> workspace) {
    auto home = workspace.value_or(focused_workspace().value_or(disconnected_workspace_));
    std::optional<OutputId> return_output;
    if (parent) {
        const auto *parent_state = state_.window(*parent);
        if (!parent_state) {
            return {};
        }
        home = parent_state->home_workspace;
    } else if (const auto owner = workspace_owner(home);
               home != scratchpad_workspace && owner && !connected(*owner) && primary_output_) {
        // Launched onto a monitor that went away meanwhile.
        return_output = OutputId(*owner);
        home = *workspace_on(*primary_output_, workspace_number(home));
    }
    auto id = state_.create_window(home);
    if (!id) {
        return {};
    }
    try {
        auto &window = windows_.try_emplace(*id).first->second;
        window.parent = parent;
        window.return_output = std::move(return_output);
    } catch (...) {
        (void)state_.destroy_window(*id);
        throw;
    }
    return *id;
}

bool WindowManager::initialize_window(WindowId id) {
    return state_.initialize_window(id).has_value();
}

std::optional<WindowRect> WindowManager::initial_tile_geometry(WindowId id) const {
    const auto *entry = state_.window(id);
    if (!entry || !entry->initialized || entry->mapped || !window_output(id)) {
        return {};
    }
    const auto &window = windows_.at(id);
    if (!is_tiled(id, window) || window.maximized || window.fullscreen) {
        return {};
    }
    // Preview the insertion without shrinking mapped tiles or changing focus.
    const auto workspace = entry->home_workspace;
    auto layout = workspaces_.at(workspace).layout;
    if (!layout.add({id, entry->initial_mapping_seq, window.limits}, layout_focus(workspace))) {
        return {};
    }
    const auto geometry = layout.geometry(id);
    return geometry && geometry->width > 0 && geometry->height > 0 ? geometry : std::nullopt;
}

void WindowManager::position_window(WindowId id, Window &window) {
    auto output = window_output(id);
    if (!output || window.positioned || window.ordinary.width <= 0 || window.ordinary.height <= 0) {
        return;
    }
    const auto &usable = outputs_.find(*output)->second.usable;
    const auto order = state_.window(id)->initial_mapping_seq;
    constexpr int step = 32;
    const auto offset = static_cast<int>(order == 0 ? 0 : (order - 1) % 7) * step;
    window.ordinary.x = fit_position((usable.width - window.ordinary.width) / 2 + offset,
                                     window.ordinary.width, usable.width);
    window.ordinary.y = fit_position((usable.height - window.ordinary.height) / 2 + offset,
                                     window.ordinary.height, usable.height);
    window.positioned = true;
}

bool WindowManager::map_window(WindowId id, WindowRect committed, bool ordinary_buffer) {
    if (!state_.map_window(id)) {
        return false;
    }
    auto &window = windows_.at(id);
    window.fixed_size = has_fixed_size(id, window);
    raise_subtree(id);
    // A buffer drawn for the initial tile does not establish a floating size.
    if (ordinary_buffer && !window.fullscreen && !window.maximized &&
        (!is_tiled(id, window) || window.ordinary.width == 0 || window.ordinary.height == 0)) {
        commit_geometry(id, committed);
    }
    position_window(id, window);
    attach_tile(id);

    const auto *state = state_.window(id);
    const auto active_dialog =
        window.parent && focused_window_ &&
        (*focused_window_ == *window.parent || is_descendant(*focused_window_, *window.parent));
    if (state->home_workspace == focused_workspace() && (!window.parent || active_dialog) &&
        is_visible(id)) {
        set_focus(id);
    }
    return true;
}

bool WindowManager::unmap_window(WindowId id) {
    const auto *entry = state_.window(id);
    if (!entry || !entry->mapped) {
        return false;
    }
    cancel_move(id);
    const auto workspace = entry->home_workspace;
    const auto preferred = focused_window_ == id && !is_always_on_top(id)
                               ? layout_for(id).close_focus(id)
                               : std::nullopt;
    if (!state_.unmap_window(id)) {
        return false;
    }
    remove_tile(id);
    forget_focus(id);
    auto &window = windows_.at(id);
    window.last_seat_focus = 0;
    // The next map starts a fresh XDG toplevel state, while its ID and original
    // mapping order belong to the lifetime of the Wayland object.
    window.maximized = false;
    window.fullscreen = false;
    window.pinned = false;
    window.always_on_top = false;
    window.attention = false;
    (void)state_.set_tiling_override(id, {});
    if (focused_window_ == id || (focused_window_ && !is_visible(*focused_window_))) {
        restore_after_removal(preferred, workspace);
    }
    return true;
}

bool WindowManager::destroy_window(WindowId id) {
    const auto *entry = state_.window(id);
    if (!entry) {
        return false;
    }
    cancel_move(id);
    const auto workspace = entry->home_workspace;
    const auto preferred = focused_window_ == id && !is_always_on_top(id)
                               ? layout_for(id).close_focus(id)
                               : std::nullopt;
    const auto parent = windows_.at(id).parent;
    for (auto &[child, window] : windows_) {
        if (window.parent == id) {
            set_parent(child, parent);
        }
    }
    remove_tile(id);
    forget_focus(id);
    if (!state_.destroy_window(id)) {
        return false;
    }
    windows_.erase(id);
    if (focused_window_ == id || (focused_window_ && !is_visible(*focused_window_))) {
        restore_after_removal(preferred, workspace);
    }
    return true;
}

std::optional<WindowId> WindowManager::parent(WindowId id) const {
    const auto found = windows_.find(id);
    return found == windows_.end() ? std::nullopt : found->second.parent;
}

bool WindowManager::is_descendant(WindowId id, WindowId ancestor) const {
    auto position = windows_.find(id);
    while (position != windows_.end() && position->second.parent) {
        const auto parent = *position->second.parent;
        if (parent == ancestor) {
            return true;
        }
        position = windows_.find(parent);
    }
    return false;
}

WindowId WindowManager::transient_root(WindowId id) const {
    while (const auto parent = windows_.at(id).parent) {
        id = *parent;
    }
    return id;
}

void WindowManager::raise_subtree(WindowId id) {
    std::vector<Window *> descendants;
    const auto workspace = state_.window(id)->home_workspace;
    for (const auto member : state_.workspace(workspace)->windows) {
        if (is_descendant(member, id)) {
            descendants.push_back(&windows_.at(member));
        }
    }
    // Preserve sibling order while moving every dialog above its parent.
    std::ranges::sort(descendants, {}, &Window::stacking);
    windows_.at(id).stacking = ++sequence_;
    for (auto *window : descendants) {
        window->stacking = ++sequence_;
    }
}

bool WindowManager::relocate_window(WindowId id, WorkspaceId workspace, WorkspaceLayout *prepared,
                                    bool preserve_drag) {
    if (!preserve_drag && state_.window(id)->home_workspace != workspace) {
        cancel_active_move();
    }
    for (const auto &[member, window] : windows_) {
        if (member != id && !is_descendant(member, id)) {
            continue;
        }
        const auto old = state_.window(member)->home_workspace;
        if (!state_.move_window(member, workspace)) {
            return false;
        }
        if (!migrating_) {
            windows_.at(member).return_output.reset();
        }
        if (old != workspace) {
            if (workspace == scratchpad_workspace) {
                windows_.at(member).pinned = false;
            }
            workspaces_.at(old).layout.erase(member);
            forget_focus(member);
            if (member != id || !prepared) {
                attach_tile(member);
            }
        }
    }
    if (prepared) {
        workspaces_.at(workspace).layout = std::move(*prepared);
    }
    return true;
}

bool WindowManager::set_parent(WindowId id, std::optional<WindowId> parent, bool preserve_drag) {
    auto position = windows_.find(id);
    if (position == windows_.end() ||
        (parent && (!windows_.contains(*parent) || *parent == id || is_descendant(*parent, id)))) {
        return false;
    }
    auto &window = position->second;
    if (window.parent == parent) {
        return true;
    }
    cancel_move(id);
    if (!parent && window.parent) {
        if (const auto output = window_output(id)) {
            const auto current = geometry(id, window);
            const auto &usable = outputs_.find(*output)->second.usable;
            window.ordinary.x = coordinate(std::int64_t{current.x} - usable.x);
            window.ordinary.y = coordinate(std::int64_t{current.y} - usable.y);
        }
    }
    if (parent) {
        const auto previous_parent = window.parent;
        window.parent = parent;
        if (!relocate_window(id, state_.window(*parent)->home_workspace, nullptr, preserve_drag)) {
            window.parent = previous_parent;
            return false;
        }
        remove_tile(id);
        window.pinned = false;
        window.dialog_dx = 0;
        window.dialog_dy = 0;
    }
    window.parent = parent;
    if (parent) {
        raise_subtree(id);
    }
    attach_tile(id);
    if (!preserve_drag && focused_window_) {
        if (!is_visible(*focused_window_) || window_output(*focused_window_) != focused_output_) {
            restore_focus();
        } else {
            reveal(*focused_window_);
        }
    }
    return true;
}

bool WindowManager::commit_geometry(WindowId id, WindowRect committed) {
    auto position = windows_.find(id);
    if (position == windows_.end()) {
        return false;
    }
    auto &window = position->second;
    if (window.fullscreen || window.maximized || layout_for(id).contains(id) ||
        (tile_move_ && tile_move_->tile.id == id)) {
        return true;
    }
    if (committed.width > 0) {
        window.ordinary.width = committed.width;
    }
    if (committed.height > 0) {
        window.ordinary.height = committed.height;
    }
    if (state_.window(id)->mapped) {
        position_window(id, window);
    }
    return true;
}

bool WindowManager::set_size_limits(WindowId id, int min_width, int min_height, int max_width,
                                    int max_height) {
    auto found = windows_.find(id);
    if (found == windows_.end()) {
        return false;
    }
    const TileLimits limits{min_width, min_height, max_width, max_height};
    if (found->second.limits == limits) {
        return false;
    }
    found->second.limits = limits;
    layout_for(id).update_limits(id, limits);
    if (tile_move_ && tile_move_->workspace == state_.window(id)->home_workspace) {
        tile_move_->previous.update_limits(id, limits);
        if (tile_move_->tile.id == id) {
            tile_move_->tile.limits = limits;
        }
    }
    if (focused_window_) {
        reveal(*focused_window_);
    }
    return true;
}

WindowRect WindowManager::geometry(WindowId id, const Window &window) const {
    auto ordinary = window.ordinary;
    auto output = window_output(id);
    if (!output) {
        return ordinary;
    }
    const auto &display = outputs_.find(*output)->second;
    if (window.fullscreen) {
        return display.bounds;
    }
    if (window.maximized) {
        return inset_window_rect(display.usable,
                                 layout_settings_.outer_gap + layout_settings_.border_width);
    }
    if (tile_move_ && tile_move_->tile.id == id) {
        return tile_move_->geometry;
    }
    if (floating_move_ && floating_move_->id == id) {
        return floating_move_->geometry;
    }
    const auto &layout = workspaces_.at(state_.window(id)->home_workspace).layout;
    if (const auto tile = layout.geometry(id)) {
        return *tile;
    }

    const auto &usable = display.usable;
    std::int64_t x = ordinary.x;
    std::int64_t y = ordinary.y;
    if (!window.positioned) {
        x = (usable.width - ordinary.width) / 2;
        y = (usable.height - ordinary.height) / 2;
    }
    if (window.parent) {
        const auto *parent = state_.window(*window.parent);
        const auto anchor = parent && parent->mapped
                                ? geometry(*window.parent, windows_.at(*window.parent))
                                : usable;
        x = std::int64_t{anchor.x} - usable.x + (anchor.width - ordinary.width) / 2 +
            window.dialog_dx;
        y = std::int64_t{anchor.y} - usable.y + (anchor.height - ordinary.height) / 2 +
            window.dialog_dy;
    }
    if (window.parent && (unclipped_move(id) ||
                          (layout_settings_.kind == Layout::scrolling && has_tile_ancestor(id)))) {
        ordinary.x = coordinate(std::int64_t{usable.x} + x);
        ordinary.y = coordinate(std::int64_t{usable.y} + y);
        return ordinary;
    }
    const auto fit = window.edge_positioned ? fit_edge_position : fit_position;
    ordinary.x = coordinate(std::int64_t{usable.x} + fit(x, ordinary.width, usable.width));
    ordinary.y = coordinate(std::int64_t{usable.y} + fit(y, ordinary.height, usable.height));
    return ordinary;
}

std::optional<WindowId> WindowManager::local_focus(std::string_view output,
                                                   WorkspaceId workspace) const {
    const auto valid_focus = [&](WindowId id) {
        const auto *entry = state_.window(id);
        if (!entry || !entry->mapped) {
            return false;
        }
        const bool on_workspace =
            entry->home_workspace == workspace ||
            (workspace != scratchpad_workspace && window_output(id) == output && is_pinned(id) &&
             !windows_.at(id).fullscreen);
        // An overlay can receive focus without replacing the presentation
        // beneath it. Find the last locally focused normal window.
        return on_workspace && (!is_always_on_top(id) || fullscreen_ancestor(id));
    };
    if (focused_output_ == output && focused_window_ && valid_focus(*focused_window_)) {
        return focused_window_;
    }
    const auto &history = workspaces_.at(workspace).focus_history;
    const auto previous = std::ranges::find_if(history, valid_focus);
    return previous == history.end() ? std::nullopt : std::optional{*previous};
}

std::optional<WindowId> WindowManager::fullscreen_ancestor(WindowId id) const {
    for (auto current = std::optional{id}; current; current = windows_.at(*current).parent) {
        if (windows_.at(*current).fullscreen && state_.window(*current)->mapped) {
            return current;
        }
    }
    return {};
}

std::optional<WindowId> WindowManager::fullscreen_on(std::string_view output) const {
    const auto shown = state_.output(output)->shown;
    if (!shown) {
        return {};
    }
    // A newly focused ordinary window must remain visible when it opens over
    // a fullscreen client. Keep the client's fullscreen configure and promote
    // its stack again when the user focuses it or one of its dialogs.
    if (const auto focused = local_focus(output, *shown)) {
        return fullscreen_ancestor(*focused);
    }
    std::optional<WindowId> result;
    std::uint64_t highest = 0;
    for (const auto id : state_.workspace(*shown)->windows) {
        const auto &window = windows_.at(id);
        if (state_.window(id)->mapped && window.fullscreen && window.stacking > highest) {
            highest = window.stacking;
            result = id;
        }
    }
    return result;
}

bool WindowManager::is_pinned(WindowId id) const {
    for (auto current = std::optional{id}; current; current = windows_.at(*current).parent) {
        if (windows_.at(*current).pinned && state_.window(*current)->mapped) {
            return true;
        }
    }
    return false;
}

bool WindowManager::is_always_on_top(WindowId id) const {
    for (auto current = std::optional{id}; current; current = windows_.at(*current).parent) {
        if (windows_.at(*current).always_on_top && state_.window(*current)->mapped) {
            return true;
        }
    }
    return false;
}

bool WindowManager::is_visible(WindowId id) const {
    const auto *entry = state_.window(id);
    if (!entry || !entry->mapped) {
        return false;
    }
    const auto output = workspace_output(entry->home_workspace);
    if (!output) {
        return false;
    }
    const auto &window = windows_.at(id);
    if (!window.maximized && !window.fullscreen) {
        const auto tile = workspaces_.at(entry->home_workspace).layout.geometry(id);
        if (tile && (tile->width <= 0 || tile->height <= 0)) {
            return false;
        }
    }
    const auto shown = state_.output(*output)->shown;
    const bool pinned = is_pinned(id);
    if (shown == entry->home_workspace) {
        const auto fullscreen =
            pinned && !is_always_on_top(id) ? fullscreen_on(*output) : std::nullopt;
        return !fullscreen || id == fullscreen || is_descendant(id, *fullscreen);
    }
    return shown && shown != scratchpad_workspace && pinned && !window.fullscreen &&
           (is_always_on_top(id) || !fullscreen_on(*output));
}

bool WindowManager::is_tiled(WindowId id, const Window &window) const {
    if (window.parent || window.pinned) {
        return false;
    }
    const auto *entry = state_.window(id);
    const bool fixed =
        float_fixed_size_ && (entry->mapped ? window.fixed_size : has_fixed_size(id, window));
    return entry->tiling_override.value_or(tiling_ && !fixed);
}

bool WindowManager::has_fixed_size(WindowId id, const Window &window) const {
    const auto &limits = window.limits;
    if (limits.min_width <= 0 || limits.min_height <= 0 || limits.min_width != limits.max_width ||
        limits.min_height != limits.max_height) {
        return false;
    }
    // A fixed size that does not fit beside the border keeps its tile.
    const auto output = window_output(id);
    if (!output) {
        return true;
    }
    const auto &usable = outputs_.find(*output)->second.usable;
    const auto border = std::int64_t{layout_settings_.border_width} * 2;
    return limits.min_width + border <= usable.width && limits.min_height + border <= usable.height;
}

bool WindowManager::has_tile_ancestor(WindowId id) const {
    const auto &layout = workspaces_.at(state_.window(id)->home_workspace).layout;
    for (auto parent = windows_.at(id).parent; parent; parent = windows_.at(*parent).parent) {
        const auto &window = windows_.at(*parent);
        if (window.maximized || window.fullscreen) {
            return false;
        }
        if (layout.contains(*parent)) {
            return true;
        }
        if (tile_move_ && tile_move_->tile.id == *parent) {
            return true;
        }
    }
    return false;
}

bool WindowManager::unclipped_move(WindowId id) const {
    if (!allow_edge_drag_ || (!tile_move_ && !floating_move_)) {
        return false;
    }
    const auto root = tile_move_ ? tile_move_->tile.id : floating_move_->id;
    return id == root || is_descendant(id, root);
}

WindowFlags WindowManager::window_flags(WindowId id) const {
    const auto found = windows_.find(id);
    if (found == windows_.end()) {
        return {};
    }
    const auto &window = found->second;
    return {is_tiled(id, window), window.fullscreen,    window.maximized,
            window.pinned,        window.always_on_top, window.attention};
}

std::optional<std::uint64_t> WindowManager::last_focused(WindowId id) const {
    const auto found = windows_.find(id);
    if (found == windows_.end() || found->second.last_seat_focus == 0) {
        return std::nullopt;
    }
    return found->second.last_seat_focus;
}

WindowView WindowManager::view(WindowId id) const {
    auto found = windows_.find(id);
    if (found == windows_.end()) {
        return {};
    }
    const auto &window = found->second;
    const auto workspace = state_.window(id)->home_workspace;
    const auto &layout = workspaces_.at(workspace).layout;
    const bool moving = tile_move_ && tile_move_->tile.id == id;
    const bool ordinary = !window.maximized && !window.fullscreen;
    const bool tile_layout = ordinary && layout.contains(id);
    const bool preview = ordinary && unclipped_move(id);
    const bool clipped = ordinary && !preview && (tile_layout || moving || has_tile_ancestor(id));
    auto clip = clipped ? layout.viewport() : WindowRect{};
    int border = 0;
    if (moving) {
        border = tile_move_->border_width;
    } else if (!window.fullscreen) {
        border = tile_layout ? layout.border_width(id) : layout_settings_.border_width;
    }
    const auto root = transient_root(id);
    const auto &family = windows_.at(root);
    const bool floating = !family.maximized && !is_tiled(root, family);
    auto layer = floating ? StackLayer::raised_float : StackLayer::normal;
    if (const auto output = window_output(id)) {
        if (ordinary && !preview && window.edge_positioned && !tile_layout) {
            clip = outputs_.find(*output)->second.bounds;
        }
        if (const auto shown = state_.output(*output)->shown) {
            if (const auto focused = local_focus(*output, *shown)) {
                const auto focused_root = transient_root(*focused);
                const auto &focused_family = windows_.at(focused_root);
                if (focused_root == root) {
                    // A focused tile family also clears a covering maximized window.
                    layer = StackLayer::focused;
                } else if (floating && !focused_family.maximized &&
                           is_tiled(focused_root, focused_family)) {
                    layer = StackLayer::lowered_float;
                }
            }
        }
        if (const auto fullscreen = fullscreen_on(*output);
            fullscreen && (*fullscreen == id || is_descendant(id, *fullscreen))) {
            // Order the full presentation above ordinary windows even when
            // the submitted buffer is smaller than the requested rectangle.
            layer = StackLayer::fullscreen;
        } else if (family.fullscreen) {
            layer = StackLayer::inactive_fullscreen;
        }
    }
    if (preview) {
        layer = StackLayer::drag;
    }
    if (is_always_on_top(id)) {
        layer = StackLayer::always_on_top;
    }
    return WindowView{
        .geometry = geometry(id, window),
        .visible = is_visible(id),
        .maximized = window.maximized,
        .fullscreen = window.fullscreen,
        .pinned = window.pinned,
        .tiled = is_tiled(id, window),
        .tile_layout = tile_layout,
        .clip = clip,
        .border_width = border,
        .stacking = stack_order(layer, moving ? tile_move_->stacking : window.stacking),
        .unclipped_move = preview,
    };
}

void WindowManager::remember_focus(WindowId id, WorkspaceId workspace) {
    const auto *window = state_.window(id);
    if (window && window->mapped) {
        promote_focus(workspaces_.at(workspace).focus_history, id);
    }
}

void WindowManager::forget_focus(WindowId id) {
    // A pinned window can have focus history on several workspaces.
    for (auto &[workspace, state] : workspaces_) {
        std::erase(state.focus_history, id);
    }
}

void WindowManager::promote_seat_focus() noexcept {
    if (seat_focus_window_) {
        auto window = windows_.find(*seat_focus_window_);
        if (window != windows_.end() && state_.window(window->first)->mapped) {
            window->second.last_seat_focus = ++sequence_;
        }
    }
}

void WindowManager::record_seat_focus(std::optional<WindowId> id) noexcept {
    if (const auto found = id ? windows_.find(*id) : windows_.end(); found != windows_.end()) {
        found->second.attention = false;
    }
    if (seat_focus_window_ != id) {
        seat_focus_window_ = id;
        if (!cycle_) {
            promote_seat_focus();
        }
    }
}

void WindowManager::set_focus(std::optional<WindowId> id, bool remember,
                              std::optional<Direction> direction) {
    if (id && remember && focused_workspace()) {
        remember_focus(*id, *focused_workspace());
    }
    if (id && id != focused_window_) {
        const auto root = transient_root(*id);
        if (!is_tiled(root, windows_.at(root))) {
            raise_subtree(root);
        }
        if (*id != root) {
            raise_subtree(*id);
        }
    }
    focused_window_ = id;
    if (!track_keyboard_focus_) {
        record_seat_focus(id);
    }
    if (id) {
        reveal(*id, direction);
    }
}

bool WindowManager::eligible(WindowId id, WorkspaceId workspace) const {
    const auto *entry = state_.window(id);
    if (!entry || !is_visible(id)) {
        return false;
    }
    const auto output = window_output(id);
    return entry->home_workspace == workspace ||
           (output && state_.output(*output)->shown == workspace);
}

void WindowManager::restore_focus() {
    const auto workspace = focused_workspace();
    if (!workspace) {
        set_focus({});
        return;
    }
    const auto &history = workspaces_.at(*workspace).focus_history;
    for (const auto id : history) {
        if (eligible(id, *workspace)) {
            set_focus(id, false);
            return;
        }
    }
    std::optional<WindowId> candidate;
    std::uint64_t highest = 0;
    for (const auto &[id, window] : windows_) {
        if (eligible(id, *workspace) && window.stacking > highest) {
            candidate = id;
            highest = window.stacking;
        }
    }
    set_focus(candidate, false);
}

bool WindowManager::click(WindowId id) {
    if (!is_visible(id)) {
        return false;
    }
    const auto output = *window_output(id);
    const auto top = fullscreen_on(output);
    if (top && *top != id && !is_descendant(id, *top) && !is_always_on_top(id)) {
        return false;
    }
    finish_focus_cycle();
    set_focused_output(output);
    auto &window = windows_.at(id);
    if (focused_window_ == id && !is_tiled(id, window)) {
        raise_subtree(id);
    }
    set_focus(id);
    return true;
}

bool WindowManager::request_attention(WindowId id) noexcept {
    const auto *entry = state_.window(id);
    if (!entry || !entry->mapped) {
        return false;
    }
    windows_.at(id).attention = true;
    return true;
}

bool WindowManager::focus_window(WindowId id) {
    const auto *entry = state_.window(id);
    const auto output = window_output(id);
    if (!entry || !entry->mapped || !output) {
        return false;
    }
    finish_focus_cycle();
    const auto shown = state_.output(*output)->shown;
    const auto &window = windows_.at(id);
    // A pinned window follows whichever numbered workspace its output shows.
    const bool follows_output = is_pinned(id) && !window.fullscreen;
    if (shown != entry->home_workspace && (!follows_output || shown == scratchpad_workspace)) {
        cancel_active_move();
        const auto workspace =
            follows_output && scratchpad_restore_ ? *scratchpad_restore_ : entry->home_workspace;
        if (workspace == scratchpad_workspace ? !show_scratchpad(*output)
                                              : !show_workspace(*output, workspace)) {
            return false;
        }
    }
    if (!set_focused_output(*output)) {
        return false;
    }
    // Focus reveals a pinned window that a fullscreen client currently hides.
    // A tile that no longer fits its workspace cannot be shown.
    if (!is_pinned(id) && !is_visible(id)) {
        restore_focus();
        return true;
    }
    if (focused_window_ == id && !is_tiled(id, window)) {
        raise_subtree(id);
    }
    set_focus(id);
    return true;
}

bool WindowManager::ordinary_focus_pair(WindowId previous) const {
    const auto workspace = focused_workspace();
    const auto ordinary = [&](WindowId id) {
        const auto *state = state_.window(id);
        if (!state || !state->mapped || state->home_workspace != workspace) {
            return false;
        }
        const auto &window = windows_.at(id);
        return !window.parent && !window.pinned && !window.always_on_top && !window.maximized &&
               !window.fullscreen && !is_tiled(id, window);
    };
    if (!focused_window_ || focused_window_ == previous || !ordinary(previous) ||
        !ordinary(*focused_window_)) {
        return false;
    }
    // Dialogs share the parent's home workspace. If a subtree could change layer or be
    // raised, preserve the full ordered placement, including older reparented windows.
    return std::ranges::none_of(state_.workspace(*workspace)->windows, [&](WindowId id) {
        const auto parent = windows_.at(id).parent;
        return parent == previous || parent == focused_window_;
    });
}

bool WindowManager::focus_direction(Direction direction) {
    finish_focus_cycle();
    const auto home = focused_workspace();
    if (!home || direction == Direction::none) {
        return false;
    }
    if (!focused_window_) {
        restore_focus();
        return focused_window_.has_value();
    }
    const bool horizontal = direction == Direction::left || direction == Direction::right;
    const auto &layout = workspaces_.at(*home).layout;
    const bool scrolling = layout_settings_.kind == Layout::scrolling;
    const bool from_column = scrolling && layout.contains(*focused_window_);
    if (from_column && horizontal) {
        if (const auto next = layout.neighbor(*focused_window_, direction);
            next && eligible(*next, *home)) {
            set_focus(next, true, direction);
            return true;
        }
    }
    const bool can_wrap = !scrolling || !horizontal;
    const int sign = (direction == Direction::left || direction == Direction::up) ? -1 : 1;
    const auto origin = view(*focused_window_).geometry;
    const auto center = [horizontal, sign](WindowRect rect) {
        const auto x = std::int64_t{2} * rect.x + rect.width;
        const auto y = std::int64_t{2} * rect.y + rect.height;
        return horizontal ? std::pair{x * sign, y} : std::pair{y * sign, x};
    };
    const auto [from_axis, from_cross] = center(origin);
    // Prefer candidates intersecting the originating row or column, then the
    // nearest center. At the edge, pick the opposite extreme on the same axis.
    using Rank = std::tuple<bool, std::int64_t, std::int64_t, WindowId>;
    std::optional<Rank> closest;
    std::optional<std::tuple<std::int64_t, std::int64_t, WindowId>> wrap;
    for (const auto &[id, window] : windows_) {
        if (id == focused_window_ || !eligible(id, *home) || (from_column && layout.contains(id))) {
            continue;
        }
        const auto rect = view(id).geometry;
        const auto [towards, across] = center(rect);
        const auto cross = distance_of(across - from_cross);
        if (can_wrap) {
            const auto next = std::tuple(towards, cross, id);
            if (!wrap || next < *wrap) {
                wrap = next;
            }
        }
        if (towards > from_axis) {
            const auto spans = horizontal ? std::int64_t{origin.height} + rect.height
                                          : std::int64_t{origin.width} + rect.width;
            const auto rank = Rank{cross >= spans, towards - from_axis + cross, cross, id};
            if (!closest || rank < *closest) {
                closest = rank;
            }
        }
    }
    if (closest) {
        set_focus(std::get<3>(*closest), true, direction);
        return true;
    }
    if (wrap) {
        set_focus(std::get<2>(*wrap), true, direction);
        return true;
    }
    return false;
}

bool WindowManager::cycle_focus(bool held) {
    if (!cycle_) {
        FocusCycle cycle;
        for (const auto &[id, window] : windows_) {
            if (is_visible(id)) {
                cycle.windows.push_back(id);
            }
        }
        if (cycle.windows.empty()) {
            return false;
        }
        std::ranges::sort(cycle.windows, [&](WindowId a, WindowId b) {
            const auto first = windows_.at(a).last_seat_focus;
            const auto second = windows_.at(b).last_seat_focus;
            return first == second ? a < b : first > second;
        });
        const auto current = seat_focus_window_
                                 ? std::ranges::find(cycle.windows, *seat_focus_window_)
                                 : cycle.windows.end();
        if (current != cycle.windows.end()) {
            std::rotate(cycle.windows.begin(), current, current + 1);
            cycle.next = 1 % cycle.windows.size();
        }
        cycle_ = std::move(cycle);
    }
    for (std::size_t attempt = 0; attempt < cycle_->windows.size(); ++attempt) {
        const auto id = cycle_->windows[cycle_->next];
        cycle_->next = (cycle_->next + 1) % cycle_->windows.size();
        if (id != seat_focus_window_ && is_visible(id) && set_focused_output(*window_output(id))) {
            set_focus(id, false);
            if (!held) {
                finish_focus_cycle();
            }
            return true;
        }
    }
    if (!held) {
        finish_focus_cycle();
    }
    return false;
}

void WindowManager::finish_focus_cycle() {
    if (!cycle_) {
        return;
    }
    cycle_.reset();
    promote_seat_focus();
    if (focused_window_ && focused_workspace()) {
        remember_focus(*focused_window_, *focused_workspace());
    }
}

bool WindowManager::move_to_workspace(WindowId id, WorkspaceId destination) {
    const auto *entry = state_.window(id);
    const auto output = workspace_output(destination);
    if (!entry || !entry->mapped || destination == scratchpad_workspace || !output ||
        (windows_.at(id).parent && entry->home_workspace != scratchpad_workspace)) {
        return false;
    }
    cancel_active_move();
    finish_focus_cycle();
    if (!relocate_window(transient_root(id), destination) ||
        !show_workspace(*output, destination) || !set_focused_output(*output)) {
        return false;
    }
    // The explicit move gives a pinned window focus even if the destination
    // currently suppresses pinned windows behind a fullscreen client.
    if (windows_.at(id).pinned || is_visible(id)) {
        set_focus(id);
    } else {
        restore_focus();
    }
    return true;
}

bool WindowManager::move_background_window(WindowId id, WorkspaceId destination) {
    const auto *entry = state_.window(id);
    if (!entry || !entry->mapped || destination == scratchpad_workspace ||
        !state_.workspace(destination) || workspace_visible(destination) ||
        workspace_visible(entry->home_workspace)) {
        return false;
    }
    const auto root = transient_root(id);
    if (std::ranges::any_of(windows_, [&](const auto &record) {
            return record.second.pinned &&
                   (record.first == root || is_descendant(record.first, root));
        })) {
        return false;
    }
    // Both layouts are hidden and no member of the family can be pinned on
    // another workspace. The physical seat's layout and drag remain intact.
    return relocate_window(root, destination, nullptr, true);
}

bool WindowManager::move_to_output(WindowId id, std::string_view output) {
    if (!connected(output)) {
        return false;
    }
    auto shown = state_.output(output)->shown;
    if (shown == scratchpad_workspace) {
        shown = scratchpad_restore_;
    }
    return shown && move_to_workspace(id, *shown);
}

bool WindowManager::move_to_scratchpad(WindowId id) {
    const auto *entry = state_.window(id);
    if (!entry || !entry->mapped || entry->home_workspace == scratchpad_workspace) {
        return false;
    }
    cancel_active_move();
    finish_focus_cycle();
    if (!relocate_window(transient_root(id), scratchpad_workspace)) {
        return false;
    }
    if (scratchpad_output_ && is_visible(id)) {
        set_focused_output(*scratchpad_output_);
        set_focus(id);
    } else if (focused_window_ && !is_visible(*focused_window_)) {
        restore_focus();
    }
    return true;
}

bool WindowManager::set_maximized(WindowId id, bool enabled, bool preserve_cycle) {
    auto found = windows_.find(id);
    if (found == windows_.end()) {
        return false;
    }
    cancel_move(id);
    if (!preserve_cycle) {
        finish_focus_cycle();
    }
    found->second.maximized = enabled;
    if (!enabled && focused_window_ &&
        (*focused_window_ == id || is_descendant(*focused_window_, id))) {
        if (is_visible(*focused_window_)) {
            reveal(*focused_window_);
        } else {
            restore_focus();
        }
    }
    return true;
}

bool WindowManager::set_fullscreen(WindowId id, bool enabled, bool preserve_cycle) {
    auto found = windows_.find(id);
    if (found == windows_.end()) {
        return false;
    }
    cancel_move(id);
    if (!preserve_cycle) {
        finish_focus_cycle();
    }
    auto &window = found->second;
    window.fullscreen = enabled;
    const auto *entry = state_.window(id);
    const auto output = window_output(id);
    if (enabled && entry->mapped && output &&
        state_.output(*output)->shown == entry->home_workspace) {
        raise_subtree(id);
        if (focused_output_ == output) {
            set_focus(id);
        } else {
            remember_focus(id, entry->home_workspace);
        }
    } else if (focused_window_ && !is_visible(*focused_window_)) {
        restore_focus();
    } else if (!enabled && focused_window_ &&
               (*focused_window_ == id || is_descendant(*focused_window_, id))) {
        reveal(*focused_window_);
    }
    return true;
}

bool WindowManager::toggle_pin(WindowId id) {
    auto found = windows_.find(id);
    const auto *entry = state_.window(id);
    if (found == windows_.end() || !entry->mapped || found->second.parent ||
        entry->home_workspace == scratchpad_workspace) {
        return false;
    }
    cancel_active_move();
    finish_focus_cycle();
    if (found->second.pinned) {
        const auto output = window_output(id);
        const auto shown = output ? state_.output(*output)->shown : std::nullopt;
        if (shown && shown != scratchpad_workspace && !relocate_window(id, *shown)) {
            return false;
        }
    }
    found->second.pinned = !found->second.pinned;
    if (found->second.pinned) {
        remove_tile(id);
    } else {
        attach_tile(id);
    }
    if (focused_window_ && !is_visible(*focused_window_)) {
        restore_focus();
    } else if (focused_window_ == id) {
        set_focus(id);
    }
    return true;
}

bool WindowManager::toggle_always_on_top(WindowId id) {
    auto found = windows_.find(id);
    if (found == windows_.end() || !state_.window(id)->mapped) {
        return false;
    }
    found->second.always_on_top = !found->second.always_on_top;
    return true;
}

bool WindowManager::toggle_tiling(WindowId id) {
    auto found = windows_.find(id);
    if (found == windows_.end() || !state_.window(id)->mapped || found->second.parent ||
        found->second.pinned || found->second.fullscreen || found->second.maximized) {
        return false;
    }
    cancel_active_move();
    finish_focus_cycle();
    const bool enabled = !is_tiled(id, found->second);
    if (!state_.set_tiling_override(id, enabled)) {
        return false;
    }
    if (enabled) {
        attach_tile(id);
        if (focused_window_ == id) {
            reveal(id);
        }
    } else {
        remove_tile(id);
        raise_subtree(id);
    }
    return true;
}

bool WindowManager::apply_layout_config(const Config &config) {
    if (allow_edge_drag_ != config.window.allow_edge_drag) {
        cancel_active_move();
        allow_edge_drag_ = config.window.allow_edge_drag;
        if (!allow_edge_drag_) {
            for (auto &[id, window] : windows_) {
                window.edge_positioned = false;
            }
        }
    }
    const auto settings = layout_settings(config);
    const bool rebuild = settings.kind != layout_settings_.kind;
    const bool changed_tiling = config.window.tiling != tiling_;
    // Windows toggled by hand keep their choice when only this changes.
    const bool changed_fixed = config.window.float_fixed_size != float_fixed_size_;
    if (settings == layout_settings_ && !changed_tiling && !changed_fixed) {
        return false;
    }
    cancel_active_move();
    if (rebuild || changed_tiling) {
        state_.clear_tiling_overrides();
    }
    tiling_ = config.window.tiling;
    float_fixed_size_ = config.window.float_fixed_size;
    layout_settings_ = settings;
    for (auto &[workspace_id, workspace] : workspaces_) {
        workspace.layout.set_settings(settings);
        if (!rebuild && !changed_tiling && !changed_fixed) {
            continue;
        }
        std::vector<WindowId> participants;
        for (const auto id : state_.workspace(workspace_id)->windows) {
            const auto *entry = state_.window(id);
            if (entry->mapped && is_tiled(id, windows_.at(id))) {
                participants.push_back(id);
            } else {
                workspace.layout.erase(id);
            }
        }
        std::ranges::sort(participants, {},
                          [this](WindowId id) { return state_.window(id)->initial_mapping_seq; });
        std::optional<WindowId> previous;
        for (const auto id : participants) {
            if (!workspace.layout.contains(id)) {
                const auto *entry = state_.window(id);
                workspace.layout.add({id, entry->initial_mapping_seq, windows_.at(id).limits},
                                     previous);
            }
            previous = id;
        }
    }
    if (focused_window_ && !is_visible(*focused_window_)) {
        restore_focus();
    } else if (focused_window_ && !rebuild) {
        reveal(*focused_window_);
    } else if (rebuild && settings.kind == Layout::scrolling && focused_window_) {
        const auto current = view(*focused_window_);
        const auto workspace = focused_workspace();
        if (current.clip.width > 0 && workspace &&
            !intersects_horizontally(current.geometry, current.clip)) {
            // A scrolling rebuild opens at the left edge. If the old focus is
            // beyond it, put focus in the first presented column.
            std::optional<std::pair<int, WindowId>> first;
            for (const auto id : state_.workspace(*workspace)->windows) {
                const auto column = view(id);
                if (column.tile_layout && column.visible &&
                    intersects_horizontally(column.geometry, current.clip)) {
                    const auto candidate = std::pair{column.geometry.x, id};
                    if (!first || candidate < *first) {
                        first = candidate;
                    }
                }
            }
            if (first) {
                set_focus(first->second);
            }
        }
    }
    return true;
}

bool WindowManager::move_window(WindowId id, Direction direction, int step) {
    if (step <= 0) {
        return false;
    }
    cancel_active_move();
    if (const auto current = view(id); current.tile_layout && current.visible) {
        finish_focus_cycle();
        const bool moved = layout_for(id).move(id, direction);
        if (moved && focused_window_ == id) {
            reveal(id, direction);
        }
        return moved;
    }
    switch (direction) {
    case Direction::left:
        return move_window_by(id, -step, 0);
    case Direction::right:
        return move_window_by(id, step, 0);
    case Direction::up:
        return move_window_by(id, 0, -step);
    case Direction::down:
        return move_window_by(id, 0, step);
    case Direction::none:
        return false;
    }
    return false;
}

bool WindowManager::move_window_by(WindowId id, int dx, int dy) {
    auto found = windows_.find(id);
    const auto output = window_output(id);
    if (found == windows_.end() || !output || !state_.window(id)->mapped) {
        return false;
    }
    auto *preview = tile_move_ && tile_move_->tile.id == id      ? &tile_move_->geometry
                    : floating_move_ && floating_move_->id == id ? &floating_move_->geometry
                                                                 : nullptr;
    if (preview) {
        preview->x = coordinate(std::int64_t{preview->x} + dx);
        preview->y = coordinate(std::int64_t{preview->y} + dy);
        return true;
    }
    auto &window = found->second;
    if (window.maximized || window.fullscreen || is_tiled(id, window)) {
        return false;
    }
    finish_focus_cycle();
    const auto &area = outputs_.find(*output)->second.usable;
    const auto current = geometry(id, window);
    place_floating(id, area, std::int64_t{current.x} + dx, std::int64_t{current.y} + dy, false);
    return true;
}

void WindowManager::place_floating(WindowId id, WindowRect area, std::int64_t x, std::int64_t y,
                                   bool allow_overhang) {
    auto &window = windows_.at(id);
    const auto current = geometry(id, window);
    const auto fit = allow_overhang ? fit_edge_position : fit_position;
    const auto target_x = fit(x - area.x, current.width, area.width);
    const auto target_y = fit(y - area.y, current.height, area.height);
    if (window.parent) {
        window.dialog_dx =
            coordinate(std::int64_t{window.dialog_dx} + target_x - current.x + area.x);
        window.dialog_dy =
            coordinate(std::int64_t{window.dialog_dy} + target_y - current.y + area.y);
    } else {
        window.ordinary.x = target_x;
        window.ordinary.y = target_y;
        window.positioned = true;
    }
    window.edge_positioned =
        allow_overhang &&
        (target_x < 0 || target_y < 0 || std::int64_t{target_x} + current.width > area.width ||
         std::int64_t{target_y} + current.height > area.height);
}

bool WindowManager::swap_window(WindowId id, Direction direction) {
    cancel_active_move();
    if (!view(id).tile_layout || !is_visible(id)) {
        return false;
    }
    finish_focus_cycle();
    auto &layout = layout_for(id);
    const auto target = layout.neighbor(id, direction);
    if (!target || !view(*target).tile_layout || !layout.swap(id, *target)) {
        return false;
    }
    if (focused_window_ == id) {
        reveal(id, direction);
    }
    return true;
}

bool WindowManager::resize_window(WindowId id, Direction direction, int distance) {
    cancel_active_move();
    if (!view(id).tile_layout || !is_visible(id)) {
        return false;
    }
    finish_focus_cycle();
    const bool resized = layout_for(id).resize(id, direction, distance);
    if (resized && focused_window_ == id) {
        reveal(id);
    }
    return resized;
}

ResizeResult WindowManager::resize_window_by(WindowId id, int dw, int dh) {
    auto found = windows_.find(id);
    const auto output = window_output(id);
    if (found == windows_.end() || !output || !state_.window(id)->mapped) {
        return ResizeResult::invalid;
    }
    auto &window = found->second;
    if (window.maximized || window.fullscreen || (tile_move_ && tile_move_->tile.id == id)) {
        return ResizeResult::invalid;
    }
    finish_focus_cycle();
    if (is_tiled(id, window)) {
        const bool resized = layout_for(id).resize_by(id, dw, dh);
        if (resized && focused_window_ == id) {
            reveal(id);
        }
        return resized ? ResizeResult::changed : ResizeResult::invalid;
    }
    const auto extent = [](int size, int delta, int minimum, int maximum, int available) {
        if (!delta) {
            return size;
        }
        const int lower = std::clamp(minimum, 1, available);
        const int upper = maximum > 0 ? std::clamp(maximum, lower, available) : available;
        return static_cast<int>(std::clamp<std::int64_t>(std::int64_t{size} + delta, lower, upper));
    };
    const auto &area = outputs_.find(*output)->second.usable;
    const auto &limits = window.limits;
    auto &rect = window.ordinary;
    const int width = extent(rect.width, dw, limits.min_width, limits.max_width, area.width);
    const int height = extent(rect.height, dh, limits.min_height, limits.max_height, area.height);
    if (width == rect.width && height == rect.height) {
        return ResizeResult::unchanged;
    }
    rect.width = width;
    rect.height = height;
    return ResizeResult::changed;
}

bool WindowManager::has_tile_resize_edge(WindowId id, Direction edge) const noexcept {
    const auto *window = state_.window(id);
    return window && workspaces_.at(window->home_workspace).layout.has_resize_edge(id, edge);
}

bool WindowManager::resize_tile_edges(WindowId id, WindowRect start, Direction horizontal, int dx,
                                      Direction vertical, int dy) {
    const auto current = view(id);
    if (!current.tile_layout || !current.visible || tile_move_) {
        return false;
    }
    finish_focus_cycle();
    const auto delta = [](int movement, int initial, int now, int initial_extent, int now_extent,
                          bool trailing) {
        auto distance = std::int64_t{initial} + movement - now;
        if (trailing) {
            distance += std::int64_t{initial_extent} - now_extent;
        }
        return coordinate(distance);
    };
    const auto box = current.geometry;
    auto &layout = layout_for(id);
    const bool x = layout.resize_edge(
        id, horizontal,
        delta(dx, start.x, box.x, start.width, box.width, horizontal == Direction::right));
    const bool y = layout.resize_edge(
        id, vertical,
        delta(dy, start.y, box.y, start.height, box.height, vertical == Direction::down));
    return x || y;
}

bool WindowManager::resize_floating(WindowId id, WindowRect start, std::optional<int> dx,
                                    std::optional<int> dy, bool from_left, bool from_top) {
    const auto output = window_output(id);
    if (!output || !is_visible(id)) {
        return false;
    }
    auto &window = windows_.at(id);
    if (is_tiled(id, window) || window.maximized || window.fullscreen) {
        return false;
    }
    const auto &area = outputs_.find(*output)->second.usable;
    const auto current = geometry(id, window);
    const auto axis = [](int position, int extent, int area_start, int area_extent, int delta,
                         bool near, int minimum, int maximum) {
        const std::int64_t anchor = std::int64_t{position} + (near ? extent : 0);
        const std::int64_t available =
            near ? anchor - area_start : std::int64_t{area_start} + area_extent - anchor;
        int upper = static_cast<int>(std::clamp<std::int64_t>(available, 1, area_extent));
        if (maximum > 0) {
            upper = std::min(upper, maximum);
        }
        const int lower = std::clamp(minimum, 1, upper);
        const auto change = near ? -std::int64_t{delta} : std::int64_t{delta};
        const int desired =
            static_cast<int>(std::clamp<std::int64_t>(extent + change, lower, upper));
        return std::pair{near ? coordinate(anchor - desired) : position, desired};
    };
    const auto [x, width] = dx ? axis(start.x, start.width, area.x, area.width, *dx, from_left,
                                      window.limits.min_width, window.limits.max_width)
                               : std::pair{current.x, current.width};
    const auto [y, height] = dy ? axis(start.y, start.height, area.y, area.height, *dy, from_top,
                                       window.limits.min_height, window.limits.max_height)
                                : std::pair{current.y, current.height};
    window.ordinary.width = width;
    window.ordinary.height = height;
    const auto resized = geometry(id, window);
    move_window_by(id, coordinate(std::int64_t{x} - resized.x),
                   coordinate(std::int64_t{y} - resized.y));
    return geometry(id, window) != current;
}

bool WindowManager::begin_move(WindowId id) {
    const auto current = view(id);
    if (!current.visible || current.maximized || current.fullscreen || tile_move_ ||
        floating_move_) {
        return false;
    }
    if (!current.tile_layout) {
        if (allow_edge_drag_) {
            floating_move_.emplace(FloatingMove{id, current.geometry});
        }
        return true;
    }
    auto &layout = layout_for(id);
    auto previous = layout;
    const auto tile = layout.erase(id);
    if (!tile) {
        return false;
    }
    tile_move_.emplace(TileMove{state_.window(id)->home_workspace, *tile, std::move(previous),
                                current.geometry, current.border_width, ++sequence_});
    return true;
}

bool WindowManager::finish_move(WindowId id, double x, double y) {
    const bool floating = floating_move_ && floating_move_->id == id;
    if (!floating && (!tile_move_ || tile_move_->tile.id != id)) {
        return false;
    }
    const auto source = window_output(id);
    if (!source) {
        cancel_move(id);
        return false;
    }
    auto output = outputs_.find(*source);
    std::optional<WorkspaceId> destination;
    if (allow_edge_drag_ && !windows_.at(id).parent) {
        const auto other = std::ranges::find_if(outputs_, [&](const auto &entry) {
            return entry.first != *source && entry.second.connected &&
                   contains(entry.second.bounds, x, y);
        });
        if (other != outputs_.end()) {
            destination = state_.output(other->first)->shown;
            if (destination) {
                output = other;
            }
        }
    }
    if (floating) {
        const auto position = std::exchange(floating_move_, std::nullopt)->geometry;
        if (destination && !relocate_window(id, *destination)) {
            return false;
        }
        place_floating(id, output->second.usable, position.x, position.y, true);
    } else if (destination) {
        auto layout = workspaces_.at(*destination).layout;
        if (!layout.add(tile_move_->tile, layout_focus(*destination), layout.drop_at(x, y))) {
            cancel_move(id);
            return false;
        }
        // The destination layout is ready, and State transfers existing set
        // nodes for the toplevel and dialogs. Keep the source tile detached.
        tile_move_.reset();
        if (!relocate_window(id, *destination, &layout)) {
            return false;
        }
    } else {
        auto &layout = layout_for(id);
        const auto drop = layout.drop_at(x, y);
        if (!drop || !layout.add(tile_move_->tile, {}, drop)) {
            cancel_move(id);
            return false;
        }
        tile_move_.reset();
    }
    if (destination) {
        set_focused_output(output->first);
        if (windows_.at(id).pinned || is_visible(id)) {
            set_focus(id);
        } else {
            restore_focus();
        }
    } else if (focused_window_ == id) {
        reveal(id);
    }
    return true;
}

void WindowManager::cancel_move(WindowId id) {
    if (floating_move_ && floating_move_->id == id) {
        floating_move_.reset();
    }
    if (tile_move_ && tile_move_->tile.id == id) {
        cancel_active_move();
    }
}

void WindowManager::cancel_active_move() {
    floating_move_.reset();
    if (tile_move_) {
        workspaces_.at(tile_move_->workspace).layout = std::move(tile_move_->previous);
        tile_move_.reset();
        if (focused_window_) {
            reveal(*focused_window_);
        }
    }
}

} // namespace seaside
