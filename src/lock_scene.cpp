#include "lock_scene.hpp"

#include "wayland_listener.hpp"
#include "wlr_compat.hpp"
#include "wlr_scene_compat.hpp"

#include <algorithm>
#include <list>
#include <new>

extern "C" {
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_session_lock_v1.h>
}

namespace seaside {
namespace {

constexpr float waiting_color[] = {0, 0, 0, 1};
constexpr float abandoned_color[] = {0.25F, 0.05F, 0.05F, 1};

struct LockOutput {
    LockSceneState *owner;
    wlr_output *output;
    wlr_scene_output *viewport;
    // As large as the output. The software renderer draws no huge rectangles.
    wlr_scene_rect *backdrop;
    std::uint32_t first_frame = 0;
    bool committed = false, presented = false;
    Listener<LockOutput> destroy;
};

struct LockSurface {
    LockSceneState *owner;
    wlr_session_lock_surface_v1 *role;
    wlr_scene_tree *tree;
    int width = 0, height = 0;
    Listener<LockSurface> destroy;
};

struct SurfaceSearch {
    const wlr_surface *surface;
    double x, y;
    bool found;
};

void find_surface(wlr_scene_buffer *buffer, int x, int y, void *data) noexcept {
    auto &search = *static_cast<SurfaceSearch *>(data);
    const auto *match = wlr_scene_surface_try_from_buffer(buffer);
    if (match && match->surface == search.surface && !search.found) {
        search = {search.surface, search.x - x, search.y - y, true};
    }
}

} // namespace

struct LockSceneState {
    wlr_scene *scene = nullptr;
    wlr_scene_tree *backdrops = nullptr;
    wlr_scene_tree *surfaces = nullptr;
    bool abandoned = false;
    std::list<LockOutput> outputs;
    std::list<LockSurface> screens;

    ~LockSceneState() {
        while (!screens.empty()) {
            remove(screens.front());
        }
        while (!outputs.empty()) {
            // Its destroy listener takes the record off the list.
            wlr_scene_output_destroy(outputs.front().viewport);
        }
        if (scene) {
            wlr_scene_node_destroy(&scene->tree.node);
        }
    }

    LockOutput *find(const wlr_output *output) noexcept {
        const auto found = std::ranges::find(outputs, output, &LockOutput::output);
        return found == outputs.end() ? nullptr : &*found;
    }

    void remove(LockSurface &screen) noexcept {
        wl_list_remove(&screen.destroy.listener.link);
        wlr_scene_node_destroy(&screen.tree->node);
        std::erase_if(screens, [&](const LockSurface &entry) { return &entry == &screen; });
    }

    void fit(LockSurface &screen) noexcept {
        const auto *place = find(screen.role->output);
        wlr_scene_node_set_enabled(&screen.tree->node, place != nullptr);
        if (!place) {
            return;
        }
        wlr_scene_node_set_position(&screen.tree->node, place->viewport->x, place->viewport->y);
        int width = 0, height = 0;
        wlr_output_effective_resolution(place->output, &width, &height);
        if (width > 0 && height > 0 && (width != screen.width || height != screen.height)) {
            screen.width = width;
            screen.height = height;
            wlr_session_lock_surface_v1_configure(screen.role, static_cast<std::uint32_t>(width),
                                                  static_cast<std::uint32_t>(height));
        }
    }

    const float *color() const noexcept { return abandoned ? abandoned_color : waiting_color; }

