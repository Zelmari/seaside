#pragma once

#include <stdint.h>
#include <wlr/config.h>

struct wlr_renderer;
struct wlr_texture;

// Filters an already composited XRGB8888 target. False selects the regular
// texture-readback and software filter.
#if WLR_HAS_GLES2_RENDERER
bool seaside_blur_filter_gles(wlr_texture *texture, int radius, int passes, uint32_t *pixels);
// True if this renderer can wait for a client's explicit sync point.
bool seaside_blur_waits_gles(wlr_renderer *renderer);
// Waits until nothing drawn so far still reads a client's buffer. Does nothing
// with another renderer.
void seaside_blur_finish_gles(wlr_renderer *renderer);
#else
inline bool seaside_blur_filter_gles(wlr_texture *, int, int, uint32_t *) {
    return false;
}
inline bool seaside_blur_waits_gles(wlr_renderer *) {
    return false;
}
inline void seaside_blur_finish_gles(wlr_renderer *) {}
#endif
