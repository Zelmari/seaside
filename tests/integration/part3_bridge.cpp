#include "part3_bridge.hpp"
#include "wlr_compat.hpp"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <type_traits>
#include <unistd.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/render/gles2.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
}

constexpr int OUTPUT_WIDTH = 160, OUTPUT_HEIGHT = 90, CLIENT_WIDTH = 16, CLIENT_HEIGHT = 8;
static const uint32_t CLIENT_RGB = 0x335577;

struct part3_output {
    struct wlr_output *output;
    struct wl_listener commit;
    struct wl_listener destroy;
    struct part3_output_snapshot snapshot;
    struct part3_output_pixel sample;
    unsigned sample_x, sample_y;
    bool sample_pixel;
    bool listening;
    bool render_locked;
    bool has_previous_pixels;
    uint32_t previous_pixels[OUTPUT_HEIGHT][OUTPUT_WIDTH];
};
static_assert(std::is_standard_layout_v<part3_output>);

static void output_commit(struct wl_listener *listener, void *data) noexcept {
    struct part3_output *observer = wl_container_of(listener, observer, commit);
    const auto *event = static_cast<const wlr_output_event_commit *>(data);
    if ((event->state->committed & WLR_OUTPUT_STATE_DAMAGE) &&
        pixman_region32_not_empty(&event->state->damage)) {
        auto &snapshot = observer->snapshot;
        ++snapshot.damaged_frames;
        const auto *bounds = pixman_region32_extents(&event->state->damage);
        snapshot.damage_left = bounds->x1;
        snapshot.damage_top = bounds->y1;
        snapshot.damage_right = bounds->x2;
        snapshot.damage_bottom = bounds->y2;
        int count;
        const auto *rects = pixman_region32_rectangles(&event->state->damage, &count);
        for (int i = 0; i < count; ++i) {
            snapshot.damaged_pixels +=
                static_cast<unsigned>((rects[i].x2 - rects[i].x1) * (rects[i].y2 - rects[i].y1));
        }
    }
    if (!(event->state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        return;
    }
    void *pixels;
    uint32_t format;
    size_t stride;
    struct wlr_buffer *buffer = event->state->buffer;
    if (!buffer) {
        observer->snapshot.invalid_frames++;
        return;
    }
    const bool mapped = wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                                         &pixels, &format, &stride);
    uint32_t readback[OUTPUT_HEIGHT][OUTPUT_WIDTH];
    if (!mapped) {
        if (buffer->width != OUTPUT_WIDTH || buffer->height != OUTPUT_HEIGHT) {
            observer->snapshot.invalid_frames++;
            return;
        }
        auto *client_buffer = wlr_client_buffer_get(buffer);
        auto *texture = client_buffer ? client_buffer->texture
                                      : wlr_texture_from_buffer(observer->output->renderer, buffer);
        format = DRM_FORMAT_ARGB8888;
        stride = sizeof(readback[0]);
        const wlr_texture_read_pixels_options options{.data = readback,
                                                      .format = format,
                                                      .stride = sizeof(readback[0]),
                                                      .dst_x = 0,
                                                      .dst_y = 0,
                                                      .src_box = {}};
        const bool ok = texture && wlr_texture_read_pixels(texture, &options);
        if (!client_buffer) {
            wlr_texture_destroy(texture);
        }
        if (!ok) {
            observer->snapshot.invalid_frames++;
            return;
        }
        pixels = readback;
    }
    bool black = true;
    bool client = true;
    if ((format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888) ||
        buffer->width != OUTPUT_WIDTH || buffer->height != OUTPUT_HEIGHT ||
        stride < OUTPUT_WIDTH * sizeof(uint32_t)) {
        black = false;
        client = false;
    } else {
        uint64_t hash = 14695981039346656037ull;
        const unsigned width = (unsigned)(CLIENT_WIDTH * observer->output->scale + 0.5f);
        const unsigned height = (unsigned)(CLIENT_HEIGHT * observer->output->scale + 0.5f);
        for (unsigned y = 0; y < OUTPUT_HEIGHT; y++) {
            for (unsigned x = 0; x < OUTPUT_WIDTH; x++) {
                uint32_t pixel;
                memcpy(&pixel, (const unsigned char *)pixels + y * stride + x * sizeof(pixel),
                       sizeof(pixel));
                pixel &= 0xFFFFFF;
                if (observer->has_previous_pixels && pixel != observer->previous_pixels[y][x]) {
                    ++observer->snapshot.changed_pixels;
                    if ((event->state->committed & WLR_OUTPUT_STATE_DAMAGE) &&
                        !pixman_region32_contains_point(&event->state->damage, static_cast<int>(x),
                                                        static_cast<int>(y), nullptr)) {
                        ++observer->snapshot.changes_outside_damage;
                    }
                }
                observer->previous_pixels[y][x] = pixel;
                hash = (hash ^ pixel) * 1099511628211ull;
                if (observer->sample_pixel && x == observer->sample_x && y == observer->sample_y) {
                    observer->sample.frames++;
                    observer->sample.rgb = pixel;
                }
                black = black && pixel == 0;
                const uint32_t expected = x < width && y < height ? CLIENT_RGB : 0;
                client = client && pixel == expected;
            }
        }
        observer->snapshot.pixel_hash = hash;
        observer->has_previous_pixels = true;
    }
    if (mapped)
        wlr_buffer_end_data_ptr_access(buffer);
    if (black) {
        observer->snapshot.black_frames++;
    } else if (client) {
        observer->snapshot.client_frames++;
    } else {
        observer->snapshot.invalid_frames++;
    }
}

