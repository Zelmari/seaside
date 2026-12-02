
#include "output_capture.hpp"
#include "capture_dmabuf_fixture.hpp"
#include "capture_fence_fixture.hpp"
#include "capture_gpu_gate.hpp"
#include "scene_bridge.hpp"
#include "tearing-control-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "window_screenshot.hpp"
#include "wlr_compat.hpp"

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <atomic>
#include <chrono>
#include <drm_fourcc.h>
#include <errno.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <png.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>
#include <wayland-server-core.h>
extern "C" {
#include <wlr/backend/drm.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pass.h>
#include <wlr/render/pixman.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
}
#include <xf86drm.h>

enum { WIDTH = 48, HEIGHT = 42, CURSOR_SIZE = 4 };
static const uint32_t BACKGROUND_RGB = 0x00ff00;
static const uint32_t CURSOR_RGB = 0xff0000;
static const uint32_t SECOND_RGB = 0x0000ff;

// The headless backend presents real buffers synchronously. Model a driver
// that advertises async flips but rejects them for this fullscreen workload.
static struct wlr_output *tearing_output;
static bool reject_tearing, count_flips;
static unsigned async_flips, sync_flips;
static unsigned texture_readbacks;

extern "C" {
bool __real_wlr_texture_read_pixels(wlr_texture *, const wlr_texture_read_pixels_options *);
bool __wrap_wlr_texture_read_pixels(wlr_texture *texture,
                                    const wlr_texture_read_pixels_options *options) {
    ++texture_readbacks;
    return __real_wlr_texture_read_pixels(texture, options);
}
bool __real_wlr_output_is_drm(struct wlr_output *output);
bool __wrap_wlr_output_is_drm(struct wlr_output *output) {
    return (output && output == tearing_output) || __real_wlr_output_is_drm(output);
}

int __real_drmGetCap(int fd, uint64_t capability, uint64_t *value);
int __wrap_drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    if (fd == -1 && tearing_output &&
        (capability == DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP || capability == DRM_CAP_ASYNC_PAGE_FLIP)) {
        *value = 1;
        return 0;
    }
    return __real_drmGetCap(fd, capability, value);
}

bool __real_wlr_output_commit_state(struct wlr_output *output,
                                    const struct wlr_output_state *state);
bool __wrap_wlr_output_commit_state(struct wlr_output *output,
                                    const struct wlr_output_state *state) {
    if (count_flips && output == tearing_output && state->buffer) {
        if (state->tearing_page_flip) {
            async_flips++;
            if (reject_tearing) {
                return false;
            }
            struct wlr_output_state accepted = *state;
            accepted.tearing_page_flip = false;
            return __real_wlr_output_commit_state(output, &accepted);
        }
        sync_flips++;
    }
    return __real_wlr_output_commit_state(output, state);
}
}

struct listed_window {
    struct ext_foreign_toplevel_handle_v1 *handle;
    char title[600], app_id[600], identifier[64];
    bool done, closed;
};

struct CaptureFixture {
    struct wl_display *server;
    struct wl_display *client;
    struct wlr_backend *backend;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wlr_output *output;
    struct wlr_output_cursor *cursor;
    seaside::OutputCapture *capture;
    struct wl_listener output_frame;
    struct wl_registry *registry;
    struct wl_shm *shm;
    struct wl_output *client_output;
    struct wl_output *other_output;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wp_viewporter *viewporter;
    struct wp_tearing_control_manager_v1 *tearing;
    struct xdg_wm_base *shell;
    struct ext_foreign_toplevel_list_v1 *list;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *window_manager;
    struct zxdg_output_manager_v1 *layout_manager;
    struct zxdg_output_v1 *layout_output;
    struct ext_output_image_capture_source_manager_v1 *output_manager;
    struct ext_image_copy_capture_manager_v1 *copy_manager;
    struct zwlr_screencopy_manager_v1 *legacy_manager;
    uint32_t legacy_name;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    DmaFeedback dma_feedback;
    struct ext_image_capture_source_v1 *source;
    uint32_t output_name;
    uint32_t other_name;
    int32_t layout_x, layout_y, layout_width, layout_height;
    bool layout_named, layout_done;
    bool render_failed;
    bool blue_output;
    bool patterned_output;
    bool empty_output_damage;
    struct wlr_buffer *fixed_primary;
    struct wlr_drm_syncobj_timeline *explicit_primary;
    struct listed_window windows[3];
};

static_assert(std::is_standard_layout_v<CaptureFixture>);

struct capture_client {
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    struct wl_buffer *buffer;
    uint32_t *pixels;
    size_t mapped;
    uint32_t width, height, format;
    uint32_t dma_format;
    bool constrained, stopped, ready, failed, full_damage, timestamp;
};

template <typename Cleanup> struct ScopeExit {
    Cleanup cleanup;
    ~ScopeExit() noexcept { cleanup(); }
};

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "capture check failed at %d: %s\n", __LINE__, #condition);             \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

static bool transfer_messages(CaptureFixture *fixture) noexcept {
    if ((wl_display_flush(fixture->client) < 0 && errno != EAGAIN) ||
        wl_event_loop_dispatch(wl_display_get_event_loop(fixture->server), 5) < 0) {
        return false;
    }
    wl_display_flush_clients(fixture->server);
    if (wl_display_dispatch_pending(fixture->client) < 0 ||
        wl_display_prepare_read(fixture->client) < 0) {
        return false;
    }
    struct pollfd fd = {.fd = wl_display_get_fd(fixture->client), .events = POLLIN, .revents = 0};
    if (poll(&fd, 1, 0) == 1 && (fd.revents & POLLIN)) {
        return wl_display_read_events(fixture->client) >= 0 &&
               wl_display_dispatch_pending(fixture->client) >= 0;
    }
    wl_display_cancel_read(fixture->client);
    return fd.revents == 0;
}

static void sync_done(void *data, struct wl_callback *callback, uint32_t serial) noexcept {
    (void)serial;
    *static_cast<bool *>(data) = true;
    wl_callback_destroy(callback);
}

static const struct wl_callback_listener sync_listener = {.done = sync_done};

static bool pump_until(CaptureFixture *fixture, const bool *ready) noexcept {
    for (unsigned i = 0; !*ready && i < 400; ++i) {
        if (fixture->render_failed || !transfer_messages(fixture)) {
            return false;
        }
    }
    return *ready;
}

static bool sync_client(CaptureFixture *fixture) noexcept {
    bool ready = false;
    struct wl_callback *callback = wl_display_sync(fixture->client);
    if (!callback) {
        return false;
    }
    wl_callback_add_listener(callback, &sync_listener, &ready);
    if (!pump_until(fixture, &ready)) {
        wl_callback_destroy(callback);
        return false;
    }
    return true;
}

static void window_closed(void *data, struct ext_foreign_toplevel_handle_v1 *handle) noexcept {
    (void)handle;
    static_cast<listed_window *>(data)->closed = true;
}

static void window_done(void *data, struct ext_foreign_toplevel_handle_v1 *handle) noexcept {
    (void)handle;
    static_cast<listed_window *>(data)->done = true;
}

static void window_title(void *data, struct ext_foreign_toplevel_handle_v1 *handle,
                         const char *title) noexcept {
    (void)handle;
    auto *window = static_cast<listed_window *>(data);
    snprintf(window->title, sizeof(window->title), "%s", title);
}

static void window_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *handle,
                              const char *identifier) noexcept {
    (void)handle;
    auto *window = static_cast<listed_window *>(data);
    snprintf(window->identifier, sizeof(window->identifier), "%s", identifier);
}

static void window_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *handle,
                          const char *app_id) noexcept {
    (void)handle;
    auto *window = static_cast<listed_window *>(data);
    snprintf(window->app_id, sizeof(window->app_id), "%s", app_id);
}

static const struct ext_foreign_toplevel_handle_v1_listener window_listener = {
    .closed = window_closed,
    .done = window_done,
    .title = window_title,
    .app_id = window_app_id,
    .identifier = window_identifier,
};

static void foreign_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list,
                             struct ext_foreign_toplevel_handle_v1 *handle) noexcept {
    (void)list;
    auto *fixture = static_cast<CaptureFixture *>(data);
    for (size_t i = 0; i < sizeof(fixture->windows) / sizeof(fixture->windows[0]); ++i) {
        struct listed_window *window = &fixture->windows[i];
        if (!window->handle) {
            window->handle = handle;
            ext_foreign_toplevel_handle_v1_add_listener(handle, &window_listener, window);
            return;
        }
    }
    ext_foreign_toplevel_handle_v1_destroy(handle);
    fixture->render_failed = true;
}

static void foreign_finished(void *data, struct ext_foreign_toplevel_list_v1 *list) noexcept {
    (void)data;
    (void)list;
}

static const struct ext_foreign_toplevel_list_v1_listener list_listener = {
    .toplevel = foreign_toplevel,
    .finished = foreign_finished,
};

