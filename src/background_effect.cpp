#include "background_effect.hpp"

#include "wayland_listener.hpp"
#include "wlr_compat.hpp"

#include <cstdint>
#include <new>

extern "C" {
#include "ext-background-effect-v1-server-protocol.h"
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/addon.h>
}

namespace seaside {
namespace {

struct BlurRegion {
    pixman_region32_t area;
    bool set;
};

// Outlives its protocol object, because destroying that takes effect with the
// next commit like any other change.
struct SurfaceEffect {
    wlr_addon addon{};
    wlr_surface_synced synced{};
    BlurRegion pending{}, current{};
    wl_resource *resource = nullptr;
};

void init_region(void *state) {
    auto &region = *static_cast<BlurRegion *>(state);
    pixman_region32_init(&region.area);
    region.set = false;
}

void finish_region(void *state) {
    pixman_region32_fini(&static_cast<BlurRegion *>(state)->area);
}

// The pending region stays: it applies until the client sets another one.
void move_region(void *target, void *source) {
    auto &to = *static_cast<BlurRegion *>(target);
    const auto &from = *static_cast<const BlurRegion *>(source);
    pixman_region32_copy(&to.area, &from.area);
    to.set = from.set;
}

void clear_region(BlurRegion &region) {
    pixman_region32_clear(&region.area);
    region.set = false;
}

constexpr wlr_surface_synced_impl region_impl{
    .state_size = sizeof(BlurRegion),
    .init_state = init_region,
    .finish_state = finish_region,
    .move_state = move_region,
    .commit = nullptr,
};

void surface_gone(wlr_addon *addon) {
    SurfaceEffect *effect = wl_container_of(addon, effect, addon);
    if (effect->resource) {
        wl_resource_set_user_data(effect->resource, nullptr);
    }
    wlr_surface_synced_finish(&effect->synced);
    wlr_addon_finish(&effect->addon);
    delete effect;
}

constexpr wlr_addon_interface addon_impl{
    .name = "seaside_background_effect",
    .destroy = surface_gone,
};

SurfaceEffect *find_effect(const wlr_surface *surface) noexcept {
    auto *addons = const_cast<wlr_addon_set *>(&surface->addons);
    wlr_addon *addon = wlr_addon_find(addons, nullptr, &addon_impl);
    SurfaceEffect *effect = nullptr;
    return addon ? wl_container_of(addon, effect, addon) : nullptr;
}

SurfaceEffect *ensure_effect(wlr_surface *surface) noexcept {
    if (auto *effect = find_effect(surface)) {
        return effect;
    }
    auto *effect = new (std::nothrow) SurfaceEffect;
    if (!effect) {
        return nullptr;
    }
    if (!wlr_surface_synced_init(&effect->synced, surface, &region_impl, &effect->pending,
                                 &effect->current)) {
        delete effect;
        return nullptr;
    }
    wlr_addon_init(&effect->addon, &surface->addons, nullptr, &addon_impl);
    return effect;
}

void destroy_resource(wl_client *, wl_resource *resource) {
    wl_resource_destroy(resource);
}

void set_blur_region(wl_client *, wl_resource *resource, wl_resource *region) {
    auto *effect = static_cast<SurfaceEffect *>(wl_resource_get_user_data(resource));
    if (!effect) {
        wl_resource_post_error(resource, EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED,
                               "The surface was destroyed");
        return;
    }
    if (region) {
        pixman_region32_copy(&effect->pending.area, wlr_region_from_resource(region));
        effect->pending.set = true;
    } else {
        clear_region(effect->pending);
    }
}

void effect_destroyed(wl_resource *resource) {
    if (auto *effect = static_cast<SurfaceEffect *>(wl_resource_get_user_data(resource))) {
        effect->resource = nullptr;
        clear_region(effect->pending);
    }
}

constexpr struct ext_background_effect_surface_v1_interface surface_impl{
    .destroy = destroy_resource,
    .set_blur_region = set_blur_region,
};

void get_background_effect(wl_client *client, wl_resource *manager, std::uint32_t id,
                           wl_resource *surface) {
    auto *effect = ensure_effect(wlr_surface_from_resource(surface));
    if (effect && effect->resource) {
        wl_resource_post_error(manager,
                               EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS,
                               "The surface already has a background effect");
        return;
    }
    auto *resource = effect
                         ? wl_resource_create(client, &ext_background_effect_surface_v1_interface,
                                              wl_resource_get_version(manager), id)
                         : nullptr;
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    effect->resource = resource;
    wl_resource_set_implementation(resource, &surface_impl, effect, effect_destroyed);
}

constexpr struct ext_background_effect_manager_v1_interface manager_impl{
    .destroy = destroy_resource,
    .get_background_effect = get_background_effect,
};

void manager_destroyed(wl_resource *resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

} // namespace

struct BackgroundEffectState {
    explicit BackgroundEffectState(wl_display *display) noexcept {
        wl_list_init(&managers);
        global =
            wl_global_create(display, &ext_background_effect_manager_v1_interface, 1, this, bind);
        if (global) {
            display_destroy.owner = this;
            display_destroy.listener.notify = on_display_destroy;
            wl_display_add_destroy_listener(display, &display_destroy.listener);
        }
    }
    ~BackgroundEffectState() { detach(); }
    BackgroundEffectState(const BackgroundEffectState &) = delete;
    BackgroundEffectState &operator=(const BackgroundEffectState &) = delete;

