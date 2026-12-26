#ifndef SEASIDE_WINDOW_CAPTURE_H
#define SEASIDE_WINDOW_CAPTURE_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct wl_display;
struct wlr_allocator;
struct wlr_ext_image_capture_source_v1;
struct wlr_ext_image_copy_capture_manager_v1;
struct wlr_render_texture_options;
struct wlr_renderer;
struct wlr_xdg_toplevel;
struct seaside_window_capture;
struct seaside_window_source;
struct seaside_window_capture_info;

typedef bool (*seaside_window_cursor_fn)(void *data, double pixel_scale_x, double pixel_scale_y,
                                         struct wlr_render_texture_options *cursor);

/* All calls belong to the display thread. Destroy sources before the manager
 * and tear the manager down before the borrowed display and renderer. */
struct seaside_window_capture *
seaside_window_capture_create(struct wl_display *display, struct wlr_allocator *allocator,
                              struct wlr_renderer *renderer,
                              struct wlr_ext_image_copy_capture_manager_v1 *copy);
void seaside_window_capture_destroy(struct seaside_window_capture *capture);
struct seaside_window_source *seaside_window_capture_map(struct seaside_window_capture *capture,
                                                         struct wlr_xdg_toplevel *toplevel,
                                                         bool presented,
                                                         seaside_window_cursor_fn cursor,
                                                         void *cursor_data);
void seaside_window_capture_unmap(struct seaside_window_source *source);
void seaside_window_capture_commit(struct seaside_window_source *source);
/* Tells clients that list capturable windows about a new title or app ID. */
void seaside_window_capture_update_text(struct seaside_window_source *source);
/* Null without a source. */
const char *seaside_window_capture_identifier(const struct seaside_window_source *source);
bool seaside_window_capture_get_info(const struct seaside_window_source *source,
                                     struct seaside_window_capture_info *info);
void seaside_window_capture_presented(struct seaside_window_source *source, bool presented);
void seaside_window_capture_cursor_changed(struct seaside_window_capture *capture);
/* While paused, no window's pixels or titles leave: running captures get no
 * frames and new ones are refused. Afterwards, resume every source. */
void seaside_window_capture_pause(struct seaside_window_capture *capture, bool paused);
void seaside_window_capture_resume(struct seaside_window_source *source);
/* The source a capture session would drive. Benchmarks use it directly. */
struct wlr_ext_image_capture_source_v1 *
seaside_window_capture_source(struct seaside_window_source *source);
/* Makes a client's title or app ID safe to pass on: printable UTF-8 on one
 * line, cut to fit. A null input gives an empty string. */
enum { SEASIDE_WINDOW_TEXT_SIZE = 513 };
void seaside_window_sanitize_text(char out[SEASIDE_WINDOW_TEXT_SIZE], const char *input);
bool seaside_window_capture_client_ready(const struct seaside_window_capture *capture, pid_t pid,
                                         uid_t uid);

#endif