static void registry_add(void *data, struct wl_registry *registry, uint32_t name,
                         const char *interface, uint32_t version) noexcept {
    (void)version;
    auto *fixture = static_cast<CaptureFixture *>(data);
    if (strcmp(interface, wl_shm_interface.name) == 0) {
        fixture->shm =
            static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        if (!fixture->client_output) {
            fixture->client_output =
                static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 4));
            fixture->output_name = name;
        } else {
            fixture->other_output =
                static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 4));
            fixture->other_name = name;
        }
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        fixture->layout_manager = static_cast<zxdg_output_manager_v1 *>(
            wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, 2));
    } else if (strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) == 0) {
        fixture->output_manager =
            static_cast<ext_output_image_capture_source_manager_v1 *>(wl_registry_bind(
                registry, name, &ext_output_image_capture_source_manager_v1_interface, 1));
    } else if (strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
        fixture->copy_manager = static_cast<ext_image_copy_capture_manager_v1 *>(
            wl_registry_bind(registry, name, &ext_image_copy_capture_manager_v1_interface, 1));
    } else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        fixture->legacy_name = name;
        fixture->legacy_manager = static_cast<zwlr_screencopy_manager_v1 *>(
            wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, 3));
    } else if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        fixture->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
            wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, 4));
    } else if (strcmp(interface, wl_compositor_interface.name) == 0) {
        fixture->compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        fixture->viewporter = static_cast<wp_viewporter *>(
            wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
    } else if (strcmp(interface, wp_tearing_control_manager_v1_interface.name) == 0) {
        fixture->tearing = static_cast<wp_tearing_control_manager_v1 *>(
            wl_registry_bind(registry, name, &wp_tearing_control_manager_v1_interface, 1));
    } else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
        fixture->subcompositor = static_cast<wl_subcompositor *>(
            wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        fixture->shell =
            static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
    } else if (strcmp(interface, ext_foreign_toplevel_list_v1_interface.name) == 0) {
        fixture->list = static_cast<ext_foreign_toplevel_list_v1 *>(
            wl_registry_bind(registry, name, &ext_foreign_toplevel_list_v1_interface, 1));
        ext_foreign_toplevel_list_v1_add_listener(fixture->list, &list_listener, fixture);
    } else if (strcmp(interface,
                      ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) == 0) {
        fixture->window_manager =
            static_cast<ext_foreign_toplevel_image_capture_source_manager_v1 *>(wl_registry_bind(
                registry, name, &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
                1));
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) noexcept {
    (void)registry;
    auto *fixture = static_cast<CaptureFixture *>(data);
    if (fixture->client_output && fixture->output_name == name) {
        if (fixture->layout_output) {
            zxdg_output_v1_destroy(fixture->layout_output);
            fixture->layout_output = nullptr;
        }
        wl_output_release(fixture->client_output);
        fixture->client_output = nullptr;
    } else if (fixture->other_output && fixture->other_name == name) {
        wl_output_release(fixture->other_output);
        fixture->other_output = nullptr;
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_add,
    .global_remove = registry_remove,
};

static void layout_position(void *data, struct zxdg_output_v1 *output, int32_t x,
                            int32_t y) noexcept {
    (void)output;
    auto *fixture = static_cast<CaptureFixture *>(data);
    fixture->layout_x = x;
    fixture->layout_y = y;
}

static void layout_size(void *data, struct zxdg_output_v1 *output, int32_t width,
                        int32_t height) noexcept {
    (void)output;
    auto *fixture = static_cast<CaptureFixture *>(data);
    fixture->layout_width = width;
    fixture->layout_height = height;
}

static void layout_done(void *data, struct zxdg_output_v1 *output) noexcept {
    (void)output;
    auto *fixture = static_cast<CaptureFixture *>(data);
    fixture->layout_done = true;
}

static void layout_name(void *data, struct zxdg_output_v1 *output, const char *name) noexcept {
    (void)output;
    auto *fixture = static_cast<CaptureFixture *>(data);
    fixture->layout_named = fixture->output && strcmp(name, fixture->output->name) == 0;
}

static void layout_description(void *data, struct zxdg_output_v1 *output,
                               const char *description) noexcept {
    (void)data;
    (void)output;
    (void)description;
}

static const struct zxdg_output_v1_listener layout_listener = {
    .logical_position = layout_position,
    .logical_size = layout_size,
    .done = layout_done,
    .name = layout_name,
    .description = layout_description,
};

static bool verify_layout(CaptureFixture *fixture) noexcept {
    if (!fixture->layout_manager || !fixture->client_output || fixture->layout_output) {
        return false;
    }
    fixture->layout_done = false;
    fixture->layout_named = false;
    fixture->layout_x = -1;
    fixture->layout_y = -1;
    fixture->layout_width = 0;
    fixture->layout_height = 0;
    fixture->layout_output =
        zxdg_output_manager_v1_get_xdg_output(fixture->layout_manager, fixture->client_output);
    if (!fixture->layout_output) {
        return false;
    }
    zxdg_output_v1_add_listener(fixture->layout_output, &layout_listener, fixture);
    return pump_until(fixture, &fixture->layout_done) && fixture->layout_named &&
           fixture->layout_x == 0 && fixture->layout_y == 0 && fixture->layout_width == WIDTH &&
           fixture->layout_height == HEIGHT;
}

static void render_output(struct wl_listener *listener, void *data) noexcept {
    CaptureFixture *fixture = wl_container_of(listener, fixture, output_frame);
    auto *output = static_cast<wlr_output *>(data);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    if (fixture->fixed_primary) {
        wlr_output_state_set_buffer(&state, fixture->fixed_primary);
        fixture->render_failed = !wlr_output_commit_state(output, &state);
        if (fixture->explicit_primary && !fixture->render_failed) {
            // Headless doesn't implement an IN_FENCE_FD. Supply the equivalent
            // commit notification, then let its real presentation event fire.
            wlr_output_state_set_wait_timeline(&state, fixture->explicit_primary, 1);
            wlr_output_event_commit commit{.output = output, .when = {}, .state = &state};
            wl_signal_emit_mutable(&output->events.commit, &commit);
        }
        wlr_output_state_finish(&state);
        return;
    }
    if (fixture->empty_output_damage) {
        pixman_region32_t damage;
        pixman_region32_init(&damage);
        wlr_output_state_set_damage(&state, &damage);
        pixman_region32_fini(&damage);
    }
    struct wlr_render_pass *pass = wlr_output_begin_render_pass(output, &state, nullptr);
    if (!pass) {
        fixture->render_failed = true;
    } else {
        wlr_render_rect_options options{};
        options.box.width = WIDTH;
        options.box.height = HEIGHT;
        options.color.a = 1;
        if (fixture->blue_output) {
            options.color.b = 1;
        } else {
            options.color.g = 1;
        }
        wlr_render_pass_add_rect(pass, &options);
        if (fixture->patterned_output) {
            options.box = {6, 31, 3, 3};
            options.color = {0, 0, 1, 1};
            wlr_render_pass_add_rect(pass, &options);
        }
        fixture->render_failed =
            !wlr_render_pass_submit(pass) || !wlr_output_commit_state(output, &state);
    }
    wlr_output_state_finish(&state);
}

static bool stage_cursor(CaptureFixture *fixture) noexcept {
    struct wlr_buffer *buffer = wlr_allocator_create_buffer(
        fixture->allocator, CURSOR_SIZE, CURSOR_SIZE, &fixture->output->swapchain->format);
    if (!buffer) {
        return false;
    }
    struct wlr_render_pass *pass =
        wlr_renderer_begin_buffer_pass(fixture->renderer, buffer, nullptr);
    if (pass) {
        wlr_render_rect_options options{};
        options.box.width = CURSOR_SIZE;
        options.box.height = CURSOR_SIZE;
        options.color.r = 1;
        options.color.a = 1;
        wlr_render_pass_add_rect(pass, &options);
    }
    const bool rendered = pass && wlr_render_pass_submit(pass);
    if (rendered) {
        fixture->cursor = wlr_output_cursor_create(fixture->output);
    }
    const bool ok = fixture->cursor && wlr_output_cursor_move(fixture->cursor, 12, 21) &&
                    wlr_output_cursor_set_buffer(fixture->cursor, buffer, 1, 1);
    wlr_buffer_drop(buffer);
    return ok && fixture->output->hardware_cursor == fixture->cursor;
}

static bool add_output(CaptureFixture *fixture) noexcept {
    fixture->output = wlr_headless_add_output(fixture->backend, WIDTH, HEIGHT);
    if (!fixture->output) {
        return false;
    }
    fixture->output_frame.notify = render_output;
    wl_signal_add(&fixture->output->events.frame, &fixture->output_frame);

    if (!wlr_output_init_render(fixture->output, fixture->allocator, fixture->renderer)) {
        return false;
    }
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, WIDTH, HEIGHT, 60000);
    const bool committed = wlr_output_commit_state(fixture->output, &state);
    wlr_output_state_finish(&state);
    if (!committed || !stage_cursor(fixture)) {
        return false;
    }
    wlr_output_create_global(fixture->output, fixture->server);
    return true;
}

static bool set_output_power(struct wlr_output *output, bool enabled) noexcept {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, enabled);
    bool committed = wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    return committed;
}

static void remove_output(CaptureFixture *fixture) noexcept {
    if (fixture->output) {
        wl_list_remove(&fixture->output_frame.link);
        wlr_output_destroy(fixture->output);
        fixture->output = nullptr;
        fixture->cursor = nullptr;
    }
}

static void on_buffer_size(void *data, struct ext_image_copy_capture_session_v1 *session,
                           uint32_t width, uint32_t height) noexcept {
    (void)session;
    auto *client = static_cast<capture_client *>(data);
    client->width = width;
    client->height = height;
}

static void on_shm_format(void *data, struct ext_image_copy_capture_session_v1 *session,
                          uint32_t format) noexcept {
    (void)session;
    auto *client = static_cast<capture_client *>(data);
    client->format = format;
}

static void on_constraints(void *data, struct ext_image_copy_capture_session_v1 *session) noexcept {
    (void)session;
    auto *client = static_cast<capture_client *>(data);
    client->constrained = true;
}

static void on_stopped(void *data, struct ext_image_copy_capture_session_v1 *session) noexcept {
    (void)session;
    auto *client = static_cast<capture_client *>(data);
    client->stopped = true;
}

static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    .buffer_size = on_buffer_size,
    .shm_format = on_shm_format,
    .dmabuf_device = nullptr,
    .dmabuf_format = nullptr,
    .done = on_constraints,
    .stopped = on_stopped,
};

static bool start_session(CaptureFixture *fixture, struct capture_client *client,
                          uint32_t options) noexcept {
    client->format = UINT32_MAX;
    client->session = ext_image_copy_capture_manager_v1_create_session(fixture->copy_manager,
                                                                       fixture->source, options);
    if (!client->session) {
        return false;
    }
    ext_image_copy_capture_session_v1_add_listener(client->session, &session_listener, client);
    return true;
}

static bool create_buffer(CaptureFixture *fixture, struct capture_client *client) noexcept {
    if (client->width == 0 || client->height == 0 || client->width > 128 || client->height > 128 ||
        (client->format != WL_SHM_FORMAT_XRGB8888 && client->format != WL_SHM_FORMAT_ARGB8888)) {
        return false;
    }
    const int32_t width = (int32_t)client->width;
    const int32_t height = (int32_t)client->height;
    const int32_t stride = width * (int32_t)sizeof(uint32_t);
    const int32_t size = stride * height;
    int fd = memfd_create("seaside-capture-fixture", MFD_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    if (ftruncate(fd, size) < 0) {
        close(fd);
        return false;
    }
    void *mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        close(fd);
        return false;
    }
    client->pixels = static_cast<uint32_t *>(mapping);
    client->mapped = size;
    struct wl_shm_pool *pool = wl_shm_create_pool(fixture->shm, fd, size);
    close(fd);
    if (!pool) {
        return false;
    }
    client->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, client->format);
    wl_shm_pool_destroy(pool);
    return client->buffer != nullptr;
}

static void on_transform(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                         uint32_t transform) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->failed |= transform != WL_OUTPUT_TRANSFORM_NORMAL;
}

static void on_damage(void *data, struct ext_image_copy_capture_frame_v1 *frame, int32_t x,
                      int32_t y, int32_t width, int32_t height) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->full_damage |=
        x == 0 && y == 0 && width == (int32_t)client->width && height == (int32_t)client->height;
}

static void on_time(void *data, struct ext_image_copy_capture_frame_v1 *frame, uint32_t sec_hi,
                    uint32_t sec_lo, uint32_t nsec) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->timestamp = (sec_hi || sec_lo || nsec) && nsec < 1000000000U;
}

static void on_ready(void *data, struct ext_image_copy_capture_frame_v1 *frame) noexcept {
    auto *client = static_cast<capture_client *>(data);
    client->ready = true;
    client->frame = nullptr;
    ext_image_copy_capture_frame_v1_destroy(frame);
}

static void on_failed(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                      uint32_t reason) noexcept {
    auto *client = static_cast<capture_client *>(data);
    fprintf(stderr, "capture frame failed with reason %u\n", reason);
    client->failed = true;
    client->ready = true;
    client->frame = nullptr;
    ext_image_copy_capture_frame_v1_destroy(frame);
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    .transform = on_transform,
    .damage = on_damage,
    .presentation_time = on_time,
    .ready = on_ready,
    .failed = on_failed,
};

