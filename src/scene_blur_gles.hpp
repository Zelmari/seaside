#pragma once

#include <stdint.h>
#include <wlr/config.h>

struct wlr_texture;

// Filters an already composited XRGB8888 target. False selects the regular
// texture-readback and software filter.
#if WLR_HAS_GLES2_RENDERER
bool seaside_blur_filter_gles(wlr_texture *texture, int radius, int passes, uint32_t *pixels);
#else
inline bool seaside_blur_filter_gles(wlr_texture *, int, int, uint32_t *) {
    return false;
}
#endif
