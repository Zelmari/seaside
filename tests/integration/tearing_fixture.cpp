#include "tearing_fixture.hpp"

#include "background_effect.hpp"
#include "content-type-v1-client-protocol.h"
#include "cursor_generation.hpp"
#include "ext-background-effect-v1-client-protocol.h"
#include "scene_bridge.hpp"
#include "server.hpp"
#include "tearing-control-v1-client-protocol.h"
#include "wlr_compat.hpp"
#include "wlr_layer_shell_client_compat.hpp"
#include "wlr_scene_compat.hpp"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
extern "C" {
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pass.h>
#include <wlr/render/pixman.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
}
#include <xf86drm.h>

namespace {

constexpr int width = 64, height = 48, cursor_size = 4, layer_size = 8;

// The output this fixture presents to. Only it is reported as DRM, and only
// its scene builds and frame callbacks are counted.
struct wlr_output *fake_drm;
unsigned builds, frame_dones, late_attempts;
bool attempt_open;
uint64_t clock_base_ns, clock_offset_ns;
bool atomic_interface, atomic_async = true, legacy_async = true;
uint32_t injected_state;

} // namespace

extern "C" {
bool __real_wlr_output_is_drm(struct wlr_output *output);
bool __wrap_wlr_output_is_drm(struct wlr_output *output) {
    return (output && output == fake_drm) || __real_wlr_output_is_drm(output);
}

int __real_drmGetCap(int fd, uint64_t capability, uint64_t *value);
int __wrap_drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    // The headless backend has no DRM fd. Report the configured caps.
    if (fd == -1 && fake_drm &&
        (capability == DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP || capability == DRM_CAP_ASYNC_PAGE_FLIP)) {
        *value = capability == DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP ? atomic_async : legacy_async;
        return 0;
    }
    return __real_drmGetCap(fd, capability, value);
}

int __real_drmSetClientCap(int fd, uint64_t capability, uint64_t value);
int __wrap_drmSetClientCap(int fd, uint64_t capability, uint64_t value) {
    if (fd == -1 && fake_drm && capability == DRM_CLIENT_CAP_ATOMIC) {
        return atomic_interface ? 0 : -EOPNOTSUPP;
    }
    return __real_drmSetClientCap(fd, capability, value);
}

bool __real_wlr_scene_output_build_state(struct wlr_scene_output *scene_output,
                                         struct wlr_output_state *state,
                                         const struct wlr_scene_output_state_options *options);
bool __wrap_wlr_scene_output_build_state(struct wlr_scene_output *scene_output,
                                         struct wlr_output_state *state,
                                         const struct wlr_scene_output_state_options *options) {
    if (scene_output->output == fake_drm) {
        builds++;
        late_attempts += attempt_open ? 1 : 0;
        attempt_open = true;
    }
    const bool built = __real_wlr_scene_output_build_state(scene_output, state, options);
    if (built && scene_output->output == fake_drm && injected_state) {
        if (injected_state & WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED) {
            wlr_output_state_set_adaptive_sync_enabled(state, true);
        }
        if (injected_state & WLR_OUTPUT_STATE_COLOR_TRANSFORM) {
            wlr_output_state_set_color_transform(state, nullptr);
        }
        if (injected_state & WLR_OUTPUT_STATE_MODE) {
            wlr_output_state_set_custom_mode(state, scene_output->output->width,
                                             scene_output->output->height,
                                             scene_output->output->refresh);
        }
    }
    return built;
}

void __real_wlr_scene_output_send_frame_done(struct wlr_scene_output *scene_output,
                                             struct timespec *now);
void __wrap_wlr_scene_output_send_frame_done(struct wlr_scene_output *scene_output,
                                             struct timespec *now) {
    if (scene_output->output == fake_drm) {
        frame_dones++;
        attempt_open = false;
    }
    __real_wlr_scene_output_send_frame_done(scene_output, now);
}