static bool request_capture(struct capture_client *client) noexcept {
    client->ready = false;
    client->full_damage = false;
    client->timestamp = false;
    client->frame = ext_image_copy_capture_session_v1_create_frame(client->session);
    if (!client->frame) {
        return false;
    }
    ext_image_copy_capture_frame_v1_add_listener(client->frame, &frame_listener, client);
    ext_image_copy_capture_frame_v1_attach_buffer(client->frame, client->buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(client->frame, 0, 0, (int32_t)client->width,
                                                  (int32_t)client->height);
    ext_image_copy_capture_frame_v1_capture(client->frame);
    return true;
}

static bool check_pixels(const struct capture_client *client, bool cursors, int x, int y) noexcept {
    if (client->failed || !client->full_damage || !client->timestamp) {
        return false;
    }
    for (int row = 0; row < HEIGHT; ++row) {
        for (int column = 0; column < WIDTH; ++column) {
            const bool inside = cursors && row >= y - 1 && row < y - 1 + CURSOR_SIZE &&
                                column >= x - 1 && column < x - 1 + CURSOR_SIZE;
            const uint32_t want = inside ? CURSOR_RGB : BACKGROUND_RGB;
            const uint32_t actual = client->pixels[row * WIDTH + column] & 0xffffff;
            if (actual != want) {
                fprintf(stderr, "capture pixel at (%d,%d) expected %06x, got %06x\n", column, row,
                        want, actual);
                return false;
            }
        }
    }
    return true;
}

static void release_buffer(struct capture_client *client) noexcept {
    if (client->buffer) {
        wl_buffer_destroy(client->buffer);
        client->buffer = nullptr;
    }
    if (client->pixels) {
        munmap(client->pixels, client->mapped);
        client->pixels = nullptr;
    }
}

static void finish_session(struct capture_client *client) noexcept {
    if (client->frame) {
        ext_image_copy_capture_frame_v1_destroy(client->frame);
    }
    if (client->session) {
        ext_image_copy_capture_session_v1_destroy(client->session);
    }
    release_buffer(client);
    *client = {};
}

static bool capture_pair(CaptureFixture *fixture, struct capture_client *hidden,
                         struct capture_client *embedded, int x, int y) noexcept {
    return request_capture(hidden) && request_capture(embedded) &&
           pump_until(fixture, &hidden->ready) && pump_until(fixture, &embedded->ready) &&
           check_pixels(hidden, false, x, y) && check_pixels(embedded, true, x, y) &&
           fixture->output->hardware_cursor == fixture->cursor &&
           fixture->output->software_cursor_locks == 0 && fixture->output->attach_render_locks == 1;
}

static bool plain_frame(const struct capture_client *client, uint32_t rgb) noexcept {
    if (!client->ready || client->failed || !client->timestamp || !client->full_damage) {
        return false;
    }
    for (size_t i = 0; i < (size_t)client->width * client->height; ++i) {
        if ((client->pixels[i] & 0xffffff) != rgb) {
            return false;
        }
    }
    return true;
}

static bool check_two_outputs(CaptureFixture *fixture) noexcept {
    CaptureFixture second{};
    second.server = fixture->server;
    second.backend = fixture->backend;
    second.allocator = fixture->allocator;
    second.renderer = fixture->renderer;
    second.blue_output = true;
    struct capture_client first_frames{}, second_frames{};
    struct ext_image_capture_source_v1 *first_source = nullptr;
    const ScopeExit cleanup{[&] noexcept {
        finish_session(&first_frames);
        finish_session(&second_frames);
        if (first_source) {
            if (fixture->source) {
                ext_image_capture_source_v1_destroy(fixture->source);
            }
            fixture->source = first_source;
        }
        remove_output(&second);
    }};

    CHECK(add_output(&second));
    CHECK(fixture->capture->add_output(second.output, WIDTH, -3));
    CHECK(sync_client(fixture) && sync_client(fixture) && fixture->other_output);
    CHECK(start_session(fixture, &first_frames, 0));
    first_source = fixture->source;
    fixture->source = ext_output_image_capture_source_manager_v1_create_source(
        fixture->output_manager, fixture->other_output);
    CHECK(fixture->source && start_session(fixture, &second_frames, 0));
    CHECK(pump_until(fixture, &first_frames.constrained) && create_buffer(fixture, &first_frames));
    CHECK(pump_until(fixture, &second_frames.constrained) &&
          create_buffer(fixture, &second_frames));
    CHECK(request_capture(&first_frames) && request_capture(&second_frames));
    CHECK(pump_until(fixture, &first_frames.ready) && plain_frame(&first_frames, BACKGROUND_RGB));
    CHECK(pump_until(fixture, &second_frames.ready) && plain_frame(&second_frames, SECOND_RGB));
    // A frame requested while asleep resumes on the same source after wake.
    CHECK(set_output_power(second.output, false) && sync_client(fixture));
    CHECK(!second_frames.stopped && request_capture(&second_frames));
    CHECK(request_capture(&first_frames) && pump_until(fixture, &first_frames.ready) &&
          plain_frame(&first_frames, BACKGROUND_RGB));
    CHECK(!second_frames.ready && !second_frames.failed);
    CHECK(set_output_power(second.output, true));
    wlr_output_schedule_frame(second.output);
    CHECK(pump_until(fixture, &second_frames.ready) && !second_frames.failed);
    second.blue_output = false;
    CHECK(request_capture(&second_frames));
    CHECK(pump_until(fixture, &second_frames.ready) && plain_frame(&second_frames, BACKGROUND_RGB));
    remove_output(&second);
    CHECK(pump_until(fixture, &second_frames.stopped) && !first_frames.stopped);
    CHECK(request_capture(&first_frames) && pump_until(fixture, &first_frames.ready) &&
          plain_frame(&first_frames, BACKGROUND_RGB));
    return !second.render_failed;
}

struct painted_window {
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    int32_t width, height;
    bool configured;
};

static void xdg_configure(void *data, struct xdg_surface *surface, uint32_t serial) noexcept {
    static_cast<painted_window *>(data)->configured = true;
    xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener xdg_listener = {.configure = xdg_configure};

static void top_configure(void *data, struct xdg_toplevel *toplevel, int32_t width, int32_t height,
                          struct wl_array *states) noexcept {
    (void)toplevel;
    (void)states;
    auto *window = static_cast<painted_window *>(data);
    window->width = width;
    window->height = height;
}

static const xdg_toplevel_listener top_listener = {
    .configure = top_configure,
    .close = nullptr,
    .configure_bounds = nullptr,
    .wm_capabilities = nullptr,
};

static bool paint_pattern(CaptureFixture *fixture, struct wl_surface *surface, uint32_t width,
                          uint32_t height, uint32_t rgb, bool quadrants) noexcept {
    capture_client paint{};
    paint.width = width;
    paint.height = height;
    paint.format = WL_SHM_FORMAT_XRGB8888;
    if (!create_buffer(fixture, &paint)) {
        release_buffer(&paint);
        return false;
    }
    for (size_t y = 0; y < height; ++y) {
        for (size_t x = 0; x < width; ++x) {
            uint32_t value = rgb;
            if (quadrants) {
                value = x < width / 2 ? (y < height / 2 ? CURSOR_RGB : SECOND_RGB)
                                      : (y < height / 2 ? BACKGROUND_RGB : 0xffff00);
            }
            paint.pixels[y * width + x] = value;
        }
    }
    wl_surface_attach(surface, paint.buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, (int32_t)width, (int32_t)height);
    wl_surface_commit(surface);
    release_buffer(&paint);
    return true;
}

static bool paint(CaptureFixture *fixture, struct wl_surface *surface, uint32_t width,
                  uint32_t height, uint32_t rgb) noexcept {
    return paint_pattern(fixture, surface, width, height, rgb, false);
}

static bool map_painted_window(CaptureFixture *fixture, struct painted_window *window,
                               const char *name, uint32_t rgb) noexcept {
    window->surface = wl_compositor_create_surface(fixture->compositor);
    if (!window->surface) {
        return false;
    }
    window->xdg = xdg_wm_base_get_xdg_surface(fixture->shell, window->surface);
    if (!window->xdg) {
        return false;
    }
    window->toplevel = xdg_surface_get_toplevel(window->xdg);
    if (!window->toplevel) {
        return false;
    }
    xdg_surface_add_listener(window->xdg, &xdg_listener, window);
    xdg_toplevel_add_listener(window->toplevel, &top_listener, window);
    xdg_toplevel_set_title(window->toplevel, name);
    xdg_toplevel_set_app_id(window->toplevel, "seaside-capture-fixture");
    wl_surface_commit(window->surface);
    return pump_until(fixture, &window->configured) && paint(fixture, window->surface, 20, 14, rgb);
}

static void close_painted_window(struct painted_window *window) noexcept {
    if (window->toplevel) {
        xdg_toplevel_destroy(window->toplevel);
    }
    if (window->xdg) {
        xdg_surface_destroy(window->xdg);
    }
    if (window->surface) {
        wl_surface_destroy(window->surface);
    }
    *window = {};
}

struct window_placement {
    struct seaside_scene_bridge *scene;
    uint64_t next_id;
};

static void place_window(struct seaside_scene_bridge *scene, uint64_t id, int x, int y,
                         bool visible) noexcept {
    seaside_scene_window_placement placement{};
    placement.geometry = {x, y, 20, 14};
    placement.output = {0, 0, WIDTH, HEIGHT};
    placement.clip = {0, 0, WIDTH, HEIGHT};
    placement.stacking = id;
    placement.visible = visible;
    seaside_scene_place_window(scene, id, &placement);
}

static uint64_t window_event(void *data, const struct seaside_scene_window_event *event) noexcept {
    auto *placement = static_cast<window_placement *>(data);
    if (event->kind == SEASIDE_WINDOW_CREATED) {
        return ++placement->next_id;
    }
    if (event->kind == SEASIDE_WINDOW_MAPPED) {
        place_window(placement->scene, event->id, 2, 3, true);
    }
    return 0;
}

static bool pump_for(CaptureFixture *fixture, long milliseconds) noexcept {
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
        return false;
    }
    do {
        if (!transfer_messages(fixture) || clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            return false;
        }
    } while ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 <
             milliseconds);
    return true;
}

static void legacy_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t format,
                          uint32_t width, uint32_t height, uint32_t stride) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->format = format;
    client->width = width;
    client->height = height;
    client->failed |= format != WL_SHM_FORMAT_XRGB8888 || stride != width * sizeof(uint32_t);
}

static void legacy_flags(void *data, struct zwlr_screencopy_frame_v1 *frame,
                         uint32_t flags) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->failed |= flags != 0;
}

static void legacy_ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t sec_hi,
                         uint32_t sec_lo, uint32_t nsec) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->timestamp = (sec_hi || sec_lo || nsec) && nsec < 1000000000U;
    client->ready = true;
}

static void legacy_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->failed = true;
    client->ready = true;
}

static void legacy_damage(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t x,
                          uint32_t y, uint32_t width, uint32_t height) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->full_damage = x == 0 && y == 0 && width == client->width && height == client->height;
}

static void legacy_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t format,
                          uint32_t width, uint32_t height) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->failed |= client->dma_format || client->constrained || width != client->width ||
                      height != client->height;
    client->dma_format = format;
}

static void legacy_buffers_done(void *data, struct zwlr_screencopy_frame_v1 *frame) noexcept {
    (void)frame;
    auto *client = static_cast<capture_client *>(data);
    client->constrained = true;
}

static const struct zwlr_screencopy_frame_v1_listener legacy_listener = {
    .buffer = legacy_buffer,
    .flags = legacy_flags,
    .ready = legacy_ready,
    .failed = legacy_failed,
    .damage = legacy_damage,
    .linux_dmabuf = legacy_dmabuf,
    .buffer_done = legacy_buffers_done,
};

static struct zwlr_screencopy_frame_v1 *legacy_region(CaptureFixture *fixture,
                                                      struct capture_client *client) noexcept {
    client->constrained = client->ready = client->failed = client->full_damage = false;
    client->dma_format = DRM_FORMAT_INVALID;
    struct zwlr_screencopy_frame_v1 *frame = zwlr_screencopy_manager_v1_capture_output_region(
        fixture->legacy_manager, 1, fixture->client_output, 23, 28, 8, 8);
    if (frame) {
        zwlr_screencopy_frame_v1_add_listener(frame, &legacy_listener, client);
    }
    return frame;
}

