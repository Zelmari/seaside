#pragma once

#include <cstdint>

struct wlr_surface;
struct wlr_subsurface;

namespace seaside {
bool effectively_synchronized(wlr_surface *surface);
void seal_subsurface_snapshot(wlr_surface *parent);
void guard_synchronized_commit(wlr_subsurface *sub);
void unlock_paced_commit(wlr_surface *surface, uint32_t seq);
} // namespace seaside