int __real_clock_gettime(clockid_t clock, struct timespec *time);
int __wrap_clock_gettime(clockid_t clock, struct timespec *time) {
    const int result = __real_clock_gettime(clock, time);
    if (result == 0 && clock == CLOCK_MONOTONIC && fake_drm) {
        const uint64_t now = clock_base_ns + clock_offset_ns;
        time->tv_sec = (time_t)(now / 1000000000);
        time->tv_nsec = (long)(now % 1000000000);
    }
    return result;
}
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "tearing fixture check failed at %d: %s\n", __LINE__, #condition);     \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

struct TearingFixture::State {
    std::unique_ptr<seaside::Server> server;
    struct wl_display *display = nullptr;
    struct wl_event_loop *loop = nullptr;
    struct wlr_output *output = nullptr;
    struct wlr_output_cursor *cursor = nullptr;
    struct wlr_buffer *cursor_image = nullptr, *cursor_hidden = nullptr;
    struct seaside_scene_bridge *scene = nullptr;
    int cursor_x = 10;

    struct wl_display *client = nullptr;
    struct wl_registry *registry = nullptr;
    struct wl_compositor *compositor = nullptr;
    struct wl_shm *shm = nullptr;
    struct wl_subcompositor *subcompositor = nullptr;
    struct wl_client *server_client = nullptr;
    struct wlr_output *second = nullptr;
    struct wl_surface *child = nullptr, *icon_surface = nullptr;
    struct wl_subsurface *subsurface = nullptr;
    struct wp_tearing_control_v1 *child_hint = nullptr;
    struct wlr_drag_icon *icon = nullptr;
    struct xdg_wm_base *shell = nullptr;
    struct wp_tearing_control_manager_v1 *tearing = nullptr;
    struct wl_surface *surface = nullptr;
    struct xdg_surface *xdg = nullptr;
    struct xdg_toplevel *toplevel = nullptr;
    struct wp_tearing_control_v1 *hint = nullptr;
    struct wp_content_type_manager_v1 *content_types = nullptr;
    struct wp_content_type_v1 *content_type = nullptr, *child_content_type = nullptr;
    struct zwlr_layer_shell_v1 *layers = nullptr;
    struct zwlr_layer_surface_v1 *layer = nullptr;
    struct wl_surface *layer_surface = nullptr;
    std::unique_ptr<seaside::BackgroundEffect> background_effect;
    struct ext_background_effect_manager_v1 *effects = nullptr;
    struct ext_background_effect_surface_v1 *layer_effect = nullptr;
    struct wlr_output *layer_output = nullptr;
    bool layer_configured = false;
    enum seaside_tearing_mode mode = SEASIDE_TEARING_CLIENT;
    struct wl_buffer *buffers[2] = {};
    unsigned next_buffer = 0;
    bool configured = false;
    bool mapped = false;

    ~State() noexcept;
    bool start() noexcept;
    bool transfer() noexcept;
    bool sync() noexcept;
    bool create_buffers() noexcept;
    bool create_cursor() noexcept;
    bool commit_buffer() noexcept;
};

static const struct ext_background_effect_manager_v1_listener effects_listener = {
    .capabilities = [](void *, struct ext_background_effect_manager_v1 *, uint32_t) noexcept {}};

static void registry_add(void *data, struct wl_registry *registry, uint32_t name,
                         const char *interface, uint32_t version) noexcept {
    (void)version;
    auto *state = static_cast<TearingFixture::State *>(data);
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        state->compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        state->shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
        state->subcompositor = static_cast<wl_subcompositor *>(
            wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        state->shell =
            static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
    } else if (strcmp(interface, wp_tearing_control_manager_v1_interface.name) == 0) {
        state->tearing = static_cast<wp_tearing_control_manager_v1 *>(
            wl_registry_bind(registry, name, &wp_tearing_control_manager_v1_interface, 1));
    } else if (strcmp(interface, wp_content_type_manager_v1_interface.name) == 0) {
        state->content_types = static_cast<wp_content_type_manager_v1 *>(
            wl_registry_bind(registry, name, &wp_content_type_manager_v1_interface, 1));
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        state->layers = static_cast<zwlr_layer_shell_v1 *>(
            wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 4));
    } else if (strcmp(interface, ext_background_effect_manager_v1_interface.name) == 0) {
        state->effects = static_cast<ext_background_effect_manager_v1 *>(
            wl_registry_bind(registry, name, &ext_background_effect_manager_v1_interface, 1));
        ext_background_effect_manager_v1_add_listener(state->effects, &effects_listener, state);
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) noexcept {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_add,
    .global_remove = registry_remove,
};