static bool check_legacy_capture(CaptureFixture *fixture, bool expect_dmabuf = false) noexcept {
    struct capture_client buffer{};
    struct zwlr_screencopy_frame_v1 *frame = nullptr;
    const ScopeExit cleanup{[&] noexcept {
        fixture->empty_output_damage = false;
        if (frame) {
            zwlr_screencopy_frame_v1_destroy(frame);
        }
        release_buffer(&buffer);
    }};

    CHECK(fixture->legacy_manager && wlr_output_cursor_move(fixture->cursor, 25, 30));
    fixture->empty_output_damage = true;
    frame = legacy_region(fixture, &buffer);
    CHECK(frame && pump_until(fixture, &buffer.constrained));
    CHECK(!buffer.failed && (buffer.dma_format != DRM_FORMAT_INVALID) == expect_dmabuf &&
          buffer.width == 8 && buffer.height == 8 && create_buffer(fixture, &buffer));
    zwlr_screencopy_frame_v1_copy_with_damage(frame, buffer.buffer);
    CHECK(pump_until(fixture, &buffer.ready) && !buffer.failed && buffer.full_damage &&
          buffer.timestamp);
    CHECK((buffer.pixels[9] & 0xffffff) == CURSOR_RGB &&
          (buffer.pixels[0] & 0xffffff) == BACKGROUND_RGB &&
          (buffer.pixels[63] & 0xffffff) == BACKGROUND_RGB);
    zwlr_screencopy_frame_v1_destroy(frame);

    frame = legacy_region(fixture, &buffer);
    CHECK(frame && pump_until(fixture, &buffer.constrained));
    zwlr_screencopy_frame_v1_copy_with_damage(frame, buffer.buffer);
    CHECK(pump_for(fixture, 50) && !buffer.ready && fixture->output->attach_render_locks == 1);
    CHECK(wlr_output_cursor_move(fixture->cursor, 29, 33));
    fixture->capture->cursor_changed();
    CHECK(pump_until(fixture, &buffer.ready) && !buffer.failed && buffer.full_damage &&
          (buffer.pixels[9] & 0xffffff) == BACKGROUND_RGB &&
          (buffer.pixels[37] & 0xffffff) == CURSOR_RGB);
    CHECK(fixture->output->attach_render_locks == 0 &&
          fixture->output->hardware_cursor == fixture->cursor &&
          fixture->output->software_cursor_locks == 0);
    zwlr_screencopy_frame_v1_destroy(frame);

    frame = legacy_region(fixture, &buffer);
    CHECK(frame && pump_until(fixture, &buffer.constrained));
    zwlr_screencopy_frame_v1_copy_with_damage(frame, buffer.buffer);
    CHECK(sync_client(fixture) && fixture->output->attach_render_locks == 1);
    zwlr_screencopy_frame_v1_destroy(frame);
    frame = nullptr;
    CHECK(sync_client(fixture) && fixture->output->attach_render_locks == 0 && !buffer.ready);
    return true;
}

static bool check_legacy_versions(CaptureFixture *fixture) noexcept {
    for (uint32_t version : {1u, 2u}) {
        auto *manager = static_cast<zwlr_screencopy_manager_v1 *>(
            wl_registry_bind(fixture->registry, fixture->legacy_name,
                             &zwlr_screencopy_manager_v1_interface, version));
        capture_client client{};
        auto *frame = zwlr_screencopy_manager_v1_capture_output(manager, 0, fixture->client_output);
        zwlr_screencopy_frame_v1_add_listener(frame, &legacy_listener, &client);
        zwlr_screencopy_manager_v1_destroy(manager);
        const ScopeExit cleanup{[&] noexcept {
            zwlr_screencopy_frame_v1_destroy(frame);
            release_buffer(&client);
        }};
        CHECK(sync_client(fixture) && !client.constrained && !client.dma_format &&
              client.width == WIDTH && client.height == HEIGHT && create_buffer(fixture, &client));
        zwlr_screencopy_frame_v1_copy(frame, client.buffer);
        CHECK(pump_until(fixture, &client.ready) && !client.failed && client.timestamp &&
              (client.pixels[0] & 0xffffff) == BACKGROUND_RGB);
    }
    return true;
}

static const wl_buffer_listener release_listener = {
    .release = [](void *data, wl_buffer *) { *static_cast<bool *>(data) = true; },
};

static bool wait_dma_completion(CaptureFixture *fixture) noexcept {
    for (unsigned i = 0; i < 400 && !capture_test_dma_completed(); ++i) {
        CHECK(transfer_messages(fixture));
    }
    return capture_test_dma_completed();
}

static bool check_dma_capture(CaptureFixture *fixture) noexcept {
    CHECK(wlr_output_cursor_move(fixture->cursor, 25, 30));
    bool buffer_released = false;
    capture_client client{};
    DmaTarget target;
    auto *frame = legacy_region(fixture, &client);
    const ScopeExit cleanup{[&] noexcept {
        fixture->empty_output_damage = false;
        if (frame) {
            zwlr_screencopy_frame_v1_destroy(frame);
        }
        release_buffer(&client);
    }};
    CHECK(pump_until(fixture, &client.constrained) && !client.failed && client.width == 8 &&
          client.height == 8 && client.dma_format &&
          target.allocate(fixture->dma_feedback, client.width, client.height, client.dma_format));
    client.buffer = target.export_buffer(fixture->dmabuf, DRM_FORMAT_MOD_LINEAR);
    CHECK(client.buffer);
    wl_buffer_add_listener(client.buffer, &release_listener, &buffer_released);
    const auto readbacks = texture_readbacks;
    fixture->empty_output_damage = true;
    capture_test_hold_dma_completion();
    zwlr_screencopy_frame_v1_copy(frame, client.buffer);
    CHECK(wait_dma_completion(fixture) && !client.ready && !buffer_released);
    capture_test_deliver_dma_completion();
    CHECK(pump_until(fixture, &client.ready) && !client.failed && client.timestamp &&
          target.pixels_match(BACKGROUND_RGB, CURSOR_RGB, 1, 1, CURSOR_SIZE));
    CHECK(pump_until(fixture, &buffer_released));
    zwlr_screencopy_frame_v1_destroy(frame);

    frame = legacy_region(fixture, &client);
    CHECK(pump_until(fixture, &client.constrained));
    zwlr_screencopy_frame_v1_copy_with_damage(frame, client.buffer);
    CHECK(pump_for(fixture, 50) && !client.ready);
    CHECK(wlr_output_cursor_move(fixture->cursor, 29, 33));
    fixture->capture->cursor_changed();
    CHECK(pump_until(fixture, &client.ready) && !client.failed && client.full_damage &&
          target.pixels_match(BACKGROUND_RGB, CURSOR_RGB, 5, 4, CURSOR_SIZE));
    zwlr_screencopy_frame_v1_destroy(frame);

    frame = legacy_region(fixture, &client);
    CHECK(pump_until(fixture, &client.constrained));
    buffer_released = false;
    capture_test_hold_dma_completion();
    zwlr_screencopy_frame_v1_copy(frame, client.buffer);
    CHECK(wait_dma_completion(fixture) && !client.ready);
    zwlr_screencopy_frame_v1_destroy(frame);
    frame = nullptr;
    CHECK(sync_client(fixture) && fixture->output->attach_render_locks == 0 && !buffer_released);
    capture_test_deliver_dma_completion();
    CHECK(pump_until(fixture, &buffer_released) && !client.ready);

    for (const auto fault :
         {DmaFault::begin, DmaFault::target_acquire, DmaFault::source_acquire,
          DmaFault::missing_fence, DmaFault::submit, DmaFault::publish, DmaFault::completion}) {
        frame = legacy_region(fixture, &client);
        CHECK(pump_until(fixture, &client.constrained));
        buffer_released = false;
        const unsigned drained = capture_test_dma_drains();
        const unsigned draws = capture_test_dma_submissions();
        capture_test_dma_fault(fault);
        const bool submitted = fault == DmaFault::submit || fault == DmaFault::publish ||
                               fault == DmaFault::completion;
        if (submitted) {
            capture_test_hold_dma_completion();
        }
        zwlr_screencopy_frame_v1_copy(frame, client.buffer);
        if (submitted) {
            CHECK(wait_dma_completion(fixture) && !client.ready && !buffer_released);
            capture_test_deliver_dma_completion();
        }
        CHECK(pump_until(fixture, &client.ready) && client.failed && buffer_released &&
              fixture->output->attach_render_locks == 0);
        CHECK(capture_test_dma_drains() == drained + (fault == DmaFault::missing_fence));
        CHECK(capture_test_dma_submissions() ==
              draws + (submitted || fault == DmaFault::missing_fence));
        zwlr_screencopy_frame_v1_destroy(frame);
    }

    // Size and fourcc match, but this modifier was not renderable. Failure
    // leaves the connection intact for a fresh SHM frame.
    frame = legacy_region(fixture, &client);
    CHECK(pump_until(fixture, &client.constrained));
    auto *unsupported = target.export_buffer(fixture->dmabuf, UINT64_MAX);
    CHECK(unsupported);
    zwlr_screencopy_frame_v1_copy(frame, unsupported);
    wl_buffer_destroy(unsupported);
    CHECK(pump_until(fixture, &client.ready) && client.failed &&
          fixture->output->attach_render_locks == 0 && texture_readbacks == readbacks);
    return true;
}

