#pragma once

#include <wayland-server-core.h>

extern "C" {
#include <wlr/util/addon.h>
}

struct wlr_scene_output;

namespace seaside {

bool create_fifo_manager(wl_display *display);

// Barriers waiting for this scene output's next non-tearing latch.
struct FifoOutput {
    wlr_addon addon;
    wl_list barriers;
    wlr_scene_output *viewport;

    void init(wlr_scene_output *scene_output);
    void unavailable();
    void finish();
    void submitted(uint32_t seq);
    void presented(uint32_t seq, bool success);
};

} // namespace seaside