static void output_destroyed(struct wl_listener *listener, void *data) noexcept {
    (void)data;
    struct part3_output *observer = wl_container_of(listener, observer, destroy);
    if (observer->render_locked) {
        wlr_output_lock_attach_render(observer->output, false);
        observer->render_locked = false;
    }
    wl_list_remove(&observer->commit.link);
    wl_list_remove(&observer->destroy.link);
    observer->listening = false;
    observer->output = nullptr;
}

struct wlr_backend *part3_headless_backend_create(struct wl_display *display) {
    return wlr_headless_backend_create(wl_display_get_event_loop(display));
}

struct wlr_renderer *part3_pixman_renderer_create(void) {
    return wlr_pixman_renderer_create();
}

struct wlr_renderer *part3_render_node_renderer(const char *path) {
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    auto *renderer = drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER
                         ? wlr_gles2_renderer_create_with_drm_fd(fd)
                         : nullptr;
    close(fd);
    return renderer;
}

struct part3_output *part3_output_create(struct wl_display *display, struct wlr_backend *backend,
                                         struct wlr_allocator *allocator,
                                         struct wlr_renderer *renderer, int refresh) {
    auto *observer = static_cast<part3_output *>(calloc(1, sizeof(part3_output)));
    if (!observer) {
        return nullptr;
    }
    observer->output = wlr_headless_add_output(backend, OUTPUT_WIDTH, OUTPUT_HEIGHT);
    if (!observer->output || !wlr_output_init_render(observer->output, allocator, renderer)) {
        part3_output_destroy(observer);
        return nullptr;
    }
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, OUTPUT_WIDTH, OUTPUT_HEIGHT, refresh);
    bool committed = wlr_output_commit_state(observer->output, &state);
    wlr_output_state_finish(&state);
    if (!committed) {
        part3_output_destroy(observer);
        return nullptr;
    }
    wlr_output_create_global(observer->output, display);
    observer->commit.notify = output_commit;
    observer->destroy.notify = output_destroyed;
    wl_signal_add(&observer->output->events.commit, &observer->commit);
    wl_signal_add(&observer->output->events.destroy, &observer->destroy);
    observer->listening = true;
    /* Pixel assertions require the actual composed output, not a client-sized
     * direct-scanout buffer plus backend destination metadata. This lock is
     * test-only and does not select production rendering or cursor policy. */
    wlr_output_lock_attach_render(observer->output, true);
    observer->render_locked = true;
    return observer;
}

struct wlr_output *part3_output_handle(struct part3_output *output) {
    return output ? output->output : nullptr;
}

void part3_output_allow_scanout(struct part3_output *output) {
    if (output->render_locked) {
        wlr_output_lock_attach_render(output->output, false);
        output->render_locked = false;
    }
}

void part3_output_damage_whole(struct part3_output *output) {
    pixman_region32_t damage;
    int width, height;
    wlr_output_transformed_resolution(output->output, &width, &height);
    pixman_region32_init_rect(&damage, 0, 0, width, height);
    wlr_output_event_damage event{output->output, &damage};
    wl_signal_emit_mutable(&output->output->events.damage, &event);
    pixman_region32_fini(&damage);
}

bool part3_output_set_mode(struct part3_output *output, int width, int height) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_custom_mode(&state, width, height, output->output->refresh);
    const bool committed = wlr_output_commit_state(output->output, &state);
    wlr_output_state_finish(&state);
    return committed;
}