static std::optional<bool> check_busy_dma(CaptureFixture *fixture,
                                          std::optional<seaside::OutputCapture> &capture) {
    // Re-present existing primaries. A test producer can occupy the GPU
    // queue; output rendering must not queue behind the stalled draw.
    auto *first_primary = wlr_swapchain_acquire(fixture->output->swapchain);
    auto *second_primary = wlr_swapchain_acquire(fixture->output->swapchain);
    const ScopeExit unlock{[&] noexcept {
        fixture->fixed_primary = nullptr;
        wlr_buffer_unlock(first_primary);
        wlr_buffer_unlock(second_primary);
    }};
    CHECK(first_primary && second_primary);
    fixture->fixed_primary = first_primary;
    capture_client clients[3]{};
    DmaTarget targets[3];
    zwlr_screencopy_frame_v1 *frames[3]{};
    bool released[3]{};
    const ScopeExit cleanup{[&] noexcept {
        for (int i = 0; i < 3; ++i) {
            if (frames[i]) {
                zwlr_screencopy_frame_v1_destroy(frames[i]);
            }
            release_buffer(&clients[i]);
        }
    }};
    auto frame = [&](int i) {
        if (frames[i]) {
            zwlr_screencopy_frame_v1_destroy(frames[i]);
        }
        auto &client = clients[i];
        client.constrained = client.failed = client.ready = released[i] = false;
        client.dma_format = 0;
        frames[i] = zwlr_screencopy_manager_v1_capture_output_region(
            fixture->legacy_manager, 0, fixture->client_output, 0, 0, 8, 8);
        zwlr_screencopy_frame_v1_add_listener(frames[i], &legacy_listener, &client);
        return pump_until(fixture, &client.constrained) && !client.failed;
    };
    for (int i = 0; i < 3; ++i) {
        CHECK(frame(i) && targets[i].allocate(fixture->dma_feedback, 8, 8, clients[i].dma_format));
        clients[i].buffer = targets[i].export_buffer(fixture->dmabuf, DRM_FORMAT_MOD_LINEAR);
        CHECK(clients[i].buffer);
        wl_buffer_add_listener(clients[i].buffer, &release_listener, &released[i]);
    }
    auto *timeline = wlr_drm_syncobj_timeline_create(targets[0].drm_fd);
    CHECK(timeline);
    const ScopeExit unref{[&] noexcept {
        fixture->explicit_primary = nullptr;
        wlr_drm_syncobj_timeline_unref(timeline);
    }};
    fixture->explicit_primary = timeline;
    auto draws = capture_test_dma_submissions();
    // No materialized point; then a materialized point with an injected
    // negative sync_file status. Neither is permission to sample the primary.
    for (bool materialized : {false, true}) {
        if (materialized) {
            CHECK(wlr_drm_syncobj_timeline_signal(timeline, 1));
            capture_test_dma_fault(DmaFault::explicit_acquire);
        }
        zwlr_screencopy_frame_v1_copy(frames[0], clients[0].buffer);
        CHECK(pump_until(fixture, &clients[0].ready) && clients[0].failed && released[0] &&
              capture_test_dma_submissions() == draws);
        CHECK(frame(0));
    }
    auto gate = CaptureGpuGate::create(targets[0].drm_fd);
    if (!gate) {
        puts("SKIP: Vulkan test producer unavailable for host-controlled sync_file");
        return std::nullopt;
    }
    // A pending external reader must finish BEFORE the compositor draws.
    CHECK(targets[0].add_reader(gate->fence_fd()));
    zwlr_screencopy_frame_v1_copy(frames[0], clients[0].buffer);
    CHECK(pump_for(fixture, 40) && !clients[0].ready && !released[0] &&
          capture_test_dma_submissions() == draws);
    gate->signal();
    CHECK(pump_until(fixture, &clients[0].ready) && !clients[0].failed &&
          capture_test_dma_submissions() == draws + 1 && released[0]);
    CHECK(frame(0));
    fixture->explicit_primary = nullptr;

    // A client can leave a prior reader unfinished. Expire this acquire
    // without submitting, then accept the next request on the same buffer.
    gate = CaptureGpuGate::create(targets[0].drm_fd);
    CHECK(gate && targets[0].add_reader(gate->fence_fd()));
    draws = capture_test_dma_submissions();
    zwlr_screencopy_frame_v1_copy(frames[0], clients[0].buffer);
    CHECK(pump_until(fixture, &clients[0].ready) && clients[0].failed && released[0] &&
          capture_test_dma_submissions() == draws);
    pollfd reader{.fd = gate->fence_fd(), .events = POLLIN, .revents = 0};
    CHECK(poll(&reader, 1, 0) == 0);
    gate->signal();
    CHECK(frame(0));

    // Losing the native fence after a genuine, queued draw must synchronously
    // drain it. Release the GPU gate only after glFinish has actually begun.
    gate = CaptureGpuGate::create(targets[0].drm_fd);
    CHECK(gate);
    capture_test_block_next_draw(gate->fence_fd());
    capture_test_dma_fault(DmaFault::missing_fence);
    const unsigned drained = capture_test_dma_drains();
    {
        std::atomic_bool released_gate = false;
        std::jthread release([&](std::stop_token stop) {
            while (!stop.stop_requested() && capture_test_dma_drains() == drained) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            released_gate = true;
            gate->signal();
        });
        zwlr_screencopy_frame_v1_copy(frames[0], clients[0].buffer);
        CHECK(pump_until(fixture, &clients[0].ready) && clients[0].failed && released[0] &&
              capture_test_dma_drains() == drained + 1 && released_gate);
    }
    CHECK(frame(0));

    gate = CaptureGpuGate::create(targets[0].drm_fd);
    CHECK(gate);
    capture_test_block_next_draw(gate->fence_fd());
    draws = capture_test_dma_submissions();
    for (int i : {0, 1}) {
        fixture->fixed_primary = i ? second_primary : first_primary;
        if (i == 0) {
            capture_test_dma_fault(DmaFault::publish);
        }
        zwlr_screencopy_frame_v1_copy(frames[i], clients[i].buffer);
        for (int j = 0; capture_test_dma_submissions() != draws + i + 1 && j < 100; ++j) {
            CHECK(transfer_messages(fixture));
        }
        CHECK(capture_test_dma_submissions() == draws + i + 1 && capture_test_last_draw_pending());
    }
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_transform(&state, WL_OUTPUT_TRANSFORM_180);
    const bool committed = wlr_output_commit_state(fixture->output, &state);
    wlr_output_state_finish(&state);
    CHECK(committed && sync_client(fixture));
    // The third descriptor was invalidated, but the first two writes remain
    // charged to this output and have neither failed nor released early.
    CHECK(clients[2].failed && !clients[0].ready && !clients[1].ready && !released[0] &&
          !released[1]);
    CHECK(frame(2));
    zwlr_screencopy_frame_v1_copy(frames[2], clients[2].buffer);
    CHECK(pump_until(fixture, &clients[2].ready) && clients[2].failed &&
          capture_test_dma_submissions() == draws + 2 && capture_test_last_draw_pending());
    gate->signal();
    CHECK(pump_until(fixture, &released[0]) && pump_until(fixture, &released[1]) &&
          clients[0].failed && clients[1].failed);

    CHECK(frame(2));
    gate = CaptureGpuGate::create(targets[2].drm_fd);
    CHECK(gate);
    capture_test_block_next_draw(gate->fence_fd());
    capture_test_dma_fault(DmaFault::submit);
    zwlr_screencopy_frame_v1_copy(frames[2], clients[2].buffer);
    for (int i = 0; capture_test_dma_submissions() != draws + 3 && i < 100; ++i) {
        CHECK(transfer_messages(fixture));
    }
    CHECK(capture_test_last_draw_pending());
    std::atomic_bool signaled = false;
    std::jthread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        signaled = true;
        gate->signal();
    });
    capture.reset();
    CHECK(signaled && pump_until(fixture, &released[2]) && clients[2].failed);
    puts("busy DMA-BUF PASS pending-reader=waited timeout=no-draw explicit-source=checked "
         "missing-fence=drained pending-writes=2 transform-cap=preserved teardown=drained");
    return true;
}

static bool check_transformed_dma(CaptureFixture *fixture) noexcept {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_transform(&state, WL_OUTPUT_TRANSFORM_90);
    wlr_output_state_set_scale(&state, 2);
    const bool committed = wlr_output_commit_state(fixture->output, &state);
    wlr_output_state_finish(&state);
    CHECK(committed);
    fixture->patterned_output = true;
    capture_client client{};
    DmaTarget target;
    auto *frame = zwlr_screencopy_manager_v1_capture_output_region(
        fixture->legacy_manager, 0, fixture->client_output, -1, 2, 8, 5);
    zwlr_screencopy_frame_v1_add_listener(frame, &legacy_listener, &client);
    const ScopeExit cleanup{[&] noexcept {
        zwlr_screencopy_frame_v1_destroy(frame);
        release_buffer(&client);
    }};
    // Clipping then rotating/scaling maps the request to raw box (4,28 10x14).
    CHECK(pump_until(fixture, &client.constrained) && client.width == 10 && client.height == 14 &&
          target.allocate(fixture->dma_feedback, client.width, client.height, client.dma_format));
    client.buffer = target.export_buffer(fixture->dmabuf, DRM_FORMAT_MOD_LINEAR);
    CHECK(client.buffer);
    zwlr_screencopy_frame_v1_copy(frame, client.buffer);
    CHECK(pump_until(fixture, &client.ready) && !client.failed &&
          target.pixels_match(BACKGROUND_RGB, SECOND_RGB, 2, 3, 3));
    zwlr_screencopy_frame_v1_destroy(frame);
    frame = zwlr_screencopy_manager_v1_capture_output_region(fixture->legacy_manager, 0,
                                                             fixture->client_output, -1, 2, 8, 5);
    client.ready = client.failed = client.constrained = false;
    client.dma_format = DRM_FORMAT_INVALID;
    zwlr_screencopy_frame_v1_add_listener(frame, &legacy_listener, &client);
    CHECK(pump_until(fixture, &client.constrained));
    bool released = false;
    wl_buffer_add_listener(client.buffer, &release_listener, &released);
    capture_test_hold_dma_completion();
    zwlr_screencopy_frame_v1_copy(frame, client.buffer);
    CHECK(wait_dma_completion(fixture));
    remove_output(fixture);
    CHECK(sync_client(fixture) && !client.ready && !released);
    capture_test_deliver_dma_completion();
    CHECK(pump_until(fixture, &client.ready) && client.failed && released);
    return true;
}

