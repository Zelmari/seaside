#pragma once

struct wlr_surface;

namespace seaside {
bool effectively_synchronized(wlr_surface *surface);
void seal_subsurface_snapshot(wlr_surface *parent);
} // namespace seaside
