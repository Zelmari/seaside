#pragma once

struct wl_display;

namespace seaside {
// Qualification fixtures only. wlroots 0.20.2 locks a locally desynchronized
// child under a synchronized ancestor, but parent apply doesn't release that
// native lock. A timed parent can therefore present with an older child.
// Run seaside-surface-pacing --qualify-commit-timing before enabling this.
bool create_commit_timing_manager(wl_display *display);
} // namespace seaside
