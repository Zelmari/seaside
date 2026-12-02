#pragma once

#include <cstdint>

struct wl_display;
struct wlr_surface;

namespace seaside {
bool create_commit_timing_manager(wl_display *display);
bool has_commit_time_lock(wlr_surface *surface, uint32_t seq);
} // namespace seaside
