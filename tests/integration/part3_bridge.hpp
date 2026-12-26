#ifndef SEASIDE_PART3_BRIDGE_H
#define SEASIDE_PART3_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>

struct wl_display;
struct wlr_backend;
struct wlr_renderer;
struct wlr_allocator;
struct wlr_output;
struct wlr_seat;
struct part3_output;
struct part3_input;

struct part3_output_snapshot {
    unsigned black_frames;
    unsigned client_frames;
    unsigned invalid_frames;
    unsigned damaged_frames;
    unsigned damaged_pixels;
    int damage_left, damage_top, damage_right, damage_bottom;
    uint64_t pixel_hash;
    unsigned changed_pixels;
    unsigned changes_outside_damage;
};

struct part3_output_pixel {
    unsigned frames;
    uint32_t rgb;
};

struct wlr_backend *part3_headless_backend_create(struct wl_display *display);
struct wlr_renderer *part3_pixman_renderer_create(void);
struct wlr_renderer *part3_render_node_renderer(const char *path);
struct part3_output *part3_output_create(struct wl_display *display, struct wlr_backend *backend,
                                         struct wlr_allocator *allocator,
                                         struct wlr_renderer *renderer, int refresh = 60000);
struct wlr_output *part3_output_handle(struct part3_output *output);
void part3_output_allow_scanout(struct part3_output *output);
void part3_output_damage_whole(struct part3_output *output);
bool part3_output_set_mode(struct part3_output *output, int width, int height);
bool part3_output_set_scale(struct part3_output *output, float scale);
bool part3_output_set_transform(struct part3_output *output, int transform);
bool part3_output_set_enabled(struct part3_output *output, bool enabled);
struct part3_input *part3_input_create(struct wlr_backend *backend);
void part3_input_destroy(struct part3_input *input);
void part3_input_key(struct part3_input *input, uint32_t code, bool pressed);
void part3_input_button(struct part3_input *input, uint32_t code, bool pressed);
void part3_input_relative(struct part3_input *input, double dx, double dy, double raw_x,
                          double raw_y);
void part3_input_absolute(struct part3_input *input, double x, double y);
bool part3_seat_has_drag(const struct wlr_seat *seat);
/* Makes the next frames fail. The compositor repeats a failed frame once. */
void part8_reject_next_frame(struct wlr_output *output, unsigned count = 1);
void part8_reject_frame_now(struct wlr_output *output);
struct part3_output_snapshot part3_output_get_snapshot(struct part3_output *output);
bool part3_output_sample_pixel(struct part3_output *output, unsigned x, unsigned y);
struct part3_output_pixel part3_output_get_pixel(struct part3_output *output);
void part3_output_destroy(struct part3_output *output);

#endif
