#include "adaptive_sync_rig.hpp"

#include "part3_bridge.hpp"
#include "tearing-control-v1-client-protocol.h"
#include "wlr_compat.hpp"
#include "xdg-shell-client-protocol.h"

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/types/wlr_output.h>
#include <xf86drm.h>
}

namespace {

seaside::bench::CommitCounters counters;
bool reject_sync = false;
bool reject_sync_on_buffer = false;
bool drm_output = false;

} // namespace

extern "C" bool __real_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state);
extern "C" bool __real_wlr_output_is_drm(struct wlr_output *output);

extern "C" bool __wrap_wlr_output_is_drm(struct wlr_output *output) {
    return drm_output || __real_wlr_output_is_drm(output);
}

// The headless backend has no DRM fd. A modelled DRM output uses atomic KMS
// and offers asynchronous page flips, so the scene attempts tearing.
extern "C" int __real_drmGetCap(int fd, uint64_t capability, uint64_t *value);
extern "C" int __wrap_drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    if (fd == -1 && drm_output && capability == DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP) {
        *value = 1;
        return 0;
    }
    return __real_drmGetCap(fd, capability, value);
}

extern "C" int __real_drmSetClientCap(int fd, uint64_t capability, uint64_t value);
extern "C" int __wrap_drmSetClientCap(int fd, uint64_t capability, uint64_t value) {
    if (fd == -1 && drm_output && capability == DRM_CLIENT_CAP_ATOMIC) {
        return 0;
    }
    return __real_drmSetClientCap(fd, capability, value);
}

// Model a display with adaptive sync around the headless backend, which
// rejects the field. The change still rides the commit it arrived on.
extern "C" bool __wrap_wlr_output_commit_state(struct wlr_output *output,
                                               const struct wlr_output_state *state) {
    ++counters.commits;
    const bool buffer = (state->committed & WLR_OUTPUT_STATE_BUFFER) != 0;
    counters.bufferless += buffer ? 0 : 1;
    counters.tearing += state->tearing_page_flip ? 1 : 0;
    if (!(state->committed & WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)) {
        return __real_wlr_output_commit_state(output, state);
    }
    const bool enabled = output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
    const bool change = enabled != state->adaptive_sync_enabled;
    if (change && state->tearing_page_flip) {
        // The kernel rejects a changed VRR_ENABLED in an asynchronous flip.
        ++counters.sync_tearing;
        ++counters.sync_rejected;
        return false;
    }
    if (change && (reject_sync || (buffer && reject_sync_on_buffer))) {
        ++counters.sync_rejected;
        return false;
    }
    struct wlr_output_state accepted = *state;
    accepted.committed &= ~WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED;
    if (accepted.committed && !__real_wlr_output_commit_state(output, &accepted)) {
        return false;
    }
    if (change) {
        (buffer ? counters.sync_on_buffer : counters.sync_bufferless)++;
    }
    output->adaptive_sync_status = state->adaptive_sync_enabled ? WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED
                                                                : WLR_OUTPUT_ADAPTIVE_SYNC_DISABLED;
    return true;
}