    void fit_output(const wlr_output *output) noexcept {
        if (const auto *place = find(output)) {
            // One more pixel for a fractional scale. wlroots fills any gap with black.
            int width = 0, height = 0;
            wlr_output_effective_resolution(place->output, &width, &height);
            wlr_scene_node_set_position(&place->backdrop->node, place->viewport->x,
                                        place->viewport->y);
            wlr_scene_rect_set_size(place->backdrop, width + 1, height + 1);
        }
        for (auto &screen : screens) {
            if (screen.role->output == output) {
                fit(screen);
            }
        }
    }
};

LockScene::LockScene(std::unique_ptr<LockSceneState> state) noexcept : state_(std::move(state)) {}
LockScene::~LockScene() noexcept = default;

std::unique_ptr<LockScene> LockScene::create() noexcept {
    std::unique_ptr<LockSceneState> state{new (std::nothrow) LockSceneState};
    if (!state || !(state->scene = wlr_scene_create())) {
        return nullptr;
    }
    state->backdrops = wlr_scene_tree_create(&state->scene->tree);
    state->surfaces = wlr_scene_tree_create(&state->scene->tree);
    if (!state->backdrops || !state->surfaces) {
        return nullptr;
    }
    return std::unique_ptr<LockScene>{new (std::nothrow) LockScene(std::move(state))};
}

void LockScene::set_abandoned(bool abandoned) noexcept {
    state_->abandoned = abandoned;
    for (const auto &output : state_->outputs) {
        wlr_scene_rect_set_color(output.backdrop, state_->color());
    }
}

bool LockScene::add_output(wlr_output *output, int x, int y) noexcept {
    if (state_->find(output)) {
        return true;
    }
    auto *backdrop = wlr_scene_rect_create(state_->backdrops, 0, 0, state_->color());
    auto *viewport = backdrop ? wlr_scene_output_create(state_->scene, output) : nullptr;
    if (!viewport) {
        wlr_scene_node_destroy(backdrop ? &backdrop->node : nullptr);
        return false;
    }
    try {
        state_->outputs.push_back({state_.get(), output, viewport, backdrop, 0, false, false, {}});
    } catch (const std::bad_alloc &) {
        wlr_scene_output_destroy(viewport);
        wlr_scene_node_destroy(&backdrop->node);
        return false;
    }
    auto &added = state_->outputs.back();
    added.destroy.connect(viewport->events.destroy, added, [](wl_listener *listener, void *) {
        auto &gone = Listener<LockOutput>::from(listener);
        auto *owner = gone.owner;
        const auto *handle = gone.output;
        wl_list_remove(&gone.destroy.listener.link);
        wlr_scene_node_destroy(&gone.backdrop->node);
        owner->outputs.remove_if([&](const LockOutput &entry) { return &entry == &gone; });
        owner->fit_output(handle);
    });
    update_output(output, x, y);
    return true;
}

void LockScene::update_output(wlr_output *output, int x, int y) noexcept {
    if (auto *entry = state_->find(output)) {
        wlr_scene_output_set_position(entry->viewport, x, y);
        state_->fit_output(output);
    }
}

void LockScene::remove_output(wlr_output *output) noexcept {
    if (auto *entry = state_->find(output)) {
        wlr_scene_output_destroy(entry->viewport);
    }
}

wlr_scene_output *LockScene::viewport(const wlr_output *output) const noexcept {
    const auto *entry = state_->find(output);
    return entry ? entry->viewport : nullptr;
}

bool LockScene::add_surface(wlr_session_lock_surface_v1 *surface) noexcept {
    auto *tree = wlr_scene_subsurface_tree_create(state_->surfaces, surface->surface);
    if (!tree) {
        return false;
    }
    try {
        state_->screens.push_back({state_.get(), surface, tree, 0, 0, {}});
    } catch (const std::bad_alloc &) {
        wlr_scene_node_destroy(&tree->node);
        return false;
    }
    auto &added = state_->screens.back();
    added.destroy.connect(surface->events.destroy, added, [](wl_listener *listener, void *) {
        auto &gone = Listener<LockSurface>::from(listener);
        gone.owner->remove(gone);
    });
    state_->fit(added);
    return true;
}

bool LockScene::surface_at(double x, double y, wlr_surface *&surface, double &sx,
                           double &sy) const noexcept {
    auto *root = &state_->surfaces->node;
    if (surface) {
        SurfaceSearch search{surface, x, y, false};
        wlr_scene_node_for_each_buffer(root, find_surface, &search);
        sx = search.x;
        sy = search.y;
        return search.found;
    }
    auto *node = wlr_scene_node_at(root, x, y, &sx, &sy);
    const auto *found = node && node->type == WLR_SCENE_NODE_BUFFER
                            ? wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node))
                            : nullptr;
    surface = found ? found->surface : nullptr;
    return surface;
}

wlr_output *LockScene::surface_output(wlr_surface *surface) const noexcept {
    const auto *root = surface ? wlr_surface_get_root_surface(surface) : nullptr;
    const auto found = std::ranges::find_if(
        state_->screens, [&](const LockSurface &screen) { return screen.role->surface == root; });
    return root && found != state_->screens.end() && state_->find(found->role->output)
               ? found->role->output
               : nullptr;
}

wlr_surface *LockScene::keyboard_surface(const wlr_output *preferred) const noexcept {
    wlr_surface *fallback = nullptr;
    for (const auto &screen : state_->screens) {
        if (screen.role->surface->mapped && state_->find(screen.role->output)) {
            if (screen.role->output == preferred) {
                return screen.role->surface;
            }
            fallback = screen.role->surface;
        }
    }
    return fallback;
}

void LockScene::frame_committed(const wlr_output *output, std::uint32_t sequence) noexcept {
    auto *entry = state_->find(output);
    if (entry && !entry->committed) {
        entry->committed = true;
        entry->first_frame = sequence;
    }
}

void LockScene::frame_presented(const wlr_output *output,
                                const wlr_output_event_present &event) noexcept {
    auto *entry = state_->find(output);
    // Commits after the first frame hold this scene or an empty buffer, so a
    // later one proves as much. The sequence wraps around.
    if (entry && entry->committed && event.presented &&
        static_cast<std::int32_t>(event.commit_seq - entry->first_frame) >= 0) {
        entry->presented = true;
    }
}

void LockScene::blank_uncovered(bool (*blank)(wlr_output *output, void *data),
                                void *data) noexcept {
    for (auto &entry : state_->outputs) {
        if (entry.output->enabled && !entry.presented && blank(entry.output, data)) {
            entry.presented = true;
        }
    }
}

bool LockScene::covers_every_output() const noexcept {
    return std::ranges::all_of(state_->outputs, [](const LockOutput &entry) {
        return !entry.output->enabled || entry.presented;
    });
}

} // namespace seaside