    static void bind(wl_client *client, void *data, std::uint32_t version, std::uint32_t id) {
        auto &state = *static_cast<BackgroundEffectState *>(data);
        auto *resource = wl_resource_create(client, &ext_background_effect_manager_v1_interface,
                                            static_cast<int>(version), id);
        if (!resource) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(resource, &manager_impl, nullptr, manager_destroyed);
        wl_list_insert(&state.managers, wl_resource_get_link(resource));
        state.send_capabilities(resource);
    }

    static void on_display_destroy(wl_listener *listener, void *) noexcept {
        Listener<BackgroundEffectState>::from(listener).detach();
    }

    void send_capabilities(wl_resource *manager) const noexcept {
        ext_background_effect_manager_v1_send_capabilities(
            manager, blur ? EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR : 0);
    }

    // Clients can keep their objects longer than this.
    void detach() noexcept {
        wl_resource *resource, *next;
        wl_resource_for_each_safe(resource, next, &managers) {
            wl_list_remove(wl_resource_get_link(resource));
            wl_list_init(wl_resource_get_link(resource));
        }
        if (global) {
            wl_list_remove(&display_destroy.listener.link);
            wl_global_destroy(global);
            global = nullptr;
        }
    }

    wl_global *global = nullptr;
    wl_list managers{};
    Listener<BackgroundEffectState> display_destroy;
    bool blur = false;
};

BackgroundEffect::BackgroundEffect(std::unique_ptr<BackgroundEffectState> state) noexcept
    : state_(std::move(state)) {}

BackgroundEffect::~BackgroundEffect() noexcept = default;

std::unique_ptr<BackgroundEffect> BackgroundEffect::create(wl_display *display) noexcept try {
    auto state = std::make_unique<BackgroundEffectState>(display);
    if (!state->global) {
        return nullptr;
    }
    return std::unique_ptr<BackgroundEffect>(new BackgroundEffect(std::move(state)));
} catch (...) {
    return nullptr;
}

void BackgroundEffect::set_blur(bool available) noexcept {
    if (state_->blur == available) {
        return;
    }
    state_->blur = available;
    wl_resource *resource;
    wl_resource_for_each(resource, &state_->managers) {
        state_->send_capabilities(resource);
    }
}

const pixman_region32_t *background_blur_region(const wlr_surface *surface) noexcept {
    const auto *effect = find_effect(surface);
    return effect && effect->current.set ? &effect->current.area : nullptr;
}

} // namespace seaside
