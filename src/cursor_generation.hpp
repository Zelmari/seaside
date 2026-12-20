#ifndef SEASIDE_CURSOR_GENERATION_H
#define SEASIDE_CURSOR_GENERATION_H

#include "wlr_compat.hpp"

#include <new>
#include <stdint.h>

extern "C" {
#include <wlr/types/wlr_output.h>
#include <wlr/util/addon.h>
}

// Counts hardware cursor image changes per output. The tearing path compares
// it with the value at the last commit, because a texture address alone can
// be reused when an image is replaced and restored between two frames.
// Header-only: the TTY code that sets cursor images does not link the scene.
namespace seaside::cursor_generation {

struct Counter {
    struct wlr_addon addon;
    uint64_t value;
};

inline void destroy(struct wlr_addon *addon) noexcept {
    Counter *counter = wl_container_of(addon, counter, addon);
    wlr_addon_finish(&counter->addon);
    delete counter;
}

inline const struct wlr_addon_interface counter_impl = {
    .name = "seaside-cursor-generation",
    .destroy = destroy,
};
inline const char owner = 0;

inline Counter *find(struct wlr_output *output) noexcept {
    struct wlr_addon *addon = wlr_addon_find(&output->addons, &owner, &counter_impl);
    if (!addon) {
        return nullptr;
    }
    Counter *counter = wl_container_of(addon, counter, addon);
    return counter;
}

} // namespace seaside::cursor_generation

// Zero until the first image is set through seaside_output_cursor_set_buffer.
inline uint64_t seaside_output_cursor_generation(struct wlr_output *output) noexcept {
    const auto *counter = seaside::cursor_generation::find(output);
    return counter ? counter->value : 0;
}

// wlr_output_cursor_set_buffer that also advances the output's generation.
inline bool seaside_output_cursor_set_buffer(struct wlr_output_cursor *cursor,
                                             struct wlr_buffer *buffer, int32_t hotspot_x,
                                             int32_t hotspot_y) noexcept {
    namespace generation = seaside::cursor_generation;
    struct wlr_output *output = cursor->output;
    generation::Counter *counter = generation::find(output);
    if (!counter) {
        counter = new (std::nothrow) generation::Counter{};
        if (counter) {
            wlr_addon_init(&counter->addon, &output->addons, &generation::owner,
                           &generation::counter_impl);
        }
    }
    if (counter) {
        counter->value++;
    }
    return wlr_output_cursor_set_buffer(cursor, buffer, hotspot_x, hotspot_y);
}

#endif