namespace seaside::bench {

CommitCounters &commit_counters() noexcept {
    return counters;
}

void reject_adaptive_sync(bool reject) noexcept {
    reject_sync = reject;
}

void reject_adaptive_sync_on_buffer(bool reject) noexcept {
    reject_sync_on_buffer = reject;
}

void model_drm_output(bool drm) noexcept {
    drm_output = drm;
}

DrmOutputDescription RigDrm::describe_output(wlr_output &output) const {
    return {.make = "Seaside",
            .model = "Adaptive",
            .preferred_width = output.width,
            .preferred_height = output.height,
            .max_refresh_millihz = output.refresh,
            .max_pixels = std::int64_t{output.width} * output.height,
            .adaptive_sync_supported = true};
}

bool RigDrm::output_status(wlr_output &output, DrmOutputStatus &status) {
    const bool sync = output.adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
    status = {};
    status.settings = {nullptr, output.width, output.height, output.refresh, x, y,
                       0,       output.scale, sync};
    status.last_mode = {output.width, output.height, output.refresh};
    status.logical_width = output.width;
    status.logical_height = output.height;
    status.cursor = true;
    status.adaptive_sync = sync;
    return true;
}

bool RigDrm::select_mode(wlr_output &output, DrmOutputSettings &settings) const {
    settings.width = output.width;
    settings.height = output.height;
    settings.refresh_millihz = output.refresh;
    return true;
}

bool RigDrm::check_settings(wlr_output &, const DrmOutputSettings &settings) const {
    return !(reject_sync && settings.adaptive_sync);
}

bool RigDrm::apply_settings(wlr_output &output, const DrmOutputSettings &settings) {
    if (fail_apply)
        return false;
    x = settings.x;
    y = settings.y;
    if ((output.adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) ==
        settings.adaptive_sync) {
        return true;
    }
    ++standalone_applies;
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_adaptive_sync_enabled(&state, settings.adaptive_sync);
    const bool committed = wlr_output_commit_state(&output, &state);
    wlr_output_state_finish(&state);
    if (committed) {
        wlr_output_schedule_frame(&output);
    }
    return committed;
}

struct RigClient {
    ~RigClient() {
        if (tearing)
            wp_tearing_control_v1_destroy(tearing);
        if (tearing_manager)
            wp_tearing_control_manager_v1_destroy(tearing_manager);
        if (toplevel)
            xdg_toplevel_destroy(toplevel);
        if (xdg)
            xdg_surface_destroy(xdg);
        if (surface)
            wl_surface_destroy(surface);
        if (shell)
            xdg_wm_base_destroy(shell);
        if (shm)
            wl_shm_destroy(shm);
        if (compositor)
            wl_compositor_destroy(compositor);
        if (registry)
            wl_registry_destroy(registry);
        if (display)
            wl_display_disconnect(display);
    }

    // Commit a buffer of the configured size for every configure.
    bool repaint() {
        const int width = pending_width > 0 ? pending_width : 64;
        const int height = pending_height > 0 ? pending_height : 64;
        const int stride = width * 4, length = stride * height;
        const int fd = memfd_create("seaside-adaptive-sync-rig", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, length) < 0) {
            if (fd >= 0)
                close(fd);
            return false;
        }
        auto *pool = wl_shm_create_pool(shm, fd, length);
        auto *buffer =
            wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        if (serial != acked)
            xdg_surface_ack_configure(xdg, serial);
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, height);
        wl_surface_commit(surface);
        wl_buffer_destroy(buffer);
        acked = serial;
        return true;
    }

    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    wp_tearing_control_manager_v1 *tearing_manager = nullptr;
    wp_tearing_control_v1 *tearing = nullptr;
    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_toplevel *toplevel = nullptr;
    int pending_width = 0, pending_height = 0;
    std::uint32_t serial = 0, acked = 0;
    unsigned configures = 0;
};

namespace {

void ping(void *, xdg_wm_base *shell, std::uint32_t serial) {
    xdg_wm_base_pong(shell, serial);
}
const xdg_wm_base_listener shell_listener{.ping = ping};

void global(void *data, wl_registry *registry, std::uint32_t name, const char *interface,
            std::uint32_t version) {
    auto &client = *static_cast<RigClient *>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0 && version >= 4) {
        client.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        client.shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        client.shell =
            static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
        xdg_wm_base_add_listener(client.shell, &shell_listener, nullptr);
    } else if (std::strcmp(interface, wp_tearing_control_manager_v1_interface.name) == 0) {
        client.tearing_manager = static_cast<wp_tearing_control_manager_v1 *>(
            wl_registry_bind(registry, name, &wp_tearing_control_manager_v1_interface, 1));
    }
}
void global_remove(void *, wl_registry *, std::uint32_t) {}
const wl_registry_listener registry_listener{.global = global, .global_remove = global_remove};

