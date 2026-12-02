#pragma once

#include "wlr_scene_compat.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>

extern "C" {
#include <wlr/types/wlr_xdg_shell.h>
}

namespace seaside {

// Child popup containers are anchored to the parent's XDG geometry, alongside its
// surface tree. A new buffer/geometry offset on that surface alone cannot move them.
template <typename Popup, typename Clip>
void place_committed_popup(Popup *popup, const wlr_xdg_popup *role, wl_list &owner_popups,
                           Clip clip) {
    const auto position = role->current.geometry;
    auto &node = popup->tree->node;
    const bool moved = node.x != position.x || node.y != position.y;
    wlr_scene_node_set_position(&node, position.x, position.y);
    const auto offset = [](int value) {
        return static_cast<int>(std::min(-std::int64_t{value}, std::int64_t{INT_MAX}));
    };
    const auto geometry = role->base->geometry;
    wlr_scene_node_set_position(&popup->surface_tree->node, offset(geometry.x), offset(geometry.y));
    clip(popup);
    if (!moved || wl_list_empty(&role->base->popups)) {
        return;
    }

    Popup *other;
    wl_list_for_each(other, &owner_popups, owner_link) {
        for (auto *parent = other->tree->node.parent; parent; parent = parent->node.parent) {
            if (parent == popup->tree) {
                clip(other);
                break;
            }
        }
    }
}

} // namespace seaside