bool part3_output_set_scale(struct part3_output *output, float scale) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_scale(&state, scale);
    bool committed = wlr_output_commit_state(output->output, &state);
    wlr_output_state_finish(&state);
    return committed;
}

bool part3_output_set_enabled(struct part3_output *output, bool enabled) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, enabled);
    const bool committed = wlr_output_commit_state(output->output, &state);
    wlr_output_state_finish(&state);
    return committed;
}

bool part3_output_set_transform(struct part3_output *output, int transform) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_transform(&state, (enum wl_output_transform)transform);
    const bool committed = wlr_output_commit_state(output->output, &state);
    wlr_output_state_finish(&state);
    return committed;
}

struct part3_input {
    struct wlr_keyboard keyboard;
    struct wlr_pointer pointer;
};

static const struct wlr_keyboard_impl keyboard_impl = {.name = "fixture", .led_update = nullptr};
static const struct wlr_pointer_impl pointer_impl = {.name = "fixture"};

struct part3_input *part3_input_create(struct wlr_backend *backend) {
    auto *input = static_cast<part3_input *>(calloc(1, sizeof(part3_input)));
    if (!input) {
        return nullptr;
    }
    wlr_keyboard_init(&input->keyboard, &keyboard_impl, "fixture keyboard");
    wlr_pointer_init(&input->pointer, &pointer_impl, "fixture pointer");
    wl_signal_emit_mutable(&backend->events.new_input, &input->keyboard.base);
    wl_signal_emit_mutable(&backend->events.new_input, &input->pointer.base);
    return input;
}

void part3_input_destroy(struct part3_input *input) {
    if (input) {
        wlr_pointer_finish(&input->pointer);
        wlr_keyboard_finish(&input->keyboard);
        free(input);
    }
}

void part3_input_key(struct part3_input *input, uint32_t code, bool pressed) {
    struct wlr_keyboard_key_event event = {
        .time_msec = 10,
        .keycode = code,
        .update_state = true,
        .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
    };
    wlr_keyboard_notify_key(&input->keyboard, &event);
}

void part3_input_button(struct part3_input *input, uint32_t code, bool pressed) {
    struct wlr_pointer_button_event event = {
        .pointer = &input->pointer,
        .time_msec = 10,
        .button = code,
        .state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED,
    };
    wlr_pointer_notify_button(&input->pointer, &event);
    wl_signal_emit_mutable(&input->pointer.events.frame, &input->pointer);
}

void part3_input_relative(struct part3_input *input, double dx, double dy, double raw_x,
                          double raw_y) {
    struct wlr_pointer_motion_event event = {
        .pointer = &input->pointer,
        .time_msec = 10,
        .delta_x = dx,
        .delta_y = dy,
        .unaccel_dx = raw_x,
        .unaccel_dy = raw_y,
    };
    wl_signal_emit_mutable(&input->pointer.events.motion, &event);
    wl_signal_emit_mutable(&input->pointer.events.frame, &input->pointer);
}

void part3_input_absolute(struct part3_input *input, double x, double y) {
    struct wlr_pointer_motion_absolute_event event = {
        .pointer = &input->pointer,
        .time_msec = 10,
        .x = x,
        .y = y,
    };
    wl_signal_emit_mutable(&input->pointer.events.motion_absolute, &event);
    wl_signal_emit_mutable(&input->pointer.events.frame, &input->pointer);
}

struct part3_output_snapshot part3_output_get_snapshot(struct part3_output *output) {
    return output ? output->snapshot : part3_output_snapshot{};
}

bool part3_seat_has_drag(const struct wlr_seat *seat) {
    return seat && seat->drag != nullptr;
}

bool part3_output_sample_pixel(struct part3_output *output, unsigned x, unsigned y) {
    if (!output || !output->output || x >= OUTPUT_WIDTH || y >= OUTPUT_HEIGHT) {
        return false;
    }
    output->sample_x = x;
    output->sample_y = y;
    output->sample = part3_output_pixel{};
    output->sample_pixel = true;
    wlr_output_schedule_frame(output->output);
    return true;
}

struct part3_output_pixel part3_output_get_pixel(struct part3_output *output) {
    return output ? output->sample : part3_output_pixel{};
}

void part3_output_destroy(struct part3_output *output) {
    if (!output) {
        return;
    }
    if (output->output) {
        wlr_output_destroy(output->output);
    }
    free(output);
}