static void shell_ping(void *data, struct xdg_wm_base *shell, uint32_t serial) noexcept {
    (void)data;
    xdg_wm_base_pong(shell, serial);
}

static const struct xdg_wm_base_listener shell_listener = {.ping = shell_ping};

static void xdg_configure(void *data, struct xdg_surface *surface, uint32_t serial) noexcept {
    static_cast<TearingFixture::State *>(data)->configured = true;
    xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener xdg_listener = {.configure = xdg_configure};

static void top_configure(void *data, struct xdg_toplevel *toplevel, int32_t w, int32_t h,
                          struct wl_array *states) noexcept {
    (void)data;
    (void)toplevel;
    (void)w;
    (void)h;
    (void)states;
}

static void top_close(void *data, struct xdg_toplevel *toplevel) noexcept {
    (void)data;
    (void)toplevel;
}

static const xdg_toplevel_listener top_listener = {
    .configure = top_configure,
    .close = top_close,
    .configure_bounds = nullptr,
    .wm_capabilities = nullptr,
};

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial,
                            uint32_t, uint32_t) noexcept {
    static_cast<TearingFixture::State *>(data)->layer_configured = true;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
}

static void layer_closed(void *, struct zwlr_layer_surface_v1 *) noexcept {}

static const struct zwlr_layer_surface_v1_listener layer_listener = {.configure = layer_configure,
                                                                     .closed = layer_closed};

static void sync_done(void *data, struct wl_callback *callback, uint32_t serial) noexcept {
    (void)serial;
    *static_cast<bool *>(data) = true;
    wl_callback_destroy(callback);
}

static const struct wl_callback_listener sync_listener = {.done = sync_done};

static seaside_scene_window_placement fullscreen_placement() noexcept {
    seaside_scene_window_placement placement{};
    placement.geometry = {0, 0, width, height};
    placement.output = {0, 0, width, height};
    placement.stacking = 1;
    placement.visible = true;
    placement.fullscreen = true;
    return placement;
}

static uint64_t window_event(void *data, const struct seaside_scene_window_event *event) noexcept {
    auto *state = static_cast<TearingFixture::State *>(data);
    if (event->kind == SEASIDE_WINDOW_CREATED) {
        return 1;
    }
    if (event->kind == SEASIDE_WINDOW_MAPPED) {
        const auto placement = fullscreen_placement();
        seaside_scene_place_window(state->scene, event->id, &placement);
        state->mapped = true;
    }
    return 0;
}

static void destroy_icon(TearingFixture::State *state) noexcept {
    if (state->icon) {
        wlr_surface_unmap(state->icon->surface);
        wl_signal_emit_mutable(&state->icon->events.destroy, state->icon);
        delete state->icon;
        state->icon = nullptr;
    }
}

