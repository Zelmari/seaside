#ifndef SEASIDE_WLROOTS_BRIDGE_HPP
#define SEASIDE_WLROOTS_BRIDGE_HPP

#include <stdbool.h>

struct wl_display;
struct wlr_allocator;
struct wlr_backend;
struct wlr_compositor;
struct wlr_linux_dmabuf_v1;
struct wlr_renderer;
struct wlr_surface;
struct wlr_linux_drm_syncobj_surface_v1_state;

extern "C" {

struct wlr_allocator *seaside_wlr_allocator_create(struct wlr_backend *backend,
                                                   struct wlr_renderer *renderer);
bool seaside_wlr_renderer_init_display(struct wlr_renderer *renderer, struct wl_display *display,
                                       struct wlr_backend *backend,
                                       struct wlr_linux_dmabuf_v1 **dmabuf);
struct wlr_compositor *seaside_wlr_compositor_create(struct wl_display *display,
                                                     struct wlr_renderer *renderer);
bool seaside_wlr_backend_start(struct wlr_backend *backend);
void seaside_wlr_backend_destroy(struct wlr_backend *backend);
void seaside_wlr_allocator_destroy(struct wlr_allocator *allocator);
void seaside_wlr_renderer_destroy(struct wlr_renderer *renderer);
struct wlr_linux_drm_syncobj_surface_v1_state *
seaside_wlr_attachment_sync(struct wlr_surface *surface);
}

bool seaside_wlr_surface_waits_for_sync_replacement(struct wlr_surface *surface);
bool seaside_wlr_has_explicit_attachments();
const char *seaside_wlr_renderer_name(struct wlr_renderer *renderer);
// "high", "medium" or "low" as EGL reports the GLES renderer context; null for
// other renderers or when the driver does not expose context priority.
const char *seaside_wlr_renderer_priority(struct wlr_renderer *renderer);

#endif