void surface_configure(void *data, xdg_surface *, std::uint32_t serial) {
    auto &client = *static_cast<RigClient *>(data);
    client.serial = serial;
    ++client.configures;
}
const xdg_surface_listener surface_listener{.configure = surface_configure};

void toplevel_configure(void *data, xdg_toplevel *, std::int32_t width, std::int32_t height,
                        wl_array *) {
    auto &client = *static_cast<RigClient *>(data);
    client.pending_width = width;
    client.pending_height = height;
}
void toplevel_close(void *, xdg_toplevel *) {}
const xdg_toplevel_listener toplevel_listener{.configure = toplevel_configure,
                                              .close = toplevel_close,
                                              .configure_bounds = nullptr,
                                              .wm_capabilities = nullptr};

bool read_client(RigClient &client) {
    if (wl_display_dispatch_pending(client.display) < 0 ||
        (wl_display_flush(client.display) < 0 && errno != EAGAIN)) {
        return false;
    }
    if (wl_display_prepare_read(client.display) != 0) {
        return wl_display_dispatch_pending(client.display) >= 0;
    }
    pollfd descriptor{.fd = wl_display_get_fd(client.display), .events = POLLIN, .revents = 0};
    const int status = poll(&descriptor, 1, 0);
    if (status <= 0 || !(descriptor.revents & POLLIN)) {
        wl_display_cancel_read(client.display);
        return status == 0 || (status < 0 && errno == EINTR);
    }
    return wl_display_read_events(client.display) >= 0 &&
           wl_display_dispatch_pending(client.display) >= 0;
}

} // namespace

AdaptiveSyncRig::AdaptiveSyncRig() : output_(nullptr, part3_output_destroy) {}

AdaptiveSyncRig::~AdaptiveSyncRig() {
    game_.reset();
    other_.reset();
    if (server_) {
        // Let the server see both clients go before the outputs.
        pump(std::chrono::milliseconds(5));
    }
    if (desktop_ && output_) {
        desktop_->on_projection({});
        outputs_->enabled(handle(), false);
        desktop_->remove_output(handle());
    }
    outputs_.reset();
    output_.reset();
    desktop_.reset();
}

wlr_output *AdaptiveSyncRig::handle() const noexcept {
    return part3_output_handle(output_.get());
}

bool AdaptiveSyncRig::start(AdaptiveSync mode) {
    auto server = Server::create();
    if (!server)
        return false;
    server_ = std::move(*server);
    auto *backend = part3_headless_backend_create(server_->display());
    auto *renderer = part3_pixman_renderer_create();
    if (!backend || !renderer || !server_->start(backend, renderer))
        return false;
    auto scene = Scene::create(server_->display(), server_->compositor());
    if (!scene)
        return false;
    scene_ = std::move(*scene);
    config_ = default_config();
    config_.render.adaptive_sync = mode;
    desktop_ = std::make_unique<Desktop>(*scene_, config_);
    outputs_ = std::make_unique<OutputConfig>(drm_, *desktop_);
    output_.reset(part3_output_create(server_->display(), server_->backend(), server_->allocator(),
                                      server_->renderer()));
    if (!output_)
        return false;
    // The production session lets the scene scan out a fullscreen client.
    part3_output_allow_scanout(output_.get());
    auto *output = handle();
    outputs_->observe(output, "DP-1", "seaside-adaptive", true, nullptr);
    const auto *record = outputs_->enabled(output, true);
    if (!record || !desktop_->add_output(output, record->id, {0, 0, output->width, output->height}))
        return false;
    if (!outputs_->apply(config_))
        return false;
    desktop_->set_primary_output(record->id);
    desktop_->on_projection([this] { publish(); });
    game_ = std::make_unique<RigClient>();
    other_ = std::make_unique<RigClient>();
    return open(*game_, game_id_) && open(*other_, other_id_) &&
           pump(std::chrono::milliseconds(50));
}

// Mirrors Session::publish, which every projection runs.
void AdaptiveSyncRig::publish() {
    ++projections;
    ++sync_calls;
    outputs_->sync_fullscreen(config_);
    outputs_->refresh();
}