static bool check_tearing(CaptureFixture *fixture, struct seaside_scene_bridge *scene,
                          struct wl_surface *surface) noexcept {
    struct wlr_output *plugged = nullptr;
    struct wp_tearing_control_v1 *hint =
        wp_tearing_control_manager_v1_get_tearing_control(fixture->tearing, surface);
    const ScopeExit cleanup{[&] noexcept {
        if (plugged) {
            wlr_output_destroy(plugged);
        }
        tearing_output = fixture->output;
        if (hint) {
            wp_tearing_control_v1_destroy(hint);
        }
        count_flips = false;
        seaside_scene_set_render_policy(scene, true, false, false, 4500);
        place_window(scene, 1, 2, 3, true);
    }};

    CHECK(hint);
    wp_tearing_control_v1_set_presentation_hint(hint,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    seaside_scene_window_placement fullscreen{};
    fullscreen.geometry = {0, 0, WIDTH, HEIGHT};
    fullscreen.output = {0, 0, WIDTH, HEIGHT};
    fullscreen.stacking = 3;
    fullscreen.visible = true;
    fullscreen.fullscreen = true;
    seaside_scene_place_window(scene, 1, &fullscreen);
    seaside_scene_set_render_policy(scene, true, true, false, 4500);
    count_flips = reject_tearing = true;
    for (unsigned i = 0; i < 6; i++) {
        CHECK(paint(fixture, surface, WIDTH, HEIGHT, i) && pump_for(fixture, 50));
    }
    fprintf(stderr, "Fullscreen async rejection: async=%u synchronized=%u\n", async_flips,
            sync_flips);
    CHECK(async_flips == 1 && sync_flips >= 6);
    // Changing output configuration retries async once even with the same
    // surface and hint, and tearing stays synchronized after a second rejection.
    struct wlr_output_state state;
    for (unsigned i = 0; i < 2; i++) {
        wlr_output_state_init(&state);
        if (i == 0) {
            wlr_output_state_set_custom_mode(&state, WIDTH, HEIGHT, 75000);
        } else {
            wlr_output_state_set_scale(&state, 1.25f);
        }
        bool configured = wlr_output_commit_state(fixture->output, &state);
        wlr_output_state_finish(&state);
        CHECK(configured);
        unsigned attempts = async_flips;
        CHECK(paint(fixture, surface, WIDTH, HEIGHT, i) && pump_for(fixture, 50));
        CHECK(paint(fixture, surface, WIDTH, HEIGHT, i + 1) && pump_for(fixture, 50));
        CHECK(async_flips == attempts + 1);
    }
    wlr_output_state_init(&state);
    wlr_output_state_set_scale(&state, 1);
    wlr_output_state_set_custom_mode(&state, WIDTH, HEIGHT, 60000);
    bool restored = wlr_output_commit_state(fixture->output, &state);
    wlr_output_state_finish(&state);
    CHECK(restored && paint(fixture, surface, WIDTH, HEIGHT, 0) && pump_for(fixture, 50));
    // Move the same fullscreen surface onto a newly hotplugged monitor. It
    // can present asynchronously regardless of the first monitor's rejection.
    plugged = wlr_headless_add_output(fixture->backend, WIDTH, HEIGHT);
    CHECK(plugged && wlr_output_init_render(plugged, fixture->allocator, fixture->renderer));
    CHECK(set_output_power(plugged, true));
    tearing_output = plugged;
    CHECK(seaside_scene_add_output(scene, plugged) &&
          seaside_scene_place_output(scene, plugged, WIDTH, 0));
    fullscreen.output.x = fullscreen.geometry.x = WIDTH;
    seaside_scene_place_window(scene, 1, &fullscreen);
    unsigned prior = async_flips;
    reject_tearing = false;
    CHECK(paint(fixture, surface, WIDTH, HEIGHT, 0) && pump_for(fixture, 50));
    CHECK(async_flips > prior);
    wlr_output_destroy(plugged);
    plugged = nullptr;
    tearing_output = fixture->output;
    fullscreen.output.x = fullscreen.geometry.x = 0;
    seaside_scene_place_window(scene, 1, &fullscreen);
    reject_tearing = true;
    CHECK(paint(fixture, surface, WIDTH, HEIGHT, 0) && pump_for(fixture, 50));
    prior = async_flips;
    // Changing the active hint permits another attempt.
    wp_tearing_control_v1_set_presentation_hint(hint,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
    CHECK(paint(fixture, surface, WIDTH, HEIGHT, SECOND_RGB) && pump_for(fixture, 50));
    reject_tearing = false;
    wp_tearing_control_v1_set_presentation_hint(hint,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    CHECK(paint(fixture, surface, WIDTH, HEIGHT, CURSOR_RGB) && pump_for(fixture, 50));
    CHECK(async_flips > prior);
    return true;
}

static bool check_window_png(CaptureFixture *fixture, const seaside_window_capture_info &info,
                             uint32_t rgb) {
    char staging[] = "/tmp/seaside-window-png-XXXXXX";
    CHECK(mkdtemp(staging));
    const std::filesystem::path directory(staging);
    const ScopeExit remove{[&] noexcept {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }};
    const auto path = directory / "wayland-test";
    const auto output = directory / "window.png";
    CHECK(wl_display_add_socket(fixture->server, path.c_str()) == 0);
    std::atomic<bool> done = false;
    bool saved = false;
    std::jthread screenshot([&] {
        auto result = seaside::save_window_screenshot(
            path.string(), info.identifier, info.width, info.height, output.string(),
            [] { return std::expected<void, std::string>{}; });
        saved = result.has_value();
        if (!saved)
            fprintf(stderr, "%s\n", result.error().c_str());
        done = true;
    });
    while (!done)
        CHECK(pump_for(fixture, 10));
    screenshot.join();
    CHECK(saved);
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    const ScopeExit cleanup{[&] noexcept { png_image_free(&image); }};
    CHECK(png_image_begin_read_from_file(&image, output.c_str()));
    CHECK(image.width == static_cast<uint32_t>(info.width) &&
          image.height == static_cast<uint32_t>(info.height));
    image.format = PNG_FORMAT_RGB;
    std::vector<uint8_t> pixels(PNG_IMAGE_SIZE(image));
    CHECK(png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr));
    for (size_t i = 0; i < pixels.size(); i += 3) {
        const uint32_t color = static_cast<uint32_t>(pixels[i]) << 16 |
                               static_cast<uint32_t>(pixels[i + 1]) << 8 | pixels[i + 2];
        CHECK(color == rgb);
    }
    return true;
}

static bool check_selected_window(CaptureFixture *fixture, bool screenshot) noexcept {
    struct painted_window selected{}, occluding{};
    struct seaside_scene_bridge *scene = seaside_scene_create(fixture->server);
    window_placement placement{.scene = scene, .next_id = 0};
    struct capture_client window{}, painted{}, stale{};
    struct wl_surface *child = nullptr;
    struct wl_subsurface *subsurface = nullptr;
    struct wp_viewport *viewport = nullptr;
    struct ext_image_capture_source_v1 *selected_source = nullptr, *stale_source = nullptr;
    struct wl_callback *idle_callback = nullptr, *hidden_callback = nullptr;
    bool fences_enabled = false;
    bool idle_frame = false, hidden_frame = false;
    const ScopeExit cleanup{[&] noexcept {
        if (hidden_callback && !hidden_frame) {
            wl_callback_destroy(hidden_callback);
        }
        if (idle_callback && !idle_frame) {
            wl_callback_destroy(idle_callback);
        }
        if (viewport) {
            wp_viewport_destroy(viewport);
        }
        if (subsurface) {
            wl_subsurface_destroy(subsurface);
        }
        if (child) {
            wl_surface_destroy(child);
        }
        finish_session(&window);
        finish_session(&painted);
        finish_session(&stale);
        if (stale_source) {
            ext_image_capture_source_v1_destroy(stale_source);
        }
        if (selected_source) {
            ext_image_capture_source_v1_destroy(selected_source);
            fixture->source = nullptr;
        }
        close_painted_window(&selected);
        close_painted_window(&occluding);
        seaside_scene_destroy(scene);
        if (fences_enabled) {
            capture_test_disable_fences(fixture->renderer);
        }
    }};

    CHECK(scene && wlr_compositor_create(fixture->server, 6, fixture->renderer));
    CHECK(wlr_subcompositor_create(fixture->server) && wlr_viewporter_create(fixture->server));
    CHECK(seaside_scene_enable_window_capture(scene, fixture->allocator, fixture->renderer,
                                              fixture->capture->copy_manager()));
    wl_list_remove(&fixture->output_frame.link);
    wl_list_init(&fixture->output_frame.link);
    tearing_output = fixture->output;
    CHECK(seaside_scene_add_output(scene, fixture->output));
    CHECK(seaside_scene_place_output(scene, fixture->output, 0, 0));
    seaside_scene_set_window_handler(scene, window_event, &placement);
    CHECK(!seaside_scene_window_capture_client_ready(scene, getpid(), getuid()));
    CHECK(sync_client(fixture) && sync_client(fixture));
    CHECK(fixture->compositor && fixture->subcompositor && fixture->shell &&
          fixture->window_manager && fixture->list && fixture->viewporter);
    CHECK(seaside_scene_window_capture_client_ready(scene, getpid(), getuid()));
    CHECK(!seaside_scene_window_capture_client_ready(scene, getpid(), getuid() + 1));
    CHECK(!seaside_scene_window_capture_client_ready(scene, getpid() + 1, getuid()));

    const uint32_t selected_rgb = 0xa84819;
    CHECK(map_painted_window(fixture, &selected, "selected", selected_rgb));
    CHECK(map_painted_window(fixture, &occluding, "overlap", SECOND_RGB));
    CHECK(pump_until(fixture, &fixture->windows[0].done) &&
          pump_until(fixture, &fixture->windows[1].done));
    CHECK(placement.next_id == 2 && strcmp(fixture->windows[0].title, "selected") == 0 &&
          strcmp(fixture->windows[1].title, "overlap") == 0 &&
          strcmp(fixture->windows[0].identifier, fixture->windows[1].identifier) != 0);
    char identifier[sizeof(fixture->windows[0].identifier)];
    memcpy(identifier, fixture->windows[0].identifier, sizeof(identifier));
    seaside_window_capture_info original{}, competing{}, geometry{};
    CHECK(seaside_scene_get_window_capture_info(scene, 1, &original));
    CHECK(seaside_scene_get_window_capture_info(scene, 2, &competing));
    CHECK(strcmp(original.identifier, identifier) == 0 && original.width == 20 &&
          original.height == 14 && original.surface.width == 20 && original.surface.height == 14 &&
          original.frame_id != competing.frame_id);
    fixture->windows[0].done = false;
    xdg_toplevel_set_title(selected.toplevel, "two\nlines\x1b\xe2\x80\xa8 \xce\xbb");
    xdg_toplevel_set_app_id(selected.toplevel, "app\t\xe2\x80\xaeid");
    CHECK(pump_until(fixture, &fixture->windows[0].done) && sync_client(fixture));
    CHECK(strcmp(fixture->windows[0].title, "two lines   \xce\xbb") == 0);
    CHECK(strcmp(fixture->windows[0].app_id, "app  id") == 0);
    char long_title[900];
    memset(long_title, 'x', sizeof(long_title) - 1);
    memcpy(long_title + 511, "\xe2\x82\xac", 3);
    long_title[sizeof(long_title) - 1] = '\0';
    fixture->windows[0].done = false;
    xdg_toplevel_set_title(selected.toplevel, long_title);
    CHECK(pump_until(fixture, &fixture->windows[0].done));
    CHECK(strlen(fixture->windows[0].title) == 511 &&
          strcmp(fixture->windows[0].identifier, identifier) == 0);

    CHECK(fixture->tearing && check_tearing(fixture, scene, selected.surface));
    CHECK(paint(fixture, selected.surface, 20, 14, selected_rgb) && sync_client(fixture));

    selected_source = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
        fixture->window_manager, fixture->windows[0].handle);
    CHECK(selected_source);
    ext_image_capture_source_v1_destroy(fixture->source);
    fixture->source = selected_source;
    CHECK(start_session(fixture, &window, 0));
    CHECK(pump_until(fixture, &window.constrained) && window.width == 20 && window.height == 14 &&
          create_buffer(fixture, &window));
    CHECK(request_capture(&window) && pump_until(fixture, &window.ready) &&
          plain_frame(&window, selected_rgb));
    CHECK(
        start_session(fixture, &painted, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS));
    CHECK(pump_until(fixture, &painted.constrained) && create_buffer(fixture, &painted));
    CHECK(wlr_output_cursor_move(fixture->cursor, 8, 9));
    seaside_scene_capture_pointer(scene, 8, 9);
    CHECK(request_capture(&painted) && pump_until(fixture, &painted.ready) &&
          plain_frame(&painted, selected_rgb));
    // Once the pointer is over the selected view, only the opted-in session
    // receives the private cursor sprite. The physical cursor remains in use.
    place_window(scene, 2, 24, 19, true);
    CHECK(wlr_output_cursor_move(fixture->cursor, 9, 10));
    seaside_scene_capture_pointer(scene, 9, 10);
    CHECK(request_capture(&painted) && request_capture(&window));
    CHECK(pump_until(fixture, &painted.ready) && !painted.failed &&
          (painted.pixels[6 * painted.width + 6] & 0xffffff) == CURSOR_RGB &&
          (painted.pixels[5 * painted.width + 5] & 0xffffff) == selected_rgb);
    CHECK(pump_until(fixture, &window.ready) && plain_frame(&window, selected_rgb) &&
          fixture->output->hardware_cursor == fixture->cursor &&
          fixture->output->software_cursor_locks == 0);
    // A rotated 2x buffer has a color boundary halfway through a logical pixel.
    // The selected source and embedded cursor both use the advertised pixel grid.
    wl_surface_set_buffer_scale(selected.surface, 2);
    wl_surface_set_buffer_transform(selected.surface, WL_OUTPUT_TRANSFORM_90);
    window.constrained = painted.constrained = false;
    CHECK(paint_pattern(fixture, selected.surface, 30, 42, 0, true));
    CHECK(pump_until(fixture, &window.constrained) && pump_until(fixture, &painted.constrained));
    CHECK(window.width == 42 && window.height == 30 && painted.width == 42 && painted.height == 30);
    CHECK(seaside_scene_get_window_capture_info(scene, 1, &geometry) && geometry.width == 42 &&
          geometry.height == 30 && geometry.surface.width == 21 && geometry.surface.height == 15 &&
          geometry.frame_id != original.frame_id);
    release_buffer(&window);
    release_buffer(&painted);
    CHECK(create_buffer(fixture, &window) && create_buffer(fixture, &painted));
    CHECK(request_capture(&window) && request_capture(&painted) &&
          pump_until(fixture, &window.ready) && pump_until(fixture, &painted.ready));
    CHECK((window.pixels[20] & 0xffffff) == SECOND_RGB &&
          (window.pixels[21] & 0xffffff) == CURSOR_RGB &&
          (painted.pixels[12 * painted.width + 12] & 0xffffff) == CURSOR_RGB &&
          (painted.pixels[11 * painted.width + 11] & 0xffffff) == SECOND_RGB);
    wl_surface_set_buffer_transform(selected.surface, WL_OUTPUT_TRANSFORM_NORMAL);
    wl_surface_set_buffer_scale(selected.surface, 1);
    // A 1.5x cropped viewport retains all 30x21 sampled pixels. The raw
    // buffer extends outside that crop, shifting both color boundaries.
    viewport = wp_viewporter_get_viewport(fixture->viewporter, selected.surface);
    CHECK(viewport);
    wp_viewport_set_source(viewport, wl_fixed_from_int(2), wl_fixed_from_int(3),
                           wl_fixed_from_int(30), wl_fixed_from_int(21));
    wp_viewport_set_destination(viewport, 20, 14);
    window.constrained = false;
    CHECK(paint_pattern(fixture, selected.surface, 32, 24, 0, true) &&
          pump_until(fixture, &window.constrained));
    CHECK(window.width == 30 && window.height == 21);
    release_buffer(&window);
    CHECK(create_buffer(fixture, &window) && request_capture(&window) &&
          pump_until(fixture, &window.ready));
    CHECK((window.pixels[8 * window.width + 13] & 0xffffff) == CURSOR_RGB &&
          (window.pixels[8 * window.width + 14] & 0xffffff) == BACKGROUND_RGB &&
          (window.pixels[9 * window.width + 13] & 0xffffff) == SECOND_RGB);
    wp_viewport_destroy(viewport);
    viewport = nullptr;
    window.constrained = false;
    CHECK(paint(fixture, selected.surface, 20, 14, selected_rgb) &&
          pump_until(fixture, &window.constrained) && window.width == 20 && window.height == 14);
    CHECK(seaside_scene_get_window_capture_info(scene, 1, &geometry) &&
          geometry.frame_id != original.frame_id && geometry.width == original.width &&
          geometry.height == original.height);
    const auto restored_frame_id = geometry.frame_id;
    release_buffer(&window);
    CHECK(create_buffer(fixture, &window) && request_capture(&window) &&
          pump_until(fixture, &window.ready) && plain_frame(&window, selected_rgb));
    finish_session(&painted);
    CHECK(sync_client(fixture));

    seaside_scene_window_placement resize{};
    resize.geometry = {2, 3, 31, 23};
    resize.output = {0, 0, WIDTH, HEIGHT};
    resize.clip = {7, 6, WIDTH - 7, HEIGHT - 6};
    resize.stacking = 1;
    resize.visible = true;
    resize.tiled = true;
    resize.fit_resize_buffer = true;
    selected.configured = false;
    CHECK(seaside_scene_configure_tiled_window(scene, 1, resize.geometry));
    CHECK(pump_until(fixture, &selected.configured) && selected.width == 31 &&
          selected.height == 23);
    struct seaside_scene_window_placement floating = resize;
    floating.tiled = false;
    floating.unconstrained_restore = true;
    selected.configured = false;
    seaside_scene_place_window(scene, 1, &floating);
    CHECK(pump_until(fixture, &selected.configured) && selected.width == 0 && selected.height == 0);

    selected.configured = false;
    const uint32_t resize_serial = seaside_scene_configure_tiled_window(scene, 1, resize.geometry);
    CHECK(resize_serial && pump_until(fixture, &selected.configured));
    CHECK(seaside_scene_configure_tiled_window(scene, 1, resize.geometry) == resize_serial);
    const struct seaside_scene_rect source = seaside_scene_window_content_geometry(scene, 1);
    CHECK(source.width == 20 && source.height == 14);
    seaside_scene_place_window(scene, 1, &resize);
    struct seaside_scene_target target{};
    CHECK(seaside_scene_window_at(scene, 31, 10, &target) && target.id == 1 && target.surface &&
          target.sx > 18.70 && target.sx < 18.72 && target.sy > 4.25 && target.sy < 4.27);
    CHECK(seaside_scene_window_at(scene, 31, 10, &target) && target.id == 1 && target.sx > 18.70 &&
          target.sx < 18.72 && target.sy > 4.25 && target.sy < 4.27);
    target = {};
    CHECK(!seaside_scene_window_at(scene, 6, 10, &target));
    seaside_scene_set_fit_resize_buffer(scene, 1, false);
    target = {};
    CHECK(!seaside_scene_window_at(scene, 31, 10, &target));

    // Moving and then hiding the selected scene view must not change its source.
    place_window(scene, 1, 25, 9, true);
    place_window(scene, 1, 25, 9, false);
    CHECK(seaside_scene_get_window_capture_info(scene, 1, &geometry) &&
          geometry.frame_id == restored_frame_id);
    CHECK(request_capture(&window));
    CHECK(paint(fixture, occluding.surface, 20, 14, BACKGROUND_RGB));
    CHECK(pump_for(fixture, 45) && !window.ready);
    hidden_callback = wl_surface_frame(selected.surface);
    CHECK(hidden_callback);
    wl_callback_add_listener(hidden_callback, &sync_listener, &hidden_frame);
    wl_surface_commit(selected.surface);
    CHECK(pump_until(fixture, &hidden_frame));
    CHECK(paint(fixture, selected.surface, 20, 14, SECOND_RGB));
    CHECK(pump_until(fixture, &window.ready) && plain_frame(&window, SECOND_RGB));

    // Deliver a controlled GPU completion on a hidden, actively captured client.
    capture_test_enable_fences(fixture->renderer);
    fences_enabled = true;
    CHECK(request_capture(&window) && paint(fixture, selected.surface, 20, 14, CURSOR_RGB));
    CHECK(pump_for(fixture, 40) && !window.ready && capture_test_fence_pending());
    capture_test_complete_fence();
    CHECK(sync_client(fixture) && window.ready && plain_frame(&window, CURSOR_RGB));
    capture_test_disable_fences(fixture->renderer);
    fences_enabled = false;

    window.constrained = false;
    CHECK(paint(fixture, selected.surface, 27, 15, BACKGROUND_RGB));
    CHECK(pump_until(fixture, &window.constrained) && window.width == 27 && window.height == 15);
    release_buffer(&window);
    CHECK(create_buffer(fixture, &window) && request_capture(&window) &&
          pump_until(fixture, &window.ready) && plain_frame(&window, BACKGROUND_RGB));
    CHECK(!fixture->windows[0].closed && !fixture->windows[2].handle);

    child = wl_compositor_create_surface(fixture->compositor);
    CHECK(child);
    subsurface = wl_subcompositor_get_subsurface(fixture->subcompositor, child, selected.surface);
    CHECK(subsurface);
    wl_subsurface_set_position(subsurface, 3, 4);
    CHECK(request_capture(&window) && paint(fixture, child, 6, 5, CURSOR_RGB));
    wl_surface_commit(selected.surface);
    CHECK(pump_until(fixture, &window.ready) && !window.failed && window.full_damage &&
          (window.pixels[4 * window.width + 3] & 0xffffff) == CURSOR_RGB &&
          (window.pixels[0] & 0xffffff) == BACKGROUND_RGB);
    // The raw 4×6 texture becomes a 6×4 surface. Its right and bottom edges
    // lie beyond the explicitly declared window, so only logical 2×3 remains.
    xdg_surface_set_window_geometry(selected.xdg, 0, 0, 27, 15);
    wl_subsurface_set_position(subsurface, 25, 12);
    wl_surface_set_buffer_transform(child, WL_OUTPUT_TRANSFORM_90);
    CHECK(request_capture(&window) && paint_pattern(fixture, child, 4, 6, 0, true));
    wl_surface_commit(selected.surface);
    CHECK(pump_until(fixture, &window.ready) && !window.failed && window.full_damage &&
          (window.pixels[12 * window.width + 25] & 0xffffff) == SECOND_RGB &&
          (window.pixels[14 * window.width + 25] & 0xffffff) == 0xffff00 &&
          (window.pixels[12 * window.width + 24] & 0xffffff) == BACKGROUND_RGB);
    wl_subsurface_destroy(subsurface);
    subsurface = nullptr;
    wl_surface_destroy(child);
    child = nullptr;

    finish_session(&window);
    CHECK(sync_client(fixture));
    if (screenshot) {
        // Give the visible dialog the same title. ID 1 must still select
        // the hidden parent, and its PNG contains only its own surface tree.
        xdg_toplevel_set_title(selected.toplevel, "duplicate");
        xdg_toplevel_set_title(occluding.toplevel, "duplicate");
        xdg_toplevel_set_parent(occluding.toplevel, selected.toplevel);
        CHECK(sync_client(fixture) && seaside_scene_get_window_capture_info(scene, 1, &geometry) &&
              check_window_png(fixture, geometry, BACKGROUND_RGB));
    }
    idle_callback = wl_surface_frame(selected.surface);
    CHECK(idle_callback);
    wl_callback_add_listener(idle_callback, &sync_listener, &idle_frame);
    wl_surface_commit(selected.surface);
    CHECK(pump_for(fixture, 55) && !idle_frame);
    wl_callback_destroy(idle_callback);
    idle_callback = nullptr;

    CHECK(start_session(fixture, &window, 0) && pump_until(fixture, &window.constrained) &&
          create_buffer(fixture, &window));
    CHECK(request_capture(&window) && pump_until(fixture, &window.ready));
    CHECK(request_capture(&window));
    CHECK(seaside_scene_get_window_capture_info(scene, 1, &geometry));
    const auto last_frame_id = geometry.frame_id;
    wl_surface_attach(selected.surface, nullptr, 0, 0);
    wl_surface_commit(selected.surface);
    CHECK(pump_until(fixture, &window.stopped) && window.failed && fixture->windows[0].closed &&
          !fixture->windows[1].closed);
    CHECK(!seaside_scene_get_window_capture_info(scene, 1, &geometry));
    stale_source = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
        fixture->window_manager, fixture->windows[0].handle);
    CHECK(stale_source);
    fixture->source = stale_source;
    CHECK(start_session(fixture, &stale, 0) && pump_until(fixture, &stale.stopped) &&
          !stale.constrained);
    selected.configured = false;
    wl_surface_commit(selected.surface);
    CHECK(pump_until(fixture, &selected.configured) &&
          paint(fixture, selected.surface, 27, 15, BACKGROUND_RGB) &&
          pump_until(fixture, &fixture->windows[2].done));
    CHECK(seaside_scene_get_window_capture_info(scene, 1, &geometry) &&
          geometry.frame_id != last_frame_id && strcmp(identifier, geometry.identifier) != 0);
    return true;
}