TearingFixture::State::~State() noexcept {
    destroy_icon(this);
    if (layer_effect) {
        ext_background_effect_surface_v1_destroy(layer_effect);
    }
    if (effects) {
        ext_background_effect_manager_v1_destroy(effects);
    }
    if (layer) {
        zwlr_layer_surface_v1_destroy(layer);
    }
    if (layer_surface) {
        wl_surface_destroy(layer_surface);
    }
    if (layers) {
        zwlr_layer_shell_v1_destroy(layers);
    }
    if (child_hint) {
        wp_tearing_control_v1_destroy(child_hint);
    }
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
    }
    if (child) {
        wl_surface_destroy(child);
    }
    if (icon_surface) {
        wl_surface_destroy(icon_surface);
    }
    if (subcompositor) {
        wl_subcompositor_destroy(subcompositor);
    }
    for (auto *buffer : buffers) {
        if (buffer) {
            wl_buffer_destroy(buffer);
        }
    }
    if (hint) {
        wp_tearing_control_v1_destroy(hint);
    }
    if (content_type) {
        wp_content_type_v1_destroy(content_type);
    }
    if (child_content_type) {
        wp_content_type_v1_destroy(child_content_type);
    }
    if (toplevel) {
        xdg_toplevel_destroy(toplevel);
    }
    if (xdg) {
        xdg_surface_destroy(xdg);
    }
    if (surface) {
        wl_surface_destroy(surface);
    }
    if (tearing) {
        wp_tearing_control_manager_v1_destroy(tearing);
    }
    if (content_types) {
        wp_content_type_manager_v1_destroy(content_types);
    }
    if (shell) {
        xdg_wm_base_destroy(shell);
    }
    if (shm) {
        wl_shm_destroy(shm);
    }
    if (compositor) {
        wl_compositor_destroy(compositor);
    }
    if (registry) {
        wl_registry_destroy(registry);
    }
    if (client) {
        wl_display_disconnect(client);
    }
    if (display) {
        wl_display_destroy_clients(display);
    }
    part8_async = {};
    if (cursor) {
        wlr_output_cursor_destroy(cursor);
    }
    wlr_buffer_drop(cursor_image);
    wlr_buffer_drop(cursor_hidden);
    seaside_scene_destroy(scene);
    if (output) {
        wlr_output_destroy(output);
    }
    if (second) {
        wlr_output_destroy(second);
    }
    fake_drm = nullptr;
    injected_state = 0;
    atomic_interface = false;
    atomic_async = legacy_async = true;
    background_effect.reset();
    server.reset();
}

bool TearingFixture::State::transfer() noexcept {
    if ((wl_display_flush(client) < 0 && errno != EAGAIN) || wl_event_loop_dispatch(loop, 0) < 0) {
        return false;
    }
    wl_display_flush_clients(display);
    if (wl_display_dispatch_pending(client) < 0 || wl_display_prepare_read(client) < 0) {
        return false;
    }
    struct pollfd fd = {.fd = wl_display_get_fd(client), .events = POLLIN, .revents = 0};
    if (poll(&fd, 1, 0) == 1 && (fd.revents & POLLIN)) {
        return wl_display_read_events(client) >= 0 && wl_display_dispatch_pending(client) >= 0;
    }
    wl_display_cancel_read(client);
    return fd.revents == 0;
}

bool TearingFixture::State::sync() noexcept {
    bool done = false;
    struct wl_callback *callback = wl_display_sync(client);
    CHECK(callback);
    wl_callback_add_listener(callback, &sync_listener, &done);
    for (unsigned i = 0; !done && i < 10000; ++i) {
        if (!transfer()) {
            if (!done) {
                wl_callback_destroy(callback);
            }
            return false;
        }
    }
    CHECK(done);
    return true;
}