bool AdaptiveSyncRig::open(RigClient &client, WindowId &id) {
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0)
        return false;
    if (!wl_client_create(server_->display(), sockets[0])) {
        close(sockets[0]);
        close(sockets[1]);
        return false;
    }
    client.display = wl_display_connect_to_fd(sockets[1]);
    if (!client.display)
        return false;
    client.registry = wl_display_get_registry(client.display);
    wl_registry_add_listener(client.registry, &registry_listener, &client);
    wl_display_flush(client.display);
    if (!wait([&] { return client.compositor && client.shm && client.shell; }))
        return false;
    const auto before = desktop_->windows().state().windows().size();
    client.surface = wl_compositor_create_surface(client.compositor);
    client.xdg = xdg_wm_base_get_xdg_surface(client.shell, client.surface);
    xdg_surface_add_listener(client.xdg, &surface_listener, &client);
    client.toplevel = xdg_surface_get_toplevel(client.xdg);
    xdg_toplevel_add_listener(client.toplevel, &toplevel_listener, &client);
    wl_surface_commit(client.surface);
    if (!wait([&] { return client.configures > 0; }))
        return false;
    const bool mapped = wait([&] {
        for (const auto &[window, state] : desktop_->windows().state().windows()) {
            if (state.mapped && window != game_id_ && window != other_id_) {
                id = window;
                return true;
            }
        }
        return false;
    });
    return mapped && desktop_->windows().state().windows().size() == before + 1;
}

bool AdaptiveSyncRig::pump(std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    auto *loop = wl_display_get_event_loop(server_->display());
    do {
        if (wl_event_loop_dispatch(loop, 1) < 0)
            return false;
        wl_display_flush_clients(server_->display());
        for (auto *client : {game_.get(), other_.get()}) {
            if (!client || !client->display)
                continue;
            if (!read_client(*client))
                return false;
            if (client->xdg && client->serial != client->acked && !client->repaint())
                return false;
            wl_display_flush(client->display);
        }
    } while (std::chrono::steady_clock::now() < deadline);
    return true;
}

bool AdaptiveSyncRig::set_game_fullscreen(bool fullscreen) {
    if (desktop_->windows().view(game_id_).fullscreen == fullscreen)
        return true;
    Action toggle{};
    toggle.kind = ActionKind::toggle_window_fullscreen;
    return desktop_->dispatch(toggle, 0, game_id_).value_or(false) &&
           desktop_->windows().view(game_id_).fullscreen == fullscreen;
}

bool AdaptiveSyncRig::request_game_tearing() {
    if (!game_->tearing_manager)
        return false;
    if (!game_->tearing) {
        game_->tearing = wp_tearing_control_manager_v1_get_tearing_control(game_->tearing_manager,
                                                                           game_->surface);
    }
    wp_tearing_control_v1_set_presentation_hint(game_->tearing,
                                                WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
    return repaint_game();
}

bool AdaptiveSyncRig::repaint_game() {
    return game_->repaint() && wl_display_flush(game_->display) >= 0 &&
           pump(std::chrono::milliseconds(1));
}

bool AdaptiveSyncRig::focus_game(bool game) {
    const auto target = game ? game_id_ : other_id_;
    if (desktop_->windows().focused_window() == target)
        return true;
    Action cycle{};
    cycle.kind = ActionKind::cycle_focus_mru;
    return desktop_->dispatch(cycle).has_value() && desktop_->windows().focused_window() == target;
}

bool AdaptiveSyncRig::has_fullscreen() const {
    return desktop_->windows().has_fullscreen(outputs_->outputs().begin()->first);
}

bool AdaptiveSyncRig::adaptive_sync_applied() {
    outputs_->refresh();
    return output().status.adaptive_sync;
}

const OutputConfig::Output &AdaptiveSyncRig::output() const {
    return outputs_->outputs().begin()->second;
}

} // namespace seaside::bench