static bool check_display_destroy() noexcept {
    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> display(wl_display_create(),
                                                                       wl_display_destroy);
    auto created = seaside::OutputCapture::create(display.get());
    if (!created) {
        return false;
    }
    auto capture = std::move(*created);
    display.reset();
    return !capture.copy_manager() && !capture.client_ready(getpid(), getuid());
}

static std::optional<bool> run_capture(bool part7, bool screenshot, const char *gpu,
                                       bool busy) noexcept {
    CHECK(check_display_destroy());
    CaptureFixture fixture{};
    std::optional<seaside::OutputCapture> capture;
    struct capture_client hidden{}, embedded{}, resumed{};

    const ScopeExit cleanup{[&] noexcept {
        finish_session(&hidden);
        finish_session(&embedded);
        finish_session(&resumed);
        if (fixture.source) {
            ext_image_capture_source_v1_destroy(fixture.source);
        }
        if (fixture.tearing) {
            wp_tearing_control_manager_v1_destroy(fixture.tearing);
        }
        if (fixture.copy_manager) {
            ext_image_copy_capture_manager_v1_destroy(fixture.copy_manager);
        }
        if (fixture.legacy_manager) {
            zwlr_screencopy_manager_v1_destroy(fixture.legacy_manager);
        }
        if (fixture.dmabuf) {
            zwp_linux_dmabuf_v1_destroy(fixture.dmabuf);
        }
        if (fixture.output_manager) {
            ext_output_image_capture_source_manager_v1_destroy(fixture.output_manager);
        }
        if (fixture.layout_output) {
            zxdg_output_v1_destroy(fixture.layout_output);
        }
        if (fixture.layout_manager) {
            zxdg_output_manager_v1_destroy(fixture.layout_manager);
        }
        if (fixture.client_output) {
            wl_output_release(fixture.client_output);
        }
        if (fixture.other_output) {
            wl_output_release(fixture.other_output);
        }
        for (size_t i = 0; i < sizeof(fixture.windows) / sizeof(fixture.windows[0]); ++i) {
            if (fixture.windows[i].handle) {
                ext_foreign_toplevel_handle_v1_destroy(fixture.windows[i].handle);
            }
        }
        if (fixture.window_manager) {
            ext_foreign_toplevel_image_capture_source_manager_v1_destroy(fixture.window_manager);
        }
        if (fixture.list) {
            ext_foreign_toplevel_list_v1_destroy(fixture.list);
        }
        if (fixture.viewporter) {
            wp_viewporter_destroy(fixture.viewporter);
        }
        if (fixture.shell) {
            xdg_wm_base_destroy(fixture.shell);
        }
        if (fixture.subcompositor) {
            wl_subcompositor_destroy(fixture.subcompositor);
        }
        if (fixture.compositor) {
            wl_compositor_destroy(fixture.compositor);
        }
        if (fixture.shm) {
            wl_shm_destroy(fixture.shm);
        }
        if (fixture.registry) {
            wl_registry_destroy(fixture.registry);
        }
        if (fixture.client) {
            wl_display_disconnect(fixture.client);
        }
        if (fixture.server) {
            wl_display_destroy_clients(fixture.server);
        }
        capture.reset();
        remove_output(&fixture);
        if (fixture.backend) {
            wlr_backend_destroy(fixture.backend);
        }
        if (fixture.allocator) {
            wlr_allocator_destroy(fixture.allocator);
        }
        if (fixture.renderer) {
            wlr_renderer_destroy(fixture.renderer);
        }
        if (fixture.server) {
            wl_display_destroy(fixture.server);
        }
    }};

    fixture.server = wl_display_create();
    CHECK(fixture.server);
    fixture.backend = wlr_headless_backend_create(wl_display_get_event_loop(fixture.server));
    CHECK(fixture.backend);
    if (gpu) {
        CHECK(setenv("WLR_RENDERER", gpu, 1) == 0);
        fixture.renderer = wlr_renderer_autocreate(fixture.backend);
        if (!fixture.renderer) {
            printf("SKIP: no usable DRM render node for %s\n", gpu);
            return std::nullopt;
        }
    } else {
        fixture.renderer = wlr_pixman_renderer_create();
    }
    CHECK(fixture.renderer);
    fixture.allocator = wlr_allocator_autocreate(fixture.backend, fixture.renderer);
    CHECK(fixture.allocator);
    CHECK(wlr_renderer_init_wl_shm(fixture.renderer, fixture.server));
    CHECK(!gpu || wlr_linux_dmabuf_v1_create_with_renderer(fixture.server, 5, fixture.renderer));
    CHECK(wlr_backend_start(fixture.backend));
    auto created_capture =
        seaside::OutputCapture::create(fixture.server, gpu ? fixture.renderer : nullptr);
    CHECK(created_capture);
    capture.emplace(std::move(*created_capture));
    fixture.capture = &*capture;
    CHECK(!fixture.capture->client_ready(getpid(), getuid()));

    int socket_fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, socket_fds) == 0);
    struct wl_client *server_client = wl_client_create(fixture.server, socket_fds[0]);
    if (!server_client) {
        close(socket_fds[0]);
        close(socket_fds[1]);
    }
    CHECK(server_client);
    fixture.client = wl_display_connect_to_fd(socket_fds[1]);
    CHECK(fixture.client);

    fixture.registry = wl_display_get_registry(fixture.client);
    CHECK(fixture.registry);
    wl_registry_add_listener(fixture.registry, &registry_listener, &fixture);
    CHECK(sync_client(&fixture) && sync_client(&fixture));
    CHECK(fixture.shm && !fixture.client_output && fixture.copy_manager && fixture.output_manager);
    CHECK(fixture.capture->client_ready(getpid(), getuid()));
    CHECK(!fixture.capture->client_ready(getpid(), getuid() + 1));
    CHECK(add_output(&fixture));
    CHECK(fixture.capture->add_output(fixture.output, 0, 0));
    CHECK(!fixture.capture->client_ready(getpid(), getuid()));
    CHECK(sync_client(&fixture) && sync_client(&fixture));
    CHECK(fixture.shm && fixture.client_output && fixture.copy_manager && fixture.output_manager);
    CHECK(verify_layout(&fixture));
    CHECK(fixture.capture->client_ready(getpid(), getuid()));
    CHECK(!fixture.capture->client_ready(getpid(), getuid() + 1));

    if (gpu) {
        CHECK(fixture.dmabuf);
        const bool vulkan = strcmp(gpu, "vulkan") == 0;
        const bool disabled_sync = getenv("WLR_RENDER_NO_EXPLICIT_SYNC") != nullptr;
        if (vulkan || !fixture.renderer->features.timeline || disabled_sync) {
            CHECK(check_legacy_versions(&fixture) && check_legacy_capture(&fixture));
            puts("SHM-only negotiation and capture passed (no qualified GLES2 completion)");
            return !busy && (vulkan || disabled_sync) ? std::optional(true) : std::nullopt;
        }
        auto *feedback = fixture.dma_feedback.request(fixture.dmabuf);
        CHECK(pump_until(&fixture, &fixture.dma_feedback.done));
        zwp_linux_dmabuf_feedback_v1_destroy(feedback);
        // Probe the independent modern source and the client's feedback. A
        // missing legacy event for an eligible renderer must fail, not skip.
        fixture.source = ext_output_image_capture_source_manager_v1_create_source(
            fixture.output_manager, fixture.client_output);
        CHECK(sync_client(&fixture));
        auto *source = wlr_ext_image_capture_source_v1_from_resource(wl_client_get_object(
            server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy *>(fixture.source))));
        CHECK(source);
        const auto supports_linear = [&](uint32_t format) {
            return wlr_drm_format_set_has(&source->dmabuf_formats, format, DRM_FORMAT_MOD_LINEAR);
        };
        if (!(fixture.dma_feedback.xrgb_linear && supports_linear(DRM_FORMAT_XRGB8888)) &&
            !(fixture.dma_feedback.argb_linear && supports_linear(DRM_FORMAT_ARGB8888))) {
            CHECK(check_legacy_capture(&fixture));
            puts("SKIP: no shared linear capture format; SHM fallback passed");
            return std::nullopt;
        }
        CHECK(source->dmabuf_device == fixture.dma_feedback.main_device);
        if (busy) {
            return check_busy_dma(&fixture, capture);
        }
        CHECK(check_dma_capture(&fixture) && check_legacy_versions(&fixture) &&
              check_legacy_capture(&fixture, true) && check_transformed_dma(&fixture));
        printf("legacy DMA-BUF PASS renderer=%s client=GBM readbacks=0 crop=scaled-rotated "
               "cursor=embedded damage=reused delayed-ready=yes cancel=drained SHM=v1/v2/v3\n",
               gpu);
        return true;
    }
    fixture.source = ext_output_image_capture_source_manager_v1_create_source(
        fixture.output_manager, fixture.client_output);
    CHECK(fixture.source);
    CHECK(start_session(&fixture, &hidden, 0));
    CHECK(start_session(&fixture, &embedded,
                        EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS));
    CHECK(pump_until(&fixture, &hidden.constrained) && pump_until(&fixture, &embedded.constrained));
    CHECK(create_buffer(&fixture, &hidden) && create_buffer(&fixture, &embedded));
    CHECK(capture_pair(&fixture, &hidden, &embedded, 12, 21));
    CHECK(wlr_output_cursor_move(fixture.cursor, 25, 30));
    CHECK(capture_pair(&fixture, &hidden, &embedded, 25, 30));
    CHECK(!part7 || check_two_outputs(&fixture));

    remove_output(&fixture);
    CHECK(pump_until(&fixture, &hidden.stopped) && pump_until(&fixture, &embedded.stopped));
    CHECK(fixture.capture->client_ready(getpid(), getuid()));
    finish_session(&hidden);
    finish_session(&embedded);
    ext_image_capture_source_v1_destroy(fixture.source);
    fixture.source = nullptr;

    CHECK(add_output(&fixture)); // A recovered output uses the existing client manager bindings.
    CHECK(fixture.capture->add_output(fixture.output, 0, 0));
    CHECK(sync_client(&fixture) && sync_client(&fixture));
    CHECK(verify_layout(&fixture));
    CHECK(fixture.capture->client_ready(getpid(), getuid()));
    fixture.source = ext_output_image_capture_source_manager_v1_create_source(
        fixture.output_manager, fixture.client_output);
    CHECK(fixture.source);
    CHECK(
        start_session(&fixture, &resumed, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS));
    CHECK(pump_until(&fixture, &resumed.constrained) && create_buffer(&fixture, &resumed));
    CHECK(request_capture(&resumed) && pump_until(&fixture, &resumed.ready));
    CHECK(check_pixels(&resumed, true, 12, 21));
    CHECK(fixture.output->hardware_cursor == fixture.cursor);
    CHECK(fixture.output->software_cursor_locks == 0);
    finish_session(&resumed);
    CHECK(sync_client(&fixture) && fixture.output->attach_render_locks == 0);
    CHECK(!part7 || check_legacy_capture(&fixture));
    CHECK(!part7 || check_legacy_versions(&fixture));
    CHECK(!part7 || check_selected_window(&fixture, screenshot));
    puts("output capture PASS hidden=2 embedded=3 moved=yes reattached=yes layout=yes "
         "cursor-locks=0");
    if (part7) {
        puts("selected window capture PASS isolated-pixels=no-overlap hidden-updates=yes "
             "resized=yes subsurface=yes idle-callbacks=0 loss=stopped two-outputs=yes "
             "paint-cursors=verified");
    }
    return true;
}

int main(int argc, char **argv) {
    const char *gpu = nullptr;
    bool busy = argc == 2 && strcmp(argv[1], "dmabuf-busy") == 0;
    if (busy || (argc == 2 && strcmp(argv[1], "dmabuf") == 0)) {
        gpu = "gles2";
    } else if (argc == 2 && strcmp(argv[1], "dmabuf-vulkan") == 0) {
        gpu = "vulkan";
    }
    const bool screenshot = argc == 2 && strcmp(argv[1], "part13") == 0;
    auto result = run_capture(screenshot || (argc == 2 && strcmp(argv[1], "part7") == 0),
                              screenshot, gpu, busy);
    return !result ? 77 : *result ? 0 : 1;
}