bool TearingFixture::State::create_buffers() noexcept {
    const size_t stride = (size_t)width * 4, size = stride * height;
    const int fd = memfd_create("seaside-tearing-fixture", MFD_CLOEXEC);
    CHECK(fd >= 0);
    bool ok = ftruncate(fd, (off_t)(2 * size)) == 0;
    void *pixels =
        ok ? mmap(nullptr, 2 * size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    struct wl_shm_pool *pool =
        pixels != MAP_FAILED ? wl_shm_create_pool(shm, fd, (int32_t)(2 * size)) : nullptr;
    close(fd);
    CHECK(pool);
    auto *words = static_cast<uint32_t *>(pixels);
    for (size_t i = 0; i < (size_t)width * height; ++i) {
        words[i] = 0x2060a0;
        words[(size_t)width * height + i] = 0xa06020;
    }
    munmap(pixels, 2 * size);
    for (unsigned i = 0; i < 2; ++i) {
        buffers[i] = wl_shm_pool_create_buffer(pool, (int32_t)(i * size), width, height,
                                               (int32_t)stride, WL_SHM_FORMAT_XRGB8888);
    }
    wl_shm_pool_destroy(pool);
    CHECK(buffers[0] && buffers[1]);
    return true;
}

static struct wlr_buffer *cursor_buffer(struct wlr_output *output, float alpha) noexcept {
    struct wlr_buffer *buffer = wlr_allocator_create_buffer(
        output->allocator, cursor_size, cursor_size, &output->swapchain->format);
    if (!buffer) {
        return nullptr;
    }
    struct wlr_render_pass *pass =
        wlr_renderer_begin_buffer_pass(output->renderer, buffer, nullptr);
    if (pass) {
        wlr_render_rect_options options{};
        options.box.width = cursor_size;
        options.box.height = cursor_size;
        options.color.r = alpha;
        options.color.a = alpha;
        options.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
        wlr_render_pass_add_rect(pass, &options);
    }
    if (!pass || !wlr_render_pass_submit(pass)) {
        wlr_buffer_drop(buffer);
        return nullptr;
    }
    return buffer;
}

bool TearingFixture::State::create_cursor() noexcept {
    cursor_image = cursor_buffer(output, 1);
    cursor_hidden = cursor_buffer(output, 0);
    CHECK(cursor_image && cursor_hidden);
    cursor = wlr_output_cursor_create(output);
    CHECK(cursor && wlr_output_cursor_move(cursor, cursor_x, 20) &&
          seaside_output_cursor_set_buffer(cursor, cursor_image, 1, 1));
    CHECK(output->hardware_cursor == cursor);
    return true;
}

bool TearingFixture::State::commit_buffer() noexcept {
    wl_surface_attach(surface, buffers[next_buffer++ % 2], 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    return sync();
}

bool TearingFixture::State::start() noexcept {
    struct timespec now;
    CHECK(__real_clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    clock_base_ns = (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
    clock_offset_ns = 0;
    part8_async = {};
    builds = frame_dones = late_attempts = 0;
    attempt_open = false;

    auto created = seaside::Server::create();
    CHECK(created);
    server = std::move(*created);
    display = server->display();
    loop = wl_display_get_event_loop(display);
    struct wlr_backend *backend = wlr_headless_backend_create(loop);
    struct wlr_renderer *renderer = wlr_pixman_renderer_create();
    CHECK(backend && renderer && server->start(backend, renderer));
    scene = seaside_scene_create(display);
    CHECK(scene);
    seaside_scene_set_window_handler(scene, window_event, this);
    background_effect = seaside::BackgroundEffect::create(display);
    CHECK(background_effect);

    // A 1 Hz mode keeps the headless frame timer out of the way. Vblanks
    // come only from present().
    output = wlr_headless_add_output(server->backend(), width, height);
    CHECK(output && wlr_output_init_render(output, server->allocator(), server->renderer()));
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, width, height, 1000);
    const bool enabled = wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    CHECK(enabled && create_cursor());
    fake_drm = output;
    CHECK(seaside_scene_add_output(scene, output) &&
          seaside_scene_place_output(scene, output, 0, 0));
    seaside_scene_set_render_policy(scene, true, mode, false, 4500);

    int fds[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    server_client = wl_client_create(display, fds[0]);
    if (!server_client) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    client = wl_display_connect_to_fd(fds[1]);
    CHECK(client);
    registry = wl_display_get_registry(client);
    CHECK(registry);
    wl_registry_add_listener(registry, &registry_listener, this);
    CHECK(sync() && sync());
    CHECK(compositor && shm && shell && tearing && content_types);
    xdg_wm_base_add_listener(shell, &shell_listener, this);
    CHECK(create_buffers());

    surface = wl_compositor_create_surface(compositor);
    CHECK(surface);
    hint = wp_tearing_control_manager_v1_get_tearing_control(tearing, surface);
    xdg = xdg_wm_base_get_xdg_surface(shell, surface);
    CHECK(hint && xdg);
    toplevel = xdg_surface_get_toplevel(xdg);
    CHECK(toplevel);
    xdg_surface_add_listener(xdg, &xdg_listener, this);
    xdg_toplevel_add_listener(toplevel, &top_listener, this);
    xdg_toplevel_set_title(toplevel, "tearing fixture");
    wp_tearing_control_v1_set_presentation_hint(hint,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    wl_surface_commit(surface);
    for (unsigned i = 0; !configured && i < 100; ++i) {
        CHECK(sync());
    }
    CHECK(configured && commit_buffer() && mapped);
    part8_async.output = output;
    return true;
}

std::unique_ptr<TearingFixture> TearingFixture::create() noexcept {
    auto state = std::make_unique<State>();
    if (!state->start()) {
        return nullptr;
    }
    std::unique_ptr<TearingFixture> fixture{new TearingFixture(std::move(state))};
    // Settle the initial map and placement into presented frames.
    Frame frame{};
    for (unsigned i = 0; i < 2; ++i) {
        if (!fixture->present(&frame)) {
            return nullptr;
        }
    }
    return fixture;
}

TearingFixture::TearingFixture(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}

TearingFixture::~TearingFixture() noexcept = default;

struct wlr_output *TearingFixture::output() const noexcept {
    return state_->output;
}

struct seaside_scene_bridge *TearingFixture::scene() const noexcept {
    return state_->scene;
}

struct wl_surface *TearingFixture::surface() const noexcept {
    return state_->surface;
}

bool TearingFixture::sync() noexcept {
    return state_->sync();
}

bool TearingFixture::present(Frame *frame) noexcept {
    const unsigned first_build = builds, first_late = late_attempts;
    const unsigned first_async = part8_async.async_presented;
    CHECK(state_->commit_buffer());
    // The vblank: the frame handler builds and commits the client's buffer.
    wlr_output_send_frame(state_->output);
    frame->late = attempt_open || late_attempts != first_late;
    // Let a scheduled retry run in the following loop iterations.
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(wl_event_loop_dispatch(state_->loop, 0) >= 0);
    }
    frame->builds = builds - first_build;
    frame->async = part8_async.async_presented != first_async;
    return true;
}

bool TearingFixture::move_cursor() noexcept {
    state_->cursor_x = state_->cursor_x == 10 ? 11 : 10;
    CHECK(wlr_output_cursor_move(state_->cursor, state_->cursor_x, 20));
    part8_async.cursor_dirty = true;
    return true;
}

bool TearingFixture::hide_cursor(bool hidden) noexcept {
    CHECK(seaside_output_cursor_set_buffer(
        state_->cursor, hidden ? state_->cursor_hidden : state_->cursor_image, 1, 1));
    part8_async.cursor_dirty = true;
    return true;
}

bool TearingFixture::set_async_hint(bool async) noexcept {
    wp_tearing_control_v1_set_presentation_hint(
        state_->hint, async ? WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC
                            : WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
    return true;
}

bool TearingFixture::reset_candidate() noexcept {
    Frame frame{};
    seaside_scene_set_render_policy(state_->scene, true, SEASIDE_TEARING_OFF, false, 4500);
    CHECK(present(&frame));
    seaside_scene_set_render_policy(state_->scene, true, state_->mode, false, 4500);
    return present(&frame);
}

void TearingFixture::set_tearing_mode(enum seaside_tearing_mode mode) noexcept {
    state_->mode = mode;
    seaside_scene_set_render_policy(state_->scene, true, mode, false, 4500);
}

bool TearingFixture::set_content_type(uint32_t type) noexcept {
    State &state = *state_;
    if (!state.content_type) {
        state.content_type =
            wp_content_type_manager_v1_get_surface_content_type(state.content_types, state.surface);
        CHECK(state.content_type);
    }
    wp_content_type_v1_set_content_type(state.content_type, type);
    return true;
}

void TearingFixture::advance_clock(uint64_t nanoseconds) noexcept {
    clock_offset_ns += nanoseconds;
}

void TearingFixture::set_drm_caps(bool atomic, bool atomic_cap, bool legacy_cap) noexcept {
    atomic_interface = atomic;
    atomic_async = atomic_cap;
    legacy_async = legacy_cap;
}

void TearingFixture::inject_state(uint32_t fields) noexcept {
    injected_state = fields;
}

bool TearingFixture::add_async_subsurface() noexcept {
    State &state = *state_;
    CHECK(state.subcompositor && !state.child);
    state.child = wl_compositor_create_surface(state.compositor);
    CHECK(state.child);
    state.subsurface =
        wl_subcompositor_get_subsurface(state.subcompositor, state.child, state.surface);
    state.child_hint =
        wp_tearing_control_manager_v1_get_tearing_control(state.tearing, state.child);
    CHECK(state.subsurface && state.child_hint);
    wp_tearing_control_v1_set_presentation_hint(state.child_hint,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    wl_surface_attach(state.child, state.buffers[1], 0, 0);
    wl_surface_damage_buffer(state.child, 0, 0, width, height);
    wl_surface_commit(state.child);
    wp_tearing_control_v1_set_presentation_hint(state.hint,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
    return true;
}

bool TearingFixture::add_content_subsurface(uint32_t type) noexcept {
    State &state = *state_;
    CHECK(state.subcompositor && !state.child);
    state.child = wl_compositor_create_surface(state.compositor);
    CHECK(state.child);
    state.subsurface =
        wl_subcompositor_get_subsurface(state.subcompositor, state.child, state.surface);
    state.child_content_type =
        wp_content_type_manager_v1_get_surface_content_type(state.content_types, state.child);
    CHECK(state.subsurface && state.child_content_type);
    wp_content_type_v1_set_content_type(state.child_content_type, type);
    // Cover part of the window only, so the root's frames stay visible.
    wl_subsurface_set_position(state.subsurface, width / 2, height / 2);
    wl_surface_attach(state.child, state.buffers[1], 0, 0);
    wl_surface_damage_buffer(state.child, 0, 0, width, height);
    wl_surface_commit(state.child);
    return true;
}

struct wlr_output *TearingFixture::add_output() noexcept {
    State &state = *state_;
    state.second = wlr_headless_add_output(state.server->backend(), width, height);
    if (!state.second || !wlr_output_init_render(state.second, state.server->allocator(),
                                                 state.server->renderer())) {
        return nullptr;
    }
    struct wlr_output_state output_state;
    wlr_output_state_init(&output_state);
    wlr_output_state_set_enabled(&output_state, true);
    wlr_output_state_set_custom_mode(&output_state, width, height, 1000);
    const bool enabled = wlr_output_commit_state(state.second, &output_state);
    wlr_output_state_finish(&output_state);
    if (!enabled || !seaside_scene_add_output(state.scene, state.second) ||
        !seaside_scene_place_output(state.scene, state.second, width, 0)) {
        return nullptr;
    }
    return state.second;
}

bool TearingFixture::show_drag_icon(int x, int y) noexcept {
    State &state = *state_;
    if (!state.icon) {
        if (!state.icon_surface) {
            state.icon_surface = wl_compositor_create_surface(state.compositor);
            CHECK(state.icon_surface);
            wl_surface_attach(state.icon_surface, state.buffers[0], 0, 0);
            wl_surface_damage_buffer(state.icon_surface, 0, 0, 8, 8);
            wl_surface_commit(state.icon_surface);
            CHECK(sync());
        }
        struct wl_resource *resource = wl_client_get_object(
            state.server_client, wl_proxy_get_id(reinterpret_cast<wl_proxy *>(state.icon_surface)));
        CHECK(resource);
        // A drag icon as wlr_data_device would create for a client's drag.
        state.icon = new wlr_drag_icon{};
        state.icon->surface = wlr_surface_from_resource(resource);
        CHECK(wlr_surface_has_buffer(state.icon->surface));
        wlr_surface_map(state.icon->surface);
        wl_signal_init(&state.icon->events.destroy);
        seaside_scene_set_drag_icon(state.scene, state.icon);
    }
    seaside_scene_move_drag_icon(state.scene, x, y);
    return true;
}

bool TearingFixture::hide_drag_icon() noexcept {
    destroy_icon(state_.get());
    return true;
}

void TearingFixture::set_fullscreen(bool overlays_shown) noexcept {
    seaside_scene_set_overlays_over_fullscreen(state_->scene, overlays_shown);
    seaside_scene_layer_work_area(state_->scene, state_->output, {0, 0, width, height}, true);
}

static struct wl_buffer *layer_buffer(struct wl_shm *shm, bool transparent) noexcept {
    constexpr int stride = layer_size * 4, size = stride * layer_size;
    const int fd = memfd_create("seaside-tearing-layer", MFD_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    // A new file holds zeros, which ARGB shows as transparent and XRGB as black.
    struct wl_shm_pool *pool =
        ftruncate(fd, size) == 0 ? wl_shm_create_pool(shm, fd, size) : nullptr;
    close(fd);
    if (!pool) {
        return nullptr;
    }
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, layer_size, layer_size, stride,
                                  transparent ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    return buffer;
}

bool TearingFixture::open_layer(struct wlr_output *output, uint32_t layer,
                                LayerContent content) noexcept {
    State &state = *state_;
    CHECK(state.layers && !state.layer);
    // A surface that names no output opens on the focused one.
    state.layer_output = output;
    seaside_scene_set_layer_handler(
        state.scene, [](void *data) { return static_cast<State *>(data)->layer_output; }, nullptr,
        nullptr, &state);
    state.layer_configured = false;
    state.layer_surface = wl_compositor_create_surface(state.compositor);
    state.layer = zwlr_layer_shell_v1_get_layer_surface(state.layers, state.layer_surface, nullptr,
                                                        layer, "tearing-fixture");
    CHECK(state.layer_surface && state.layer);
    zwlr_layer_surface_v1_add_listener(state.layer, &layer_listener, &state);
    zwlr_layer_surface_v1_set_size(state.layer, layer_size, layer_size);
    wl_surface_commit(state.layer_surface);
    CHECK(sync() && sync() && state.layer_configured);
    if (content == LayerContent::none) {
        return true;
    }
    struct wl_buffer *buffer = layer_buffer(state.shm, content == LayerContent::transparent);
    CHECK(buffer);
    wl_surface_attach(state.layer_surface, buffer, 0, 0);
    wl_surface_damage_buffer(state.layer_surface, 0, 0, layer_size, layer_size);
    wl_surface_commit(state.layer_surface);
    wl_buffer_destroy(buffer);
    return sync() && sync();
}

bool TearingFixture::blur_layer() noexcept {
    State &state = *state_;
    CHECK(state.effects && state.layer && !state.layer_effect);
    seaside_scene_set_blur(state.scene, true, 1, 2);
    state.layer_effect =
        ext_background_effect_manager_v1_get_background_effect(state.effects, state.layer_surface);
    struct wl_region *region = wl_compositor_create_region(state.compositor);
    wl_region_add(region, 0, 0, layer_size, layer_size);
    ext_background_effect_surface_v1_set_blur_region(state.layer_effect, region);
    wl_region_destroy(region);
    wl_surface_commit(state.layer_surface);
    return sync() && sync();
}

bool TearingFixture::unmap_layer() noexcept {
    wl_surface_attach(state_->layer_surface, nullptr, 0, 0);
    wl_surface_commit(state_->layer_surface);
    return sync() && sync();
}

bool TearingFixture::close_layer() noexcept {
    State &state = *state_;
    if (state.layer_effect) {
        ext_background_effect_surface_v1_destroy(state.layer_effect);
        state.layer_effect = nullptr;
    }
    zwlr_layer_surface_v1_destroy(state.layer);
    wl_surface_destroy(state.layer_surface);
    state.layer = nullptr;
    state.layer_surface = nullptr;
    return sync() && sync();
}
