#pragma once

#include <cstdint>

struct wlr_surface;
struct wlr_subsurface;

namespace seaside {
bool effectively_synchronized(wlr_surface *surface);
void record_subsurface_generations(wlr_surface *parent);
void release_detached_cache(wlr_subsurface *sub);
void seal_subsurface_snapshot(wlr_surface *parent, bool owns_pacing_lock = false);
void guard_synchronized_commit(wlr_subsurface *sub);
void unlock_paced_commit(wlr_surface *surface, uint32_t seq);
} // namespace seaside
