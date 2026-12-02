#pragma once

struct wl_display;

namespace seaside {
bool create_commit_timing_manager(wl_display *display);
}
