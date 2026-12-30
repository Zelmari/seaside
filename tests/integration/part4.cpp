#include "alpha-modifier-v1-client-protocol.h"
#include "automation.hpp"
#include "background_effect.hpp"
#include "desktop.hpp"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "ext-workspace-v1-client-protocol.h"
#include "ipc.hpp"
#include "linux-drm-syncobj-v1-client-protocol.h"
#include "live_config.hpp"
#include "output_capture.hpp"
#include "part3_bridge.hpp"
#include "pointer-constraints-client-protocol.h"
#include "relative-pointer-client-protocol.h"
#include "satellite.hpp"
#include "security-context-v1-client-protocol.h"
#include "server.hpp"
#include "session_control.hpp"
#include "storage_fd.hpp"
#include "test_directory.hpp"
#include "tty_input.hpp"
#include "viewporter-client-protocol.h"
#include "wayland_listener.hpp"
#include "window_list.hpp"
#include "window_screenshot.hpp"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "wlr_compat.hpp"
#include "wlr_layer_shell_client_compat.hpp"
#include "wlroots_bridge.hpp"
#include "workspace_launch.hpp"
#include "workspace_list.hpp"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <linux/input-event-codes.h>
#include <map>
#include <memory>
#include <new>
#include <png.h>
#include <poll.h>
#include <set>
#include <span>
#include <spawn.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon-keysyms.h>
extern "C" {
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_session_lock_v1.h>
}

extern "C" int __real_wl_event_source_remove(wl_event_source *source);
extern "C" int __real_wl_event_source_timer_update(wl_event_source *source, int delay);
struct wlr_scene_node;
struct wlr_scene_rect;
struct wlr_scene_tree;
extern "C" wlr_scene_rect *__real_wlr_scene_rect_create(wlr_scene_tree *parent, int width,
                                                        int height, const float color[4]);
extern "C" void __real_wlr_scene_subsurface_tree_set_clip(wlr_scene_node *node, const wlr_box *box);

namespace {

using seaside::Action;
using seaside::ActionKind;
using seaside::Direction;
using seaside::WindowId;
using seaside::WindowRect;

constexpr WindowRect output_bounds{0, 0, 160, 90};
constexpr int ordinary_width = 48;
constexpr int ordinary_height = 32;
constexpr std::uint8_t super = 1;
constexpr unsigned all_tiled_edges = 0xf;
constexpr std::uint32_t red = 0xa03030;
constexpr std::uint32_t green = 0x30a030;
constexpr std::uint32_t blue = 0x3030a0;

bool reject_next_rect = false;

struct ClipTrace {
    ClipTrace() { active = this; }
    ~ClipTrace() { active = nullptr; }
    ClipTrace(const ClipTrace &) = delete;
    ClipTrace &operator=(const ClipTrace &) = delete;
    inline static ClipTrace *active = nullptr;
    std::vector<wlr_scene_node *> nodes;
};

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "Desktop fixture failed at %s:%d: %s\n", __FILE__, __LINE__,      \
                         #condition);                                                              \
            return false;                                                                          \
        }                                                                                          \
    } while (false)

// Only the desktop opening uses a 90 ms timer in these fixtures. Hold each
// one independently, then run its actual callback with the original delay.
struct OpeningDeadline {
    OpeningDeadline() noexcept { active = this; }
    ~OpeningDeadline() { active = nullptr; }
    OpeningDeadline(const OpeningDeadline &) = delete;
    OpeningDeadline &operator=(const OpeningDeadline &) = delete;

    bool start() const noexcept {
        return !timers.empty() && __real_wl_event_source_timer_update(timers.front(), delay) == 0;
    }

    static inline OpeningDeadline *active = nullptr;
    static constexpr int delay = 90;
    std::vector<wl_event_source *> timers;
    unsigned arms = 0;
};

struct Configure {
    int width = 0;
    int height = 0;
    bool activated = false;
    bool suspended = false;
    bool maximized = false;
    bool fullscreen = false;
    bool resizing = false;
    unsigned tiled_edges = 0;
};

struct Client {
    ~Client() {
        destroy_window();
        if (pointer) {
            wl_pointer_release(pointer);
        }
        if (constraints) {
            zwp_pointer_constraints_v1_destroy(constraints);
        }
        if (relative_manager) {
            zwp_relative_pointer_manager_v1_destroy(relative_manager);
        }
        if (keyboard) {
            wl_keyboard_release(keyboard);
        }
        if (seat) {
            wl_seat_release(seat);
        }
        for (auto *output : outputs) {
            if (output) {
                wl_output_destroy(output);
            }
        }
        if (layers) {
            zwlr_layer_shell_v1_destroy(layers);
        }
        if (capture_sources) {
            ext_output_image_capture_source_manager_v1_destroy(capture_sources);
        }
        if (capture_sessions) {
            ext_image_copy_capture_manager_v1_destroy(capture_sessions);
        }
        if (screencopy) {
            zwlr_screencopy_manager_v1_destroy(screencopy);
        }
        if (data_devices) {
            wl_data_device_manager_destroy(data_devices);
        }
        if (shell) {
            xdg_wm_base_destroy(shell);
        }
        if (activation) {
            xdg_activation_v1_destroy(activation);
        }
        if (decorations) {
            zxdg_decoration_manager_v1_destroy(decorations);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
        }
        if (viewporter) {
            wp_viewporter_destroy(viewporter);
        }
        if (sync_manager) {
            wp_linux_drm_syncobj_manager_v1_destroy(sync_manager);
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display && owns_display) {
            wl_display_disconnect(display);
        }
    }

    void destroy_window() {
        if (decoration) {
            zxdg_toplevel_decoration_v1_destroy(decoration);
            decoration = nullptr;
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (xdg) {
            xdg_surface_destroy(xdg);
            xdg = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
    }

    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wp_viewporter *viewporter = nullptr;
    wp_alpha_modifier_v1 *alpha_modifier = nullptr;
    wp_linux_drm_syncobj_manager_v1 *sync_manager = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    xdg_activation_v1 *activation = nullptr;
    zxdg_decoration_manager_v1 *decorations = nullptr;
    zxdg_toplevel_decoration_v1 *decoration = nullptr;
    zwlr_layer_shell_v1 *layers = nullptr;
    ext_output_image_capture_source_manager_v1 *capture_sources = nullptr;
    ext_image_copy_capture_manager_v1 *capture_sessions = nullptr;
    zwlr_screencopy_manager_v1 *screencopy = nullptr;
    wl_data_device_manager *data_devices = nullptr;
    wl_seat *seat = nullptr;
    wl_keyboard *keyboard = nullptr;
    wl_pointer *pointer = nullptr;
    zwp_pointer_constraints_v1 *constraints = nullptr;
    zwp_relative_pointer_manager_v1 *relative_manager = nullptr;
    std::array<wl_output *, 2> outputs{};
    wl_surface *keyboard_surface = nullptr;
    wl_surface *pointer_surface = nullptr;
    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_toplevel *toplevel = nullptr;
    std::vector<wl_output_transform> transform_hints;
    double pointer_x = 0, pointer_y = 0;
    std::function<void()> on_button_release;
    unsigned compositor_version = 4;
    std::uint32_t decoration_mode = 0;
    unsigned keys = 0;
    unsigned key_releases = 0;
    unsigned button_releases = 0;
    unsigned axis_events = 0;
    std::uint32_t depressed_modifiers = 0;
    unsigned seat_globals = 0;
    unsigned seat_index = 1;
    std::vector<std::string> interfaces;
    std::map<std::string, std::uint32_t, std::less<>> versions;
    std::uint32_t window_list_global = 0;
    std::uint32_t workspace_list_global = 0;
    std::uint32_t capture_list_global = 0;
    std::uint32_t icon_global = 0;
    std::uint32_t sandbox_global = 0;
    unsigned pointer_motions = 0;
    std::uint32_t button_serial = 0;
    Configure pending;
    Configure configured;
    std::uint32_t serial = 0;
    std::uint32_t acked_serial = 0;
    unsigned configures = 0;
    unsigned frames = 0;
    bool owns_display = true;
    bool clipboard_control_available = false;
    bool close_requested = false;
};

struct Popup {
    ~Popup() {
        if (role) {
            xdg_popup_destroy(role);
        }
        if (xdg) {
            xdg_surface_destroy(xdg);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }

    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_popup *role = nullptr;
    WindowRect geometry;
    std::uint32_t serial = 0;
    bool dismissed = false;
};

struct Subsurface {
    ~Subsurface() {
        if (role) {
            wl_subsurface_destroy(role);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
    }

    wl_surface *surface = nullptr;
    wl_subsurface *role = nullptr;
};

struct Layer {
    ~Layer() { destroy(); }
    void destroy() {
        if (role) {
            zwlr_layer_surface_v1_destroy(role);
            role = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
    }
    void create(Client &client, wl_output *output, std::uint32_t level, std::uint32_t anchor,
                std::uint32_t width, std::uint32_t height, int zone) {
        surface = wl_compositor_create_surface(client.compositor);
        role = zwlr_layer_shell_v1_get_layer_surface(client.layers, surface, output, level,
                                                     "seaside-test");
        zwlr_layer_surface_v1_set_anchor(role, anchor);
        zwlr_layer_surface_v1_set_size(role, width, height);
        zwlr_layer_surface_v1_set_exclusive_zone(role, zone);
    }
    zwlr_layer_surface_v1 *role = nullptr;
    wl_surface *surface = nullptr;
    std::uint32_t serial = 0;
    int width = 0;
    int height = 0;
    bool closed = false;
};

void layer_configure(void *data, zwlr_layer_surface_v1 *, std::uint32_t serial, std::uint32_t width,
                     std::uint32_t height) {
    auto &layer = *static_cast<Layer *>(data);
    layer.serial = serial;
    layer.width = static_cast<int>(width);
    layer.height = static_cast<int>(height);
}

void layer_closed(void *data, zwlr_layer_surface_v1 *) {
    static_cast<Layer *>(data)->closed = true;
}

const zwlr_layer_surface_v1_listener layer_listener{.configure = layer_configure,
                                                    .closed = layer_closed};

void keyboard_keymap(void *, wl_keyboard *, std::uint32_t, int fd, std::uint32_t) {
    close(fd);
}
void keyboard_enter(void *data, wl_keyboard *, std::uint32_t, wl_surface *surface, wl_array *) {
    static_cast<Client *>(data)->keyboard_surface = surface;
}
void keyboard_leave(void *data, wl_keyboard *, std::uint32_t, wl_surface *) {
    static_cast<Client *>(data)->keyboard_surface = nullptr;
}
void keyboard_key(void *data, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t,
                  std::uint32_t state) {
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        ++static_cast<Client *>(data)->keys;
    } else {
        ++static_cast<Client *>(data)->key_releases;
    }
}
void keyboard_modifiers(void *data, wl_keyboard *, std::uint32_t, std::uint32_t depressed,
                        std::uint32_t, std::uint32_t, std::uint32_t) {
    static_cast<Client *>(data)->depressed_modifiers = depressed;
}
void keyboard_repeat(void *, wl_keyboard *, std::int32_t, std::int32_t) {}
const wl_keyboard_listener keyboard_listener{.keymap = keyboard_keymap,
                                             .enter = keyboard_enter,
                                             .leave = keyboard_leave,
                                             .key = keyboard_key,
                                             .modifiers = keyboard_modifiers,
                                             .repeat_info = keyboard_repeat};

void pointer_enter(void *data, wl_pointer *, std::uint32_t, wl_surface *surface, wl_fixed_t x,
                   wl_fixed_t y) {
    auto &client = *static_cast<Client *>(data);
    client.pointer_surface = surface;
    client.pointer_x = wl_fixed_to_double(x);
    client.pointer_y = wl_fixed_to_double(y);
}
void pointer_leave(void *data, wl_pointer *, std::uint32_t, wl_surface *) {
    static_cast<Client *>(data)->pointer_surface = nullptr;
}
void pointer_motion(void *data, wl_pointer *, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
    auto &client = *static_cast<Client *>(data);
    ++client.pointer_motions;
    client.pointer_x = wl_fixed_to_double(x);
    client.pointer_y = wl_fixed_to_double(y);
}
void pointer_button(void *data, wl_pointer *, std::uint32_t serial, std::uint32_t, std::uint32_t,
                    std::uint32_t state) {
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        static_cast<Client *>(data)->button_serial = serial;
    } else {
        auto &client = *static_cast<Client *>(data);
        ++client.button_releases;
        if (client.on_button_release) {
            client.on_button_release();
        }
    }
}
void pointer_axis(void *data, wl_pointer *, std::uint32_t, std::uint32_t, wl_fixed_t) {
    ++static_cast<Client *>(data)->axis_events;
}
void pointer_frame(void *, wl_pointer *) {}
void pointer_source(void *, wl_pointer *, std::uint32_t) {}
void pointer_stop(void *, wl_pointer *, std::uint32_t, std::uint32_t) {}
void pointer_discrete(void *, wl_pointer *, std::uint32_t, std::int32_t) {}
const auto pointer_listener = [] {
    wl_pointer_listener listener{};
    listener.enter = pointer_enter;
    listener.leave = pointer_leave;
    listener.motion = pointer_motion;
    listener.button = pointer_button;
    listener.axis = pointer_axis;
    listener.frame = pointer_frame;
    listener.axis_source = pointer_source;
    listener.axis_stop = pointer_stop;
    listener.axis_discrete = pointer_discrete;
    return listener;
}();

void seat_capabilities(void *data, wl_seat *seat, std::uint32_t capabilities) {
    auto &client = *static_cast<Client *>(data);
    if (capabilities & WL_SEAT_CAPABILITY_KEYBOARD && !client.keyboard) {
        client.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(client.keyboard, &keyboard_listener, &client);
    }
    if (capabilities & WL_SEAT_CAPABILITY_POINTER && !client.pointer) {
        client.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(client.pointer, &pointer_listener, &client);
    }
}
void seat_name(void *, wl_seat *, const char *) {}
const wl_seat_listener seat_listener{.capabilities = seat_capabilities, .name = seat_name};

void output_geometry(void *, wl_output *, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                     std::int32_t, const char *, const char *, std::int32_t) {}
void output_mode(void *, wl_output *, std::uint32_t, std::int32_t, std::int32_t, std::int32_t) {}
const wl_output_listener output_listener{.geometry = output_geometry,
                                         .mode = output_mode,
                                         .done = nullptr,
                                         .scale = nullptr,
                                         .name = nullptr,
                                         .description = nullptr};

void ping(void *, xdg_wm_base *shell, std::uint32_t serial) {
    xdg_wm_base_pong(shell, serial);
}
const xdg_wm_base_listener shell_listener{.ping = ping};

void global(void *data, wl_registry *registry, std::uint32_t name, const char *interface,
            std::uint32_t version) {
    auto &client = *static_cast<Client *>(data);
    client.interfaces.emplace_back(interface);
    client.versions[interface] = version;
    if (std::strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0) {
        client.window_list_global = name;
    } else if (std::strcmp(interface, ext_workspace_manager_v1_interface.name) == 0) {
        client.workspace_list_global = name;
    } else if (std::strcmp(interface, ext_foreign_toplevel_list_v1_interface.name) == 0) {
        client.capture_list_global = name;
    } else if (std::strcmp(interface, xdg_toplevel_icon_manager_v1_interface.name) == 0) {
        client.icon_global = name;
    } else if (std::strcmp(interface, wp_security_context_manager_v1_interface.name) == 0) {
        client.sandbox_global = name;
    } else if (std::strcmp(interface, wp_alpha_modifier_v1_interface.name) == 0) {
        client.alpha_modifier = static_cast<wp_alpha_modifier_v1 *>(
            wl_registry_bind(registry, name, &wp_alpha_modifier_v1_interface, 1));
    } else if (std::strcmp(interface, wl_compositor_interface.name) == 0 && version >= 4) {
        client.compositor = static_cast<wl_compositor *>(
            wl_registry_bind(registry, name, &wl_compositor_interface,
                             std::min(version, client.compositor_version)));
    } else if (std::strcmp(interface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0) {
        client.sync_manager = static_cast<wp_linux_drm_syncobj_manager_v1 *>(
            wl_registry_bind(registry, name, &wp_linux_drm_syncobj_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wp_viewporter_interface.name) == 0) {
        client.viewporter = static_cast<wp_viewporter *>(
            wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
    } else if (std::strcmp(interface, wl_subcompositor_interface.name) == 0) {
        client.subcompositor = static_cast<wl_subcompositor *>(
            wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        client.shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0 && version >= 6) {
        client.shell =
            static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, 6));
        xdg_wm_base_add_listener(client.shell, &shell_listener, nullptr);
    } else if (std::strcmp(interface, xdg_activation_v1_interface.name) == 0) {
        client.activation = static_cast<xdg_activation_v1 *>(
            wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1));
    } else if (std::strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        client.decorations = static_cast<zxdg_decoration_manager_v1 *>(
            wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1));
    } else if (std::strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        client.layers = static_cast<zwlr_layer_shell_v1 *>(wl_registry_bind(
            registry, name, &zwlr_layer_shell_v1_interface, std::min(version, 5u)));
    } else if (std::strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) ==
               0) {
        client.capture_sources =
            static_cast<ext_output_image_capture_source_manager_v1 *>(wl_registry_bind(
                registry, name, &ext_output_image_capture_source_manager_v1_interface, 1));
    } else if (std::strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        client.screencopy = static_cast<zwlr_screencopy_manager_v1 *>(
            wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, 1));
    } else if (std::strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
        client.capture_sessions = static_cast<ext_image_copy_capture_manager_v1 *>(
            wl_registry_bind(registry, name, &ext_image_copy_capture_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wl_data_device_manager_interface.name) == 0 && version >= 3) {
        client.data_devices = static_cast<wl_data_device_manager *>(
            wl_registry_bind(registry, name, &wl_data_device_manager_interface, 3));
    } else if (std::strcmp(interface, "zwlr_data_control_manager_v1") == 0) {
        client.clipboard_control_available = true;
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0 && version >= 5) {
        if (++client.seat_globals == client.seat_index) {
            client.seat =
                static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, 5));
            wl_seat_add_listener(client.seat, &seat_listener, &client);
        }
    } else if (std::strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0) {
        client.constraints = static_cast<zwp_pointer_constraints_v1 *>(
            wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1));
    } else if (std::strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
        client.relative_manager = static_cast<zwp_relative_pointer_manager_v1 *>(
            wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        const auto found = std::ranges::find(client.outputs, nullptr);
        if (found != client.outputs.end()) {
            *found =
                static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 1));
            wl_output_add_listener(*found, &output_listener, nullptr);
        }
    }
}

void global_remove(void *, wl_registry *, std::uint32_t) {}
const wl_registry_listener registry_listener{.global = global, .global_remove = global_remove};

void surface_configure(void *data, xdg_surface *, std::uint32_t serial) {
    auto &client = *static_cast<Client *>(data);
    client.configured = client.pending;
    client.serial = serial;
    ++client.configures;
}
const xdg_surface_listener surface_listener{.configure = surface_configure};

void toplevel_configure(void *data, xdg_toplevel *, std::int32_t width, std::int32_t height,
                        wl_array *states) {
    auto &client = *static_cast<Client *>(data);
    client.pending = Configure{.width = width, .height = height};
    auto *state = static_cast<const std::uint32_t *>(states->data);
    for (std::size_t i = 0; i < states->size / sizeof(*state); ++i) {
        client.pending.activated |= state[i] == XDG_TOPLEVEL_STATE_ACTIVATED;
        client.pending.suspended |= state[i] == XDG_TOPLEVEL_STATE_SUSPENDED;
        client.pending.maximized |= state[i] == XDG_TOPLEVEL_STATE_MAXIMIZED;
        client.pending.fullscreen |= state[i] == XDG_TOPLEVEL_STATE_FULLSCREEN;
        client.pending.resizing |= state[i] == XDG_TOPLEVEL_STATE_RESIZING;
        if (state[i] >= XDG_TOPLEVEL_STATE_TILED_LEFT &&
            state[i] <= XDG_TOPLEVEL_STATE_TILED_BOTTOM) {
            client.pending.tiled_edges |= 1u << (state[i] - XDG_TOPLEVEL_STATE_TILED_LEFT);
        }
    }
}
void toplevel_close(void *data, xdg_toplevel *) {
    static_cast<Client *>(data)->close_requested = true;
}
void toplevel_bounds(void *, xdg_toplevel *, std::int32_t, std::int32_t) {}
void toplevel_capabilities(void *, xdg_toplevel *, wl_array *) {}
const xdg_toplevel_listener toplevel_listener{
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_bounds,
    .wm_capabilities = toplevel_capabilities,
};

void popup_surface_configure(void *data, xdg_surface *, std::uint32_t serial) {
    static_cast<Popup *>(data)->serial = serial;
}
const xdg_surface_listener popup_surface_listener{.configure = popup_surface_configure};

void popup_configure(void *data, xdg_popup *, std::int32_t x, std::int32_t y, std::int32_t width,
                     std::int32_t height) {
    static_cast<Popup *>(data)->geometry = WindowRect{x, y, width, height};
}
void popup_done(void *data, xdg_popup *) {
    static_cast<Popup *>(data)->dismissed = true;
}
void popup_repositioned(void *, xdg_popup *, std::uint32_t) {}
const xdg_popup_listener popup_listener{
    .configure = popup_configure, .popup_done = popup_done, .repositioned = popup_repositioned};

void sync_done(void *data, wl_callback *, std::uint32_t) {
    *static_cast<bool *>(data) = true;
}
const wl_callback_listener sync_listener{.done = sync_done};

void frame_done(void *data, wl_callback *callback, std::uint32_t) {
    ++static_cast<Client *>(data)->frames;
    wl_callback_destroy(callback);
}
const wl_callback_listener frame_listener{.done = frame_done};

void watch_transforms(wl_surface *surface, std::vector<wl_output_transform> &events) {
    static const wl_surface_listener hints{
        .enter = [](void *, wl_surface *, wl_output *) {},
        .leave = [](void *, wl_surface *, wl_output *) {},
        .preferred_buffer_scale = [](void *, wl_surface *, int32_t) {},
        .preferred_buffer_transform =
            [](void *data, wl_surface *, uint32_t transform) {
                static_cast<std::vector<wl_output_transform> *>(data)->push_back(
                    static_cast<wl_output_transform>(transform));
            },
    };
    wl_surface_add_listener(surface, &hints, &events);
}

class Connection {
  public:
    explicit Connection(wl_display *server) : server_(server) {}

    bool connect(Client &client) {
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0) {
            std::perror("desktop socketpair");
            return false;
        }
        if (!wl_client_create(server_, sockets[0])) {
            std::perror("desktop wl_client_create");
            close(sockets[0]);
            close(sockets[1]);
            return false;
        }
        client.display = wl_display_connect_to_fd(sockets[1]);
        if (!client.display) {
            std::perror("desktop wl_display_connect_to_fd");
            return false;
        }
        return bind_globals(client);
    }

    bool connect_socket(Client &client, const std::filesystem::path &socket) {
        client.display = wl_display_connect(socket.c_str());
        return client.display && bind_globals(client);
    }

    bool connect_background(Client &client, seaside::WorkspaceId workspace,
                            seaside::WorkspaceLaunchCompletion complete) {
        const auto scoped = seaside::connect_workspace_client(server_, workspace);
        if (!scoped) {
            return false;
        }
        client.display = wl_display_connect_to_fd(scoped->child_fd);
        return client.display &&
               seaside::await_workspace_window(scoped->client, std::move(complete)) &&
               bind_globals(client);
    }

    bool connect_sibling(Client &client, const Client &owner) {
        client.display = owner.display;
        client.owns_display = false;
        return bind_globals(client);
    }

    // Drive both ends of real Wayland connections from one thread. The test
    // has no sleeps or races with a separate owner of the compositor state.
    bool pump(Client &client) {
        if (wl_display_dispatch_pending(client.display) < 0 ||
            (wl_display_flush(client.display) < 0 && errno != EAGAIN) ||
            wl_event_loop_dispatch(wl_display_get_event_loop(server_), 5) < 0) {
            return false;
        }
        wl_display_flush_clients(server_);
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

    template <class Predicate> bool wait(Client &client, Predicate ready) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!ready() && std::chrono::steady_clock::now() < deadline) {
            if (!pump(client)) {
                return false;
            }
        }
        return ready();
    }

    bool roundtrip(Client &client) {
        bool done = false;
        auto *callback = wl_display_sync(client.display);
        wl_callback_add_listener(callback, &sync_listener, &done);
        const bool complete = wait(client, [&] { return done; });
        wl_callback_destroy(callback);
        return complete;
    }

    bool open(Client &client, int minimum_width = 0, bool negotiate_decoration = false) {
        client.surface = wl_compositor_create_surface(client.compositor);
        watch_transforms(client.surface, client.transform_hints);
        client.xdg = xdg_wm_base_get_xdg_surface(client.shell, client.surface);
        xdg_surface_add_listener(client.xdg, &surface_listener, &client);
        client.toplevel = xdg_surface_get_toplevel(client.xdg);
        xdg_toplevel_add_listener(client.toplevel, &toplevel_listener, &client);
        if (negotiate_decoration) {
            if (!client.decorations) {
                return false;
            }
            client.decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
                client.decorations, client.toplevel);
            static const zxdg_toplevel_decoration_v1_listener listener{
                .configure =
                    [](void *data, zxdg_toplevel_decoration_v1 *, std::uint32_t mode) {
                        static_cast<Client *>(data)->decoration_mode = mode;
                    },
            };
            zxdg_toplevel_decoration_v1_add_listener(client.decoration, &listener, &client);
            zxdg_toplevel_decoration_v1_set_mode(client.decoration,
                                                 ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
        if (minimum_width) {
            xdg_toplevel_set_min_size(client.toplevel, minimum_width, 0);
        }
        wl_surface_commit(client.surface);
        return wait(client, [&] { return client.configures > 0; });
    }

    // Opens a toplevel whose smallest and largest sizes are the same.
    bool open_fixed(Client &client, int width, int height) {
        client.surface = wl_compositor_create_surface(client.compositor);
        client.xdg = xdg_wm_base_get_xdg_surface(client.shell, client.surface);
        xdg_surface_add_listener(client.xdg, &surface_listener, &client);
        client.toplevel = xdg_surface_get_toplevel(client.xdg);
        xdg_toplevel_add_listener(client.toplevel, &toplevel_listener, &client);
        xdg_toplevel_set_min_size(client.toplevel, width, height);
        xdg_toplevel_set_max_size(client.toplevel, width, height);
        wl_surface_commit(client.surface);
        return wait(client, [&] { return client.configures > 0; });
    }

    bool attach(Client &client, int width, int height, bool ack = true, std::uint32_t rgb = 0) {
        return attach(client, client.surface, client.xdg, ack ? client.serial : 0, width, height,
                      rgb);
    }

    bool queue_paint(Client &client, int width, int height, std::uint32_t rgb) {
        return queue_buffer(client, client.surface, nullptr, 0, width, height, rgb);
    }

    bool repaint_surface(Client &client, int width, int height, std::uint32_t rgb) {
        const WindowRect whole{0, 0, INT32_MAX, INT32_MAX};
        return queue_buffer(client, client.surface, nullptr, 0, width, height, rgb, nullptr, 0,
                            &whole) &&
               roundtrip(client);
    }

    bool paint_patch(Client &client, wl_surface *surface, int width, int height,
                     std::uint32_t background, WindowRect patch, std::uint32_t color,
                     const WindowRect *surface_damage = nullptr) {
        return queue_buffer(client, surface, nullptr, 0, width, height, background, &patch, color,
                            surface_damage) &&
               roundtrip(client);
    }

    bool attach_configured(Client &client, std::uint32_t rgb = 0) {
        return attach(client, client.configured.width, client.configured.height,
                      client.serial != client.acked_serial, rgb);
    }

    // Four distinct logical corners let the output observer catch a missing
    // or reversed rotation. Buffer dimensions are physical; configures aren't.
    bool paint_corners(Client &client, bool obey_hint) {
        const auto transform = obey_hint && !client.transform_hints.empty()
                                   ? client.transform_hints.back()
                                   : WL_OUTPUT_TRANSFORM_NORMAL;
        const int width = client.configured.width, height = client.configured.height;
        const bool rotated =
            transform == WL_OUTPUT_TRANSFORM_90 || transform == WL_OUTPUT_TRANSFORM_270;
        const int stride = rotated ? height : width;
        std::vector<uint32_t> pixels(width * height);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                int bx = x, by = y;
                if (transform == WL_OUTPUT_TRANSFORM_90) {
                    bx = y;
                    by = width - 1 - x;
                } else if (transform == WL_OUTPUT_TRANSFORM_270) {
                    bx = height - 1 - y;
                    by = x;
                }
                pixels[by * stride + bx] = y < height / 2 ? (x < width / 2 ? red : green)
                                                          : (x < width / 2 ? blue : 0xffffff);
            }
        }
        wl_surface_set_buffer_transform(client.surface, transform);
        const auto frames = client.frames;
        wl_callback_add_listener(wl_surface_frame(client.surface), &frame_listener, &client);
        const auto serial = client.serial == client.acked_serial ? 0 : client.serial;
        return queue_buffer(client, client.surface, client.xdg, serial, stride,
                            rotated ? width : height, 0, nullptr, 0, nullptr, pixels) &&
               wait(client, [&] { return client.frames > frames; });
    }

    bool attach_subsurface(Client &client, Subsurface &subsurface, int width, int height,
                           std::uint32_t rgb) {
        return attach(client, subsurface.surface, nullptr, 0, width, height, rgb);
    }

    bool attach_layer(Client &client, Layer &layer, std::uint32_t rgb) {
        zwlr_layer_surface_v1_ack_configure(layer.role, layer.serial);
        return attach(client, layer.surface, nullptr, 0, layer.width, layer.height, rgb);
    }

    static xdg_positioner *popup_positioner(Client &client, int anchor_x) {
        auto *positioner = xdg_wm_base_create_positioner(client.shell);
        xdg_positioner_set_size(positioner, 12, 8);
        xdg_positioner_set_anchor_rect(positioner, anchor_x, 0, 10, 10);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        return positioner;
    }

    bool open_popup(Client &client, Popup &popup, Layer *layer = nullptr, std::uint32_t grab = 0,
                    int anchor_x = 0, Popup *parent = nullptr, std::uint32_t rgb = 0) {
        popup.surface = wl_compositor_create_surface(client.compositor);
        popup.xdg = xdg_wm_base_get_xdg_surface(client.shell, popup.surface);
        xdg_surface_add_listener(popup.xdg, &popup_surface_listener, &popup);
        auto *positioner = popup_positioner(client, anchor_x);
        popup.role = xdg_surface_get_popup(popup.xdg,
                                           layer    ? nullptr
                                           : parent ? parent->xdg
                                                    : client.xdg,
                                           positioner);
        xdg_positioner_destroy(positioner);
        xdg_popup_add_listener(popup.role, &popup_listener, &popup);
        if (layer) {
            zwlr_layer_surface_v1_get_popup(layer->role, popup.role);
        }
        if (grab) {
            xdg_popup_grab(popup.role, client.seat, grab);
        }
        wl_surface_commit(popup.surface);
        return wait(client, [&] { return popup.serial || popup.dismissed; }) && !popup.dismissed &&
               attach(client, popup.surface, popup.xdg, popup.serial, popup.geometry.width,
                      popup.geometry.height, rgb);
    }

  private:
    bool bind_globals(Client &client) {
        client.registry = wl_display_get_registry(client.display);
        wl_registry_add_listener(client.registry, &registry_listener, &client);
        return roundtrip(client) && client.compositor && client.shm && client.shell;
    }

    bool attach(Client &client, wl_surface *surface, xdg_surface *xdg, std::uint32_t serial,
                int width, int height, std::uint32_t rgb = 0) {
        return queue_buffer(client, surface, xdg, serial, width, height, rgb) && roundtrip(client);
    }

    bool queue_buffer(Client &client, wl_surface *surface, xdg_surface *xdg, std::uint32_t serial,
                      int width, int height, std::uint32_t rgb, const WindowRect *patch = nullptr,
                      std::uint32_t patch_color = 0, const WindowRect *surface_damage = nullptr,
                      std::span<const std::uint32_t> pixels = {}) {
        if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
            return false;
        }
        const int stride = width * 4;
        const int length = stride * height;
        const int fd = memfd_create("seaside-desktop-client", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (ftruncate(fd, length) < 0) {
            close(fd);
            return false;
        }
        if (rgb || patch || !pixels.empty()) {
            void *data =
                mmap(nullptr, static_cast<std::size_t>(length), PROT_WRITE, MAP_SHARED, fd, 0);
            if (data == MAP_FAILED) {
                close(fd);
                return false;
            }
            if (pixels.empty()) {
                std::fill_n(static_cast<std::uint32_t *>(data), width * height, rgb);
            } else {
                std::copy(pixels.begin(), pixels.end(), static_cast<std::uint32_t *>(data));
            }
            if (patch) {
                for (int y = patch->y; y < patch->y + patch->height; ++y) {
                    auto *row = static_cast<std::uint32_t *>(data) + y * width;
                    std::fill_n(row + patch->x, patch->width, patch_color);
                }
            }
            munmap(data, static_cast<std::size_t>(length));
        }
        auto *pool = wl_shm_create_pool(client.shm, fd, length);
        auto *buffer =
            wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        if (serial) {
            xdg_surface_ack_configure(xdg, serial);
            if (surface == client.surface) {
                client.acked_serial = serial;
            }
        }
        wl_surface_attach(surface, buffer, 0, 0);
        const auto damage = patch ? *patch : WindowRect{0, 0, width, height};
        if (surface_damage) {
            wl_surface_damage(surface, surface_damage->x, surface_damage->y, surface_damage->width,
                              surface_damage->height);
        } else {
            wl_surface_damage_buffer(surface, damage.x, damage.y, damage.width, damage.height);
        }
        wl_surface_commit(surface);
        wl_buffer_destroy(buffer);
        return true;
    }

    wl_display *server_;
};

wlr_scene_node *committed_clip(Connection &connection, Client &client, wl_surface *surface) {
    ClipTrace trace;
    wl_surface_commit(surface);
    return connection.roundtrip(client) && trace.nodes.size() == 1 ? trace.nodes.front() : nullptr;
}

bool hit(seaside::Scene &scene, WindowRect geometry, WindowId id) {
    seaside_scene_target target{};
    return scene.window_at(geometry.x + 3, geometry.y + 3, target) && target.id == id &&
           target.surface == scene.window_surface(id) && target.sx == 3.0 && target.sy == 3.0;
}

Action monitor_action(ActionKind kind, std::int64_t step) {
    Action result{};
    result.kind = kind;
    result.argument = step;
    return result;
}

// The workspace number on a named monitor, as IPC and bars ask for it.
Action workspace_on(ActionKind kind, std::int64_t number, std::string output) {
    Action result{};
    result.kind = kind;
    result.argument = number;
    result.text = std::move(output);
    return result;
}

Action action(ActionKind kind, std::int64_t argument = 0) {
    Action result{};
    result.kind = kind;
    result.argument = argument;
    return result;
}

Action directional_action(ActionKind kind, Direction direction, int distance = 0) {
    auto result = action(kind, distance);
    result.direction = direction;
    return result;
}

using Output = std::unique_ptr<part3_output, decltype(&part3_output_destroy)>;

struct Fixture {
    wl_display *display;
    seaside::Scene &scene;
    seaside::Desktop &desktop;
    wlr_backend *backend;
    wlr_allocator *allocator;
    wlr_renderer *renderer;

    Output output(int refresh = 60000) const {
        return Output(part3_output_create(display, backend, allocator, renderer, refresh),
                      part3_output_destroy);
    }
};

bool start_fixture_server(seaside::Server &server, bool gpu, const char *render_node) {
    auto *backend = part3_headless_backend_create(server.display());
    auto *renderer = render_node      ? part3_render_node_renderer(render_node)
                     : gpu && backend ? wlr_renderer_autocreate(backend)
                                      : part3_pixman_renderer_create();
    if (!backend || !renderer) {
        if (backend) {
            seaside_wlr_backend_destroy(backend);
        }
        if (renderer) {
            seaside_wlr_renderer_destroy(renderer);
        }
        return false;
    }
    return server.start(backend, renderer).has_value();
}

enum class SceneSetup { server_first, tty_order, watch_after_map };

template <typename Scenario>
bool run_fixture(const seaside::Config &config, Scenario scenario, bool gpu = false,
                 SceneSetup setup = SceneSetup::server_first, const char *render_node = nullptr) {
    auto server = seaside::Server::create();
    REQUIRE(server);
    auto *display = (*server)->display();
    if (setup == SceneSetup::server_first) {
        REQUIRE(start_fixture_server(**server, gpu, render_node));
    }
    auto scene = seaside::Scene::create(display, (*server)->compositor());
    REQUIRE(scene);
    if (setup != SceneSetup::server_first) {
        REQUIRE(start_fixture_server(**server, gpu, render_node));
        if (setup == SceneSetup::tty_order) {
            (*scene)->watch_surfaces((*server)->compositor());
        }
    }
    if (render_node) {
        REQUIRE((*server)->dmabuf());
        (*scene)->set_linux_dmabuf((*server)->dmabuf());
    }
    seaside::Desktop desktop(**scene, config);
    return scenario({display, **scene, desktop, (*server)->backend(), (*server)->allocator(),
                     (*server)->renderer()});
}

bool run_workspace_launch(const Fixture &fixture) {
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && wlr_data_device_manager_create(fixture.display));
    REQUIRE(wlr_data_control_manager_v1_create(fixture.display));
    auto &desktop = fixture.desktop;
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", {160, 0, 160, 90}));
    const auto &windows = desktop.windows();
    const auto right_1 = *windows.workspace_on("right", 1);
    const auto right_3 = *windows.workspace_on("right", 3);
    REQUIRE(windows.workspace_visible(1) && windows.workspace_visible(right_1));
    REQUIRE(!windows.workspace_visible(2) && !windows.workspace_visible(right_3));

    Connection connection(fixture.display);
    Client foreground;
    REQUIRE(connection.connect(foreground) && foreground.layers && foreground.activation);
    REQUIRE(foreground.data_devices && foreground.clipboard_control_available);
    REQUIRE(connection.open(foreground));
    REQUIRE(connection.attach(foreground, ordinary_width, ordinary_height, true, red));
    const auto foreground_id = desktop.keyboard_window();
    REQUIRE(foreground_id);

    auto result = std::make_shared<std::optional<seaside::WorkspaceLaunchResult>>();
    Client app;
    REQUIRE(connection.connect_background(app, 2, [result](auto reply) { *result = reply; }));
    REQUIRE(!app.layers && !app.activation && !app.clipboard_control_available);
    REQUIRE(app.data_devices);
    REQUIRE(connection.open(app));
    REQUIRE(!*result && desktop.keyboard_window() == foreground_id);
    REQUIRE(windows.state().workspace(2)->windows.size() == 1);
    const auto window = *windows.state().workspace(2)->windows.begin();
    REQUIRE(connection.attach(app, ordinary_width, ordinary_height, true, green));
    REQUIRE(*result && result->value() && *result->value() == window);
    REQUIRE(!windows.view(window).visible && desktop.keyboard_window() == foreground_id);

    {
        Client other;
        REQUIRE(connection.connect(other) && connection.open(other));
        REQUIRE(connection.attach(other, ordinary_width, ordinary_height));
        const auto other_id = desktop.keyboard_window();
        REQUIRE(other_id && other_id != foreground_id);
        const auto before_request = fixture.scene.snapshot().window_placements;
        xdg_toplevel_set_maximized(app.toplevel);
        REQUIRE(connection.roundtrip(app) && windows.view(window).maximized);
        const auto placed = fixture.scene.snapshot().window_placements;
        REQUIRE(placed - before_request == 1 && desktop.keyboard_window() == other_id);
        REQUIRE(desktop.dispatch(action(ActionKind::cycle_focus_mru)).value_or(false));
        REQUIRE(fixture.scene.snapshot().window_placements - placed == 2);
        REQUIRE(connection.wait(app, [&] { return app.configured.maximized; }));
        REQUIRE(!app.configured.activated && connection.attach_configured(app, green));

        xdg_toplevel_set_fullscreen(app.toplevel, nullptr);
        REQUIRE(connection.wait(app, [&] { return app.configured.fullscreen; }));
        REQUIRE(!app.configured.activated && !app.configured.maximized &&
                app.configured.width == output_bounds.width &&
                app.configured.height == output_bounds.height);
        REQUIRE(connection.attach_configured(app, green));
        REQUIRE(!fixture.scene.visible_output(fixture.scene.window_surface(window)) &&
                !desktop.fullscreen_inhibits_idle(part3_output_handle(left.get())));
        REQUIRE(desktop.keyboard_window() == foreground_id &&
                hit(fixture.scene, windows.view(*foreground_id).geometry, *foreground_id));
        xdg_toplevel_unset_fullscreen(app.toplevel);
        REQUIRE(connection.wait(
            app, [&] { return !app.configured.fullscreen && app.configured.maximized; }));
        xdg_toplevel_unset_maximized(app.toplevel);
        REQUIRE(connection.wait(app, [&] { return !app.configured.maximized; }));
        REQUIRE(!app.configured.activated && app.configured.width == ordinary_width &&
                app.configured.height == ordinary_height);
        REQUIRE(connection.attach_configured(app, green));
    }

    Client dialog;
    REQUIRE(connection.connect_sibling(dialog, app) && connection.open(dialog));
    const auto child = *windows.state().workspace(2)->windows.rbegin();
    REQUIRE(child != window);
    xdg_toplevel_set_parent(dialog.toplevel, app.toplevel);
    REQUIRE(connection.attach(dialog, ordinary_width, ordinary_height, true, blue));
    REQUIRE(windows.is_descendant(child, window));
    REQUIRE(windows.state().window(child)->home_workspace == 2);
    REQUIRE(!windows.view(child).visible && desktop.keyboard_window() == foreground_id);
    const auto denied = desktop.move_background_window(child, right_1);
    REQUIRE(!denied && denied.error() == seaside::DesktopActionError::invalid_state);
    REQUIRE(desktop.move_background_window(child, right_3).value_or(false));
    REQUIRE(windows.state().window(window)->home_workspace == right_3);
    REQUIRE(windows.state().window(child)->home_workspace == right_3);
    REQUIRE(desktop.keyboard_window() == foreground_id);

    Popup hidden_popup;
    REQUIRE(connection.open_popup(app, hidden_popup));
    REQUIRE(desktop.keyboard_window() == foreground_id);
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 3, "right")));
    REQUIRE(windows.view(window).visible && windows.view(child).visible);
    Popup visible_popup;
    REQUIRE(!connection.open_popup(app, visible_popup) && visible_popup.dismissed);
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "right")));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "left")));
    REQUIRE(desktop.keyboard_window() == foreground_id);

    wl_surface_attach(app.surface, nullptr, 0, 0);
    wl_surface_commit(app.surface);
    REQUIRE(connection.roundtrip(app));
    const auto earlier_configure = app.configures;
    wl_surface_commit(app.surface);
    REQUIRE(connection.wait(app, [&] { return app.configures > earlier_configure; }));
    REQUIRE(connection.attach(app, ordinary_width, ordinary_height));
    REQUIRE(windows.state().window(window)->home_workspace == right_3);
    REQUIRE(!windows.view(window).visible && desktop.keyboard_window() == foreground_id);

    auto late_result = std::make_shared<std::optional<seaside::WorkspaceLaunchResult>>();
    Client late;
    REQUIRE(connection.connect_background(late, 3,
                                          [late_result](auto reply) { *late_result = reply; }));
    REQUIRE(connection.open(late));
    REQUIRE(desktop.action(action(ActionKind::workspace, 3)));
    REQUIRE(!connection.attach(late, ordinary_width, ordinary_height));
    REQUIRE(*late_result && !late_result->value());
    REQUIRE(late_result->value().error() == seaside::WorkspaceLaunchError::workspace_visible);
    REQUIRE(windows.focused_workspace() == 3 && !desktop.keyboard_window());
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_titlebars(const Fixture &fixture) {
    constexpr auto client_side = ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    constexpr auto server_side = ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    Connection connection(fixture.display);
    Client first;
    REQUIRE(connection.connect(first) && connection.open(first, 0, true));
    REQUIRE(first.decoration_mode == client_side);
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));

    auto config = seaside::default_config();
    config.window.titlebars = false;
    fixture.desktop.apply_config(config);
    REQUIRE(connection.wait(first, [&] { return first.decoration_mode == server_side; }));

    // Reverse the policy while the client still owes an acknowledgement.
    config.window.titlebars = true;
    fixture.desktop.apply_config(config);
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));
    REQUIRE(connection.wait(first, [&] { return first.decoration_mode == client_side; }));
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));

    config.window.titlebars = false;
    fixture.desktop.apply_config(config);
    Client second;
    REQUIRE(connection.connect(second) && connection.open(second, 0, true));
    REQUIRE(second.decoration_mode == server_side);
    zxdg_toplevel_decoration_v1_set_mode(second.decoration, client_side);
    REQUIRE(connection.attach(second, ordinary_width, ordinary_height));
    REQUIRE(second.decoration_mode == server_side);
    REQUIRE(connection.wait(first, [&] { return first.decoration_mode == server_side; }));
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));

    config.window.titlebars = true;
    fixture.desktop.apply_config(config);
    REQUIRE(connection.wait(first, [&] { return first.decoration_mode == client_side; }));
    REQUIRE(connection.wait(second, [&] { return second.decoration_mode == client_side; }));
    return !fixture.desktop.failed();
}

bool run_sparse_view_ids(const Fixture &fixture) {
    // Exercise two concurrent live IDs with identical low bits and a large gap.
    constexpr WindowId low = 17, high = (WindowId{1} << 48) + low;
    WindowId next = low;
    fixture.scene.set_window_handler(
        [](void *data, const seaside_scene_window_event *event) -> WindowId {
            return event->kind == SEASIDE_WINDOW_CREATED ? *static_cast<WindowId *>(data) : 0;
        },
        &next);
    Connection connection(fixture.display);
    Client first, second;
    REQUIRE(connection.connect(first) && connection.open(first));
    next = high;
    REQUIRE(connection.connect(second) && connection.open(second));
    xdg_toplevel_set_app_id(first.toplevel, "low");
    xdg_toplevel_set_app_id(second.toplevel, "high");
    REQUIRE(connection.attach(first, 20, 10) && connection.attach(second, 30, 15));
    const auto app_id = [&](WindowId id) {
        const char *value = fixture.scene.window_metadata(id).app_id;
        return std::string_view(value ? value : "");
    };
    REQUIRE(app_id(low) == "low" && app_id(high) == "high");
    first.destroy_window();
    REQUIRE(connection.roundtrip(first));
    REQUIRE(!fixture.scene.window_metadata(low).app_id);
    auto *surface = fixture.scene.window_surface(high);
    REQUIRE(surface && !fixture.scene.window_surface(low));
    wl_surface_attach(second.surface, nullptr, 0, 0);
    wl_surface_commit(second.surface);
    REQUIRE(connection.roundtrip(second) && !fixture.scene.window_surface(high));
    xdg_toplevel_set_app_id(second.toplevel, "remapped");
    const auto before = second.configures;
    wl_surface_commit(second.surface);
    REQUIRE(connection.wait(second, [&] { return second.configures > before; }));
    REQUIRE(connection.attach(second, 24, 12) && fixture.scene.window_surface(high) == surface);
    REQUIRE(app_id(high) == "remapped");
    second.destroy_window();
    REQUIRE(connection.roundtrip(second) && !fixture.scene.window_metadata(high).app_id);
    fixture.scene.set_window_handler(nullptr, nullptr);
    return true;
}

bool run_part4(const Fixture &fixture) {
    auto &scene = fixture.scene;
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    const auto &windows = desktop.windows();
    const auto original_workspace = windows.focused_workspace();
    REQUIRE(original_workspace);

    Connection connection(fixture.display);
    Client first;
    REQUIRE(connection.connect(first));
    REQUIRE(connection.open(first));
    REQUIRE(first.configured.width == 0 && first.configured.height == 0 &&
            !first.configured.activated);
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));
    REQUIRE(connection.wait(first, [&] { return first.configured.activated; }));
    const auto a = windows.focused_window();
    REQUIRE(a);
    const auto first_geometry = windows.view(*a).geometry;
    REQUIRE(hit(scene, first_geometry, *a));

    Client second;
    REQUIRE(connection.connect(second));
    REQUIRE(connection.open(second));
    REQUIRE(connection.attach(second, ordinary_width, ordinary_height));
    REQUIRE(connection.wait(second, [&] { return second.configured.activated; }));
    REQUIRE(connection.wait(first, [&] { return !first.configured.activated; }));
    const auto b = windows.focused_window();
    REQUIRE(b && b != a);
    const auto ordinary = windows.view(*b).geometry;
    REQUIRE(ordinary.width == ordinary_width && ordinary.height == ordinary_height);
    REQUIRE(hit(scene, ordinary, *b));

    xdg_toplevel_set_maximized(second.toplevel);
    REQUIRE(connection.wait(second, [&] { return second.configured.maximized; }));
    const WindowRect maximized{12, 12, 136, 66};
    REQUIRE(second.configured.width == maximized.width &&
            second.configured.height == maximized.height);
    REQUIRE(connection.attach(second, second.configured.width, second.configured.height));
    REQUIRE(windows.view(*b).geometry == maximized);
    xdg_toplevel_set_fullscreen(second.toplevel, nullptr);
    REQUIRE(connection.wait(second, [&] { return second.configured.fullscreen; }));
    REQUIRE(connection.attach(second, second.configured.width, second.configured.height));
    xdg_toplevel_unset_fullscreen(second.toplevel);
    REQUIRE(connection.wait(
        second, [&] { return !second.configured.fullscreen && second.configured.maximized; }));
    REQUIRE(connection.attach(second, second.configured.width, second.configured.height));
    xdg_toplevel_unset_maximized(second.toplevel);
    // Submit one last old-size buffer before the new configure is acked.
    REQUIRE(connection.attach(second, maximized.width, maximized.height, false));
    REQUIRE(connection.wait(second, [&] { return !second.configured.maximized; }));
    REQUIRE(second.configured.width == ordinary.width &&
            second.configured.height == ordinary.height);
    REQUIRE(connection.attach(second, second.configured.width, second.configured.height));
    REQUIRE(windows.view(*b).geometry == ordinary);

    REQUIRE(desktop.action(action(ActionKind::move_to_workspace, 4)));
    REQUIRE(windows.focused_window() == b && windows.focused_workspace() == 4);
    REQUIRE(windows.state().window(*b)->home_workspace == 4 && !windows.view(*a).visible);
    REQUIRE(desktop.action(action(ActionKind::workspace, *original_workspace)));
    REQUIRE(connection.wait(first, [&] { return first.configured.activated; }));
    REQUIRE(connection.wait(second, [&] { return !second.configured.activated; }));
    REQUIRE(windows.focused_window() == a && !windows.view(*b).visible);
    REQUIRE(hit(scene, first_geometry, *a));

    {
        Popup popup;
        REQUIRE(connection.open_popup(first, popup));
        REQUIRE(popup.geometry == (WindowRect{10, 10, 12, 8}));
        seaside_scene_target target{};
        const double x = first_geometry.x + popup.geometry.x + 2;
        const double y = first_geometry.y + popup.geometry.y + 2;
        REQUIRE(scene.window_at(x, y, target));
        REQUIRE(target.id == a && target.surface != scene.window_surface(*a));
        REQUIRE(target.sx == 2.0 && target.sy == 2.0);
        REQUIRE(desktop.action(action(ActionKind::workspace, 4)));
        REQUIRE(connection.wait(first, [&] { return popup.dismissed; }));
        REQUIRE(!windows.view(*a).visible);
        REQUIRE(desktop.action(action(ActionKind::workspace, *original_workspace)));
    }

    REQUIRE(desktop.action(action(ActionKind::toggle_window_pin)));
    REQUIRE(desktop.action(action(ActionKind::workspace, 4)));
    REQUIRE(windows.view(*a).visible && windows.view(*a).pinned);
    REQUIRE(windows.state().window(*a)->home_workspace == *original_workspace);
    REQUIRE(windows.focused_window() == b);
    desktop.remove_output(part3_output_handle(output.get()));
    output.reset();
    REQUIRE(!windows.focused_window() && !windows.focused_output());
    REQUIRE(!windows.view(*a).visible && !windows.view(*b).visible);
    REQUIRE(windows.state().window(*a)->mapped && windows.state().window(*b)->mapped);
    REQUIRE(connection.roundtrip(first) && connection.roundtrip(second));

    output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    REQUIRE(windows.focused_workspace() == 4 && windows.focused_window() == b);
    REQUIRE(windows.view(*a).visible && windows.view(*b).visible);
    REQUIRE(hit(scene, ordinary, *b));
    auto *frame = wl_surface_frame(second.surface);
    wl_callback_add_listener(frame, &frame_listener, &second);
    wl_surface_damage_buffer(second.surface, 0, 0, ordinary.width, ordinary.height);
    wl_surface_commit(second.surface);
    REQUIRE(connection.wait(second, [&] { return second.frames == 1; }));

    const auto mapping = windows.state().window(*b)->initial_mapping_seq;
    wl_surface_attach(second.surface, nullptr, 0, 0);
    wl_surface_commit(second.surface);
    REQUIRE(connection.roundtrip(second));
    REQUIRE(!windows.state().window(*b)->mapped && !windows.view(*b).visible);
    const auto count = second.configures;
    wl_surface_commit(second.surface);
    REQUIRE(connection.wait(second, [&] { return second.configures > count; }));
    REQUIRE(connection.attach(second, ordinary_width, ordinary_height));
    REQUIRE(windows.state().window(*b)->mapped && windows.focused_window() == b);
    REQUIRE(windows.state().window(*b)->initial_mapping_seq == mapping);

    REQUIRE(desktop.action(action(ActionKind::close_window)));
    REQUIRE(connection.wait(second, [&] { return second.close_requested; }));
    second.destroy_window();
    REQUIRE(connection.roundtrip(second));
    REQUIRE(!windows.state().window(*b));
    REQUIRE(desktop.action(action(ActionKind::workspace, *original_workspace)));
    REQUIRE(windows.focused_window() == a);
    first.destroy_window();
    REQUIRE(connection.roundtrip(first));
    REQUIRE(windows.state().window_count() == 0);
    REQUIRE(!windows.focused_window() && windows.state().valid());
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

bool run_failure_report(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    unsigned reports = 0;
    desktop.on_failure([&] { ++reports; });
    REQUIRE(desktop.dispatch(action(ActionKind::workspace, 2)) && !desktop.failed() && !reports);
    desktop.on_projection([] { throw std::bad_alloc(); });
    REQUIRE(!desktop.dispatch(action(ActionKind::workspace, 3)));
    desktop.on_projection({});
    REQUIRE(desktop.failed() && reports == 1);
    desktop.on_failure({});

    auto &scene = fixture.scene;
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client) &&
            connection.attach(client, ordinary_width, ordinary_height));
    REQUIRE(!scene.snapshot().failed);
    reports = 0;
    scene.set_failure_handler([](void *count) { ++*static_cast<unsigned *>(count); }, &reports);
    reject_next_rect = true;
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_fullscreen)) && !reject_next_rect);
    REQUIRE(scene.snapshot().failed && reports == 1);
    scene.set_failure_handler(nullptr, nullptr);
    return true;
}

bool run_workspace_topology(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    const auto &windows = desktop.windows();
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    const WindowRect right_bounds{output_bounds.width, 0, output_bounds.width,
                                  output_bounds.height};
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", right_bounds));
    // Each monitor has its own ten, and Super+N counts on the focused one.
    REQUIRE(windows.state().workspaces().size() == seaside::workspace_count * 2);
    const auto right_8 = *windows.workspace_on("right", 8);
    REQUIRE(windows.state().output("left")->shown == 1);
    REQUIRE(windows.state().output("right")->shown == windows.workspace_on("right", 1));
    REQUIRE(!desktop.dispatch(action(ActionKind::workspace, 1)).value_or(true));
    REQUIRE(desktop.dispatch(monitor_action(ActionKind::focus_monitor, 1)).value_or(false));
    REQUIRE(windows.focused_output() == "right");
    REQUIRE(desktop.dispatch(action(ActionKind::workspace, 8)).value_or(false));
    REQUIRE(windows.focused_workspace() == right_8);
    REQUIRE(windows.state().output("left")->shown == 1);
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height));
    const auto window = desktop.keyboard_window();
    REQUIRE(window);
    REQUIRE(windows.view(*window).geometry.x >= right_bounds.x);

    // Without its monitor, the window waits on the left one's workspace 8.
    desktop.remove_output(part3_output_handle(right.get()));
    right.reset();
    REQUIRE(!windows.workspace_output(right_8));
    REQUIRE(windows.workspace_owner(right_8) == "right");
    REQUIRE(windows.state().window(*window)->home_workspace == 8);
    REQUIRE(windows.focused_workspace() == 1);
    REQUIRE(windows.focused_output() == "left");
    REQUIRE(desktop.dispatch(action(ActionKind::workspace, 8)).value_or(false));
    REQUIRE(desktop.keyboard_window() == window);
    REQUIRE(windows.view(*window).geometry.x < right_bounds.x);

    // And goes back with it.
    right = fixture.output();
    REQUIRE(right);
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", right_bounds));
    REQUIRE(windows.workspace_output(right_8) == "right");
    REQUIRE(windows.state().window(*window)->home_workspace == right_8);
    REQUIRE(windows.state().output("right")->shown == right_8);
    REQUIRE(windows.state().output("left")->shown == 8);
    // The keyboard stays with the window it was typing into.
    REQUIRE(windows.focused_output() == "right");
    REQUIRE(desktop.keyboard_window() == window);
    REQUIRE(windows.view(*window).geometry.x >= right_bounds.x);
    REQUIRE(desktop.dispatch(monitor_action(ActionKind::focus_monitor, -1)).value_or(false));
    REQUIRE(windows.focused_output() == "left" && !desktop.keyboard_window());
    REQUIRE(desktop.dispatch(monitor_action(ActionKind::focus_monitor, 1)).value_or(false));
    REQUIRE(windows.focused_output() == "right");
    REQUIRE(desktop.keyboard_window() == window);
    // The primary changes nothing that is shown.
    desktop.set_primary_output("right");
    REQUIRE(windows.state().output("right")->shown == right_8);
    REQUIRE(windows.state().output("left")->shown == 8);
    REQUIRE(windows.focused_output() == "right");
    REQUIRE(desktop.keyboard_window() == window);
    // Super+Shift+Comma takes the window over to the left monitor.
    REQUIRE(desktop.dispatch(monitor_action(ActionKind::move_to_monitor, 1)).value_or(false));
    REQUIRE(windows.state().window(*window)->home_workspace == 8);
    REQUIRE(windows.focused_output() == "left");
    REQUIRE(desktop.keyboard_window() == window);
    REQUIRE(windows.view(*window).geometry.x < right_bounds.x);
    REQUIRE(hit(fixture.scene, windows.view(*window).geometry, *window));
    REQUIRE(windows.state().valid() && !desktop.failed() && !fixture.scene.snapshot().failed);
    desktop.remove_output(part3_output_handle(right.get()));
    desktop.remove_output(part3_output_handle(left.get()));
    return true;
}

bool wait_tiled(Connection &connection, Client &client, int width, int height) {
    return connection.wait(client, [&] {
        return client.configured.tiled_edges == all_tiled_edges &&
               client.configured.width == width && client.configured.height == height;
    });
}

bool map_tiled(const Fixture &fixture, Connection &connection, Client &client, WindowId &id,
               int width, int height, int minimum_width = 0, std::uint32_t rgb = 0) {
    REQUIRE(connection.connect(client));
    REQUIRE(connection.open(client, minimum_width));
    REQUIRE(client.configured.width == width && client.configured.height == height);
    REQUIRE(client.configured.tiled_edges == all_tiled_edges && !client.configured.activated);
    REQUIRE(connection.attach_configured(client, rgb));
    id = fixture.desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    REQUIRE(connection.wait(client, [&] { return client.configured.activated; }));
    REQUIRE(wait_tiled(connection, client, width, height));
    REQUIRE(connection.attach_configured(client, rgb));
    return true;
}

bool begin_drag(const Fixture &fixture, WindowId id, std::uint32_t button, double x, double y) {
    seaside_scene_target target{};
    REQUIRE(fixture.scene.window_at(x, y, target) && target.id == id);
    return fixture.desktop.button(target.id, button, true, super, x, y);
}

bool wait_pixel(Connection &connection, Client &client, part3_output *output, unsigned x,
                unsigned y, std::uint32_t expected) {
    REQUIRE(part3_output_sample_pixel(output, x, y));
    const bool ready = connection.wait(client, [&] {
        const auto pixel = part3_output_get_pixel(output);
        return pixel.frames && pixel.rgb == expected;
    });
    if (!ready) {
        const auto pixel = part3_output_get_pixel(output);
        std::fprintf(stderr, "Pixel at (%u, %u) expected %06x, got %06x after %u frames\n", x, y,
                     expected, pixel.rgb, pixel.frames);
    }
    return ready;
}

bool matches_full_repaint(Connection &connection, Client &client, part3_output *output) {
    const auto partial = part3_output_get_snapshot(output);
    REQUIRE(partial.changes_outside_damage == 0);
    part3_output_damage_whole(output);
    REQUIRE(connection.wait(client, [&] {
        return part3_output_get_snapshot(output).damaged_frames > partial.damaged_frames;
    }));
    const auto full = part3_output_get_snapshot(output);
    REQUIRE(full.pixel_hash == partial.pixel_hash);
    REQUIRE(full.damaged_frames == partial.damaged_frames + 1 && full.damage_left == 0 &&
            full.damage_top == 0 && full.damage_right == 160 && full.damage_bottom == 90);
    REQUIRE(full.damaged_pixels - partial.damaged_pixels == 160 * 90);
    return true;
}

bool run_hidden_tile_configures(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client foreground, opening, first, second;
    WindowId shown{};
    REQUIRE(map_tiled(fixture, connection, foreground, shown, 160, 90, 0, red));
    REQUIRE(connection.connect(opening) && connection.open(opening));
    REQUIRE(connection.attach(opening, 8, 8, true, green));
    REQUIRE(wait_tiled(connection, foreground, 80, 90));
    const auto next_focus = desktop.windows().focused_window();
    REQUIRE(next_focus && next_focus != shown && desktop.keyboard_window() == shown);

    // Leave the foreground tile's configure uncommitted throughout the hidden reflows.
    REQUIRE(connection.connect_background(first, 2, [](auto) {}) && connection.open(first));
    REQUIRE(wait_tiled(connection, first, 160, 90) && connection.attach_configured(first));
    REQUIRE(connection.connect_sibling(second, first) && connection.open(second));
    REQUIRE(wait_tiled(connection, second, 80, 90) && first.configured.width == 160);
    REQUIRE(connection.attach_configured(second));
    REQUIRE(wait_tiled(connection, first, 80, 90) && connection.attach_configured(first));
    REQUIRE(!first.configured.activated && !second.configured.activated &&
            desktop.keyboard_window() == shown);

    const auto id = *desktop.windows().state().workspace(2)->windows.rbegin();
    REQUIRE(desktop.move_background_window(id, 3).value_or(false));
    REQUIRE(wait_tiled(connection, first, 160, 90) && wait_tiled(connection, second, 160, 90));
    xdg_toplevel_set_parent(second.toplevel, first.toplevel);
    REQUIRE(connection.wait(second, [&] { return !second.configured.tiled_edges; }));
    REQUIRE(desktop.windows().state().window(id)->home_workspace == 2);
    xdg_toplevel_set_parent(second.toplevel, nullptr);
    REQUIRE(wait_tiled(connection, first, 80, 90) && wait_tiled(connection, second, 80, 90));
    xdg_toplevel_set_min_size(second.toplevel, 100, 0);
    REQUIRE(connection.attach_configured(second));
    REQUIRE(wait_tiled(connection, first, 60, 90) && wait_tiled(connection, second, 100, 90));

    wl_surface_attach(second.surface, nullptr, 0, 0);
    wl_surface_commit(second.surface);
    REQUIRE(wait_tiled(connection, first, 160, 90));
    REQUIRE(!first.configured.activated && desktop.keyboard_window() == shown &&
            desktop.windows().focused_window() == next_focus);
    seaside_scene_target pending{};
    REQUIRE(fixture.scene.window_at(110, 55, pending) && pending.id == shown);
    REQUIRE(wait_pixel(connection, foreground, output.get(), 110, 55, red));
    REQUIRE(connection.attach_configured(opening, green));
    REQUIRE(wait_pixel(connection, opening, output.get(), 110, 55, green));
    REQUIRE(desktop.keyboard_window() == next_focus && !desktop.failed());
    return true;
}

bool run_edge_drag(const Fixture &fixture) {
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    constexpr WindowRect right_bounds{160, 0, 160, 90};
    auto &desktop = fixture.desktop;
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", right_bounds));
    const auto &windows = desktop.windows();
    Connection connection(fixture.display);
    Client client;
    WindowId tiled{};
    REQUIRE(map_tiled(fixture, connection, client, tiled, 160, 90, 0, red));

    REQUIRE(begin_drag(fixture, tiled, BTN_LEFT, 100, 45));
    desktop.motion(185, 45);
    REQUIRE(windows.state().window(tiled)->home_workspace == 1);
    REQUIRE(windows.view(tiled).unclipped_move);
    REQUIRE(wait_pixel(connection, client, right.get(), 30, 45, red));
    seaside_scene_target preview{};
    REQUIRE(fixture.scene.window_at(190, 45, preview) && preview.id == tiled);

    desktop.button(0, BTN_LEFT, false, super, 185, 45);
    REQUIRE(windows.state().window(tiled)->home_workspace == windows.workspace_on("right", 1));
    REQUIRE(windows.focused_window() == tiled && windows.focused_output() == "right");
    REQUIRE(windows.view(tiled).tile_layout && windows.view(tiled).geometry == right_bounds);
    REQUIRE(wait_tiled(connection, client, 160, 90));
    REQUIRE(connection.attach_configured(client, red));

    REQUIRE(begin_drag(fixture, tiled, BTN_LEFT, 220, 45));
    desktop.motion(145, 45);
    REQUIRE(connection.wait(client, [&] { return !client.configured.tiled_edges; }));
    REQUIRE(wait_pixel(connection, client, left.get(), 120, 45, red));
    // Canceling the preview restores the single tile even though there is no
    // neighbor to move it to. No later successful action should be needed.
    const auto rejected =
        desktop.dispatch(directional_action(ActionKind::move_window, Direction::left));
    REQUIRE(!rejected && rejected.error() == seaside::DesktopActionError::invalid_state);
    REQUIRE(wait_tiled(connection, client, right_bounds.width, right_bounds.height));
    seaside_scene_target restored{};
    REQUIRE(!fixture.scene.window_at(120, 45, restored));
    REQUIRE(hit(fixture.scene, right_bounds, tiled));
    REQUIRE(wait_pixel(connection, client, left.get(), 120, 45, 0));
    REQUIRE(wait_pixel(connection, client, right.get(), 150, 45, red));
    desktop.button(0, BTN_LEFT, false, super, 145, 45);
    REQUIRE(windows.state().window(tiled)->home_workspace == windows.workspace_on("right", 1));
    REQUIRE(windows.view(tiled).tile_layout && windows.view(tiled).geometry == right_bounds);
    REQUIRE(desktop.update_output(part3_output_handle(left.get()), right_bounds));
    REQUIRE(desktop.update_output(part3_output_handle(right.get()), output_bounds));
    REQUIRE(windows.focused_output() == "right");
    REQUIRE(windows.primary_output() == "left");
    REQUIRE(windows.view(tiled).geometry == output_bounds);
    REQUIRE(begin_drag(fixture, tiled, BTN_LEFT, 100, 45));
    desktop.motion(185, 45);
    desktop.button(0, BTN_LEFT, false, super, 185, 45);
    REQUIRE(windows.state().window(tiled)->home_workspace == 1);
    REQUIRE(windows.focused_window() == tiled && windows.focused_output() == "left");
    REQUIRE(windows.view(tiled).geometry == right_bounds);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    desktop.remove_output(part3_output_handle(right.get()));
    desktop.remove_output(part3_output_handle(left.get()));
    return true;
}

bool run_edge_preview_family(const Fixture &fixture) {
    auto left = fixture.output();
    auto right = fixture.output();
    auto &desktop = fixture.desktop;
    REQUIRE(left && right);
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", {160, 0, 160, 90}));
    Connection connection(fixture.display);
    Client neighbor, parent, dialog, nested;
    desktop.button(0, BTN_LEFT, true, 0, 200, 45);
    REQUIRE(connection.connect(neighbor) && connection.open(neighbor));
    REQUIRE(connection.attach(neighbor, 160, 90, true, green));
    const auto neighbor_id = desktop.keyboard_window();
    desktop.button(0, BTN_LEFT, true, 0, 40, 45);
    REQUIRE(connection.connect(parent) && connection.open(parent));
    REQUIRE(connection.attach(parent, 50, 40, true, red));
    const auto parent_id = desktop.keyboard_window();
    REQUIRE(parent_id && neighbor_id);
    REQUIRE(connection.connect_sibling(dialog, parent) && connection.open(dialog));
    xdg_toplevel_set_parent(dialog.toplevel, parent.toplevel);
    REQUIRE(connection.attach(dialog, 24, 20));
    REQUIRE(connection.connect_sibling(nested, parent) && connection.open(nested));
    xdg_toplevel_set_parent(nested.toplevel, dialog.toplevel);
    REQUIRE(connection.attach(nested, 10, 8, true, blue));
    const auto nested_id = desktop.keyboard_window();
    REQUIRE(nested_id && nested_id != parent_id);
    auto *parent_tree = committed_clip(connection, parent, parent.surface);
    auto *dialog_tree = committed_clip(connection, dialog, dialog.surface);
    auto *nested_tree = committed_clip(connection, nested, nested.surface);
    REQUIRE(parent_tree && dialog_tree && nested_tree);

    const auto parent_box = desktop.windows().view(*parent_id).geometry;
    const int x = parent_box.x + 2, y = parent_box.y + 2;
    REQUIRE(begin_drag(fixture, *parent_id, BTN_LEFT, x, y));
    const auto start = fixture.scene.snapshot().window_placements;
    desktop.motion(172, y);
    const auto before = fixture.scene.snapshot().window_placements;
    REQUIRE(before - start == 4);
    {
        ClipTrace motion;
        desktop.motion(200, y);
        REQUIRE((motion.nodes == std::vector{parent_tree, dialog_tree, nested_tree}));
    }
    REQUIRE(fixture.scene.snapshot().window_placements - before == 3);
    const auto child_box = desktop.windows().view(*nested_id).geometry;
    REQUIRE(child_box.x > 200 && hit(fixture.scene, child_box, *nested_id));
    REQUIRE(
        wait_pixel(connection, nested, right.get(), child_box.x - 160 + 2, child_box.y + 2, blue));
    REQUIRE(wait_pixel(connection, neighbor, right.get(), 15, y, green));
    const auto before_cancel = fixture.scene.snapshot().window_placements;
    desktop.cancel_drag();
    REQUIRE(fixture.scene.snapshot().window_placements - before_cancel == 4);
    REQUIRE(desktop.windows().view(*parent_id).geometry == parent_box);
    REQUIRE(wait_pixel(connection, neighbor, right.get(), child_box.x - 160 + 2, child_box.y + 2,
                       green));
    return true;
}

bool pump_frames(Connection &connection, Client &client) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(35);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!connection.pump(client)) {
            return false;
        }
    }
    return true;
}

bool check_idle_resize(const Fixture &fixture, Connection &connection, Client &client,
                       std::initializer_list<std::pair<double, double>> positions) {
    REQUIRE(pump_frames(connection, client));
    unsigned commits = 0;
    fixture.scene.set_frame_observer(
        [](void *data, wlr_output *, const seaside_scene_frame_observation *frame) {
            if (std::strcmp(frame->event, "commit") == 0 && frame->succeeded) {
                ++*static_cast<unsigned *>(data);
            }
        },
        &commits);
    bool pumped = true;
    for (const auto &[x, y] : positions) {
        fixture.desktop.motion(x, y);
        pumped = pump_frames(connection, client) && pumped;
    }
    fixture.scene.set_frame_observer(nullptr, nullptr);
    REQUIRE(pumped && commits == 0);
    return true;
}

// A paced move follows every report in the model and projects once per frame.
bool run_paced_move(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    desktop.enable_frame_paced_resize();
    unsigned projections = 0;
    desktop.on_projection([&] { ++projections; });
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height));
    REQUIRE(connection.wait(client, [&] { return client.configured.activated; }));
    const auto id = desktop.windows().focused_window();
    REQUIRE(id);
    const auto initial = desktop.windows().view(*id).geometry;
    const auto shown_at = [&](WindowRect geometry) {
        seaside_scene_target target{};
        return fixture.scene.window_at(geometry.x + 1, geometry.y + 1, target) &&
               target.id == *id && target.sx == 1 && target.sy == 1;
    };
    REQUIRE(shown_at(initial));
    const double x = initial.x + 10, y = initial.y + 10;
    REQUIRE(begin_drag(fixture, *id, BTN_LEFT, x, y));
    REQUIRE(pump_frames(connection, client));

    // Starting the move projects at once.
    auto before = projections;
    desktop.motion(x + 1, y);
    REQUIRE(projections == before + 1);
    REQUIRE(shown_at(desktop.windows().view(*id).geometry));
    before = projections;
    for (int step = 2; step <= 6; ++step) {
        desktop.motion(x + step, y + 0.4 * step);
    }
    const auto moved = desktop.windows().view(*id).geometry;
    REQUIRE(moved.x == initial.x + 6 && moved.y == initial.y + 2);
    REQUIRE(projections == before && !shown_at(moved));
    // An idle output projects on the frame the move schedules.
    REQUIRE(connection.wait(client, [&] { return projections == before + 1; }));
    REQUIRE(shown_at(moved));
    REQUIRE(pump_frames(connection, client) && projections == before + 1);

    // A release before the next frame places the window at its exact final position.
    // Whole-pixel steps keep their fractions, so this lands one pixel above y - 3.2.
    desktop.motion(x + 30, y - 5.5);
    desktop.motion(x + 20, y - 3.2);
    REQUIRE(!shown_at(desktop.windows().view(*id).geometry));
    desktop.button(0, BTN_LEFT, false, super, x + 20, y - 3.2);
    const auto dropped = desktop.windows().view(*id).geometry;
    REQUIRE(dropped.x == initial.x + 20 && dropped.y == initial.y - 4);
    REQUIRE(shown_at(dropped));
    before = projections;
    REQUIRE(pump_frames(connection, client) && projections == before);
    return true;
}

// A move paces to whichever output shows the window, not only its home output.
bool run_paced_move_across_outputs(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto home = fixture.output();
    auto neighbor = fixture.output();
    REQUIRE(home && neighbor);
    REQUIRE(desktop.add_output(part3_output_handle(home.get()), "home", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(neighbor.get()), "neighbor", {160, 0, 160, 90}));
    desktop.enable_frame_paced_resize();
    unsigned projections = 0;
    desktop.on_projection([&] { ++projections; });
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height));
    REQUIRE(connection.wait(client, [&] { return client.configured.activated; }));
    const auto id = desktop.windows().focused_window();
    REQUIRE(id);
    const auto shown_at = [&](WindowRect geometry) {
        seaside_scene_target target{};
        return fixture.scene.window_at(geometry.x + 1, geometry.y + 1, target) &&
               target.id == *id && target.sx == 1 && target.sy == 1;
    };
    const auto initial = desktop.windows().view(*id).geometry;
    REQUIRE(initial.x + initial.width <= 160 && shown_at(initial));
    const double x = initial.x + 10, y = initial.y + 10;
    REQUIRE(begin_drag(fixture, *id, BTN_LEFT, x, y));
    desktop.motion(x + 1, y);
    // Straddle both outputs, then leave only the one being crossed onto producing frames.
    const double straddle = 170 - initial.x - initial.width;
    desktop.motion(x + straddle, y);
    REQUIRE(pump_frames(connection, client));
    REQUIRE(part3_output_set_enabled(home.get(), false));
    auto before = projections;
    for (int step = 2; step <= 120; step += 2) {
        desktop.motion(x + straddle + step, y);
    }
    auto moved = desktop.windows().view(*id).geometry;
    REQUIRE(moved.x >= 160 && projections == before && !shown_at(moved));
    REQUIRE(connection.wait(client, [&] { return projections == before + 1; }));
    REQUIRE(shown_at(moved));

    // With no output left to frame it, the move projects at once.
    REQUIRE(part3_output_set_enabled(neighbor.get(), false));
    before = projections;
    desktop.motion(x + straddle + 125, y);
    moved = desktop.windows().view(*id).geometry;
    REQUIRE(projections == before + 1 && shown_at(moved));
    desktop.button(0, BTN_LEFT, false, super, x + straddle + 125, y);
    return true;
}

bool run_opening_transaction(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client first, second;
    WindowId left{};
    REQUIRE(map_tiled(fixture, connection, first, left, 160, 90, 0, red));
    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(second.configured.width == 80 && second.configured.height == 90 &&
            second.configured.tiled_edges == all_tiled_edges);
    REQUIRE(connection.attach_configured(second, green));
    REQUIRE(wait_tiled(connection, first, 80, 90));
    // The neighbor has not acknowledged or supplied its replacement buffer.
    REQUIRE(deadline.arms == 0 && connection.roundtrip(second) && second.configured.activated);
    const auto right = desktop.windows().focused_window();
    REQUIRE(right && right != left && desktop.keyboard_window() == right);
    const auto workspace = desktop.windows().focused_workspace();
    REQUIRE(workspace);
    const auto unchanged = desktop.dispatch(action(ActionKind::workspace, *workspace));
    REQUIRE(unchanged && !*unchanged);
    seaside_scene_target shown{};
    REQUIRE(fixture.scene.window_at(110, 45, shown) && shown.id == right);
    shown = {};
    REQUIRE(fixture.scene.window_at(40, 45, shown) && shown.id == left && shown.sx == 80);
    REQUIRE(wait_pixel(connection, second, output.get(), 110, 55, green));
    REQUIRE(wait_pixel(connection, first, output.get(), 40, 55, red));
    REQUIRE(!desktop.button(left, BTN_LEFT, true, 0, 40, 45));
    REQUIRE(!desktop.button(left, BTN_LEFT, false, 0, 40, 45));
    REQUIRE(desktop.keyboard_window() == left);
    REQUIRE(connection.attach_configured(first, red));
    shown = {};
    REQUIRE(fixture.scene.window_at(40, 45, shown) && shown.id == left && shown.sx == 40);

    desktop.enable_frame_paced_resize();
    REQUIRE(begin_drag(fixture, *right, BTN_RIGHT, 110, 45));
    REQUIRE(connection.wait(second, [&] { return second.configured.activated; }));
    REQUIRE(check_idle_resize(fixture, connection, first,
                              {{110, 45}, {110.2, 45.1}, {109.5, 44.2}, {110.6, 45}, {110.6, 45}}));
    desktop.motion(115, 45);
    desktop.motion(109.8, 45);
    REQUIRE(pump_frames(connection, first));
    // The fractional part remains available to the next sampled position.
    REQUIRE(desktop.windows().view(left).geometry.width == 80);
    desktop.motion(111.1, 45);
    REQUIRE(
        connection.wait(first, [&] { return desktop.windows().view(left).geometry.width == 81; }));
    REQUIRE(connection.wait(
        second, [&] { return second.configured.resizing && second.configured.width == 79; }));
    desktop.motion(115, 45);
    desktop.motion(130, 45);
    REQUIRE(desktop.windows().view(left).geometry.width == 81);
    REQUIRE(
        connection.wait(first, [&] { return desktop.windows().view(left).geometry.width == 100; }));
    REQUIRE(wait_pixel(connection, first, output.get(), 98, 45, red));
    REQUIRE(wait_pixel(connection, first, output.get(), 102, 45, green));

    desktop.motion(135, 45);
    desktop.button(0, BTN_RIGHT, false, super, 135, 45);
    REQUIRE(desktop.windows().view(left).geometry.width == 105);
    REQUIRE(connection.wait(
        second, [&] { return !second.configured.resizing && second.configured.width == 55; }));
    REQUIRE(wait_pixel(connection, first, output.get(), 103, 45, red));
    REQUIRE(wait_pixel(connection, first, output.get(), 107, 45, green));
    REQUIRE(begin_drag(fixture, *right, BTN_RIGHT, 115, 45));
    desktop.motion(135, 45);
    desktop.cancel_drag();
    REQUIRE(pump_frames(connection, first));
    REQUIRE(desktop.windows().view(left).geometry.width == 105);

    Client third;
    REQUIRE(connection.connect(third) && connection.open(third));
    REQUIRE(third.configured.tiled_edges == all_tiled_edges);
    REQUIRE(connection.attach_configured(third, blue));
    const auto opened = desktop.windows().focused_window();
    REQUIRE(opened && desktop.dispatch(action(ActionKind::toggle_window_tiling), 0, opened));
    REQUIRE(connection.wait(third, [&] {
        return !third.configured.tiled_edges && !third.configured.width && !third.configured.height;
    }));
    REQUIRE(connection.attach(third, ordinary_width, ordinary_height, true, blue));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_workspace_during_opening(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client first, second, third;
    WindowId left{};
    REQUIRE(map_tiled(fixture, connection, first, left, 160, 90, 0, red));
    const auto workspace = desktop.windows().focused_workspace();
    REQUIRE(workspace);
    REQUIRE(connection.connect(second) && connection.open(second) &&
            connection.attach(second, 8, 8, true, green));
    const auto right = desktop.windows().focused_window();
    REQUIRE(right && right != left && desktop.keyboard_window() == left);
    const auto reselected = desktop.dispatch(action(ActionKind::workspace, *workspace));
    REQUIRE(reselected && !*reselected);
    seaside_scene_target pending{};
    REQUIRE(fixture.scene.window_at(110, 45, pending) && pending.id == left);
    REQUIRE(wait_pixel(connection, first, output.get(), 110, 45, red));
    // Reselect throughout the stall. The original opening timer must still fire
    // while the newcomer withholds its requested size.
    REQUIRE(deadline.arms == 1 && deadline.start());
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (desktop.keyboard_window() == left && std::chrono::steady_clock::now() < limit) {
        const auto unchanged = desktop.dispatch(action(ActionKind::workspace, *workspace));
        REQUIRE(unchanged && !*unchanged && desktop.keyboard_window() == left);
        REQUIRE(connection.pump(first));
    }
    REQUIRE(deadline.arms == 1 && desktop.keyboard_window() == right);
    REQUIRE(wait_pixel(connection, second, output.get(), 110, 55, green));
    REQUIRE(connection.connect(third) && connection.open(third) &&
            connection.attach(third, 8, 8, true, blue));
    REQUIRE(desktop.keyboard_window() == right);
    Client fourth;
    REQUIRE(connection.connect(fourth) && connection.open(fourth) &&
            connection.attach(fourth, 8, 8, true, green));
    REQUIRE(deadline.arms == 2 && deadline.timers.size() == 1 &&
            desktop.keyboard_window() == right);
    // Cancelling an armed (unmoved) drag must not publish the stalled tile.
    REQUIRE(begin_drag(fixture, left, BTN_LEFT, 40, 45));
    const auto rejected =
        desktop.dispatch(directional_action(ActionKind::resize_window, Direction::left, 0));
    REQUIRE(!rejected && rejected.error() == seaside::DesktopActionError::invalid_state);
    REQUIRE(deadline.timers.size() == 1 &&
            wait_pixel(connection, first, output.get(), 40, 45, red));
    const auto switched = desktop.dispatch(action(ActionKind::workspace, 4));
    REQUIRE(switched && *switched && !desktop.keyboard_window() && deadline.timers.empty());
    seaside_scene_target empty{};
    REQUIRE(!fixture.scene.window_at(110, 55, empty));
    REQUIRE(wait_pixel(connection, third, output.get(), 110, 55, 0));
    desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

bool run_reversed_tile_maps(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client first, earlier, later;
    WindowId first_id{};
    REQUIRE(map_tiled(fixture, connection, first, first_id, 160, 90, 0, red));
    REQUIRE(connection.connect(earlier) && connection.open(earlier));
    REQUIRE(connection.connect(later) && connection.open(later));
    REQUIRE(wait_tiled(connection, earlier, 80, 90) && wait_tiled(connection, later, 80, 90));
    REQUIRE(connection.attach_configured(later, blue));
    REQUIRE(wait_pixel(connection, later, output.get(), 110, 70, blue));
    // The earlier toplevel hasn't mapped. Recompute its initial prediction
    // without clearing its tiled state or taking focus from the later one.
    REQUIRE(wait_tiled(connection, earlier, 80, 45) && !earlier.configured.activated);
    REQUIRE(connection.attach_configured(earlier, green));
    REQUIRE(wait_pixel(connection, earlier, output.get(), 110, 70, green));
    REQUIRE(wait_pixel(connection, later, output.get(), 110, 20, blue));
    REQUIRE(deadline.arms == 0);
    return true;
}

bool run_late_neighbor_after_close(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client first, second;
    WindowId left{};
    REQUIRE(map_tiled(fixture, connection, first, left, 160, 90, 0, red));
    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(connection.attach_configured(second, green));
    REQUIRE(wait_tiled(connection, first, 80, 90));
    const auto split_serial = first.serial;
    second.destroy_window();
    REQUIRE(connection.roundtrip(second) && wait_tiled(connection, first, 160, 90));
    REQUIRE(first.serial != split_serial && desktop.keyboard_window() == left);
    // The old full-size buffer briefly matches the restored allocation. The
    // in-flight split buffer must still fill the entire tile when it arrives.
    xdg_surface_ack_configure(first.xdg, split_serial);
    REQUIRE(connection.attach(first, 80, 90, false, blue));
    seaside_scene_target hit{};
    REQUIRE(wait_pixel(connection, first, output.get(), 150, 45, blue));
    REQUIRE(fixture.scene.window_at(150, 45, hit) && hit.id == left && hit.sx == 75);
    REQUIRE(connection.attach_configured(first, red));
    hit = {};
    REQUIRE(wait_pixel(connection, first, output.get(), 150, 45, red));
    REQUIRE(fixture.scene.window_at(150, 45, hit) && hit.id == left && hit.sx == 150);
    return true;
}

bool run_remote_workspace_during_opening(const Fixture &fixture, seaside::Config config) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *right_handle = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(right_handle, "right", {160, 0, 160, 90}));
    Connection connection(fixture.display);
    Client visible, slow;
    WindowId old{};
    REQUIRE(map_tiled(fixture, connection, visible, old, 160, 90, 0, red));
    REQUIRE(connection.connect(slow) && connection.open(slow));
    REQUIRE(connection.attach(slow, 8, 8, true, green));
    REQUIRE(desktop.keyboard_window() == old && deadline.timers.size() == 1);
    // These are the geometry and config notifications for a rotation on B.
    REQUIRE(desktop.update_output(right_handle, {160, 0, 90, 160}));
    auto &monitor = config.monitors.output.emplace_back();
    monitor.match.value = "right";
    monitor.rotation = 90;
    desktop.apply_config(config);
    REQUIRE(desktop.keyboard_window() == old && deadline.timers.size() == 1);
    REQUIRE(desktop.dispatch(workspace_on(ActionKind::workspace, 2, "right")).value_or(false));
    REQUIRE(!desktop.keyboard_window() && deadline.timers.size() == 1 && deadline.arms == 1);
    seaside_scene_target hit{};
    REQUIRE(fixture.scene.window_at(110, 45, hit) && hit.id == old);
    REQUIRE(wait_pixel(connection, visible, left.get(), 110, 45, red));
    REQUIRE(connection.attach(slow, 80, 90, false, green));
    REQUIRE(wait_pixel(connection, slow, left.get(), 110, 45, green));
    REQUIRE(!desktop.keyboard_window() && deadline.timers.empty());
    desktop.remove_output(right_handle);
    desktop.remove_output(part3_output_handle(left.get()));
    return true;
}

bool run_fixed_size_windows(const Fixture &fixture, seaside::Config config) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client tile, fixed;
    WindowId tile_id{};
    REQUIRE(map_tiled(fixture, connection, tile, tile_id, 160, 90, 0, red));

    // The first configure leaves the size to the client instead of a tile.
    REQUIRE(connection.connect(fixed) && connection.open_fixed(fixed, 60, 30));
    REQUIRE(fixed.configured.width == 0 && fixed.configured.height == 0 &&
            fixed.configured.tiled_edges == 0);
    REQUIRE(connection.attach(fixed, 60, 30, true, green));
    const auto fixed_id = desktop.windows().focused_window().value_or(0);
    REQUIRE(fixed_id && fixed_id != tile_id);
    const auto floating = desktop.windows().view(fixed_id);
    REQUIRE(!floating.tiled && !floating.tile_layout);
    REQUIRE(floating.geometry.width == 60 && floating.geometry.height == 30);
    REQUIRE(floating.geometry.x >= 0 && floating.geometry.x + 60 <= output_bounds.width);
    REQUIRE(floating.geometry.y >= 0 && floating.geometry.y + 30 <= output_bounds.height);
    REQUIRE(wait_pixel(connection, fixed, output.get(), floating.geometry.x + 30,
                       floating.geometry.y + 15, green));
    REQUIRE(connection.roundtrip(tile) && tile.configured.width == 160 &&
            tile.configured.height == 90);
    REQUIRE(desktop.windows().view(tile_id).geometry == output_bounds);

    // Turning the setting off puts it into a tile at once, and on again floats it.
    config.window.float_fixed_size = false;
    desktop.apply_config(config);
    REQUIRE(desktop.windows().view(fixed_id).tile_layout);
    REQUIRE(
        connection.wait(fixed, [&] { return fixed.configured.tiled_edges == all_tiled_edges; }));
    REQUIRE(connection.attach_configured(fixed, green));
    REQUIRE(wait_tiled(connection, tile, 80, 90) && connection.attach_configured(tile, red));
    config.window.float_fixed_size = true;
    desktop.apply_config(config);
    REQUIRE(!desktop.windows().view(fixed_id).tiled);
    REQUIRE(connection.wait(fixed, [&] { return fixed.configured.tiled_edges == 0; }));
    REQUIRE(connection.attach(fixed, 60, 30, true, green));
    REQUIRE(wait_tiled(connection, tile, 160, 90) && connection.attach_configured(tile, red));
    REQUIRE(desktop.windows().view(fixed_id).geometry == floating.geometry);

    // Limits that change while the windows are open move neither of them.
    xdg_toplevel_set_min_size(fixed.toplevel, 0, 0);
    xdg_toplevel_set_max_size(fixed.toplevel, 0, 0);
    wl_surface_commit(fixed.surface);
    xdg_toplevel_set_min_size(tile.toplevel, 50, 40);
    xdg_toplevel_set_max_size(tile.toplevel, 50, 40);
    wl_surface_commit(tile.surface);
    REQUIRE(connection.roundtrip(fixed) && connection.roundtrip(tile));
    REQUIRE(!desktop.windows().view(fixed_id).tiled);
    REQUIRE(desktop.windows().view(tile_id).tile_layout);
    xdg_toplevel_set_min_size(fixed.toplevel, 60, 30);
    xdg_toplevel_set_max_size(fixed.toplevel, 60, 30);
    wl_surface_commit(fixed.surface);
    REQUIRE(connection.roundtrip(fixed) && !desktop.windows().view(fixed_id).tiled);

    // A window tiled by hand keeps its tile when the setting changes.
    REQUIRE(
        desktop.dispatch(action(ActionKind::toggle_window_tiling), 0, fixed_id).value_or(false));
    REQUIRE(desktop.windows().view(fixed_id).tile_layout);
    config.window.float_fixed_size = false;
    desktop.apply_config(config);
    config.window.float_fixed_size = true;
    desktop.apply_config(config);
    REQUIRE(desktop.windows().view(fixed_id).tile_layout);
    REQUIRE(
        connection.wait(fixed, [&] { return fixed.configured.tiled_edges == all_tiled_edges; }));
    REQUIRE(connection.attach_configured(fixed, green));

    // A fixed-size game that asks for fullscreen still fills the monitor.
    Client game;
    REQUIRE(connection.connect(game) && connection.open_fixed(game, 40, 20));
    REQUIRE(connection.attach(game, 40, 20, true, blue));
    const auto game_id = desktop.windows().focused_window().value_or(0);
    REQUIRE(game_id && !desktop.windows().view(game_id).tiled);
    xdg_toplevel_set_fullscreen(game.toplevel, nullptr);
    REQUIRE(connection.wait(game, [&] {
        return game.configured.fullscreen && game.configured.width == output_bounds.width &&
               game.configured.height == output_bounds.height;
    }));
    REQUIRE(connection.attach_configured(game, blue));
    REQUIRE(desktop.windows().view(game_id).geometry == output_bounds);
    REQUIRE(wait_pixel(connection, game, output.get(), 5, 5, blue));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_floating_delayed_commits(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height, true, red));
    const auto id = desktop.keyboard_window().value_or(0);
    REQUIRE(id);
    const auto rect = desktop.windows().view(id).geometry;
    const double x = rect.x + rect.width - 4, y = rect.y + rect.height - 4;
    REQUIRE(begin_drag(fixture, id, BTN_RIGHT, x, y));
    desktop.motion(x + 6, y);
    REQUIRE(connection.wait(client, [&] { return client.configured.width == rect.width + 6; }));
    desktop.motion(x + 12, y);
    REQUIRE(desktop.windows().view(id).geometry.width == rect.width + 12);
    REQUIRE(connection.attach_configured(client, red));
    REQUIRE(desktop.windows().view(id).geometry.width == rect.width + 12);
    REQUIRE(connection.wait(client, [&] { return client.configured.width == rect.width + 12; }));
    desktop.motion(x + 18, y);
    desktop.button(0, BTN_RIGHT, false, super, x + 18, y);
    REQUIRE(connection.attach_configured(client, red));
    REQUIRE(desktop.windows().view(id).geometry.width == rect.width + 18);
    REQUIRE(connection.wait(client, [&] {
        return !client.configured.resizing && client.configured.width == rect.width + 18;
    }));
    REQUIRE(connection.attach_configured(client, red));
    REQUIRE(desktop.windows().view(id).geometry.width == rect.width + 18);
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height, false, green));
    REQUIRE(desktop.windows().view(id).geometry.width == ordinary_width);
    return true;
}

bool run_floating_resize_edges(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height, true, red));
    const auto id = desktop.keyboard_window().value_or(0);
    REQUIRE(id);
    const auto rect = desktop.windows().view(id).geometry;
    for (int horizontal : {-1, 0, 1}) {
        for (int vertical : {-1, 0, 1}) {
            if (!horizontal && !vertical) {
                continue;
            }
            const double x = rect.x + (horizontal < 0   ? 2
                                       : horizontal > 0 ? rect.width - 2
                                                        : rect.width / 2);
            const double y = rect.y + (vertical < 0   ? 2
                                       : vertical > 0 ? rect.height - 2
                                                      : rect.height / 2);
            REQUIRE(begin_drag(fixture, id, BTN_RIGHT, x, y));
            desktop.motion(x + (horizontal ? horizontal * 5 : 7),
                           y + (vertical ? vertical * 3 : 9));
            const WindowRect expected{
                rect.x - (horizontal < 0 ? 5 : 0), rect.y - (vertical < 0 ? 3 : 0),
                rect.width + (horizontal ? 5 : 0), rect.height + (vertical ? 3 : 0)};
            REQUIRE(desktop.windows().view(id).geometry == expected);
            desktop.motion(x, y);
            REQUIRE(desktop.windows().view(id).geometry == rect);
            desktop.button(0, BTN_RIGHT, false, super, x, y);
        }
    }
    const double x = rect.x + rect.width / 2, y = rect.y + rect.height / 2;
    REQUIRE(begin_drag(fixture, id, BTN_RIGHT, x, y));
    desktop.motion(x + 8, y + 1);
    REQUIRE(desktop.windows().view(id).geometry ==
            (WindowRect{rect.x, rect.y, rect.width + 8, rect.height}));
    desktop.motion(x - 4, y - 6);
    REQUIRE(desktop.windows().view(id).geometry ==
            (WindowRect{rect.x, rect.y, rect.width - 4, rect.height}));
    desktop.button(0, BTN_RIGHT, false, super, x - 4, y - 6);
    REQUIRE(!desktop.failed());
    return true;
}

bool run_floating_resize_limits(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    xdg_toplevel_set_min_size(client.toplevel, 40, 26);
    xdg_toplevel_set_max_size(client.toplevel, ordinary_width, ordinary_height);
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height, true, red));
    const auto id = desktop.keyboard_window();
    REQUIRE(id);
    const auto rect = desktop.windows().view(*id).geometry;
    const double x = rect.x + rect.width - 4, y = rect.y + rect.height - 4;
    REQUIRE(begin_drag(fixture, *id, BTN_RIGHT, x, y));
    const auto projections = std::make_shared<unsigned>(0);
    desktop.on_projection([projections] { ++*projections; });
    for (int step = 1; step <= 5; ++step) {
        desktop.motion(x + step, y + step);
    }
    REQUIRE(*projections == 0 && desktop.windows().view(*id).geometry == rect);
    desktop.motion(x - 15, y - 15);
    REQUIRE(connection.wait(client, [&] {
        return client.configured.resizing && client.configured.width == 40 &&
               client.configured.height == 26;
    }));
    REQUIRE(connection.attach_configured(client, red));
    *projections = 0;
    desktop.motion(x - 20, y - 20);
    REQUIRE(*projections == 0);
    const auto shrink = directional_action(ActionKind::resize_window, Direction::left, 1);
    const auto finish_drag = desktop.dispatch(shrink);
    REQUIRE(finish_drag && !*finish_drag);
    REQUIRE(connection.wait(client, [&] { return !client.configured.resizing; }));
    *projections = 0;
    const auto minimum = desktop.dispatch(shrink);
    REQUIRE(minimum && !*minimum && *projections == 0);
    desktop.button(0, BTN_RIGHT, false, super, x - 20, y - 20);

    xdg_toplevel_set_max_size(client.toplevel, 0, 0);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    const auto grow = directional_action(ActionKind::resize_window, Direction::right, 200);
    REQUIRE(desktop.dispatch(grow).value_or(false));
    REQUIRE(desktop.dispatch(directional_action(ActionKind::resize_window, Direction::down, 200))
                .value_or(false));
    REQUIRE(desktop.windows().view(*id).geometry == output_bounds);
    REQUIRE(connection.wait(
        client, [&] { return client.configured.width == 160 && client.configured.height == 90; }));
    REQUIRE(connection.attach_configured(client, red));
    *projections = 0;
    const auto maximum = desktop.dispatch(grow, 0, id);
    REQUIRE(maximum && !*maximum && *projections == 0);
    REQUIRE(begin_drag(fixture, *id, BTN_RIGHT, 140, 70));
    *projections = 0;
    desktop.motion(159, 89);
    REQUIRE(*projections == 0 && desktop.windows().view(*id).geometry == output_bounds);
    desktop.button(0, BTN_RIGHT, false, super, 159, 89);
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_maximize)).value_or(false));
    const auto invalid = desktop.dispatch(grow);
    REQUIRE(!invalid && invalid.error() == seaside::DesktopActionError::invalid_state);
    desktop.on_projection({});
    desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

bool run_floating_resize_dialogs(const Fixture &fixture) {
    auto output = fixture.output();
    auto &desktop = fixture.desktop;
    REQUIRE(output &&
            desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    Connection connection(fixture.display);
    Client parent, child, nested;
    REQUIRE(connection.connect(parent) && connection.open(parent));
    REQUIRE(connection.attach(parent, 40, 32, true, red));
    const auto parent_id = desktop.windows().focused_window();
    REQUIRE(parent_id);
    // Fix the leading edge so the center of the resized parent moves.
    REQUIRE(
        desktop.dispatch(directional_action(ActionKind::move_window, Direction::left), 0, parent_id)
            .value_or(false));
    REQUIRE(connection.connect_sibling(child, parent) && connection.open(child));
    xdg_toplevel_set_parent(child.toplevel, parent.toplevel);
    REQUIRE(connection.attach(child, 22, 18, true, green));
    const auto child_id = desktop.windows().focused_window();
    REQUIRE(child_id && child_id != parent_id);
    REQUIRE(connection.connect_sibling(nested, parent) && connection.open(nested));
    xdg_toplevel_set_parent(nested.toplevel, child.toplevel);
    REQUIRE(connection.attach(nested, 8, 6, true, blue));
    const auto nested_id = desktop.windows().focused_window();
    REQUIRE(nested_id && nested_id != child_id);
    const auto before = desktop.windows().view(*nested_id).geometry;
    REQUIRE(wait_pixel(connection, nested, output.get(), before.x + 2, before.y + 2, blue));

    REQUIRE(desktop
                .dispatch(directional_action(ActionKind::resize_window, Direction::right, 24), 0,
                          parent_id)
                .value_or(false));
    const auto after = desktop.windows().view(*nested_id).geometry;
    const auto middle = desktop.windows().view(*child_id).geometry;
    REQUIRE(after.x == before.x + 12 && hit(fixture.scene, after, *nested_id));
    REQUIRE(desktop.keyboard_window() == nested_id);
    REQUIRE(wait_pixel(connection, nested, output.get(), middle.x + 1, middle.y + 1, green));
    REQUIRE(wait_pixel(connection, nested, output.get(), after.x + 2, after.y + 2, blue));
    REQUIRE(connection.wait(parent, [&] { return parent.configured.width == 64; }));
    REQUIRE(connection.attach_configured(parent, red));
    REQUIRE(hit(fixture.scene, after, *nested_id));
    return true;
}

bool run_floating_borders(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    Connection connection(fixture.display);
    Client first, second;
    REQUIRE(connection.connect(first) && connection.open(first));
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));
    const auto a = desktop.windows().focused_window();
    REQUIRE(a);
    const auto geometry = desktop.windows().view(*a).geometry;
    const auto x = static_cast<unsigned>(geometry.x - 1);
    const auto y = static_cast<unsigned>(geometry.y + 4);
    constexpr std::uint32_t active_border = 0xbfbfbf;
    constexpr std::uint32_t inactive_border = 0x595959;
    REQUIRE(wait_pixel(connection, first, output.get(), x, y, active_border));
    seaside_scene_target border{};
    REQUIRE(fixture.scene.window_at(x, y, border) && border.id == a && !border.surface);

    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(connection.attach(second, ordinary_width, ordinary_height));
    const auto b = desktop.windows().focused_window();
    REQUIRE(b && b != a);
    REQUIRE(desktop.action(directional_action(ActionKind::move_window, Direction::right, 24)));
    REQUIRE(wait_pixel(connection, first, output.get(), x, y, inactive_border));

    auto config = seaside::default_config();
    config.window.tiling = false;
    config.window.active_border_color = 0xe28437;
    config.window.inactive_border_color = 0x3254a8;
    desktop.apply_config(config);
    REQUIRE(wait_pixel(connection, first, output.get(), x, y, 0x3254a8));
    REQUIRE(desktop.action(action(ActionKind::cycle_focus_mru)));
    REQUIRE(wait_pixel(connection, first, output.get(), x, y, 0xe28437));
    config.window.border_width = 0;
    desktop.apply_config(config);
    REQUIRE(wait_pixel(connection, first, output.get(), x, y, 0));
    REQUIRE(hit(fixture.scene, geometry, *a));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

// Corners are cut from the content and its border alike, and come back square
// for a zero radius and for fullscreen windows.
bool run_rounded_corners(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    Connection connection(fixture.display);
    Client client;
    constexpr std::uint32_t green = 0x00ff00;
    constexpr std::uint32_t border = 0xbfbfbf;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height, true, green));
    const auto id = desktop.windows().focused_window();
    REQUIRE(id);
    const auto geometry = desktop.windows().view(*id).geometry;
    const auto x = static_cast<unsigned>(geometry.x), y = static_cast<unsigned>(geometry.y);
    // Straight edges keep their border and content.
    REQUIRE(wait_pixel(connection, client, output.get(), x + ordinary_width / 2, y - 1, border));
    REQUIRE(wait_pixel(connection, client, output.get(), x + ordinary_width / 2, y + 1, green));
    REQUIRE(wait_pixel(connection, client, output.get(), x + 12, y + 12, green));
    // Outside the curve the wallpaper shows, in every corner.
    REQUIRE(wait_pixel(connection, client, output.get(), x - 2, y - 2, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), x, y, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), x + ordinary_width - 1, y, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), x, y + ordinary_height - 1, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), x + ordinary_width + 1,
                       y + ordinary_height + 1, 0));
    REQUIRE(matches_full_repaint(connection, client, output.get()));
    REQUIRE(hit(fixture.scene, geometry, *id));

    auto config = seaside::default_config();
    config.window.tiling = false;
    config.window.corner_radius = 0;
    desktop.apply_config(config);
    REQUIRE(wait_pixel(connection, client, output.get(), x, y, green));
    REQUIRE(wait_pixel(connection, client, output.get(), x - 2, y - 2, border));
    config.window.corner_radius = 12;
    desktop.apply_config(config);
    REQUIRE(wait_pixel(connection, client, output.get(), x, y, 0));

    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_fullscreen)));
    REQUIRE(
        connection.wait(client, [&] { return client.configured.width == output_bounds.width; }));
    REQUIRE(connection.attach_configured(client, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 0, 0, green));
    REQUIRE(wait_pixel(connection, client, output.get(), output_bounds.width - 1,
                       output_bounds.height - 1, green));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

struct LayerSeat : seaside::TtyInputObserver {
    explicit LayerSeat(const Fixture &display) : fixture(display) {}
    ~LayerSeat() { fixture.desktop.set_input(nullptr); }

    void motion(seaside_pointer_motion kind, double dx, double dy) noexcept override {
        if (kind == SEASIDE_POINTER_ABSOLUTE) {
            pointer_absolute_delta(dx, dy, dx, dy);
        }
        x += dx;
        y += dy;
        fixture.desktop.motion(x, y);
    }

    bool pointer_absolute_delta(double nx, double ny, double &dx, double &dy) noexcept override {
        dx = nx * (2 * output_bounds.width) - x;
        dy = ny * output_bounds.height - y;
        return true;
    }

    bool shortcut_pressed(std::uint8_t mods, std::uint32_t keysym) noexcept override {
        if (keysym == XKB_KEY_F8) {
            ++shortcuts;
            return fixture.desktop.action(action(ActionKind::toggle_window_fullscreen), mods);
        }
        const auto binding = bindings.find({mods, seaside::ChordKind::keyboard, keysym});
        return binding != bindings.end() && fixture.desktop.action(binding->second, mods);
    }

    void modifiers_changed(std::uint8_t modifiers) noexcept override {
        fixture.desktop.modifiers_changed(modifiers);
    }

    bool pointer_target(seaside::TtyPointerTarget &target) noexcept override {
        return pointer_target_at(x, y, target);
    }

    bool pointer_target_at(double x, double y,
                           seaside::TtyPointerTarget &target) noexcept override {
        seaside_scene_target hit{.surface = target.surface,
                                 .id = 0,
                                 .sx = 0,
                                 .sy = 0,
                                 .below_layers = target.below_layers};
        if (!fixture.scene.window_at(x, y, hit)) {
            return false;
        }
        target = {hit.surface, hit.sx, hit.sy, hit.id, x, y};
        return true;
    }

    bool pointer_content(wlr_surface *surface, seaside_pointer_content &content) noexcept override {
        return fixture.scene.pointer_content(surface, content);
    }

    bool pointer_position(double &px, double &py) noexcept override {
        px = x;
        py = y;
        return true;
    }

    bool place_pointer(double px, double py) noexcept override {
        x = px;
        y = py;
        ++placements;
        fixture.desktop.motion(x, y);
        return true;
    }

    void pointer_locked(bool value) noexcept override { locked = value; }

    void pointer_constraint_changed() noexcept override {
        if (automation) {
            automation->projection_changed();
        }
    }

    bool pointer_button(std::uint64_t window, std::uint32_t button, bool pressed,
                        std::uint8_t mods) noexcept override {
        return fixture.desktop.button(window, button, pressed, mods, x, y);
    }

    void input_popup(wlr_input_popup_surface_v2 *popup, wlr_surface *surface,
                     const wlr_box *cursor) noexcept override {
        fixture.scene.set_input_popup(popup, surface, cursor);
    }

    bool start(bool client_cursor = false) {
        auto created = seaside::TtyInput::create(
            fixture.backend, *this, {.pointer_targets = true, .client_cursor = client_cursor});
        if (!created || !(*created)->enable_keyboard(fixture.display)) {
            return false;
        }
        input = std::move(*created);
        devices.reset(part3_input_create(fixture.backend));
        fixture.desktop.set_input(input.get());
        return devices && !input->snapshot().failed;
    }

    void key_state(std::uint32_t code, bool pressed) const {
        part3_input_key(devices.get(), code, pressed);
    }

    void key(std::uint32_t code) const {
        key_state(code, true);
        key_state(code, false);
    }

    void click(double px, double py) {
        x = px;
        y = py;
        part3_input_button(devices.get(), BTN_LEFT, true);
        part3_input_button(devices.get(), BTN_LEFT, false);
    }

    const Fixture &fixture;
    std::unique_ptr<seaside::TtyInput> input;
    std::unique_ptr<part3_input, decltype(&part3_input_destroy)> devices{nullptr,
                                                                         part3_input_destroy};
    const seaside::BindingMap bindings = seaside::default_bindings();
    double x = 1, y = 1;
    unsigned shortcuts = 0;
    unsigned placements = 0;
    bool locked = false;
    seaside::Automation *automation = nullptr;
};

bool run_cross_output_cycle(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    const auto &windows = desktop.windows();
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client first, second, remote;
    REQUIRE(connection.connect(first) && connection.open(first));
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));
    const auto a = desktop.keyboard_window();
    REQUIRE(a);
    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(connection.attach(second, ordinary_width, ordinary_height));
    const auto b = desktop.keyboard_window();
    REQUIRE(b && b != a);

    seat.click(200, 45);
    REQUIRE(!desktop.keyboard_window() && desktop.focused_output_handle() == right_output);
    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(desktop.keyboard_window() == b && desktop.focused_output_handle() == left_output);
    seat.click(200, 45);
    REQUIRE(connection.connect(remote) && connection.open(remote));
    REQUIRE(connection.attach(remote, ordinary_width, ordinary_height));
    const auto c = desktop.keyboard_window();
    REQUIRE(c && c != a && c != b);
    const auto box = windows.view(*a).geometry;
    seat.click(box.x + 1, box.y + 1);
    REQUIRE(connection.wait(first, [&] { return first.pointer_surface == first.surface; }));
    REQUIRE(desktop.keyboard_window() == a);
    Popup menu;
    REQUIRE(connection.open_popup(first, menu, nullptr, first.button_serial, 0));
    REQUIRE(first.keyboard_surface == menu.surface);

    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == c && desktop.focused_output_handle() == right_output);
    REQUIRE(connection.wait(first, [&] { return menu.dismissed; }));
    REQUIRE(connection.wait(remote, [&] { return remote.keyboard_surface == remote.surface; }));
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == b && desktop.focused_output_handle() == left_output);
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == a);
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == c);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(connection.roundtrip(first) && connection.roundtrip(remote));
    const auto first_keys = first.keys;
    const auto remote_keys = remote.keys;
    seat.key(KEY_C);
    REQUIRE(connection.roundtrip(first) && connection.roundtrip(remote));
    REQUIRE(remote.keys == remote_keys + 1 && first.keys == first_keys);
    REQUIRE(first.pointer_surface == first.surface && !remote.pointer_surface);
    REQUIRE(windows.state().output("left")->shown == 1);
    REQUIRE(windows.state().output("right")->shown == windows.workspace_on("right", 1));

    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == a && desktop.focused_output_handle() == left_output);
    desktop.remove_output(right_output);
    right.reset();
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == b);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(connection.roundtrip(second));
    const auto second_keys = second.keys;
    seat.key(KEY_B);
    REQUIRE(connection.roundtrip(second) && second.keys == second_keys + 1);
    // The window of the unplugged monitor waits on the same number here.
    REQUIRE(windows.state().output("left")->shown == 1 && windows.view(*c).visible);
    REQUIRE(windows.state().window(*c)->home_workspace == 1);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    desktop.remove_output(left_output);
    return true;
}

bool run_scratchpad(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    const auto &windows = desktop.windows();
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client normal, secondary, scratch;
    REQUIRE(connection.connect(normal) && connection.open(normal));
    REQUIRE(connection.attach(normal, ordinary_width, ordinary_height));
    const auto a = desktop.keyboard_window();
    REQUIRE(a);
    seat.click(200, 45);
    REQUIRE(connection.connect(secondary) && connection.open(secondary));
    REQUIRE(connection.attach(secondary, ordinary_width, ordinary_height));
    const auto b = desktop.keyboard_window();
    REQUIRE(b && b != a);
    const auto toggle = [&] {
        seat.key_state(KEY_LEFTMETA, true);
        seat.key(KEY_GRAVE);
        seat.key_state(KEY_LEFTMETA, false);
    };
    // The scratchpad opens on the focused monitor.
    const auto normal_box = windows.view(*a).geometry;
    seat.click(normal_box.x + 1, normal_box.y + 1);
    REQUIRE(desktop.keyboard_window() == a);
    toggle();
    REQUIRE(desktop.focused_output_handle() == left_output && !desktop.keyboard_window());
    REQUIRE(!windows.view(*a).visible);
    REQUIRE(connection.connect(scratch) && connection.open(scratch));
    REQUIRE(connection.attach(scratch, ordinary_width, ordinary_height));
    const auto s = desktop.keyboard_window();
    REQUIRE(s && s != a && s != b);
    REQUIRE(windows.state().window(*s)->home_workspace == seaside::scratchpad_workspace);
    const auto scratch_box = windows.view(*s).geometry;
    REQUIRE(hit(fixture.scene, scratch_box, *s));
    seat.click(scratch_box.x + 1, scratch_box.y + 1);
    REQUIRE(connection.wait(scratch, [&] { return scratch.pointer_surface == scratch.surface; }));
    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(desktop.keyboard_window() == b && desktop.focused_output_handle() == right_output);
    // From the other monitor the toggle brings the scratchpad over, then hides it.
    toggle();
    REQUIRE(desktop.keyboard_window() == s && desktop.focused_output_handle() == right_output);
    REQUIRE(windows.state().output("left")->shown == 1 && windows.view(*s).visible);
    REQUIRE(windows.state().output("right")->shown == seaside::scratchpad_workspace);
    toggle();
    REQUIRE(desktop.keyboard_window() == b && desktop.focused_output_handle() == right_output);
    REQUIRE(!windows.view(*s).visible);
    REQUIRE(connection.roundtrip(scratch) && connection.roundtrip(secondary));
    const auto scratch_keys = scratch.keys;
    const auto secondary_keys = secondary.keys;
    seat.key(KEY_A);
    REQUIRE(connection.roundtrip(scratch) && connection.roundtrip(secondary));
    REQUIRE(scratch.keys == scratch_keys && secondary.keys == secondary_keys + 1);
    REQUIRE(!scratch.keyboard_surface && !scratch.pointer_surface);
    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(desktop.keyboard_window() == a);

    toggle();
    REQUIRE(desktop.keyboard_window() == s && desktop.focused_output_handle() == left_output);
    REQUIRE(windows.view(*s).geometry == scratch_box);
    REQUIRE(desktop.dispatch(action(ActionKind::move_to_workspace, 3)).value_or(false));
    REQUIRE(windows.state().output("left")->shown == 3);
    REQUIRE(desktop.keyboard_window() == s);
    REQUIRE(desktop.dispatch(action(ActionKind::move_to_scratchpad)).value_or(false));
    REQUIRE(!desktop.keyboard_window() && !windows.view(*s).visible);
    toggle();
    REQUIRE(desktop.keyboard_window() == s);
    desktop.set_primary_output("right");
    REQUIRE(windows.view(*s).visible && desktop.keyboard_window() == s);
    seat.click(200, 45);
    toggle();
    REQUIRE(desktop.keyboard_window() == s && desktop.focused_output_handle() == right_output);
    desktop.remove_output(right_output);
    right.reset();
    REQUIRE(!windows.view(*s).visible);
    toggle();
    REQUIRE(desktop.keyboard_window() == s && desktop.focused_output_handle() == left_output);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    desktop.remove_output(left_output);
    return true;
}

bool run_wayland_input(const Fixture &fixture, const char *executable) {
    auto output = fixture.output();
    REQUIRE(output);
    auto *handle = part3_output_handle(output.get());
    auto &desktop = fixture.desktop;
    REQUIRE(desktop.add_output(handle, "main", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());

    int sockets[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    auto *connection = wl_client_create(fixture.display, sockets[0]);
    REQUIRE(connection);
    int transcript[2];
    REQUIRE(pipe2(transcript, O_CLOEXEC | O_NONBLOCK) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        char fd[16];
        std::snprintf(fd, sizeof(fd), "%d", sockets[1]);
        if (fcntl(sockets[1], F_SETFD, 0) < 0 || dup2(transcript[1], STDOUT_FILENO) < 0 ||
            setenv("WAYLAND_SOCKET", fd, 1) < 0) {
            _exit(1);
        }
        execl(executable, executable, "--verify-focus", nullptr);
        _exit(1);
    }
    close(sockets[1]);
    close(transcript[1]);
    struct Child {
        pid_t pid;
        int transcript;
        ~Child() {
            close(transcript);
            if (pid > 0) {
                kill(pid, SIGKILL);
                waitpid(pid, nullptr, 0);
            }
        }
    } child{pid, transcript[0]};
    REQUIRE(pid > 0);
    std::string log;
    const auto pump = [&](std::string_view expected) {
        auto *loop = wl_display_get_event_loop(fixture.display);
        for (int i = 0; i < 200 && log.find(expected) == std::string::npos; ++i) {
            wl_display_flush_clients(fixture.display);
            if (wl_event_loop_dispatch(loop, 20) < 0) {
                return false;
            }
            char bytes[256];
            const auto size = read(child.transcript, bytes, sizeof(bytes));
            if (size > 0) {
                log.append(bytes, size);
            } else if (size == 0) {
                break;
            }
        }
        return log.find(expected) != std::string::npos;
    };
    REQUIRE(pump("Wayland input composition, popup, privacy, and key forwarding passed"));
    const auto window = desktop.keyboard_window();
    REQUIRE(window);
    const auto icon = fixture.scene.window_metadata(*window);
    REQUIRE(icon.icon_name && std::string_view(icon.icon_name) == "seaside-fixture");
    REQUIRE(icon.icon_png_base64 && std::string_view(icon.icon_png_base64).starts_with("iVBOR"));
    seat.key(KEY_A);
    REQUIRE(pump("physical grab key 30 state 0"));
    // Drain the forwarded key before removing focus.
    wl_display_flush_clients(fixture.display);
    REQUIRE(wl_event_loop_dispatch(wl_display_get_event_loop(fixture.display), 20) >= 0);
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(pump("text input focus left"));
    REQUIRE(desktop.action(action(ActionKind::workspace, 1)));
    bool exited = false;
    for (int i = 0; i < 200 && !exited; ++i) {
        wl_display_flush_clients(fixture.display);
        REQUIRE(wl_event_loop_dispatch(wl_display_get_event_loop(fixture.display), 20) >= 0);
        int status;
        const auto finished = waitpid(child.pid, &status, WNOHANG);
        REQUIRE(finished >= 0);
        if (finished) {
            child.pid = -1;
            REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS);
            exited = true;
        }
    }
    REQUIRE(exited);
    desktop.remove_output(handle);
    return true;
}

template <bool outside_click> bool run_popup_shutdown(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    auto *handle = part3_output_handle(output.get());
    REQUIRE(fixture.desktop.add_output(handle, "main", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client) &&
            connection.attach(client, ordinary_width, ordinary_height));
    const auto focused = fixture.desktop.keyboard_window();
    REQUIRE(focused);
    const auto box = fixture.desktop.windows().view(*focused).geometry;
    seat.click(box.x + 4, box.y + 4);
    REQUIRE(connection.wait(client, [&] { return client.button_serial; }));
    Popup menu, submenu;
    REQUIRE(connection.open_popup(client, menu, nullptr, client.button_serial));
    REQUIRE(connection.open_popup(client, submenu, nullptr, client.button_serial, 0, &menu));
    REQUIRE(client.keyboard_surface == submenu.surface);
    if constexpr (outside_click) {
        // Real clients can still own both popup objects after popup_done.
        seat.click(0, 0);
        REQUIRE(connection.roundtrip(client) && menu.dismissed && submenu.dismissed);
    }
    // Follow the ordinary session exit path while the client is connected.
    fixture.desktop.set_input(nullptr);
    seat.input.reset();
    REQUIRE(connection.roundtrip(client) && menu.dismissed && submenu.dismissed);
    fixture.desktop.remove_output(handle);
    return true;
}

bool check_popup_branch_clips(const Fixture &fixture, Connection &connection, Client &client,
                              part3_output *output, Layer *layer, int owner_x, int owner_y,
                              WindowId id) {
    Popup parent, submenu, sibling;
    REQUIRE(connection.open_popup(client, parent, layer, 0, 136));
    REQUIRE(connection.open_popup(client, submenu, nullptr, 0, 0, &parent, blue));
    REQUIRE(connection.open_popup(client, sibling, layer, 0, 20));
    // Identify the exact surface tree clipped on each commit. In particular, an unchanged
    // parent position must not reclip its submenu, even though both are live.
    auto *leaf = committed_clip(connection, client, submenu.surface);
    auto *root = committed_clip(connection, client, parent.surface);
    auto *peer = committed_clip(connection, client, sibling.surface);
    REQUIRE(leaf && root && peer && leaf != root && leaf != peer && root != peer);

    const auto serial = parent.serial;
    auto *positioner = Connection::popup_positioner(client, 110);
    xdg_popup_reposition(parent.role, positioner, 1);
    xdg_positioner_destroy(positioner);
    REQUIRE(connection.wait(client, [&] { return parent.serial != serial; }));
    xdg_surface_ack_configure(parent.xdg, parent.serial);
    ClipTrace moved;
    wl_surface_commit(parent.surface);
    REQUIRE(connection.roundtrip(client));
    REQUIRE((moved.nodes == std::vector{root, leaf}));
    // The submenu's right side was outside the output. Moving its parent brings those
    // pixels into the viewport without another submenu buffer or configure.
    seaside_scene_target target{};
    REQUIRE(fixture.scene.window_at(owner_x + 137, owner_y + 22, target) && target.id == id &&
            target.sx == 7 && target.sy == 2);
    REQUIRE(wait_pixel(connection, client, output, owner_x + 137, owner_y + 22, blue));
    return true;
}

bool run_tile_popup(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client left, right;
    WindowId a{}, b{};
    REQUIRE(map_tiled(fixture, connection, left, a, 160, 90, 0, red));
    REQUIRE(map_tiled(fixture, connection, right, b, 80, 90, 0, green));
    REQUIRE(wait_tiled(connection, left, 80, 90) && connection.attach_configured(left, red));
    seat.click(50, 10);
    REQUIRE(connection.wait(
        left, [&] { return left.keyboard_surface == left.surface && left.button_serial; }));
    REQUIRE(check_popup_branch_clips(fixture, connection, left, output.get(), nullptr, 0, 0, a));
    Popup menu;
    REQUIRE(connection.open_popup(left, menu, nullptr, left.button_serial, 66));
    seaside_scene_target target{};
    REQUIRE(fixture.scene.window_at(83, 12, target) && target.id == a &&
            target.surface != fixture.scene.window_surface(a) && target.sx == 7 && target.sy == 2);
    REQUIRE(wait_pixel(connection, left, output.get(), 83, 12, 0));
    REQUIRE(left.keyboard_surface == menu.surface);
    auto *handle = part3_output_handle(output.get());
    auto *menu_surface = target.surface;
    REQUIRE(left.subcompositor);
    Subsurface child;
    child.surface = wl_compositor_create_surface(left.compositor);
    child.role = wl_subcompositor_get_subsurface(left.subcompositor, child.surface, menu.surface);
    wl_subsurface_set_position(child.role, 4, 4);
    REQUIRE(connection.attach_subsurface(left, child, 3, 3, blue));
    wl_surface_commit(menu.surface);
    REQUIRE(connection.roundtrip(left) && wait_pixel(connection, left, output.get(), 81, 15, blue));
    target = {};
    REQUIRE(fixture.scene.window_at(81, 15, target) && target.id == a &&
            target.surface != menu_surface && target.sx == 1 && target.sy == 1);
    auto *child_surface = target.surface;
    REQUIRE(fixture.scene.visible_output(fixture.scene.window_surface(a)) == handle);
    REQUIRE(fixture.scene.visible_output(menu_surface) == handle);
    REQUIRE(fixture.scene.visible_output(child_surface) == handle);
    {
        Popup submenu;
        REQUIRE(connection.open_popup(left, submenu, nullptr, left.button_serial, 0, &menu));
        REQUIRE(left.keyboard_surface == submenu.surface);
        target = {};
        REQUIRE(fixture.scene.window_at(88, 22, target) && target.id == a && target.sx == 2 &&
                target.sy == 2);
        REQUIRE(fixture.scene.visible_output(target.surface) == handle);
    }
    REQUIRE(connection.roundtrip(left) && left.keyboard_surface == menu.surface);
    auto shifted = output_bounds;
    shifted.x = 217;
    REQUIRE(desktop.update_output(part3_output_handle(output.get()), shifted));
    target = {};
    REQUIRE(fixture.scene.window_at(shifted.x + 83, 12, target) && target.id == a &&
            target.sx == 7 && target.sy == 2);
    REQUIRE(wait_pixel(connection, left, output.get(), 83, 12, 0));

    REQUIRE(fixture.scene.visible_output(menu_surface) == handle);
    REQUIRE(fixture.scene.visible_output(child_surface) == handle);
    Popup submenu;
    REQUIRE(connection.open_popup(left, submenu, nullptr, left.button_serial, 0, &menu));
    REQUIRE(desktop.dispatch(action(ActionKind::cycle_focus_mru)).value_or(false));
    seat.key(KEY_C);
    REQUIRE(connection.roundtrip(left) && connection.roundtrip(right));
    REQUIRE(submenu.dismissed && menu.dismissed && left.keys == 0 && right.keys == 1);
    REQUIRE(right.keyboard_surface == right.surface && desktop.keyboard_window() == b);
    REQUIRE(wait_pixel(connection, right, output.get(), 83, 12, green));
    REQUIRE(!fixture.scene.visible_output(menu_surface) &&
            !fixture.scene.visible_output(child_surface));
    desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

bool run_pending_opening_focus(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto right_bounds = output_bounds;
    right_bounds.x = output_bounds.width;
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", right_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());

    Connection connection(fixture.display);
    Client first, second, remote, opening;
    WindowId remote_id{}, first_id{};
    seat.click(210, 45);
    REQUIRE(map_tiled(fixture, connection, remote, remote_id, 160, 90, 0, blue));
    seat.click(30, 45);
    REQUIRE(map_tiled(fixture, connection, first, first_id, 160, 90, 0, red));
    REQUIRE(connection.wait(first, [&] { return first.pointer_surface == first.surface; }));

    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(connection.attach_configured(second, blue));
    REQUIRE(wait_tiled(connection, first, 80, 90));
    REQUIRE(connection.attach_configured(first, red));
    REQUIRE(connection.wait(second, [&] { return second.keyboard_surface == second.surface; }));
    const auto second_id = desktop.windows().focused_window();
    REQUIRE(second_id && second_id != first_id);

    REQUIRE(connection.connect(opening) && connection.open(opening));
    REQUIRE(connection.attach(opening, 8, 8, true, green));
    REQUIRE(wait_tiled(connection, second, 80, 45));

    const auto opening_id = desktop.windows().focused_window();
    REQUIRE(opening_id && opening_id != second_id);
    seat.key(KEY_C);
    REQUIRE(desktop.dispatch(action(ActionKind::close_window)));
    REQUIRE(connection.roundtrip(second) && connection.roundtrip(opening));
    REQUIRE(second.keys == 1 && second.close_requested && !opening.close_requested);
    REQUIRE(desktop.dispatch(action(ActionKind::close_window), 0, opening_id));
    REQUIRE(connection.roundtrip(opening) && opening.close_requested);

    // Both keys must go to the visible client just clicked, before dispatch
    // can process a resize buffer or the opening deadline.
    seat.click(30, 45);
    seat.key(KEY_A);
    seat.click(210, 45);
    seat.key(KEY_B);
    REQUIRE(desktop.dispatch(action(ActionKind::close_window)));
    seaside_scene_target shown{};
    REQUIRE(fixture.scene.window_at(110, 70, shown) && shown.id == second_id);
    REQUIRE(connection.roundtrip(first) && connection.roundtrip(second) &&
            connection.roundtrip(remote));
    REQUIRE(first.keys == 1 && second.keys == 1 && remote.keys == 1 && remote.close_requested);
    REQUIRE(remote.keyboard_surface == remote.surface);

    REQUIRE(connection.attach(opening, 80, 45, false, green));
    REQUIRE(wait_pixel(connection, opening, left.get(), 110, 70, green));
    REQUIRE(desktop.windows().focused_window() == remote_id);
    remote.destroy_window();
    REQUIRE(connection.roundtrip(remote));
    const auto empty_focus = desktop.dispatch(action(ActionKind::close_window));
    REQUIRE(!empty_focus && empty_focus.error() == seaside::DesktopActionError::no_target);
    desktop.remove_output(part3_output_handle(right.get()));
    desktop.remove_output(part3_output_handle(left.get()));
    return true;
}

bool run_superseded_opening(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client first, slow, ready;
    WindowId first_id{};
    REQUIRE(map_tiled(fixture, connection, first, first_id, 160, 90, 0, red));
    seat.click(40, 45);
    REQUIRE(connection.connect(slow) && connection.open(slow));
    REQUIRE(connection.connect(ready) && connection.open(ready));
    REQUIRE(ready.configured.width == 80 && ready.configured.height == 90);
    REQUIRE(connection.attach(slow, 8, 8, true, blue));
    REQUIRE(desktop.keyboard_window() == first_id && deadline.arms == 1);
    // The prediction changed after its initial configure. Its first buffer
    // already fits the actual tile; a further round trip buys nothing.
    REQUIRE(connection.attach(ready, 80, 45, true, green));
    const auto selected = desktop.windows().focused_window();
    REQUIRE(selected && desktop.keyboard_window() == selected && deadline.timers.empty());
    seat.key(KEY_A);
    REQUIRE(connection.roundtrip(ready) && ready.keys == 1);
    REQUIRE(wait_pixel(connection, ready, output.get(), 110, 70, green));
    REQUIRE(wait_pixel(connection, slow, output.get(), 110, 20, blue));
    REQUIRE(connection.roundtrip(first) && first.pointer_x == 80);
    // A late buffer for the superseded two-tile layout should remain fitted.
    REQUIRE(connection.attach(slow, 80, 90, false, blue));
    REQUIRE(desktop.keyboard_window() == selected);
    REQUIRE(connection.attach_configured(first, red));
    REQUIRE(connection.wait(first, [&] { return first.pointer_x == 40; }));
    desktop.remove_output(part3_output_handle(output.get()));
    return !desktop.failed();
}

bool run_alt_tab_during_opening(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client remote, current, pending;
    WindowId remote_id{}, current_id{};
    seat.click(210, 45);
    REQUIRE(map_tiled(fixture, connection, remote, remote_id, 160, 90, 0, blue));
    seat.click(30, 45);
    REQUIRE(map_tiled(fixture, connection, current, current_id, 160, 90, 0, red));
    REQUIRE(connection.connect(pending) && connection.open(pending));
    REQUIRE(connection.attach(pending, 8, 8, true, green));
    REQUIRE(desktop.windows().focused_window() != current_id);
    REQUIRE(desktop.keyboard_window() == current_id);
    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(desktop.keyboard_window() == remote_id);
    REQUIRE(connection.wait(remote, [&] { return remote.keyboard_surface == remote.surface; }));
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    return true;
}

bool run_fullscreen_idle_focus(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());

    Connection connection(fixture.display);
    Client fullscreen, neighbor, opening;
    WindowId fullscreen_id{};
    REQUIRE(map_tiled(fixture, connection, fullscreen, fullscreen_id, 160, 90, 0, red));
    REQUIRE(connection.connect(neighbor) && connection.open(neighbor));
    REQUIRE(connection.attach_configured(neighbor, blue));
    REQUIRE(wait_tiled(connection, fullscreen, 80, 90));
    REQUIRE(connection.attach_configured(fullscreen, red));
    REQUIRE(
        connection.wait(neighbor, [&] { return neighbor.keyboard_surface == neighbor.surface; }));
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, fullscreen_id)
                .value_or(false));
    REQUIRE(connection.wait(fullscreen, [&] { return fullscreen.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(fullscreen, red));
    REQUIRE(desktop.keyboard_window() == fullscreen_id);
    REQUIRE(desktop.fullscreen_inhibits_idle(left_output) &&
            !desktop.fullscreen_inhibits_idle(right_output));

    // The newly mapped tile is selected in policy while the displayed
    // fullscreen window keeps keyboard focus until the new tile has resized.
    REQUIRE(connection.connect(opening) && connection.open(opening));
    REQUIRE(connection.attach(opening, 8, 8, true, green));
    REQUIRE(desktop.windows().focused_window() != fullscreen_id);
    REQUIRE(desktop.keyboard_window() == fullscreen_id);
    REQUIRE(desktop.fullscreen_inhibits_idle(left_output) &&
            !desktop.fullscreen_inhibits_idle(right_output));

    REQUIRE(connection.attach(opening, opening.configured.width, opening.configured.height, false,
                              green));
    REQUIRE(connection.wait(opening, [&] { return opening.keyboard_surface == opening.surface; }));
    REQUIRE(!desktop.fullscreen_inhibits_idle(left_output) &&
            !desktop.fullscreen_inhibits_idle(right_output));
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    return true;
}

enum class OpeningFinish {
    right_first,
    left_first,
    right_ready,
    left_ready,
    close_right,
    close_focused,
    remove_left,
    timeout
};

template <OpeningFinish finish> bool run_overlapping_openings(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    OpeningDeadline deadline;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client a, b, c, d;
    WindowId left_old{}, right_old{};
    desktop.button(0, BTN_LEFT, true, 0, 210, 45);
    REQUIRE(map_tiled(fixture, connection, b, right_old, 160, 90, 0, blue));
    desktop.button(0, BTN_LEFT, true, 0, 30, 45);
    REQUIRE(map_tiled(fixture, connection, a, left_old, 160, 90, 0, red));
    REQUIRE(connection.connect(c) && connection.connect(d));
    REQUIRE(connection.open(c));
    REQUIRE(finish == OpeningFinish::left_ready ? connection.attach_configured(c, green)
                                                : connection.attach(c, 8, 8, true, green));
    const auto left_new = desktop.windows().focused_window();
    REQUIRE(left_new && left_new != left_old && wait_tiled(connection, a, 80, 90));
    desktop.button(right_old, BTN_LEFT, true, 0, 210, 45);
    REQUIRE(connection.open(d));
    REQUIRE(finish == OpeningFinish::right_ready ? connection.attach_configured(d, green)
                                                 : connection.attach(d, 8, 8, true, green));
    const auto right_new = desktop.windows().focused_window();
    REQUIRE(right_new && right_new != right_old && wait_tiled(connection, b, 80, 90));
    auto target = [&](int x) {
        seaside_scene_target shown{};
        return fixture.scene.window_at(x, 45, shown) ? shown.id : 0;
    };
    REQUIRE(target(110) == (finish == OpeningFinish::left_ready ? *left_new : left_old));
    REQUIRE(target(270) == (finish == OpeningFinish::right_ready ? *right_new : right_old));
    REQUIRE(
        deadline.arms ==
        (finish == OpeningFinish::right_ready || finish == OpeningFinish::left_ready ? 1U : 2U));
    if constexpr (finish == OpeningFinish::timeout) {
        REQUIRE(deadline.start());
        REQUIRE(connection.wait(c, [&] { return target(110) == *left_new; }));
        REQUIRE(target(270) == right_old && desktop.keyboard_window() == right_old);
        seat.key(KEY_A);
        REQUIRE(connection.roundtrip(b) && connection.roundtrip(d));
        REQUIRE(b.keys == 1 && d.keys == 0);
        REQUIRE(deadline.timers.size() == 1 && deadline.start());
        REQUIRE(connection.wait(d, [&] { return target(270) == *right_new; }));
        seat.key(KEY_B);
        REQUIRE(connection.roundtrip(d) && d.keys == 1);
    } else if constexpr (finish == OpeningFinish::close_right) {
        // Removing the second opening changes the right layout again. The
        // surviving left participant still owns its outstanding configure.
        d.destroy_window();
        REQUIRE(connection.roundtrip(d));
        REQUIRE(target(110) == left_old && target(270) == right_old);
        REQUIRE(connection.attach(c, 80, 90, false, green));
    } else if constexpr (finish == OpeningFinish::close_focused) {
        REQUIRE(desktop.keyboard_window() == right_old);
        b.destroy_window();
        REQUIRE(connection.roundtrip(b));
        // Without a previously displayed tile on the right there is nothing
        // to retain; its newcomer can use its small buffer immediately.
        REQUIRE(target(110) == left_old && target(270) == *right_new);
        REQUIRE(connection.attach(c, 80, 90, false, green));
        REQUIRE(desktop.keyboard_window() == right_new);
    } else if constexpr (finish == OpeningFinish::remove_left) {
        // The left windows wait on the right monitor's workspace 1, which it shows.
        desktop.remove_output(part3_output_handle(left.get()));
        const auto &windows = desktop.windows();
        const auto right_1 = windows.workspace_on("right", 1);
        REQUIRE(target(110) == 0);
        REQUIRE(windows.state().window(left_old)->home_workspace == right_1);
        REQUIRE(windows.state().window(*left_new)->home_workspace == right_1);
        REQUIRE(connection.attach(c, 80, 90, false, green));
        REQUIRE(connection.attach(d, 80, 90, false, green));
        REQUIRE(windows.view(*left_new).visible && windows.view(*right_new).visible);
        desktop.remove_output(part3_output_handle(right.get()));
        return !desktop.failed();
    } else if constexpr (finish == OpeningFinish::right_ready) {
        seat.key(KEY_A);
        REQUIRE(desktop.keyboard_window() == right_new &&
                desktop.dispatch(action(ActionKind::close_window)));
        REQUIRE(connection.roundtrip(d) && d.keys == 1 && d.close_requested);
        REQUIRE(wait_pixel(connection, d, right.get(), 110, 45, green));
        REQUIRE(wait_pixel(connection, c, left.get(), 110, 45, red));
        // A complete drag on the ready output must leave the slow one alone.
        REQUIRE(begin_drag(fixture, *right_new, BTN_RIGHT, 270, 45));
        desktop.motion(275, 45);
        desktop.button(0, BTN_RIGHT, false, super, 275, 45);
        REQUIRE(target(110) == left_old);
        REQUIRE(connection.attach(c, 80, 90, false, green));
        REQUIRE(desktop.keyboard_window() == right_new);
    } else if constexpr (finish == OpeningFinish::left_ready) {
        REQUIRE(desktop.keyboard_window() == right_old);
        REQUIRE(connection.attach(d, 80, 90, false, green));
    } else {
        const bool right_first = finish == OpeningFinish::right_first;
        REQUIRE(connection.attach(right_first ? d : c, 80, 90, false, green));
        REQUIRE(target(110) == (right_first ? left_old : *left_new));
        REQUIRE(target(270) == (right_first ? *right_new : right_old));
        REQUIRE(desktop.keyboard_window() == (right_first ? *right_new : right_old));
        REQUIRE(connection.attach(right_first ? c : d, 80, 90, false, green));
    }
    REQUIRE(target(110) == *left_new);
    REQUIRE(target(270) == (finish == OpeningFinish::close_right ? right_old : *right_new));
    REQUIRE(wait_pixel(connection, c, left.get(), 110, 45, green));
    REQUIRE(wait_pixel(connection, b, right.get(), 110, 45,
                       finish == OpeningFinish::close_right ? blue : green));
    desktop.remove_output(part3_output_handle(right.get()));
    desktop.remove_output(part3_output_handle(left.get()));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_client_gestures(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client));
    REQUIRE(connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height));
    const auto &windows = desktop.windows();
    const auto id = windows.focused_window();
    REQUIRE(id && !windows.view(*id).tiled);

    const auto initial = windows.view(*id).geometry;
    seat.x = initial.x + 10;
    seat.y = initial.y + 10;
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.wait(client, [&] { return client.button_serial != 0; }));
    const auto move_serial = client.button_serial;
    xdg_toplevel_move(client.toplevel, client.seat, move_serial);
    REQUIRE(connection.wait(client, [&] { return client.pointer_surface == nullptr; }));
    seat.x += 12;
    seat.y += 7;
    desktop.motion(seat.x, seat.y);
    const auto moved = windows.view(*id).geometry;
    REQUIRE(moved == (WindowRect{initial.x + 12, initial.y + 7, initial.width, initial.height}));
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.wait(client, [&] { return client.pointer_surface == client.surface; }));

    // A serial from a completed press cannot start another grab.
    xdg_toplevel_move(client.toplevel, client.seat, move_serial);
    REQUIRE(connection.roundtrip(client));
    desktop.motion(seat.x + 5, seat.y + 5);
    REQUIRE(windows.view(*id).geometry == moved);

    desktop.enable_frame_paced_resize();
    xdg_toplevel_set_min_size(client.toplevel, 40, 26);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    seat.x = moved.x + 6;
    seat.y = moved.y + 6;
    client.button_serial = 0;
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.wait(client, [&] { return client.button_serial != 0; }));
    xdg_toplevel_resize(client.toplevel, client.seat, move_serial,
                        XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT);
    REQUIRE(connection.roundtrip(client) && !client.configured.resizing &&
            client.pointer_surface == client.surface);
    xdg_toplevel_resize(client.toplevel, client.seat, client.button_serial,
                        XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT);
    REQUIRE(connection.wait(client, [&] { return client.configured.resizing; }));
    seat.x -= 6;
    seat.y -= 4;
    desktop.motion(seat.x, seat.y);
    const WindowRect expanded{moved.x - 6, moved.y - 4, moved.width + 6, moved.height + 4};
    REQUIRE(connection.wait(client, [&] { return windows.view(*id).geometry == expanded; }));
    REQUIRE(connection.wait(client, [&] {
        return client.configured.width == expanded.width &&
               client.configured.height == expanded.height;
    }));
    REQUIRE(connection.attach_configured(client));
    REQUIRE(check_idle_resize(fixture, connection, client,
                              {{seat.x - 0.8, seat.y - 0.3}, {seat.x - 0.1, seat.y - 0.8}}));
    // The client gesture is absolute from the original top-left press.
    desktop.motion(seat.x - 9, seat.y - 6);
    desktop.motion(seat.x + 6.2, seat.y + 4.1);
    REQUIRE(connection.wait(client, [&] { return windows.view(*id).geometry == moved; }));
    REQUIRE(connection.wait(client, [&] { return client.configured.width == moved.width; }));
    REQUIRE(connection.attach_configured(client));
    seat.x += 32;
    seat.y += 18;
    desktop.motion(seat.x, seat.y);
    const WindowRect clamped{moved.x + moved.width - 40, moved.y + moved.height - 26, 40, 26};
    REQUIRE(connection.wait(client, [&] { return windows.view(*id).geometry == clamped; }));
    REQUIRE(connection.wait(
        client, [&] { return client.configured.width == 40 && client.configured.height == 26; }));
    REQUIRE(connection.attach_configured(client));
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.wait(client, [&] { return !client.configured.resizing; }));
    REQUIRE(windows.view(*id).geometry == clamped);

    seat.x = clamped.x + 5;
    seat.y = clamped.y + 5;
    client.button_serial = 0;
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.wait(client, [&] { return client.button_serial != 0; }));
    xdg_toplevel_resize(client.toplevel, client.seat, client.button_serial,
                        XDG_TOPLEVEL_RESIZE_EDGE_RIGHT);
    REQUIRE(connection.wait(client, [&] { return client.configured.resizing; }));
    REQUIRE(check_idle_resize(fixture, connection, client, {{seat.x + 0.7, seat.y + 10}}));
    desktop.motion(seat.x + 8, seat.y);
    desktop.apply_config(seaside::default_config());
    REQUIRE(connection.wait(client, [&] {
        return !client.configured.resizing && client.configured.tiled_edges == all_tiled_edges;
    }));
    const auto tiled = windows.view(*id).geometry;
    desktop.motion(seat.x + 8, seat.y + 8);
    REQUIRE(windows.view(*id).geometry == tiled);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool map_layer(Connection &connection, Client &client, Layer &layer, int width, int height,
               std::uint32_t color) {
    zwlr_layer_surface_v1_add_listener(layer.role, &layer_listener, &layer);
    wl_surface_commit(layer.surface);
    return connection.wait(client, [&] { return layer.serial != 0; }) && layer.width == width &&
           layer.height == height && connection.attach_layer(client, layer, color);
}

enum class Cover { window, layer, overlay };

// A monitor is unplugged while something covers the wallpaper: a window, or an
// older surface that goes first. Or an overlay covers a window. As in a session,
// the desktop only learns of it when the output is being destroyed. What was
// covered must not enter it again.
template <Cover kind> bool run_unplug_with_hidden_surface(const Fixture &fixture) {
    struct Unplug {
        seaside::Listener<Unplug> destroy;
        seaside::Desktop *desktop;
    } unplug{{}, &fixture.desktop};
    auto output = fixture.output();
    auto *handle = part3_output_handle(output.get());
    REQUIRE(handle);
    unplug.destroy.connect(handle->events.destroy, unplug, [](wl_listener *listener, void *data) {
        auto &owner = seaside::Listener<Unplug>::from(listener);
        wl_list_remove(&listener->link);
        owner.desktop->remove_output(static_cast<wlr_output *>(data));
    });
    REQUIRE(fixture.desktop.add_output(handle, "main", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && client.layers && client.outputs[0]);
    constexpr auto everywhere =
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    Layer cover, wallpaper;
    const auto open_window = [&] {
        return connection.open(client) && connection.attach(client, client.configured.width,
                                                            client.configured.height, true, red);
    };
    if (kind == Cover::window) {
        REQUIRE(open_window());
        REQUIRE(fixture.desktop.action(action(ActionKind::toggle_window_fullscreen)));
        REQUIRE(connection.wait(client, [&] { return client.configured.width == 160; }));
        REQUIRE(connection.attach_configured(client, red));
    } else {
        const auto level = kind == Cover::overlay ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY
                                                  : ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
        cover.create(client, client.outputs[0], level, everywhere, 0, 0, -1);
        REQUIRE(map_layer(connection, client, cover, 160, 90, red));
    }
    REQUIRE(wait_pixel(connection, client, output.get(), 80, 45, red));
    if (kind == Cover::overlay) {
        REQUIRE(open_window());
    } else {
        wallpaper.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
                         everywhere, 0, 0, -1);
        REQUIRE(map_layer(connection, client, wallpaper, 160, 90, green));
    }
    REQUIRE(connection.roundtrip(client));
    output.reset();
    REQUIRE(connection.roundtrip(client));
    REQUIRE(!fixture.desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_layer_shell(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    auto primary = fixture.output();
    auto other = fixture.output();
    auto *first = part3_output_handle(primary.get());
    auto *second = part3_output_handle(other.get());
    REQUIRE(first && second && desktop.add_output(first, "HEADLESS-1", output_bounds) &&
            desktop.add_output(second, "HEADLESS-2", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && client.layers && client.outputs[0] && client.outputs[1]);
    REQUIRE(connection.wait(client, [&] { return client.keyboard && client.pointer; }));

    constexpr auto top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    constexpr auto bottom = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    constexpr auto left = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    constexpr auto right = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;

    seat.click(190, 80);
    Layer wallpaper;
    wallpaper.create(client, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
                     top | bottom | left | right, 0, 0, -1);
    REQUIRE(map_layer(connection, client, wallpaper, 160, 90, green));
    REQUIRE(wait_pixel(connection, client, other.get(), 3, 3, green));
    seat.click(10, 80);

    Layer underlay;
    underlay.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, 0, 40, 30, 0);
    REQUIRE(map_layer(connection, client, underlay, 40, 30, blue));
    REQUIRE(wait_pixel(connection, client, primary.get(), 80, 45, blue));

    Layer panel;
    panel.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, top | left | right, 0,
                 12, 12);
    zwlr_layer_surface_v1_set_margin(panel.role, 4, 5, 0, 3);
    REQUIRE(map_layer(connection, client, panel, 152, 12, green));
    seaside_scene_target panel_hit{};
    REQUIRE(scene.window_at(4, 5, panel_hit) && !panel_hit.id && panel_hit.sx == 1 &&
            panel_hit.sy == 1 && scene.visible_output(panel_hit.surface) == first);
    REQUIRE(wait_pixel(connection, client, primary.get(), 4, 5, green));

    REQUIRE(connection.open(client) && connection.attach(client, 50, 40, true, red));
    const auto id = desktop.windows().focused_window().value_or(0);
    const WindowRect reserved{0, 16, 160, 74};
    REQUIRE(id && desktop.windows().view(id).geometry == reserved);
    REQUIRE(connection.wait(client, [&] { return client.configured.height == reserved.height; }));
    REQUIRE(connection.attach_configured(client, red));
    REQUIRE(wait_pixel(connection, client, primary.get(), 80, 45, red));
    REQUIRE(client.keyboard_surface == client.surface);

    seat.click(4, 5);
    REQUIRE(connection.roundtrip(client) && client.pointer_surface == panel.surface &&
            client.keyboard_surface == client.surface && client.button_serial);
    REQUIRE(check_popup_branch_clips(fixture, connection, client, primary.get(), &panel, 3, 4, 0));
    {
        Popup menu;
        REQUIRE(connection.open_popup(client, menu, &panel));
        seat.click(16, 17);
        REQUIRE(connection.roundtrip(client) && client.pointer_surface == menu.surface &&
                client.keyboard_surface == client.surface);
    }
    seat.click(4, 5);
    REQUIRE(connection.roundtrip(client));
    {
        // A menu has the keyboard until it closes, although its panel never does
        // and says so again just before.
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            panel.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        wl_surface_commit(panel.surface);
        Popup menu;
        REQUIRE(connection.open_popup(client, menu, &panel, client.button_serial));
        REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == menu.surface; }));
        REQUIRE(!desktop.keyboard_window());
        seat.key(KEY_A);
        REQUIRE(connection.wait(client, [&] { return client.keys == 1; }));
        {
            Popup submenu;
            REQUIRE(
                connection.open_popup(client, submenu, nullptr, client.button_serial, 0, &menu));
            REQUIRE(client.keyboard_surface == submenu.surface);
        }
        REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == menu.surface; }));
        // A click on the panel is still one of the same client.
        seat.click(100, 5);
        REQUIRE(connection.roundtrip(client) && !menu.dismissed &&
                client.keyboard_surface == menu.surface);
        // A hidden menu gives the keyboard back, even if the client keeps it.
        wl_surface_attach(menu.surface, nullptr, 0, 0);
        wl_surface_commit(menu.surface);
        REQUIRE(connection.roundtrip(client));
        REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == client.surface; }));
    }
    REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == client.surface; }));
    REQUIRE(desktop.keyboard_window() == id);
    {
        // A click on something else closes it.
        Client neighbor;
        REQUIRE(connection.connect(neighbor) && neighbor.layers && neighbor.outputs[0]);
        Layer strip;
        strip.create(neighbor, neighbor.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, bottom, 40, 10,
                     0);
        REQUIRE(map_layer(connection, neighbor, strip, 40, 10, blue));
        seat.click(4, 5);
        REQUIRE(connection.roundtrip(client));
        {
            Popup menu;
            REQUIRE(connection.open_popup(client, menu, &panel, client.button_serial));
            seat.click(80, 85);
            REQUIRE(connection.wait(client, [&] { return menu.dismissed; }));
        }
        REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == client.surface; }));
        // So does a change of focus without a click.
        seat.click(4, 5);
        REQUIRE(connection.roundtrip(client));
        Popup menu;
        REQUIRE(connection.open_popup(client, menu, &panel, client.button_serial));
        REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == menu.surface; }));
        REQUIRE(desktop.focus_window(id).has_value());
        REQUIRE(connection.wait(
            client, [&] { return menu.dismissed && client.keyboard_surface == client.surface; }));
        // A panel that goes away takes its menu with it.
        Layer brief;
        brief.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, bottom | left, 40,
                     10, 0);
        REQUIRE(map_layer(connection, client, brief, 40, 10, blue));
        Popup last;
        REQUIRE(connection.open_popup(client, last, &brief, client.button_serial));
        REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == last.surface; }));
        brief.destroy();
        REQUIRE(connection.wait(
            client, [&] { return last.dismissed && client.keyboard_surface == client.surface; }));
    }
    REQUIRE(connection.roundtrip(client));
    client.keys = 0;
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        panel.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND);
    wl_surface_commit(panel.surface);
    REQUIRE(connection.roundtrip(client));
    seat.click(4, 5);
    REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == panel.surface; }));
    seat.key(KEY_A);
    REQUIRE(connection.wait(client, [&] { return client.keys == 1; }));

    // A panel that picks the already focused window hands the keyboard back.
    REQUIRE(desktop.windows().focused_window() == id && !desktop.keyboard_window());
    REQUIRE(desktop.focus_window(id).value_or(false));
    REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == client.surface; }));
    seat.click(4, 5);
    REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == panel.surface; }));

    Popup popup;
    REQUIRE(connection.open_popup(client, popup, &panel, client.button_serial));
    REQUIRE(client.keyboard_surface == popup.surface);
    seaside_scene_target popup_hit{};
    REQUIRE(scene.window_at(16, 17, popup_hit) && popup_hit.id == 0 && popup_hit.sx == 3 &&
            popup_hit.sy == 3 && scene.visible_output(popup_hit.surface) == first);
    seat.key(KEY_F8);
    REQUIRE(connection.roundtrip(client) && seat.shortcuts == 1 && client.keys == 1 &&
            !client.configured.fullscreen && !popup.dismissed);

    const auto fullscreen = desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, id);
    REQUIRE(fullscreen && *fullscreen);
    REQUIRE(
        connection.wait(client, [&] { return popup.dismissed && client.configured.fullscreen; }));
    REQUIRE(seat.shortcuts == 1 && client.keys == 1 && client.keyboard_surface == client.surface &&
            desktop.windows().view(id).geometry == output_bounds);
    REQUIRE(!scene.visible_output(panel_hit.surface));
    REQUIRE(connection.attach_configured(client, red));
    REQUIRE(wait_pixel(connection, client, primary.get(), 4, 5, red));
    REQUIRE(wait_pixel(connection, client, other.get(), 3, 3, green));

    Layer overlay;
    overlay.create(client, client.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, top, 40, 10, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        overlay.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    REQUIRE(map_layer(connection, client, overlay, 40, 10, blue));
    REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == overlay.surface; }));
    REQUIRE(wait_pixel(connection, client, primary.get(), 80, 5, blue));

    const auto close = action(ActionKind::close_window);
    const auto implicit = desktop.dispatch(close);
    REQUIRE(!implicit && implicit.error() == seaside::DesktopActionError::no_target);
    REQUIRE(connection.roundtrip(client) && !client.close_requested);
    const auto explicit_target = desktop.dispatch(close, 0, id);
    REQUIRE(explicit_target && !*explicit_target);
    REQUIRE(connection.wait(client, [&] { return client.close_requested; }));
    REQUIRE(client.keyboard_surface == overlay.surface);
    // An exclusive layer keeps the keyboard when a window is focused by ID.
    const auto exclusive = desktop.focus_window(id);
    REQUIRE(exclusive && !*exclusive);
    REQUIRE(connection.roundtrip(client) && client.keyboard_surface == overlay.surface);

    overlay.destroy();
    REQUIRE(connection.wait(client, [&] { return client.keyboard_surface == client.surface; }));

    seat.key(KEY_F8);
    REQUIRE(connection.wait(client, [&] { return !client.configured.fullscreen; }));
    REQUIRE(seat.shortcuts == 2 && client.keys == 1 &&
            desktop.windows().view(id).geometry == reserved);
    REQUIRE(wait_pixel(connection, client, primary.get(), 4, 5, green));
    REQUIRE(client.data_devices);
    const std::unique_ptr<wl_data_device, decltype(&wl_data_device_release)> data_device{
        wl_data_device_manager_get_data_device(client.data_devices, client.seat),
        wl_data_device_release};
    client.button_serial = 0;
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.wait(client, [&] { return client.button_serial != 0; }));
    wl_data_device_start_drag(data_device.get(), nullptr, panel.surface, nullptr,
                              client.button_serial);
    const auto *server_seat = seat.input->seat();
    REQUIRE(connection.wait(client, [&] { return part3_seat_has_drag(server_seat); }));
    const auto fullscreen_during_drag =
        desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, id);
    REQUIRE(fullscreen_during_drag && *fullscreen_during_drag);
    REQUIRE(connection.wait(client, [&] { return client.configured.fullscreen; }));
    REQUIRE(!part3_seat_has_drag(server_seat));
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    seat.key(KEY_F8);
    REQUIRE(connection.wait(client, [&] { return !client.configured.fullscreen; }));

    auto config = seaside::default_config();
    config.window.gaps_outer = 4;
    config.window.gaps_inner = 0;
    config.window.border_width = 0;
    desktop.apply_config(config);
    const auto banner =
        seaside::render_config_banner("Configuration error\nInvalid value", output_bounds.width, 1);
    REQUIRE(banner);
    scene.set_config_error(
        seaside::Diagnostic{.path = {}, .field = {}, .message = "Invalid value"});
    const auto banner_height = banner->logical_height;
    const WindowRect below_banner{4, reserved.y + banner_height + 4, 152,
                                  reserved.height - banner_height - 8};
    REQUIRE(connection.wait(client,
                            [&] { return desktop.windows().view(id).geometry == below_banner; }));
    REQUIRE(wait_pixel(connection, client, primary.get(), 4, banner_height + 5, green));
    const auto &banner_pixel = banner->pixels;
    const auto banner_color =
        static_cast<std::uint32_t>(banner_pixel[0] | banner_pixel[1] << 8 | banner_pixel[2] << 16);
    REQUIRE(wait_pixel(connection, client, other.get(), 0, 0, banner_color));

    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_maximize), 0, id).value_or(false));
    REQUIRE(desktop.windows().view(id).geometry == below_banner);
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, id).value_or(false));
    REQUIRE(desktop.windows().view(id).geometry == output_bounds);
    REQUIRE(connection.wait(client, [&] { return client.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(client, red));
    REQUIRE(wait_pixel(connection, client, primary.get(), 0, 0, red));
    REQUIRE(wait_pixel(connection, client, other.get(), 0, 0, banner_color));
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, id).value_or(false));
    REQUIRE(desktop.windows().view(id).geometry == below_banner);
    REQUIRE(wait_pixel(connection, client, primary.get(), 0, 0, banner_color));
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_maximize), 0, id).value_or(false));
    scene.set_config_error(std::nullopt);
    config.window.gaps_outer = 0;
    desktop.apply_config(config);
    REQUIRE(
        connection.wait(client, [&] { return desktop.windows().view(id).geometry == reserved; }));
    REQUIRE(wait_pixel(connection, client, primary.get(), 4, 5, green));

    zwlr_layer_surface_v1_set_exclusive_zone(panel.role, 20);
    wl_surface_commit(panel.surface);
    REQUIRE(connection.wait(client, [&] { return desktop.windows().view(id).geometry.y == 24; }));
    xdg_toplevel_set_maximized(client.toplevel);
    REQUIRE(connection.wait(client, [&] { return client.configured.maximized; }));
    REQUIRE(client.configured.width == 160 && client.configured.height == 66);

    const auto old_serial = panel.serial;
    REQUIRE(part3_output_set_scale(primary.get(), 1.25F) &&
            part3_output_set_transform(primary.get(), WL_OUTPUT_TRANSFORM_90) &&
            desktop.update_output(first, {0, 0, 72, 128}));
    REQUIRE(
        connection.wait(client, [&] { return panel.serial != old_serial && panel.width == 64; }));
    REQUIRE(panel.height == 12 && desktop.windows().view(id).geometry.height == 104);
    wl_surface_attach(panel.surface, nullptr, 0, 0);
    wl_surface_commit(panel.surface);
    REQUIRE(
        connection.wait(client, [&] { return desktop.windows().view(id).geometry.height == 128; }));
    REQUIRE(!scene.visible_output(panel_hit.surface));

    desktop.remove_output(second);
    REQUIRE(connection.wait(client, [&] { return wallpaper.closed; }));
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

// Answer every outstanding configure with a buffer of the configured size.
bool settle_clients(Connection &connection, std::span<Client *const> clients) {
    for (int round = 0; round < 16; ++round) {
        REQUIRE(connection.roundtrip(*clients.front()));
        bool answered = false;
        for (auto *client : clients) {
            if (client->toplevel && client->serial != client->acked_serial) {
                answered = true;
                REQUIRE(connection.attach_configured(*client));
            }
        }
        if (!answered) {
            return true;
        }
    }
    return false;
}

// Eight tiles on two workspaces under a panel. Returns the clients and IDs in
// mapping order: four on hidden workspace 2, then four on visible workspace 1.
bool map_two_workspaces(const Fixture &fixture, Connection &connection, Client &owner,
                        std::array<Client, 8> &clients, std::vector<Client *> &settled,
                        std::array<WindowId, 8> &ids) {
    auto &desktop = fixture.desktop;
    settled.push_back(&owner);
    for (std::size_t i = 0; i < clients.size(); ++i) {
        if (i == 0 || i == 4) {
            REQUIRE(desktop.action(action(ActionKind::workspace, i == 0 ? 2 : 1)));
        }
        auto &client = clients[i];
        REQUIRE(connection.connect_sibling(client, owner) && connection.open(client));
        settled.push_back(&client);
        REQUIRE(settle_clients(connection, settled));
        ids[i] = desktop.windows().focused_window().value_or(0);
        REQUIRE(ids[i] && fixture.scene.window_surface(ids[i]));
    }
    // Let any staged opening expire before the caller counts configures.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    REQUIRE(connection.wait(owner, [&] { return std::chrono::steady_clock::now() > deadline; }));
    REQUIRE(settle_clients(connection, settled));
    const auto &windows = desktop.windows();
    for (std::size_t i = 0; i < clients.size(); ++i) {
        const auto view = windows.view(ids[i]);
        REQUIRE(view.tile_layout && view.visible == (i >= 4));
        REQUIRE(clients[i].configured.width == view.geometry.width &&
                clients[i].configured.height == view.geometry.height);
    }
    return true;
}

bool run_fullscreen_work_area(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    const auto &windows = desktop.windows();
    auto output = fixture.output();
    REQUIRE(output &&
            desktop.add_output(part3_output_handle(output.get()), "HEADLESS-1", output_bounds));
    Connection connection(fixture.display);
    Client owner;
    REQUIRE(connection.connect(owner) && owner.layers && owner.outputs[0]);
    constexpr auto edges = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                           ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    Layer panel;
    panel.create(owner, owner.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, edges, 0, 12, 12);
    REQUIRE(map_layer(connection, owner, panel, 160, 12, blue));

    std::array<Client, 8> clients;
    std::vector<Client *> settled;
    std::array<WindowId, 8> ids{};
    REQUIRE(map_two_workspaces(fixture, connection, owner, clients, settled, ids));
    const auto game = ids[7];
    auto &player = clients[7];
    std::array<WindowRect, 8> tiles;
    std::array<unsigned, 8> configures;
    for (std::size_t i = 0; i < clients.size(); ++i) {
        tiles[i] = windows.view(ids[i]).geometry;
        configures[i] = clients[i].configures;
        REQUIRE(tiles[i].y >= 12 && tiles[i].y + tiles[i].height <= output_bounds.height);
    }

    // Entering and leaving fullscreen keeps the panel's reservation, so no
    // other window, visible or hidden, is configured.
    const auto toggle = action(ActionKind::toggle_window_fullscreen);
    for (int cycle = 0; cycle < 3; ++cycle) {
        REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
        REQUIRE(connection.wait(owner, [&] { return player.configured.fullscreen; }));
        REQUIRE(player.configured.width == output_bounds.width &&
                player.configured.height == output_bounds.height);
        REQUIRE(settle_clients(connection, settled));
        REQUIRE(wait_pixel(connection, owner, output.get(), 2, 2, 0));
        REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
        REQUIRE(connection.wait(owner, [&] { return !player.configured.fullscreen; }));
        REQUIRE(player.configured.width == tiles[7].width &&
                player.configured.height == tiles[7].height);
        REQUIRE(settle_clients(connection, settled));
        REQUIRE(wait_pixel(connection, owner, output.get(), 2, 2, blue));
    }
    for (std::size_t i = 0; i + 1 < clients.size(); ++i) {
        REQUIRE(clients[i].configures == configures[i]);
        REQUIRE(windows.view(ids[i]).geometry == tiles[i]);
    }

    // A real reservation change still moves every tile, including hidden ones.
    const auto expect_top = [&](int top) {
        REQUIRE(settle_clients(connection, settled));
        // Each workspace's first tile spans the work area's full height.
        for (const std::size_t first : {0u, 4u}) {
            const auto geometry = windows.view(ids[first]).geometry;
            REQUIRE(geometry.y == top && geometry.y + geometry.height == output_bounds.height);
        }
        for (std::size_t i = 0; i < clients.size(); ++i) {
            const auto geometry = windows.view(ids[i]).geometry;
            REQUIRE(geometry.y >= top && clients[i].configured.height == geometry.height &&
                    clients[i].configured.width == geometry.width);
        }
        return true;
    };
    zwlr_layer_surface_v1_set_exclusive_zone(panel.role, 20);
    wl_surface_commit(panel.surface);
    REQUIRE(expect_top(20));
    wl_surface_attach(panel.surface, nullptr, 0, 0);
    wl_surface_commit(panel.surface);
    REQUIRE(expect_top(0));
    const auto unmapped_serial = panel.serial;
    wl_surface_commit(panel.surface);
    REQUIRE(connection.wait(owner, [&] { return panel.serial != unmapped_serial; }));
    REQUIRE(connection.attach_layer(owner, panel, blue));
    REQUIRE(expect_top(20));

    // A reservation that changes under fullscreen applies to the tiles too.
    REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return player.configured.fullscreen; }));
    REQUIRE(settle_clients(connection, settled));
    zwlr_layer_surface_v1_set_exclusive_zone(panel.role, 16);
    wl_surface_commit(panel.surface);
    REQUIRE(settle_clients(connection, settled));
    REQUIRE(player.configured.fullscreen && player.configured.height == output_bounds.height);
    REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return !player.configured.fullscreen; }));
    REQUIRE(expect_top(16));

    // A panel that unmaps, maps again and is destroyed while the game is
    // fullscreen changes the tiles' work area each time. Each tile behind the
    // game that changes size is configured once per change.
    REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return player.configured.fullscreen; }));
    REQUIRE(settle_clients(connection, settled));
    const auto change_under_fullscreen = [&](const auto &change, int top) {
        std::array<WindowRect, 8> previous;
        std::array<unsigned, 8> counts;
        for (std::size_t i = 0; i < clients.size(); ++i) {
            previous[i] = windows.view(ids[i]).geometry;
            counts[i] = clients[i].configures;
        }
        REQUIRE(change());
        REQUIRE(settle_clients(connection, settled));
        REQUIRE(player.configured.fullscreen && windows.view(game).fullscreen &&
                player.configures == counts[7]);
        REQUIRE(windows.view(ids[0]).geometry.y == top && windows.view(ids[4]).geometry.y == top);
        for (std::size_t i = 0; i + 1 < clients.size(); ++i) {
            const auto geometry = windows.view(ids[i]).geometry;
            REQUIRE(geometry.y >= top && geometry.y + geometry.height <= output_bounds.height);
            REQUIRE(clients[i].configures - counts[i] == (geometry == previous[i] ? 0u : 1u));
            REQUIRE(clients[i].configured.width == geometry.width &&
                    clients[i].configured.height == geometry.height);
        }
        return true;
    };
    REQUIRE(change_under_fullscreen(
        [&] {
            wl_surface_attach(panel.surface, nullptr, 0, 0);
            wl_surface_commit(panel.surface);
            return connection.roundtrip(owner);
        },
        0));
    REQUIRE(change_under_fullscreen(
        [&] {
            const auto serial = panel.serial;
            wl_surface_commit(panel.surface);
            return connection.wait(owner, [&] { return panel.serial != serial; }) &&
                   connection.attach_layer(owner, panel, blue);
        },
        16));
    REQUIRE(change_under_fullscreen(
        [&] {
            panel.destroy();
            return connection.roundtrip(owner);
        },
        0));
    REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return !player.configured.fullscreen; }));
    REQUIRE(expect_top(0));

    // Fullscreen hides the config-error banner but keeps its strip, so the
    // tiles keep their size and the banner returns at the same height.
    auto &scene = fixture.scene;
    const auto banner =
        seaside::render_config_banner("Configuration error\nInvalid value", output_bounds.width, 1);
    REQUIRE(banner);
    const int banner_height = banner->logical_height;
    const auto &banner_pixel = banner->pixels;
    const auto banner_color =
        static_cast<std::uint32_t>(banner_pixel[0] | banner_pixel[1] << 8 | banner_pixel[2] << 16);
    scene.set_config_error(
        seaside::Diagnostic{.path = {}, .field = {}, .message = "Invalid value"});
    REQUIRE(
        connection.wait(owner, [&] { return windows.view(ids[4]).geometry.y == banner_height; }));
    REQUIRE(expect_top(banner_height));
    REQUIRE(wait_pixel(connection, owner, output.get(), 0, 0, banner_color));
    for (std::size_t i = 0; i < clients.size(); ++i) {
        tiles[i] = windows.view(ids[i]).geometry;
        configures[i] = clients[i].configures;
    }
    REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return player.configured.fullscreen; }));
    REQUIRE(settle_clients(connection, settled));
    REQUIRE(wait_pixel(connection, owner, output.get(), 0, 0, 0));
    for (std::size_t i = 0; i + 1 < clients.size(); ++i) {
        REQUIRE(clients[i].configures == configures[i] &&
                windows.view(ids[i]).geometry == tiles[i]);
    }
    REQUIRE(desktop.dispatch(toggle, 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return !player.configured.fullscreen; }));
    REQUIRE(expect_top(banner_height));
    REQUIRE(wait_pixel(connection, owner, output.get(), 0, 0, banner_color));
    for (std::size_t i = 0; i + 1 < clients.size(); ++i) {
        REQUIRE(clients[i].configures == configures[i] &&
                windows.view(ids[i]).geometry == tiles[i]);
    }
    scene.set_config_error(std::nullopt);
    REQUIRE(connection.wait(owner, [&] { return windows.view(ids[4]).geometry.y == 0; }));
    REQUIRE(expect_top(0));
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

bool run_layer_changes_over_fullscreen(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    const auto &windows = desktop.windows();
    auto primary = fixture.output();
    auto other = fixture.output();
    REQUIRE(primary && other);
    REQUIRE(desktop.add_output(part3_output_handle(primary.get()), "HEADLESS-1", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(other.get()), "HEADLESS-2", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client owner;
    REQUIRE(connection.connect(owner) && owner.layers && owner.outputs[0] && owner.outputs[1]);
    REQUIRE(connection.wait(owner, [&] { return owner.keyboard && owner.pointer; }));
    constexpr auto top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    constexpr auto left = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    constexpr auto right = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    Layer panel;
    panel.create(owner, owner.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, top | left | right, 0, 12,
                 12);
    REQUIRE(map_layer(connection, owner, panel, 160, 12, blue));

    std::array<Client, 8> clients;
    std::vector<Client *> settled;
    std::array<WindowId, 8> ids{};
    REQUIRE(map_two_workspaces(fixture, connection, owner, clients, settled, ids));
    const auto game = ids[7];
    auto &player = clients[7];
    REQUIRE(
        desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, game).value_or(false));
    REQUIRE(connection.wait(owner, [&] { return player.configured.fullscreen; }));
    REQUIRE(settle_clients(connection, settled));
    REQUIRE(player.keyboard_surface == player.surface && player.configured.activated);

    const auto projections = std::make_shared<unsigned>(0);
    desktop.on_projection([projections] { ++*projections; });
    struct ResetProjection {
        seaside::Desktop &desktop;
        ~ResetProjection() { desktop.on_projection({}); }
    } reset{desktop};

    // A notification over the game stays hidden. Its two commits and its
    // destruction each arrange the game's output once and project nothing.
    auto before = scene.snapshot();
    for (int cycle = 0; cycle < 2; ++cycle) {
        Layer notification;
        notification.create(owner, owner.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, top | right, 40,
                            10, 0);
        REQUIRE(map_layer(connection, owner, notification, 40, 10, green));
        REQUIRE(wait_pixel(connection, owner, primary.get(), 150, 2, 0));
        notification.destroy();
        REQUIRE(connection.roundtrip(owner));
    }
    auto after = scene.snapshot();
    REQUIRE(*projections == 0 && after.window_placements == before.window_placements);
    REQUIRE(after.layer_arranges - before.layer_arranges == 6);

    // On the other output a notification is shown. That refreshes focus once
    // when it appears and once when it goes, without placing any window or
    // arranging the game's output.
    // The refresh also moves pointer focus to it under a stationary cursor.
    seat.x = 160 + 150;
    seat.y = 2;
    seat.input->refresh_pointer();
    REQUIRE(connection.roundtrip(owner) && !owner.pointer_surface);
    before = scene.snapshot();
    {
        Layer notification;
        notification.create(owner, owner.outputs[1], ZWLR_LAYER_SHELL_V1_LAYER_TOP, top | right, 40,
                            10, 0);
        REQUIRE(map_layer(connection, owner, notification, 40, 10, green));
        REQUIRE(wait_pixel(connection, owner, other.get(), 150, 2, green));
        REQUIRE(*projections == 1 && owner.pointer_surface == notification.surface);
        notification.destroy();
        REQUIRE(connection.roundtrip(owner));
    }
    after = scene.snapshot();
    REQUIRE(*projections == 2 && after.window_placements == before.window_placements);
    REQUIRE(after.layer_arranges - before.layer_arranges == 3);

    // A launcher with exclusive keyboard focus is shown over the game and
    // takes the keyboard from it, and gives it back when it closes.
    before = after;
    {
        Layer launcher;
        launcher.create(owner, owner.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, 0, 40, 20, 0);
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            launcher.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        REQUIRE(map_layer(connection, owner, launcher, 40, 20, green));
        REQUIRE(connection.wait(owner, [&] {
            return owner.keyboard_surface == launcher.surface && !player.configured.activated;
        }));
        REQUIRE(wait_pixel(connection, owner, primary.get(), 80, 45, green));
        launcher.destroy();
        REQUIRE(connection.wait(owner, [&] {
            return player.keyboard_surface == player.surface && player.configured.activated;
        }));
    }
    after = scene.snapshot();
    REQUIRE(after.window_placements == before.window_placements);

    // A hidden layer over the game that asks for exclusive keyboard focus
    // without remapping is shown and takes the keyboard. Going back to no
    // keyboard focus hides it and returns the keyboard to the game.
    {
        Layer menu;
        menu.create(owner, owner.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, 0, 40, 20, 0);
        REQUIRE(map_layer(connection, owner, menu, 40, 20, green));
        REQUIRE(wait_pixel(connection, owner, primary.get(), 80, 45, 0));
        REQUIRE(player.keyboard_surface == player.surface && player.configured.activated);
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            menu.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        wl_surface_commit(menu.surface);
        REQUIRE(connection.wait(owner, [&] {
            return owner.keyboard_surface == menu.surface && !player.configured.activated;
        }));
        REQUIRE(wait_pixel(connection, owner, primary.get(), 80, 45, green));
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            menu.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        wl_surface_commit(menu.surface);
        REQUIRE(connection.wait(owner, [&] {
            return player.keyboard_surface == player.surface && player.configured.activated;
        }));
        REQUIRE(wait_pixel(connection, owner, primary.get(), 80, 45, 0));
        menu.destroy();
        REQUIRE(connection.roundtrip(owner));
    }
    after = scene.snapshot();
    REQUIRE(after.window_placements == before.window_placements);
    REQUIRE(player.configured.fullscreen && windows.view(game).fullscreen);
    REQUIRE(settle_clients(connection, settled));
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

// Count the composed frames of one output while it lives.
struct ComposedFrames {
    ComposedFrames(seaside::Scene &watched, wlr_output *handle) : scene(watched), output(handle) {
        scene.set_frame_observer(
            [](void *data, wlr_output *output, const seaside_scene_frame_observation *frame) {
                auto &self = *static_cast<ComposedFrames *>(data);
                self.count += output == self.output && frame->presentation_mode &&
                              std::string_view(frame->event) == "commit" &&
                              std::string_view(frame->presentation_mode) == "composed";
            },
            this);
    }
    ~ComposedFrames() { scene.set_frame_observer(nullptr, nullptr); }
    ComposedFrames(const ComposedFrames &) = delete;
    ComposedFrames &operator=(const ComposedFrames &) = delete;

    seaside::Scene &scene;
    wlr_output *output;
    unsigned count = 0;
};

// A volume popup on the overlay layer above a fullscreen game, with
// render.overlays_over_fullscreen off and on, and changed while both show.
bool run_overlays_over_fullscreen(const Fixture &fixture, seaside::Config config) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    const auto &windows = desktop.windows();
    auto primary = fixture.output();
    auto other = fixture.output();
    REQUIRE(primary && other);
    auto *output = part3_output_handle(primary.get());
    REQUIRE(desktop.add_output(output, "HEADLESS-1", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(other.get()), "HEADLESS-2", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client game;
    REQUIRE(connection.connect(game) && game.constraints && game.layers && game.outputs[1]);
    REQUIRE(connection.open(game));
    REQUIRE(connection.attach(game, 70, 50, true, red));
    const auto id = desktop.keyboard_window().value_or(0);
    REQUIRE(id);
    const auto set_fullscreen = [&](bool on) {
        return desktop.set_window_fullscreen(id, on).value_or(false) &&
               connection.wait(game, [&] { return game.configured.fullscreen == on; }) &&
               connection.attach_configured(game, red);
    };
    const auto show_overlays = [&](bool shown) {
        config.render.overlays_over_fullscreen = shown;
        desktop.apply_config(config);
        return connection.roundtrip(game);
    };
    const auto presented_as = [&](std::string_view mode) {
        return connection.wait(
            game, [&] { return scene.render_status(output).presentation_mode == mode; });
    };
    // A new game frame reaches the output, and the game still has the keyboard.
    const auto game_plays = [&] {
        const auto frames = part3_output_get_pixel(primary.get()).frames;
        return connection.attach_configured(game, red) &&
               connection.wait(
                   game, [&] { return part3_output_get_pixel(primary.get()).frames > frames; }) &&
               game.keyboard_surface == game.surface && game.configured.activated &&
               game.configured.fullscreen && desktop.keyboard_window() == id &&
               desktop.fullscreen_inhibits_idle(output);
    };
    constexpr auto top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    constexpr auto left = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    constexpr auto right = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    const auto popup_at = [&](Layer &layer, unsigned screen, std::uint32_t level,
                              std::uint32_t keyboard = 0) {
        layer.create(game, game.outputs[screen], level, top | right, 40, 10, 0);
        zwlr_layer_surface_v1_set_keyboard_interactivity(layer.role, keyboard);
        return map_layer(connection, game, layer, 40, 10, green);
    };
    constexpr auto overlay_level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
    constexpr double over_x = 150, over_y = 5, beside_x = 20, beside_y = 45;

    Layer bar;
    bar.create(game, game.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, top | left | right, 0, 12, 12);
    REQUIRE(map_layer(connection, game, bar, 160, 12, blue));
    REQUIRE(set_fullscreen(true));
    part3_output_allow_scanout(primary.get());
    REQUIRE(presented_as("scanout"));
    const auto configures = game.configures;

    // Off: nothing is drawn over the game, before, during or after the popup.
    {
        const ComposedFrames composed(scene, output);
        Layer popup;
        REQUIRE(popup_at(popup, 0, overlay_level));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, red) && game_plays());
        seat.click(over_x, over_y);
        REQUIRE(connection.roundtrip(game) && game.pointer_surface == game.surface);
        popup.destroy();
        REQUIRE(game_plays() && composed.count == 0);
    }

    // On: a change of the setting shows and hides a popup that is already open.
    {
        Layer popup;
        REQUIRE(popup_at(popup, 0, overlay_level));
        REQUIRE(show_overlays(true));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, green));
        REQUIRE(presented_as("composed") && game_plays());
        // The bar stays hidden and gives its place to the popup.
        REQUIRE(wait_pixel(connection, game, primary.get(), 20, 5, red));
        REQUIRE(show_overlays(false));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, red));
        REQUIRE(presented_as("scanout") && game_plays());
        REQUIRE(show_overlays(true));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, green));

        // The popup takes the pointer only where it is, and never the keyboard.
        seat.click(over_x, over_y);
        REQUIRE(connection.roundtrip(game) && game.pointer_surface == popup.surface);
        REQUIRE(game_plays());
        seat.click(beside_x, beside_y);
        REQUIRE(connection.roundtrip(game) && game.pointer_surface == game.surface);
        const std::unique_ptr<wl_region, decltype(&wl_region_destroy)> nothing(
            wl_compositor_create_region(game.compositor), wl_region_destroy);
        wl_surface_set_input_region(popup.surface, nothing.get());
        wl_surface_commit(popup.surface);
        REQUIRE(connection.roundtrip(game));
        seat.click(over_x, over_y);
        REQUIRE(connection.roundtrip(game) && game.pointer_surface == game.surface);

        // Closing it by detaching its buffer is enough to resume scanout.
        wl_surface_attach(popup.surface, nullptr, 0, 0);
        wl_surface_commit(popup.surface);
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, red));
        REQUIRE(presented_as("scanout") && game_plays());
    }

    // Surfaces without a buffer, on other layers or on another output do not
    // disturb the game.
    {
        const ComposedFrames composed(scene, output);
        Layer unmapped, notification, remote;
        unmapped.create(game, game.outputs[0], overlay_level, top | right, 40, 10, 0);
        wl_surface_commit(unmapped.surface);
        REQUIRE(popup_at(notification, 0, ZWLR_LAYER_SHELL_V1_LAYER_TOP));
        REQUIRE(popup_at(remote, 1, overlay_level));
        REQUIRE(wait_pixel(connection, game, other.get(), 150, 5, green));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, red));
        REQUIRE(game_plays() && composed.count == 0);
    }

    // A popup that is open first stays when the game goes fullscreen, and the
    // game gets the keyboard even if the popup had it from a click.
    {
        REQUIRE(set_fullscreen(false));
        Layer menu;
        REQUIRE(popup_at(menu, 0, overlay_level,
                         ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 17, green));
        seat.click(150, 17);
        REQUIRE(connection.wait(game, [&] { return game.keyboard_surface == menu.surface; }));
        xdg_toplevel_set_fullscreen(game.toplevel, nullptr);
        REQUIRE(connection.wait(game, [&] { return game.configured.fullscreen; }));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, green) && game_plays());
        REQUIRE(presented_as("composed"));
        // A click still gives it the keyboard, and closing it returns it.
        seat.click(over_x, over_y);
        REQUIRE(connection.wait(game, [&] { return game.keyboard_surface == menu.surface; }));
        menu.destroy();
        REQUIRE(connection.wait(game, [&] { return game.keyboard_surface == game.surface; }));
        REQUIRE(presented_as("scanout") && game_plays());
    }

    // A game that holds the pointer keeps it under a popup, and gives it up to
    // a layer that takes the keyboard.
    seat.x = over_x;
    seat.y = over_y;
    seat.input->refresh_pointer();
    unsigned released = 0;
    const auto check_held_pointer = [&](auto held) {
        Layer popup;
        REQUIRE(popup_at(popup, 0, overlay_level));
        REQUIRE(wait_pixel(connection, game, primary.get(), 150, 5, green));
        const auto clicks = game.button_releases;
        seat.click(over_x, over_y);
        REQUIRE(connection.roundtrip(game) && released == 0 && held() && game_plays());
        REQUIRE(game.pointer_surface == game.surface && game.button_releases == clicks + 1);
        Layer launcher;
        REQUIRE(popup_at(launcher, 0, overlay_level,
                         ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE));
        REQUIRE(connection.wait(game, [&] { return game.keyboard_surface == launcher.surface; }));
        REQUIRE(connection.wait(game, [&] { return released == 1; }) &&
                game.pointer_surface == launcher.surface);
        return true;
    };
    {
        const std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
            zwp_pointer_constraints_v1_lock_pointer(game.constraints, game.surface, game.pointer,
                                                    nullptr,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
            zwp_locked_pointer_v1_destroy);
        const zwp_locked_pointer_v1_listener listener{
            .locked = [](void *, zwp_locked_pointer_v1 *) {},
            .unlocked = [](void *data,
                           zwp_locked_pointer_v1 *) { ++*static_cast<unsigned *>(data); }};
        zwp_locked_pointer_v1_add_listener(lock.get(), &listener, &released);
        REQUIRE(connection.roundtrip(game) && seat.locked);
        REQUIRE(check_held_pointer([&] { return seat.locked; }));
        // With nothing above the game, it gets the pointer back.
        REQUIRE(connection.wait(game, [&] { return seat.locked; }));
    }
    REQUIRE(connection.roundtrip(game) && !seat.locked);
    released = 0;
    {
        unsigned confined = 0;
        const std::unique_ptr<zwp_confined_pointer_v1, decltype(&zwp_confined_pointer_v1_destroy)>
            confinement(zwp_pointer_constraints_v1_confine_pointer(
                            game.constraints, game.surface, game.pointer, nullptr,
                            ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
                        zwp_confined_pointer_v1_destroy);
        struct Counts {
            unsigned &confined, &released;
        } counts{confined, released};
        const zwp_confined_pointer_v1_listener listener{
            .confined = [](void *data,
                           zwp_confined_pointer_v1 *) { ++static_cast<Counts *>(data)->confined; },
            .unconfined =
                [](void *data, zwp_confined_pointer_v1 *) {
                    ++static_cast<Counts *>(data)->released;
                }};
        zwp_confined_pointer_v1_add_listener(confinement.get(), &listener, &counts);
        REQUIRE(connection.wait(game, [&] { return confined == 1; }));
        REQUIRE(check_held_pointer([&] {
            // It crosses the popup and stops at the edge of the game.
            part3_input_relative(seat.devices.get(), -60, 0, -60, 0);
            const bool crossed = seat.x == over_x - 60;
            part3_input_relative(seat.devices.get(), 200, 0, 200, 0);
            return crossed && seat.x > over_x && seat.x < output_bounds.width;
        }));
    }

    REQUIRE(windows.view(id).geometry == output_bounds);
    REQUIRE(game.configured.fullscreen && game.configures > configures);

    // Outside fullscreen, a layer over a held pointer takes it.
    REQUIRE(set_fullscreen(false));
    REQUIRE(connection.roundtrip(game));
    const auto window = windows.view(id).geometry;
    seat.x = window.x + window.width / 2.0;
    seat.y = window.y + window.height / 2.0;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(game, [&] { return game.pointer_surface == game.surface; }));
    {
        const std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
            zwp_pointer_constraints_v1_lock_pointer(game.constraints, game.surface, game.pointer,
                                                    nullptr,
                                                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
            zwp_locked_pointer_v1_destroy);
        REQUIRE(connection.roundtrip(game) && seat.locked);
        Layer popup;
        const int height = static_cast<int>(seat.y) + 5; // Leaves the lower part of the window.
        popup.create(game, game.outputs[0], overlay_level, top | left, 160, height, 0);
        REQUIRE(map_layer(connection, game, popup, 160, height, green));
        REQUIRE(connection.wait(game, [&] { return game.pointer_surface == popup.surface; }));
        REQUIRE(!seat.locked);
    }
    REQUIRE(connection.roundtrip(game) && !desktop.failed() && !scene.snapshot().failed);
    return true;
}

bool run_fullscreen_aspect(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    auto output = fixture.output();
    auto *handle = part3_output_handle(output.get());
    REQUIRE(handle && desktop.add_output(handle, "HEADLESS-1", output_bounds));

    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && client.subcompositor && connection.open(client));
    REQUIRE(connection.attach(client, 60, 60, true, red));
    const auto id = desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    const auto ordinary = desktop.windows().view(id).geometry;
    REQUIRE(ordinary.width == 60 && ordinary.height == 60);

    Subsurface child;
    child.surface = wl_compositor_create_surface(client.compositor);
    child.role =
        wl_subcompositor_get_subsurface(client.subcompositor, child.surface, client.surface);
    wl_subsurface_set_desync(child.role);
    wl_subsurface_set_position(child.role, 30, 2);
    REQUIRE(connection.attach_subsurface(client, child, 8, 8, blue));
    xdg_toplevel_set_fullscreen(client.toplevel, nullptr);
    REQUIRE(connection.wait(client, [&] { return client.configured.fullscreen; }));
    REQUIRE(client.configured.width == 160 && client.configured.height == 90);
    REQUIRE(connection.attach(client, 60, 60, true, green));
    REQUIRE(desktop.windows().view(id).geometry == output_bounds);
    REQUIRE(wait_pixel(connection, client, output.get(), 34, 45, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), 35, 45, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 124, 45, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 125, 45, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), 83, 6, blue));

    seaside_scene_target target{};
    REQUIRE(!scene.window_at(34, 45, target));
    REQUIRE(scene.window_at(65, 45, target) && target.id == id &&
            target.surface == scene.window_surface(id) && target.sx == 20 && target.sy == 30);
    REQUIRE(scene.window_at(32, 45, target) && target.sx == -2 && target.sy == 30);
    const auto before_input = part3_output_get_snapshot(output.get());
    auto *input = wl_compositor_create_region(client.compositor);
    wl_region_add(input, 10, 20, 25, 25);
    wl_surface_set_input_region(client.surface, input);
    wl_region_destroy(input);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    target = {};
    REQUIRE(!scene.window_at(40, 45, target));
    REQUIRE(scene.window_at(65, 45, target) && target.sx == 20 && target.sy == 30);
    wl_surface_set_input_region(client.surface, nullptr);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    target = {};
    REQUIRE(scene.window_at(83, 6, target) && target.id == id &&
            target.surface != scene.window_surface(id) && target.sx == 2 && target.sy == 2);

    // Wait through a presentation opportunity without scheduling a pixel sample.
    const auto frames = client.frames;
    wl_callback_add_listener(wl_surface_frame(client.surface), &frame_listener, &client);
    wl_surface_commit(client.surface);
    REQUIRE(connection.wait(client, [&] { return client.frames > frames; }));
    const auto after_input = part3_output_get_snapshot(output.get());
    std::printf("projected input/callback: %u damaged commits, %u pixels\n",
                after_input.damaged_frames - before_input.damaged_frames,
                after_input.damaged_pixels - before_input.damaged_pixels);
    REQUIRE(after_input.damaged_frames == before_input.damaged_frames &&
            after_input.pixel_hash == before_input.pixel_hash);

    REQUIRE(connection.paint_patch(client, client.surface, 60, 60, green, {20, 30, 4, 4}, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 68, 48, red));
    const auto painted = part3_output_get_snapshot(output.get());
    std::printf("projected patch: %u damaged commits, %u pixels [%d,%d .. %d,%d)\n",
                painted.damaged_frames - after_input.damaged_frames,
                painted.damaged_pixels - after_input.damaged_pixels, painted.damage_left,
                painted.damage_top, painted.damage_right, painted.damage_bottom);
    REQUIRE(painted.damaged_frames == after_input.damaged_frames + 1);
    REQUIRE(painted.damage_left >= 63 && painted.damage_left <= 65 && painted.damage_top >= 43 &&
            painted.damage_top <= 45 && painted.damage_right >= 71 && painted.damage_right <= 73 &&
            painted.damage_bottom >= 51 && painted.damage_bottom <= 53);
    REQUIRE(wait_pixel(connection, client, output.get(), 72, 52, green));
    REQUIRE(matches_full_repaint(connection, client, output.get()));

    const auto before_child = part3_output_get_snapshot(output.get());
    REQUIRE(connection.paint_patch(client, child.surface, 8, 8, blue, {2, 2, 4, 4}, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 86, 9, red));
    const auto child_patch = part3_output_get_snapshot(output.get());
    std::printf("desync child patch: %u damaged commits, %u pixels [%d,%d .. %d,%d)\n",
                child_patch.damaged_frames - before_child.damaged_frames,
                child_patch.damaged_pixels - before_child.damaged_pixels, child_patch.damage_left,
                child_patch.damage_top, child_patch.damage_right, child_patch.damage_bottom);
    REQUIRE(child_patch.damaged_frames == before_child.damaged_frames + 1 &&
            child_patch.damage_left >= 81 && child_patch.damage_left <= 83 &&
            child_patch.damage_right >= 89 && child_patch.damage_right <= 91 &&
            child_patch.damage_top >= 4 && child_patch.damage_top <= 6 &&
            child_patch.damage_bottom >= 12 && child_patch.damage_bottom <= 14);
    REQUIRE(matches_full_repaint(connection, client, output.get()));

    const auto before_restack = part3_output_get_snapshot(output.get());
    wl_subsurface_place_below(child.role, client.surface);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client) &&
            wait_pixel(connection, client, output.get(), 86, 9, green));
    const auto restacked = part3_output_get_snapshot(output.get());
    REQUIRE(restacked.damaged_pixels - before_restack.damaged_pixels == 12 * 12);
    REQUIRE(matches_full_repaint(connection, client, output.get()));
    wl_subsurface_place_above(child.role, client.surface);
    wl_subsurface_set_position(child.role, 14, 2);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client) &&
            wait_pixel(connection, client, output.get(), 62, 9, red));
    wl_subsurface_set_position(child.role, 30, 2);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client) &&
            wait_pixel(connection, client, output.get(), 62, 9, green));

    Popup popup;
    REQUIRE(connection.open_popup(client, popup));
    REQUIRE(wait_pixel(connection, client, output.get(), 53, 18, 0));
    target = {};
    REQUIRE(scene.window_at(53, 18, target) && target.id == id && target.sx == 2 && target.sy == 2);
    REQUIRE(scene.window_at(47, 18, target) && target.sx == -2 && target.sy == 2);
    const auto before_popup_patch = part3_output_get_snapshot(output.get());
    REQUIRE(connection.paint_patch(client, popup.surface, 12, 8, 0, {2, 2, 4, 4}, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 55, 20, red));
    const auto popup_patch = part3_output_get_snapshot(output.get());
    REQUIRE(popup_patch.damaged_pixels - before_popup_patch.damaged_pixels <= 64);
    REQUIRE(matches_full_repaint(connection, client, output.get()));

    auto stretch = seaside::default_config();
    stretch.window.tiling = false;
    stretch.render.fullscreen_aspect = seaside::FullscreenAspect::stretch;
    desktop.apply_config(stretch);
    REQUIRE(wait_pixel(connection, client, output.get(), 1, 45, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 158, 45, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 30, 18, 0));
    REQUIRE(wait_pixel(connection, client, output.get(), 83, 11, blue));
    REQUIRE(connection.attach_subsurface(client, child, 12, 4, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 105, 6, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 105, 11, green));

    stretch.render.fullscreen_aspect = seaside::FullscreenAspect::preserve;
    desktop.apply_config(stretch);
    REQUIRE(connection.attach(client, 160, 90, false, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 1, 45, red));
    REQUIRE(wait_pixel(connection, client, output.get(), 158, 45, red));
    target = {};
    REQUIRE(scene.window_at(100, 60, target) && target.sx == 100 && target.sy == 60);

    xdg_toplevel_unset_fullscreen(client.toplevel);
    REQUIRE(connection.wait(client, [&] { return !client.configured.fullscreen; }));
    REQUIRE(desktop.windows().view(id).geometry == ordinary);
    REQUIRE(connection.attach_configured(client, green));
    REQUIRE(hit(scene, ordinary, id));
    REQUIRE(wait_pixel(connection, client, output.get(), ordinary.x + 3, ordinary.y + 3, green));
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

bool run_fitted_damage(const Fixture &fixture) {
    auto output = fixture.output();
    auto *handle = part3_output_handle(output.get());
    REQUIRE(handle && fixture.desktop.add_output(handle, "HEADLESS-1", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, 48, 32, true, green));
    const auto id = fixture.desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    seaside_scene_window_placement placement{};
    placement.geometry = {5, 5, 120, 80};
    placement.output = {0, 0, 160, 90};
    placement.clip = {10, 5, 49, 80};
    placement.visible = placement.tiled = placement.fit_resize_buffer = true;
    fixture.scene.place_window(id, placement);
    REQUIRE(wait_pixel(connection, client, output.get(), 58, 32, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 59, 32, 0));
    const auto before = part3_output_get_snapshot(output.get());

    auto *input = wl_compositor_create_region(client.compositor);
    wl_region_add(input, 20, 10, 4, 4);
    wl_surface_set_input_region(client.surface, input);
    wl_region_destroy(input);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    seaside_scene_target target{};
    REQUIRE(!fixture.scene.window_at(30, 32, target));
    REQUIRE(fixture.scene.window_at(58, 32, target) && target.id == id);
    const auto frames = client.frames;
    wl_callback_add_listener(wl_surface_frame(client.surface), &frame_listener, &client);
    wl_surface_commit(client.surface);
    REQUIRE(connection.wait(client, [&] { return client.frames > frames; }));
    REQUIRE(part3_output_get_snapshot(output.get()).damaged_frames == before.damaged_frames);

    // 49 destination pixels cover [2, 21.6) source texels. The last
    // contributing column is lost if the crop width is truncated to 19.
    REQUIRE(connection.paint_patch(client, client.surface, 48, 32, green, {21, 10, 1, 3}, red));
    REQUIRE(connection.wait(client, [&] {
        return part3_output_get_snapshot(output.get()).damaged_frames > before.damaged_frames;
    }));
    const auto patch = part3_output_get_snapshot(output.get());
    std::printf("fitted crop edge: %u damaged commits, %u pixels [%d,%d .. %d,%d)\n",
                patch.damaged_frames - before.damaged_frames,
                patch.damaged_pixels - before.damaged_pixels, patch.damage_left, patch.damage_top,
                patch.damage_right, patch.damage_bottom);
    REQUIRE(patch.damaged_frames == before.damaged_frames + 1 && patch.damage_left >= 50 &&
            patch.damage_right == 59 && patch.damage_top >= 24 && patch.damage_bottom <= 43 &&
            patch.pixel_hash != before.pixel_hash);
    REQUIRE(matches_full_repaint(connection, client, output.get()));
    placement.clip = placement.output;
    fixture.scene.place_window(id, placement);
    REQUIRE(wait_pixel(connection, client, output.get(), 102, 32, green));

    wl_surface_set_buffer_transform(client.surface, WL_OUTPUT_TRANSFORM_90);
    wl_surface_set_buffer_scale(client.surface, 2);
    REQUIRE(connection.attach(client, 64, 96, false, green));
    REQUIRE(part3_output_set_scale(output.get(), 1.25F) &&
            part3_output_set_transform(output.get(), WL_OUTPUT_TRANSFORM_90) &&
            fixture.desktop.update_output(handle, {0, 0, 72, 128}));
    placement.output = {0, 0, 72, 128};
    placement.clip = {10, 5, 49, 80};
    fixture.scene.place_window(id, placement);
    auto initial_frames = part3_output_get_snapshot(output.get()).damaged_frames;
    part3_output_damage_whole(output.get());
    REQUIRE(connection.wait(client, [&] {
        return part3_output_get_snapshot(output.get()).damaged_frames > initial_frames;
    }));
    const auto before_rotated = part3_output_get_snapshot(output.get());
    // Buffer transform 90 and scale 2 map this to the same surface-local patch.
    REQUIRE(connection.paint_patch(client, client.surface, 64, 96, green, {20, 52, 6, 2}, red));
    REQUIRE(connection.wait(client, [&] {
        return part3_output_get_snapshot(output.get()).damaged_frames >
               before_rotated.damaged_frames;
    }));
    const auto rotated = part3_output_get_snapshot(output.get());
    std::printf("rotated/scaled fitted crop: %u pixels [%d,%d .. %d,%d)\n",
                rotated.damaged_pixels - before_rotated.damaged_pixels, rotated.damage_left,
                rotated.damage_top, rotated.damage_right, rotated.damage_bottom);
    REQUIRE(rotated.pixel_hash != before_rotated.pixel_hash &&
            rotated.damaged_pixels - before_rotated.damaged_pixels < 200);
    REQUIRE(matches_full_repaint(connection, client, output.get()));
    REQUIRE(client.viewporter);
    auto *viewport = wp_viewporter_get_viewport(client.viewporter, client.surface);
    wp_viewport_set_source(viewport, wl_fixed_from_int(4), wl_fixed_from_int(4),
                           wl_fixed_from_double(0.75), wl_fixed_from_int(4));
    wp_viewport_set_destination(viewport, 48, 32);
    REQUIRE(connection.repaint_surface(client, 64, 96, blue));
    REQUIRE(wait_pixel(connection, client, output.get(), 40, 25, blue));
    const auto before_replacement = part3_output_get_snapshot(output.get());
    REQUIRE(connection.repaint_surface(client, 64, 96, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 40, 25, green));
    REQUIRE(part3_output_get_snapshot(output.get()).damaged_frames >
            before_replacement.damaged_frames);
    REQUIRE(matches_full_repaint(connection, client, output.get()));
    wp_viewport_destroy(viewport);
    return true;
}

struct Confinement {
    unsigned entered = 0;
    unsigned exited = 0;
};

template <bool watch_after_map = false> bool run_fractional_viewport(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output &&
            fixture.desktop.add_output(part3_output_handle(output.get()), "crop", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client) && client.viewporter);
    REQUIRE(connection.attach(client, 48, 32, true, green));
    const auto id = fixture.desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    auto *surface = fixture.scene.window_surface(id);
    if constexpr (watch_after_map) {
        fixture.scene.watch_surfaces(surface->compositor);
    }
    auto *viewport = wp_viewporter_get_viewport(client.viewporter, client.surface);
    wp_viewport_set_source(viewport, wl_fixed_from_double(240.25), wl_fixed_from_double(200.25),
                           wl_fixed_from_double(0.75), wl_fixed_from_int(32));
    wp_viewport_set_destination(viewport, 12, 32);
    for (int scale : {1, 2}) {
        wl_surface_set_buffer_scale(client.surface, scale);
        for (int factor : {1, 2}) {
            REQUIRE(connection.repaint_surface(client, 768, 512, green));
            seaside_scene_window_placement placement{};
            placement.geometry = {10, 10, factor * 12, factor * 32};
            placement.output = placement.clip = {0, 0, 160, 90};
            placement.visible = placement.tiled = true;
            placement.fit_resize_buffer = factor != 1;
            fixture.scene.place_window(id, placement);
            const int sample_y = 10 + 12 * factor;
            REQUIRE(wait_pixel(connection, client, output.get(), 15, sample_y, green));
            REQUIRE(matches_full_repaint(connection, client, output.get()));
            const auto before = part3_output_get_snapshot(output.get());
            // Replace a few source rows. The subpixel-wide sample affects
            // the whole width of this stripe in surface coordinates.
            const WindowRect stripe{0, 10, 12, 5};
            REQUIRE(connection.paint_patch(client, client.surface, 768, 512, green,
                                           {240 * scale - 1, 211 * scale, 4 * scale, 3 * scale},
                                           red, &stripe));
            const auto bounds = *pixman_region32_extents(&surface->buffer_damage);
            REQUIRE(bounds.x2 - bounds.x1 <= 6 && bounds.y2 - bounds.y1 <= 14);
            REQUIRE(wait_pixel(connection, client, output.get(), 15, sample_y, red));
            const auto patch = part3_output_get_snapshot(output.get());
            const auto pixels = patch.damaged_pixels - before.damaged_pixels;
            REQUIRE(pixels > 0 && pixels < 12u * factor * 32u * factor * 2 / 3);
            REQUIRE(matches_full_repaint(connection, client, output.get()));
            std::printf("subpixel stripe scale=%d %s: buffer [%d,%d .. %d,%d), output %u pixels\n",
                        scale, factor == 1 ? "native" : "projected", bounds.x1, bounds.y1,
                        bounds.x2, bounds.y2, pixels);
        }
    }
    wp_viewport_destroy(viewport);
    return true;
}

bool run_native_clipped_viewport(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output &&
            fixture.desktop.add_output(part3_output_handle(output.get()), "crop", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client) && client.viewporter);
    auto *viewport = wp_viewporter_get_viewport(client.viewporter, client.surface);
    wp_viewport_set_destination(viewport, 160, 32);
    for (const int width : {1, 3}) {
        // Either stretch the entire one-column buffer, or select its
        // equivalent integral column in a larger buffer. Only the compositor
        // clip makes the native scene source fractional: 120 / 160 = 0.75.
        if (width == 3)
            wp_viewport_set_source(viewport, wl_fixed_from_int(1), 0, wl_fixed_from_int(1),
                                   wl_fixed_from_int(32));
        REQUIRE(connection.attach(client, width, 32, width == 1, green));
        const auto id = fixture.desktop.windows().focused_window().value_or(0);
        REQUIRE(id);
        seaside_scene_window_placement placement{};
        placement.geometry = {0, 10, 160, 32};
        placement.clip = {0, 10, 120, 32};
        placement.output = {0, 0, 160, 90};
        placement.visible = placement.tiled = true;
        fixture.scene.place_window(id, placement);
        REQUIRE(wait_pixel(connection, client, output.get(), 119, 22, green));
        REQUIRE(wait_pixel(connection, client, output.get(), 120, 22, 0));
        REQUIRE(matches_full_repaint(connection, client, output.get()));
        const auto before = part3_output_get_snapshot(output.get());
        REQUIRE(connection.paint_patch(client, client.surface, width, 32, green, {0, 11, width, 3},
                                       red));
        REQUIRE(wait_pixel(connection, client, output.get(), 119, 22, red));
        const auto patch = part3_output_get_snapshot(output.get());
        const auto pixels = patch.damaged_pixels - before.damaged_pixels;
        const auto changed = patch.changed_pixels - before.changed_pixels;
        REQUIRE(changed == 120 * 3);
        REQUIRE(patch.damaged_frames == before.damaged_frames + 1 &&
                patch.pixel_hash != before.pixel_hash);
        REQUIRE(patch.damage_left == 0 && patch.damage_right == 120 && patch.damage_top >= 19 &&
                patch.damage_top <= 21 && patch.damage_bottom >= 24 && patch.damage_bottom <= 26);
        REQUIRE(pixels >= 120 * 3 && pixels <= 120 * 7);
        REQUIRE(wait_pixel(connection, client, output.get(), 0, 22, red));
        REQUIRE(wait_pixel(connection, client, output.get(), 120, 22, 0));
        REQUIRE(matches_full_repaint(connection, client, output.get()));
        std::printf(
            "native %s viewport clipped to 0.75 texel: %u changed, %u damaged [%d,%d .. %d,%d)\n",
            width == 1 ? "destination-only" : "integral-source", changed, pixels, patch.damage_left,
            patch.damage_top, patch.damage_right, patch.damage_bottom);
    }
    wp_viewport_destroy(viewport);
    return true;
}

bool run_viewport_checks(const seaside::Config &config, bool gpu, SceneSetup setup) {
    return run_fixture(config, run_fullscreen_aspect, gpu, setup) &&
           run_fixture(config, run_fitted_damage, gpu, setup) &&
           run_fixture(config, run_fractional_viewport<>, gpu, setup) &&
           run_fixture(config, run_native_clipped_viewport, gpu, setup);
}

bool run_native_crop_edges(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output &&
            fixture.desktop.add_output(part3_output_handle(output.get()), "crop", output_bounds));
    Connection connection(fixture.display);
    struct Edge {
        int width, destination, visible, column;
        unsigned max_damage;
        bool source = true;
    };
    // First damage a column just outside the crop, then the last column
    // inside a crop, also without any viewport. The final full-buffer source
    // is an uncropped control.
    for (auto [width, destination, visible, column, max_damage, source] :
         {Edge{2, 160, 80, 1, 80 * 7}, Edge{300, 0, 79, 78, 3 * 7}, Edge{300, 0, 79, 78, 3, false},
          Edge{79, 0, 79, 78, 3}}) {
        Client client;
        REQUIRE(connection.connect(client) && connection.open(client) && client.viewporter);
        auto *viewport = wp_viewporter_get_viewport(client.viewporter, client.surface);
        if (destination) {
            wp_viewport_set_destination(viewport, destination, 32);
        } else if (source) {
            wp_viewport_set_source(viewport, 0, 0, wl_fixed_from_int(width), wl_fixed_from_int(32));
        }
        REQUIRE(connection.attach(client, width, 32, true, green));
        const auto id = fixture.desktop.windows().focused_window().value_or(0);
        REQUIRE(id);
        seaside_scene_window_placement placement{};
        placement.geometry = {0, 10, destination ? destination : width, 32};
        placement.clip = {0, 10, visible, 32};
        placement.output = {0, 0, 160, 90};
        placement.visible = placement.tiled = true;
        fixture.scene.place_window(id, placement);
        REQUIRE(wait_pixel(connection, client, output.get(), visible, 22, 0));
        REQUIRE(wait_pixel(connection, client, output.get(), visible - 1, 22, green));
        REQUIRE(matches_full_repaint(connection, client, output.get()));

        const auto before = part3_output_get_snapshot(output.get());
        const auto frames = client.frames;
        wl_callback_add_listener(wl_surface_frame(client.surface), &frame_listener, &client);
        REQUIRE(connection.paint_patch(client, client.surface, width, 32, green, {column, 11, 1, 3},
                                       red));
        REQUIRE(connection.wait(client, [&] { return client.frames > frames; }));
        const auto patch = part3_output_get_snapshot(output.get());
        const auto edge = part3_output_get_pixel(output.get()).rgb;
        const bool matches = matches_full_repaint(connection, client, output.get());
        const auto full = part3_output_get_snapshot(output.get());
        const auto pixels = patch.damaged_pixels - before.damaged_pixels;
        const auto changed = patch.changed_pixels - before.changed_pixels;
        std::printf("native width=%d destination=%d visible=%d column=%d: %u changed, %u damaged "
                    "[%d,%d .. %d,%d), edge %06x; full adds %u changes, edge %06x\n",
                    width, destination, visible, column, changed, pixels, patch.damage_left,
                    patch.damage_top, patch.damage_right, patch.damage_bottom, edge,
                    full.changed_pixels - patch.changed_pixels,
                    part3_output_get_pixel(output.get()).rgb);
        REQUIRE(matches && full.changed_pixels == patch.changed_pixels);
        REQUIRE(patch.damaged_frames == before.damaged_frames + 1 && pixels <= max_damage);
        REQUIRE(patch.damage_left >= 0 && patch.damage_right == visible && patch.damage_top >= 19 &&
                patch.damage_bottom <= 26);
        if (destination) {
            REQUIRE(edge != red && edge != green && changed > 0 && changed <= 40 * 3);
        } else {
            REQUIRE(edge == red && changed == 3);
        }
        REQUIRE(wait_pixel(connection, client, output.get(), visible, 22, 0));
        wp_viewport_destroy(viewport);
    }
    return true;
}

// The software renderer rounds a crop to whole pixels, here to one past the
// buffer. The last pixel is repeated there, as OpenGL does.
bool run_rounded_crop(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output &&
            fixture.desktop.add_output(part3_output_handle(output.get()), "crop", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client) && client.viewporter);
    auto *viewport = wp_viewporter_get_viewport(client.viewporter, client.surface);
    wp_viewport_set_source(viewport, wl_fixed_from_double(10.5), 0, wl_fixed_from_double(9.5),
                           wl_fixed_from_int(32));
    wp_viewport_set_destination(viewport, 10, 32);
    REQUIRE(connection.attach(client, 20, 32, true, green));
    const auto id = fixture.desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    seaside_scene_window_placement placement{};
    placement.geometry = {0, 10, 10, 32};
    placement.output = placement.clip = {0, 0, 160, 90};
    placement.visible = true;
    fixture.scene.place_window(id, placement);
    REQUIRE(wait_pixel(connection, client, output.get(), 8, 22, green));
    REQUIRE(wait_pixel(connection, client, output.get(), 9, 22, green));
    wp_viewport_destroy(viewport);
    return true;
}

enum class SyncCase { applied, cached, live_detach };

bool run_projection_sync(const Fixture &fixture, SyncCase scenario) {
    const bool cached = scenario == SyncCase::cached;
    const bool live_detach = scenario == SyncCase::live_detach;
    // Resolve the preloaded model explicitly so optimized builds cannot fold
    // missing weak references into null constants.
    const auto projection_test_reset =
        reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "projection_test_reset"));
    const auto projection_test_consumers =
        reinterpret_cast<unsigned (*)()>(dlsym(RTLD_DEFAULT, "projection_test_consumers"));
    const auto projection_test_releases =
        reinterpret_cast<unsigned (*)()>(dlsym(RTLD_DEFAULT, "projection_test_releases"));
    const auto projection_test_complete_consumer =
        reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "projection_test_complete_consumer"));
    const auto projection_test_block_upload =
        reinterpret_cast<void (*)(bool)>(dlsym(RTLD_DEFAULT, "projection_test_block_upload"));
    const auto projection_test_submit_upload =
        reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "projection_test_submit_upload"));
    const auto projection_test_complete_upload =
        reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "projection_test_complete_upload"));
    REQUIRE(projection_test_reset && projection_test_consumers && projection_test_releases &&
            projection_test_complete_consumer && projection_test_block_upload &&
            projection_test_submit_upload && projection_test_complete_upload);
    projection_test_reset();
    fixture.renderer->features.timeline = true;
    seaside::StorageFd fd(memfd_create("model-syncobj", MFD_CLOEXEC));
    REQUIRE(fd.get() >= 0 && wlr_linux_drm_syncobj_manager_v1_create(fixture.display, 1, fd.get()));
    auto left = fixture.output();
    auto right = fixture.output(75000);
    REQUIRE(fixture.desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(
        fixture.desktop.add_output(part3_output_handle(right.get()), "right", {160, 0, 160, 90}));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && client.sync_manager && connection.open(client));
    REQUIRE(connection.attach(client, 48, 32, true, green));
    const auto id = fixture.desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    Subsurface child;
    child.surface = wl_compositor_create_surface(client.compositor);
    child.role =
        wl_subcompositor_get_subsurface(client.subcompositor, child.surface, client.surface);
    if (!cached) {
        wl_subsurface_set_desync(child.role);
    }
    REQUIRE(connection.attach_subsurface(client, child, 40, 30, red));
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    seaside_scene_window_placement placement{};
    placement.geometry = {100, 5, 120, 80};
    placement.clip = placement.output = {0, 0, 320, 90};
    placement.visible = placement.tiled = placement.fit_resize_buffer = true;
    fixture.scene.place_window(id, placement);
    REQUIRE(wait_pixel(connection, client, left.get(), 150, 25, red));
    REQUIRE(wait_pixel(connection, client, right.get(), 10, 25, red));

    auto *timeline = wp_linux_drm_syncobj_manager_v1_import_timeline(client.sync_manager, fd.get());
    auto *object = wp_linux_drm_syncobj_manager_v1_get_surface(client.sync_manager, child.surface);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(object, timeline, 0, 11);
    wp_linux_drm_syncobj_surface_v1_set_release_point(object, timeline, 0, 19);
    if (cached || live_detach)
        projection_test_block_upload(live_detach);
    REQUIRE(connection.attach_subsurface(client, child, 40, 30, blue));
    if (!live_detach) {
        wp_linux_drm_syncobj_surface_v1_destroy(object);
        object = wp_linux_drm_syncobj_manager_v1_get_surface(client.sync_manager, child.surface);
    }
    wp_linux_drm_syncobj_timeline_v1_destroy(timeline);
    REQUIRE(connection.roundtrip(client) && projection_test_releases() == 0);
    // Retire any reads before destruction. The attachment must still retain
    // its release merger even when no frame is in flight.
    while (projection_test_consumers())
        projection_test_complete_consumer();
    REQUIRE(projection_test_releases() == 0);
    const auto frames = client.frames;
    wl_callback_add_listener(wl_surface_frame(child.surface), &frame_listener, &client);
    wl_surface_commit(child.surface);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    fixture.scene.place_window(id, placement);
    if (cached) {
        projection_test_submit_upload();
        REQUIRE(connection.roundtrip(client));
    }
    if (cached || live_detach) {
        REQUIRE(wait_pixel(connection, client, left.get(), 150, 25, red));
        REQUIRE(!projection_test_consumers());
        projection_test_complete_upload();
    }
    part3_output_damage_whole(left.get());
    part3_output_damage_whole(right.get());
    REQUIRE(connection.wait(
        client, [&] { return client.frames > frames && projection_test_consumers() == 2; }));
    REQUIRE(client.frames == frames + 1 && projection_test_releases() == 0);
    REQUIRE(wait_pixel(connection, client, left.get(), 150, 25, blue));
    REQUIRE(wait_pixel(connection, client, right.get(), 10, 25, blue));
    if (!cached && !live_detach) {
        while (projection_test_consumers()) {
            projection_test_complete_consumer();
        }
        // The native node's metadata-only commit also sees the recreated,
        // empty object. Leaving projection must retain the same attachment.
        placement.geometry = {140, 5, 48, 32};
        placement.fit_resize_buffer = false;
        fixture.scene.place_window(id, placement);
        wl_surface_commit(child.surface);
        REQUIRE(connection.roundtrip(client));
        part3_output_damage_whole(left.get());
        part3_output_damage_whole(right.get());
        REQUIRE(connection.wait(client, [&] { return projection_test_consumers() == 2; }));
        REQUIRE(projection_test_releases() == 0);
    }
    if (live_detach) {
        wl_surface_attach(child.surface, nullptr, 0, 0);
        wl_surface_commit(child.surface);
    } else {
        wp_linux_drm_syncobj_surface_v1_destroy(object);
        REQUIRE(connection.attach_subsurface(client, child, 40, 30, green));
    }
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client) && projection_test_releases() == 0);
    projection_test_complete_consumer();
    REQUIRE(projection_test_releases() == 0);
    projection_test_complete_consumer();
    REQUIRE(projection_test_releases() == 1);
    if (live_detach)
        wp_linux_drm_syncobj_surface_v1_destroy(object);
    std::printf("explicit %s attachment: acquire 11, two sampling outputs, one callback, release "
                "19 after %s and both reads\n",
                cached ? "cached" : "applied",
                live_detach ? "live-controller detach" : "replacement");
    return true;
}

// Opt-in render-node test. Only the one failed fence export is interposed;
// protocol, EGL, SHM upload, scene render and timeline operations are real.
bool run_projection_drm(const Fixture &fixture) {
    const int fd = wlr_renderer_get_drm_fd(fixture.renderer);
    const auto projection_fail_next_export =
        reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "projection_fail_next_export"));
    const auto projection_failed_pass_drained =
        reinterpret_cast<bool (*)()>(dlsym(RTLD_DEFAULT, "projection_failed_pass_drained"));
    REQUIRE(projection_fail_next_export && projection_failed_pass_drained);
    REQUIRE(fd >= 0 && fixture.renderer->features.timeline);
    REQUIRE(wlr_linux_drm_syncobj_manager_v1_create(fixture.display, 1, fd));
    auto output = fixture.output();
    REQUIRE(output &&
            fixture.desktop.add_output(part3_output_handle(output.get()), "gpu", output_bounds));
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && client.sync_manager && connection.open(client));
    REQUIRE(connection.attach(client, 48, 32, true, green));
    const auto id = fixture.desktop.windows().focused_window().value_or(0);
    REQUIRE(id);
    auto *surface = fixture.scene.window_surface(id);
    seaside_scene_window_placement placement{};
    placement.geometry = {5, 5, 120, 80};
    placement.output = placement.clip = {0, 0, 160, 90};
    placement.visible = placement.tiled = placement.fit_resize_buffer = true;
    fixture.scene.place_window(id, placement);
    const auto seq = surface->current.seq;
    const std::unique_ptr<wlr_drm_syncobj_timeline, decltype(&wlr_drm_syncobj_timeline_unref)>
        timeline(wlr_drm_syncobj_timeline_create(fd), wlr_drm_syncobj_timeline_unref);
    REQUIRE(timeline);
    seaside::StorageFd exported(wlr_drm_syncobj_timeline_export(timeline.get()));
    REQUIRE(exported.get() >= 0);
    auto *points =
        wp_linux_drm_syncobj_manager_v1_import_timeline(client.sync_manager, exported.get());
    auto *object = wp_linux_drm_syncobj_manager_v1_get_surface(client.sync_manager, client.surface);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(object, points, 0, 11);
    wp_linux_drm_syncobj_surface_v1_set_release_point(object, points, 0, 19);
    REQUIRE(connection.attach(client, 48, 32, false, blue));
    REQUIRE(surface->current.seq == seq && !wl_list_empty(&surface->cached));
    bool ready;
    // Optional externally controlled sync_file: materialization must wake
    // wlroots' availability waiter, but must not unlock the SHM upload.
    if (const char *pending = std::getenv("SEASIDE_TEST_PENDING_SYNC_FILE")) {
        const char *notify = std::getenv("SEASIDE_TEST_SIGNAL_PIPE");
        REQUIRE(notify &&
                wlr_drm_syncobj_timeline_import_sync_file(timeline.get(), 11, std::stoi(pending)));
        REQUIRE(wlr_drm_syncobj_timeline_check(timeline.get(), 11,
                                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, &ready) &&
                ready);
        REQUIRE(connection.roundtrip(client) && surface->current.seq == seq);
        REQUIRE(wlr_drm_syncobj_timeline_check(timeline.get(), 11,
                                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &ready) &&
                !ready);
        std::puts("DRM: submitted unsignalled sync_file kept SHM pending after availability "
                  "notification");
        projection_fail_next_export();
        REQUIRE(write(std::stoi(notify), "s", 1) == 1);
    } else {
        projection_fail_next_export();
        REQUIRE(wlr_drm_syncobj_timeline_signal(timeline.get(), 11));
    }
    REQUIRE(connection.wait(client, [&] { return projection_failed_pass_drained(); }));
    REQUIRE(surface->current.seq != seq && seaside_wlr_attachment_sync(surface));
    REQUIRE(wlr_drm_syncobj_timeline_check(timeline.get(), 19,
                                           DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &ready) &&
            !ready);
    wl_surface_attach(client.surface, nullptr, 0, 0);
    wl_surface_commit(client.surface);
    REQUIRE(connection.roundtrip(client));
    REQUIRE(connection.wait(client, [&] {
        return wlr_drm_syncobj_timeline_check(timeline.get(), 19,
                                              DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &ready) &&
               ready;
    }));
    wp_linux_drm_syncobj_surface_v1_destroy(object);
    wp_linux_drm_syncobj_timeline_v1_destroy(points);
    std::puts("DRM: future SHM acquire stayed cached; failed GLES fence export drained on the "
              "drawing context; NULL detach released point 19 with controller live");
    return true;
}

bool map_pointer_clients(const Fixture &fixture, Connection &connection, Client &passive,
                         Client &capture, int width, int height) {
    REQUIRE(connection.connect(passive) && connection.open(passive));
    REQUIRE(connection.attach(passive, ordinary_width, ordinary_height));
    xdg_toplevel_set_fullscreen(passive.toplevel, nullptr);
    REQUIRE(connection.wait(passive, [&] { return passive.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(passive));

    fixture.desktop.button(0, BTN_LEFT, true, 0, 170, 45);
    REQUIRE(connection.connect(capture) && connection.open(capture));
    REQUIRE(connection.attach(capture, ordinary_width, ordinary_height));
    xdg_toplevel_set_fullscreen(capture.toplevel, nullptr);
    REQUIRE(connection.wait(capture, [&] { return capture.configured.fullscreen; }));
    REQUIRE(connection.attach(capture, width, height));
    REQUIRE(connection.wait(capture, [&] {
        return capture.keyboard_surface == capture.surface && capture.constraints &&
               capture.pointer;
    }));
    return true;
}

bool run_fullscreen_confinement(const Fixture &fixture, int width, int height, int content_left,
                                bool reproject = false) {
    auto &desktop = fixture.desktop;
    auto primary = fixture.output();
    auto secondary = fixture.output();
    constexpr WindowRect neighbor{160, 0, 160, 90};
    REQUIRE(primary && secondary);
    REQUIRE(desktop.add_output(part3_output_handle(primary.get()), "main", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(secondary.get()), "neighbor", neighbor));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client passive, capture;
    REQUIRE(map_pointer_clients(fixture, connection, passive, capture, width, height));
    seat.input->set_auto_center_on_lock(true);
    const int inside = content_left + 10;
    seaside_scene_target point{};
    REQUIRE(fixture.scene.window_at(inside, 45, point) && point.id == desktop.keyboard_window());

    seat.x = 155;
    seat.y = 45;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(passive, [&] { return passive.pointer_surface == passive.surface; }));
    Confinement trace;
    const std::unique_ptr<zwp_confined_pointer_v1, decltype(&zwp_confined_pointer_v1_destroy)>
        confine(zwp_pointer_constraints_v1_confine_pointer(
                    capture.constraints, capture.surface, capture.pointer, nullptr,
                    ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
                zwp_confined_pointer_v1_destroy);
    const zwp_confined_pointer_v1_listener listener{
        .confined = [](void *data,
                       zwp_confined_pointer_v1 *) { ++static_cast<Confinement *>(data)->entered; },
        .unconfined =
            [](void *data, zwp_confined_pointer_v1 *) {
                ++static_cast<Confinement *>(data)->exited;
            }};
    zwp_confined_pointer_v1_add_listener(confine.get(), &listener, &trace);
    REQUIRE(connection.roundtrip(capture) && trace.entered == 0);
    part3_input_relative(seat.devices.get(), inside - 155, 0, 9, 0);
    REQUIRE(connection.wait(capture, [&] { return trace.entered == 1; }));
    REQUIRE(capture.pointer_surface == capture.surface && seat.x == inside && seat.placements == 0);
    REQUIRE(connection.roundtrip(passive));
    const auto passive_motions = passive.pointer_motions;

    part3_input_relative(seat.devices.get(), -80, 0, -60, 0);
    REQUIRE(connection.roundtrip(capture) && connection.roundtrip(passive));
    std::fprintf(stderr, "Confinement %dx%d: x=%.3f activation=%u deactivation=%u\n", width, height,
                 seat.x, trace.entered, trace.exited);
    REQUIRE(seat.x >= content_left && seat.x < content_left + 1 && trace.exited == 0 &&
            passive.pointer_surface == nullptr && passive.pointer_motions == passive_motions);

    part3_input_absolute(seat.devices.get(), 0.1, 0.5);
    REQUIRE(connection.roundtrip(capture) && connection.roundtrip(passive));
    REQUIRE(seat.x >= content_left && seat.x < content_left + 1 && trace.exited == 0);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.roundtrip(capture) && connection.roundtrip(passive));
    REQUIRE(capture.button_serial != 0 && passive.button_serial == 0);
    if (reproject) {
        REQUIRE(part3_output_set_scale(secondary.get(), 1.25F) &&
                part3_output_set_transform(secondary.get(), WL_OUTPUT_TRANSFORM_90) &&
                desktop.update_output(part3_output_handle(secondary.get()), {160, 0, 72, 128}));
        REQUIRE(connection.roundtrip(capture));
        REQUIRE(trace.entered == 1 && trace.exited == 0);
        part3_input_relative(seat.devices.get(), -100, -100, -80, -80);
        REQUIRE(connection.roundtrip(capture) && connection.roundtrip(passive));
        REQUIRE(seat.x >= 160 && seat.x < 161 && seat.y >= 43 && seat.y < 44 && trace.exited == 0 &&
                passive.pointer_surface == nullptr);
    }
    return true;
}

struct LockEvents {
    const Client &client;
    unsigned entered = 0, exited = 0;
    bool entered_after_pointer = false;
};

struct RelativeEvents {
    unsigned count = 0;
    double dx = 0, dy = 0, raw_x = 0, raw_y = 0;
};

bool run_ordinary_focus_placement(const Fixture &fixture) {
    auto output = fixture.output();
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client first, dialog, second, third;
    REQUIRE(connection.connect(first) && connection.open(first));
    REQUIRE(connection.attach(first, 100, 60, true, red));
    const auto a = desktop.keyboard_window();
    REQUIRE(connection.connect_sibling(dialog, first) && connection.open(dialog));
    xdg_toplevel_set_parent(dialog.toplevel, first.toplevel);
    REQUIRE(connection.attach(dialog, 20, 10, true, blue));
    const auto child = desktop.keyboard_window();
    REQUIRE(a && child && a != child);
    const auto child_box = desktop.windows().view(*child).geometry;
    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(connection.attach(second, 100, 60, true, green));
    const auto b = desktop.keyboard_window();
    REQUIRE(connection.connect(third) && connection.open(third));
    REQUIRE(connection.attach(third, 100, 60, true, red));
    const auto c = desktop.keyboard_window();
    REQUIRE(b && c && b != c);

    seat.x = child_box.x + 3;
    seat.y = child_box.y + 3;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(third, [&] { return third.pointer_surface == third.surface; }));
    auto *b_tree = committed_clip(connection, second, second.surface);
    auto *c_tree = committed_clip(connection, third, third.surface);
    REQUIRE(b_tree && c_tree && b_tree != c_tree);
    auto placed = scene.snapshot().window_placements;
    {
        ClipTrace focus;
        REQUIRE(desktop.dispatch(action(ActionKind::cycle_focus_mru)).value_or(false));
        REQUIRE((focus.nodes == std::vector{b_tree, c_tree}));
    }
    REQUIRE(scene.snapshot().window_placements - placed == 2 && desktop.keyboard_window() == b);
    REQUIRE(connection.wait(second, [&] {
        return second.pointer_surface == second.surface &&
               second.keyboard_surface == second.surface;
    }));
    REQUIRE(wait_pixel(connection, second, output.get(), child_box.x + 3, child_box.y + 3, green));

    const auto parent_box = desktop.windows().view(*a).geometry;
    placed = scene.snapshot().window_placements;
    seat.click(parent_box.x + 3, parent_box.y + 3);
    REQUIRE(scene.snapshot().window_placements - placed == 4 && desktop.keyboard_window() == a);
    REQUIRE(hit(scene, child_box, *child));
    REQUIRE(wait_pixel(connection, dialog, output.get(), child_box.x + 3, child_box.y + 3, blue));
    placed = scene.snapshot().window_placements;
    REQUIRE(
        desktop.dispatch(directional_action(ActionKind::focus, Direction::right)).value_or(false));
    REQUIRE(scene.snapshot().window_placements - placed == 4 && desktop.keyboard_window() == b);
    REQUIRE(wait_pixel(connection, second, output.get(), child_box.x + 3, child_box.y + 3, green));
    return true;
}

// A plane cannot apply a surface's alpha multiplier, so a translucent
// fullscreen surface is composed over the black background, not scanned out.
bool run_fullscreen_alpha(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    auto left = fixture.output();
    REQUIRE(left);
    auto *left_output = part3_output_handle(left.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client game;
    REQUIRE(connection.connect(game) && game.alpha_modifier && connection.open(game));
    REQUIRE(connection.attach(game, 70, 50, true, red));
    const auto game_id = desktop.keyboard_window();
    REQUIRE(game_id);
    REQUIRE(
        desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, game_id).value_or(false));
    REQUIRE(connection.wait(game, [&] { return game.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(game, red));
    part3_output_allow_scanout(left.get());
    const auto presented_as = [&](std::string_view mode) {
        return connection.wait(
            game, [&] { return scene.render_status(left_output).presentation_mode == mode; });
    };
    REQUIRE(presented_as("scanout"));
    auto *alpha = wp_alpha_modifier_v1_get_surface(game.alpha_modifier, game.surface);
    REQUIRE(alpha);
    wp_alpha_modifier_surface_v1_set_multiplier(alpha, UINT32_MAX / 2);
    REQUIRE(connection.attach_configured(game, red));
    REQUIRE(presented_as("composed"));
    wp_alpha_modifier_surface_v1_set_multiplier(alpha, UINT32_MAX);
    REQUIRE(connection.attach_configured(game, red));
    REQUIRE(presented_as("scanout"));
    wp_alpha_modifier_surface_v1_destroy(alpha);
    desktop.remove_output(left_output);
    return true;
}

bool run_window_stacking(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    const auto &windows = desktop.windows();
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());

    Connection connection(fixture.display);
    Client game, overlay, dialog, remote;
    seat.click(165, 30);
    REQUIRE(connection.connect(remote) && connection.open(remote));
    REQUIRE(connection.attach(remote, 60, 40, true, blue));
    const auto remote_id = desktop.keyboard_window();
    REQUIRE(remote_id);
    const auto remote_geometry = windows.view(*remote_id).geometry;

    seat.click(5, 30);
    REQUIRE(connection.connect(game) && connection.open(game));
    REQUIRE(connection.attach(game, 70, 50, true, red));
    const auto game_id = desktop.keyboard_window();
    REQUIRE(game_id && game_id != remote_id);
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_tiling)).value_or(false));
    REQUIRE(connection.wait(game, [&] { return game.configured.tiled_edges == all_tiled_edges; }));
    REQUIRE(connection.attach_configured(game, red));

    REQUIRE(connection.connect(overlay) && connection.open(overlay));
    REQUIRE(connection.attach(overlay, 36, 30, true, green));
    const auto overlay_id = desktop.keyboard_window();
    REQUIRE(overlay_id && overlay_id != game_id);
    for (const auto direction :
         {Direction::left, Direction::left, Direction::left, Direction::up}) {
        REQUIRE(desktop.dispatch(directional_action(ActionKind::move_window, direction))
                    .value_or(false));
    }
    const auto overlap = windows.view(*overlay_id).geometry;
    const auto alt_tab = [&] {
        seat.key_state(KEY_LEFTALT, true);
        seat.key(KEY_TAB);
        seat.key_state(KEY_LEFTALT, false);
    };
    REQUIRE(hit(scene, overlap, *overlay_id));
    REQUIRE(wait_pixel(connection, overlay, left.get(), overlap.x + 3, overlap.y + 3, green));
    alt_tab();
    REQUIRE(desktop.keyboard_window() == game_id);
    REQUIRE(wait_pixel(connection, game, left.get(), overlap.x + 3, overlap.y + 3, red));
    seat.click(overlap.x + 3, overlap.y + 3);
    REQUIRE(connection.roundtrip(game) && game.button_serial && !overlay.button_serial);
    alt_tab();
    REQUIRE(desktop.keyboard_window() == overlay_id && hit(scene, overlap, *overlay_id));
    REQUIRE(wait_pixel(connection, overlay, left.get(), overlap.x + 3, overlap.y + 3, green));

    REQUIRE(game.layers && game.outputs[0]);
    Layer panel;
    constexpr auto anchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                             ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    panel.create(game, game.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP, anchors, 0, 8, 8);
    REQUIRE(map_layer(connection, game, panel, 160, 8, blue));
    REQUIRE(wait_pixel(connection, game, left.get(), 5, 5, blue));

    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_always_on_top), 0, overlay_id)
                .value_or(false));
    REQUIRE(
        desktop.dispatch(action(ActionKind::toggle_window_maximize), 0, game_id).value_or(false));
    REQUIRE(connection.wait(game, [&] { return game.configured.maximized; }));
    REQUIRE(connection.attach_configured(game, red));
    const auto over_maximized = windows.view(*overlay_id).geometry;
    REQUIRE(wait_pixel(connection, overlay, left.get(), over_maximized.x + 3, over_maximized.y + 3,
                       green));

    REQUIRE(
        desktop.dispatch(action(ActionKind::toggle_window_fullscreen), 0, game_id).value_or(false));
    REQUIRE(connection.wait(game, [&] { return game.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(game, red));
    REQUIRE(desktop.keyboard_window() == game_id && desktop.fullscreen_inhibits_idle(left_output));
    // Fullscreen hides the panel but keeps its reservation, so the floating
    // overlay stays where it was placed below the panel.
    const auto over_fullscreen = windows.view(*overlay_id).geometry;
    REQUIRE(over_fullscreen == over_maximized);
    REQUIRE(wait_pixel(connection, game, left.get(), 5, 5, red));
    REQUIRE(wait_pixel(connection, overlay, left.get(), over_fullscreen.x + 3,
                       over_fullscreen.y + 3, green));
    part3_output_allow_scanout(left.get());
    const auto presented_as = [&](std::string_view mode) {
        return connection.wait(
            game, [&] { return scene.render_status(left_output).presentation_mode == mode; });
    };
    REQUIRE(presented_as("composed"));

    // Turning the flag off by ID restores the underlying scene with the same
    // keyboard focus, and toggling it back exposes the window again.
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_always_on_top), 0, overlay_id)
                .value_or(false));
    REQUIRE(desktop.keyboard_window() == game_id);
    REQUIRE(wait_pixel(connection, game, left.get(), over_fullscreen.x + 3, over_fullscreen.y + 3,
                       red));
    REQUIRE(presented_as("scanout"));
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_always_on_top), 0, overlay_id)
                .value_or(false));
    REQUIRE(desktop.keyboard_window() == game_id);
    REQUIRE(presented_as("composed"));

    REQUIRE(connection.connect_sibling(dialog, overlay) && connection.open(dialog));
    xdg_toplevel_set_parent(dialog.toplevel, overlay.toplevel);
    REQUIRE(connection.attach(dialog, 14, 12, true, blue));
    WindowId dialog_id = 0;
    for (const auto &[id, entry] : windows.state().windows()) {
        if (windows.is_descendant(id, *overlay_id)) {
            dialog_id = id;
        }
    }
    REQUIRE(dialog_id && desktop.keyboard_window() == game_id);
    const auto dialog_geometry = windows.view(dialog_id).geometry;
    REQUIRE(hit(scene, dialog_geometry, dialog_id));
    REQUIRE(wait_pixel(connection, dialog, left.get(), dialog_geometry.x + 3, dialog_geometry.y + 3,
                       blue));

    seat.x = 5;
    seat.y = 15;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(game, [&] { return game.pointer_surface == game.surface; }));
    unsigned unlocked = 0;
    const std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
        zwp_pointer_constraints_v1_lock_pointer(game.constraints, game.surface, game.pointer,
                                                nullptr,
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
        zwp_locked_pointer_v1_destroy);
    const zwp_locked_pointer_v1_listener lock_listener{
        .locked = [](void *, zwp_locked_pointer_v1 *) {},
        .unlocked = [](void *data, zwp_locked_pointer_v1 *) { ++*static_cast<unsigned *>(data); }};
    zwp_locked_pointer_v1_add_listener(lock.get(), &lock_listener, &unlocked);
    REQUIRE(connection.roundtrip(game) && seat.locked);
    alt_tab();
    REQUIRE(desktop.keyboard_window() == overlay_id);
    REQUIRE(connection.roundtrip(game) && unlocked == 1 && !seat.locked);
    REQUIRE(desktop.fullscreen_inhibits_idle(left_output) &&
            !desktop.fullscreen_inhibits_idle(right_output));
    REQUIRE(wait_pixel(connection, game, left.get(), 5, 5, red));

    seat.click(dialog_geometry.x + 3, dialog_geometry.y + 3);
    REQUIRE(connection.roundtrip(dialog) && dialog.button_serial &&
            dialog.pointer_surface == dialog.surface);
    REQUIRE(desktop.keyboard_window() == dialog_id &&
            desktop.fullscreen_inhibits_idle(left_output));
    const auto game_keys = game.keys;
    const auto dialog_keys = dialog.keys;
    seat.key(KEY_A);
    REQUIRE(connection.roundtrip(dialog) && connection.roundtrip(game) &&
            dialog.keys == dialog_keys + 1 && game.keys == game_keys);

    seat.click(remote_geometry.x + 3, remote_geometry.y + 3);
    REQUIRE(desktop.keyboard_window() == remote_id && hit(scene, dialog_geometry, dialog_id));
    REQUIRE(desktop.fullscreen_inhibits_idle(left_output) &&
            !desktop.fullscreen_inhibits_idle(right_output));
    REQUIRE(wait_pixel(connection, remote, right.get(), remote_geometry.x - 160 + 3,
                       remote_geometry.y + 3, blue));
    dialog.destroy_window();
    REQUIRE(connection.roundtrip(overlay) && hit(scene, over_fullscreen, *overlay_id));
    seat.click(over_fullscreen.x + 3, over_fullscreen.y + 3);
    REQUIRE(desktop.keyboard_window() == overlay_id);

    // Save a lock position behind the overlay, then test same-output return
    // with a partly and wholly occluded constraint region.
    const int covered_x = over_fullscreen.x + 3;
    const int covered_y = over_fullscreen.y + 3;
    const std::unique_ptr<wl_region, decltype(&wl_region_destroy)> covered(
        wl_compositor_create_region(game.compositor), wl_region_destroy);
    wl_region_add(covered.get(), covered_x - 1, covered_y - 1, 4, 4);
    zwp_locked_pointer_v1_set_region(lock.get(), covered.get());
    wl_surface_commit(game.surface);
    REQUIRE(connection.roundtrip(game) && !seat.locked);
    seat.click(5, 15);
    REQUIRE(desktop.keyboard_window() == game_id);
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_always_on_top), 0, overlay_id)
                .value_or(false));
    seat.x = covered_x;
    seat.y = covered_y;
    seat.input->refresh_pointer();
    REQUIRE(connection.roundtrip(game) && seat.locked);

    const std::unique_ptr<wl_region, decltype(&wl_region_destroy)> partly_visible(
        wl_compositor_create_region(game.compositor), wl_region_destroy);
    wl_region_add(partly_visible.get(), covered_x - 1, covered_y - 1, 4, 4);
    wl_region_add(partly_visible.get(), 4, 14, 4, 4);
    zwp_locked_pointer_v1_set_region(lock.get(), partly_visible.get());
    wl_surface_commit(game.surface);
    REQUIRE(connection.roundtrip(game) && seat.locked);
    REQUIRE(desktop.dispatch(action(ActionKind::toggle_window_always_on_top), 0, overlay_id)
                .value_or(false));
    REQUIRE(connection.roundtrip(game) && !seat.locked);
    seat.click(covered_x, covered_y);
    REQUIRE(desktop.keyboard_window() == overlay_id);
    const auto before_return = seat.placements;
    seat.key_state(KEY_LEFTALT, true);
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == game_id && !seat.locked && seat.x == covered_x);
    seat.key_state(KEY_LEFTALT, false);
    REQUIRE(connection.roundtrip(game) && seat.locked && seat.placements == before_return + 1 &&
            seat.x >= 4 && seat.x < 8 && seat.y >= 14 && seat.y < 18);

    zwp_locked_pointer_v1_set_region(lock.get(), covered.get());
    wl_surface_commit(game.surface);
    REQUIRE(connection.roundtrip(game) && !seat.locked);
    seat.click(covered_x, covered_y);
    REQUIRE(desktop.keyboard_window() == overlay_id);
    alt_tab();
    REQUIRE(desktop.keyboard_window() == game_id && !seat.locked && seat.x == covered_x &&
            seat.placements == before_return + 1);
    wl_surface_attach(overlay.surface, nullptr, 0, 0);
    wl_surface_commit(overlay.surface);
    REQUIRE(connection.roundtrip(overlay));
    REQUIRE(desktop.keyboard_window() == game_id && desktop.fullscreen_inhibits_idle(left_output));
    REQUIRE(connection.roundtrip(game) && seat.locked);
    REQUIRE(wait_pixel(connection, game, left.get(), over_fullscreen.x + 3, over_fullscreen.y + 3,
                       red));
    REQUIRE(presented_as("scanout"));
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

bool map_overlay_on_scanout_retry(const Fixture &fixture, Connection &connection, Client &game,
                                  Layer &overlay, wlr_output *portrait) {
    zwlr_layer_surface_v1_add_listener(overlay.role, &layer_listener, &overlay);
    wl_surface_commit(overlay.surface);
    REQUIRE(connection.wait(game, [&] { return overlay.serial != 0; }));
    // The mapping commit queues layer arrangement at idle. Interleave a
    // rejected scanout before that arrangement; its retry runs just after it.
    // Frames repaint at idle, so emit this one before the mapping commit is
    // handled, as when a page flip precedes the client in one epoll batch.
    struct MapFault {
        uint32_t game_id, overlay_id;
        wlr_output *output;
        bool fired = false, rejected = false, normal_sent = false;
        bool retried = false, normal_at_retry = false;
    } fault{wl_proxy_get_id(reinterpret_cast<wl_proxy *>(game.surface)),
            wl_proxy_get_id(reinterpret_cast<wl_proxy *>(overlay.surface)), portrait};
    auto reject_before_map = [](void *data, wl_protocol_logger_type direction,
                                const wl_protocol_logger_message *message) {
        auto &fault = *static_cast<MapFault *>(data);
        if (!fault.fired && direction == WL_PROTOCOL_LOGGER_REQUEST &&
            std::strcmp(message->message->name, "commit") == 0 &&
            std::strcmp(wl_resource_get_class(message->resource), "wl_surface") == 0 &&
            wl_resource_get_id(message->resource) == fault.overlay_id) {
            fault.fired = true;
            part8_reject_frame_now(fault.output);
        }
        if (fault.rejected && direction == WL_PROTOCOL_LOGGER_EVENT &&
            wl_resource_get_id(message->resource) == fault.game_id &&
            std::strcmp(message->message->name, "preferred_buffer_transform") == 0) {
            fault.normal_sent = message->arguments[0].u == WL_OUTPUT_TRANSFORM_NORMAL;
        }
    };
    const std::unique_ptr<wl_protocol_logger, decltype(&wl_protocol_logger_destroy)> logger(
        wl_display_add_protocol_logger(fixture.display, reject_before_map, &fault),
        wl_protocol_logger_destroy);
    fixture.scene.set_frame_observer(
        [](void *data, wlr_output *output, const seaside_scene_frame_observation *frame) {
            auto &fault = *static_cast<MapFault *>(data);
            if (output != fault.output || !fault.fired || fault.retried ||
                std::string_view(frame->event) != "commit" || !frame->presentation_mode) {
                return;
            }
            if (!frame->succeeded) {
                fault.rejected = std::string_view(frame->presentation_mode) == "scanout";
            } else if (fault.rejected) {
                fault.retried = true;
                fault.normal_at_retry =
                    fault.normal_sent && std::string_view(frame->presentation_mode) == "composed";
            }
        },
        &fault);
    const bool retried = logger && connection.attach_layer(game, overlay, 0xffffff) &&
                         connection.wait(game, [&] { return fault.retried; });
    fixture.scene.set_frame_observer(nullptr, nullptr);
    REQUIRE(retried && fault.normal_at_retry);
    return true;
}

bool check_serial_screencopy(seaside::Scene &scene, Connection &connection, Client &game,
                             part3_output *output) {
    REQUIRE(game.screencopy && pump_frames(connection, game));
    const seaside::StorageFd fd(memfd_create("screencopy-pixel", MFD_CLOEXEC));
    REQUIRE(fd.get() >= 0 && ftruncate(fd.get(), 4) == 0);
    auto *pool = wl_shm_create_pool(game.shm, fd.get(), 4);
    const std::unique_ptr<wl_buffer, decltype(&wl_buffer_destroy)> pixel(
        wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_XRGB8888), wl_buffer_destroy);
    wl_shm_pool_destroy(pool);
    struct Copy {
        wl_buffer *pixel;
        bool ready = false, failed = false;
    };
    static const zwlr_screencopy_frame_v1_listener listener{
        .buffer =
            [](void *data, auto *frame, uint32_t format, uint32_t width, uint32_t height,
               uint32_t stride) {
                auto &copy = *static_cast<Copy *>(data);
                if (format == WL_SHM_FORMAT_XRGB8888 && width == 1 && height == 1 && stride == 4) {
                    zwlr_screencopy_frame_v1_copy(frame, copy.pixel);
                } else {
                    copy.failed = true;
                }
            },
        .flags = [](void *, auto *, uint32_t) {},
        .ready = [](void *data, auto *, uint32_t, uint32_t,
                    uint32_t) { static_cast<Copy *>(data)->ready = true; },
        .failed = [](void *data, auto *) { static_cast<Copy *>(data)->failed = true; },
        .damage = nullptr,
        .linux_dmabuf = nullptr,
        .buffer_done = nullptr,
    };
    const auto hints = game.transform_hints.size();
    auto commits = part3_output_get_pixel(output).frames;
    for (int i = 0; i < 8; ++i) {
        Copy copy{pixel.get()};
        const std::unique_ptr<zwlr_screencopy_frame_v1, decltype(&zwlr_screencopy_frame_v1_destroy)>
            frame(zwlr_screencopy_manager_v1_capture_output_region(game.screencopy, 0,
                                                                   game.outputs[0], 0, 0, 1, 1),
                  zwlr_screencopy_frame_v1_destroy);
        zwlr_screencopy_frame_v1_add_listener(frame.get(), &listener, &copy);
        REQUIRE(connection.wait(game, [&] { return copy.ready || copy.failed; }) && copy.ready);
        // Let several vblanks pass after ready before the next serial request.
        REQUIRE(pump_frames(connection, game));
        ++commits;
        REQUIRE(part3_output_get_pixel(output).frames == commits);
        if (i == 1) {
            // A genuine redraw between copies must still compose.
            scene.schedule_frame(part3_output_handle(output));
            REQUIRE(pump_frames(connection, game));
            ++commits;
            REQUIRE(part3_output_get_pixel(output).frames == commits);
            REQUIRE(std::string_view(
                        scene.render_status(part3_output_handle(output)).presentation_mode) ==
                    "composed");
        }
        REQUIRE(game.transform_hints.size() == hints + 1 &&
                game.transform_hints.back() == WL_OUTPUT_TRANSFORM_NORMAL);
    }
    // The manager stays bound. Silence after the final ready is the only
    // stop signal; the static game submits no more damage.
    REQUIRE(connection.wait(game,
                            [&] { return game.transform_hints.back() == WL_OUTPUT_TRANSFORM_90; }));
    REQUIRE(pump_frames(connection, game));
    REQUIRE(game.transform_hints.size() == hints + 2 &&
            part3_output_get_pixel(output).frames == commits + 1);
    return true;
}

bool run_scanout_transform(const Fixture &fixture, unsigned version) {
    auto left = fixture.output(), right = fixture.output();
    REQUIRE(left && right);
    auto *portrait = part3_output_handle(left.get());
    auto *landscape = part3_output_handle(right.get());
    auto &desktop = fixture.desktop;
    const WindowRect rotated_bounds{0, 0, 90, 160};
    REQUIRE(part3_output_set_transform(left.get(), WL_OUTPUT_TRANSFORM_90));
    REQUIRE(desktop.add_output(portrait, "portrait", rotated_bounds));
    REQUIRE(desktop.add_output(landscape, "landscape", {90, 0, 160, 90}));
    part3_output_allow_scanout(left.get());
    part3_output_allow_scanout(right.get());
    auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && capture->add_output(portrait, 0, 0));
    Connection connection(fixture.display);
    Client game;
    game.compositor_version = version;
    REQUIRE(connection.connect(game) && connection.open(game));
    REQUIRE(wl_surface_get_version(game.surface) == version);
    REQUIRE(connection.attach(game, ordinary_width, ordinary_height));
    xdg_toplevel_set_maximized(game.toplevel);
    REQUIRE(connection.wait(game, [&] { return game.configured.maximized; }));
    const auto presented = [&](wlr_output *output, std::string_view path) {
        return connection.wait(
            game, [&] { return fixture.scene.render_status(output).presentation_mode == path; });
    };
    const auto hint = [&](wl_output_transform transform) {
        return connection.wait(game, [&] {
            return !game.transform_hints.empty() && game.transform_hints.back() == transform;
        });
    };
    if (version >= WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION) {
        REQUIRE(connection.paint_corners(game, false) && hint(WL_OUTPUT_TRANSFORM_90));
        REQUIRE(connection.paint_corners(game, true) && presented(portrait, "scanout"));
    }
    const auto maximized_hints = game.transform_hints;
    xdg_toplevel_set_fullscreen(game.toplevel, nullptr);
    REQUIRE(connection.wait(game, [&] {
        return game.configured.fullscreen && game.configured.width == 90 &&
               game.configured.height == 160;
    }));
    // The first creation of the fullscreen backdrop must not generate even
    // a transient NORMAL on the wire while the maximized buffer is visible.
    REQUIRE(game.transform_hints == maximized_hints);
    REQUIRE(connection.paint_corners(game, false));
    REQUIRE(game.transform_hints == maximized_hints);
    REQUIRE(presented(portrait, "composed"));
    REQUIRE(wait_pixel(connection, game, left.get(), 2, 3, green));
    REQUIRE(wait_pixel(connection, game, left.get(), 157, 86, blue));
    if (version < WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION) {
        REQUIRE(game.transform_hints.empty());
        return true;
    }
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_90));
    // Stay composed across the wlroots feedback debounce while ignoring the
    // hint, then honor exactly the event the client received.
    const auto initial_hints = game.transform_hints.size();
    for (int i = 0; i < 35; ++i) {
        REQUIRE(connection.paint_corners(game, false));
    }
    REQUIRE(game.transform_hints.size() == initial_hints && presented(portrait, "composed"));
    // Exit to an equally large maximized placement on both sides of the
    // format-feedback debounce. A client must never see an intervening NORMAL.
    for (int frames : {1, 35}) {
        for (int i = 0; i < frames; ++i) {
            REQUIRE(connection.paint_corners(game, true));
        }
        xdg_toplevel_unset_fullscreen(game.toplevel);
        REQUIRE(connection.wait(game, [&] {
            return !game.configured.fullscreen && game.configured.maximized &&
                   game.configured.width == rotated_bounds.width &&
                   game.configured.height == rotated_bounds.height;
        }));
        REQUIRE(connection.paint_corners(game, true) && presented(portrait, "scanout"));
        REQUIRE(game.transform_hints.size() == initial_hints);
        xdg_toplevel_set_fullscreen(game.toplevel, nullptr);
        REQUIRE(connection.wait(game, [&] { return game.configured.fullscreen; }));
    }
    REQUIRE(game.transform_hints.size() == initial_hints && presented(portrait, "scanout"));
    REQUIRE(wait_pixel(connection, game, left.get(), 2, 3, green));
    REQUIRE(wait_pixel(connection, game, left.get(), 157, 86, blue));
    part8_reject_next_frame(portrait);
    REQUIRE(connection.wait(game, [&] {
        const auto status = fixture.scene.render_status(portrait);
        return status.fallback_reason &&
               std::string_view(status.fallback_reason) == "scanout commit rejected";
    }));
    REQUIRE(game.transform_hints.size() == initial_hints);
    REQUIRE(connection.paint_corners(game, true) && presented(portrait, "scanout"));

    // Ending the last of two real capture sessions must renegotiate even
    // when the game stops drawing. Count actual output buffer commits.
    REQUIRE(game.capture_sources && game.capture_sessions);
    auto *source = ext_output_image_capture_source_manager_v1_create_source(game.capture_sources,
                                                                            game.outputs[0]);
    auto *first =
        ext_image_copy_capture_manager_v1_create_session(game.capture_sessions, source, 0);
    auto *last = ext_image_copy_capture_manager_v1_create_session(game.capture_sessions, source, 0);
    ext_image_capture_source_v1_destroy(source);
    REQUIRE(connection.paint_corners(game, true) && hint(WL_OUTPUT_TRANSFORM_NORMAL));
    REQUIRE(presented(portrait, "composed") && pump_frames(connection, game));
    const auto idle_frames = part3_output_get_pixel(left.get()).frames;
    ext_image_copy_capture_session_v1_destroy(first);
    REQUIRE(connection.roundtrip(game) && pump_frames(connection, game));
    REQUIRE(part3_output_get_pixel(left.get()).frames == idle_frames);
    ext_image_copy_capture_session_v1_destroy(last);
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_90) && presented(portrait, "scanout"));
    REQUIRE(pump_frames(connection, game));
    REQUIRE(part3_output_get_pixel(left.get()).frames == idle_frames + 1);
    REQUIRE(check_serial_screencopy(fixture.scene, connection, game, left.get()) &&
            presented(portrait, "scanout"));

    // Same output, same logical size, different buffer orientation.
    REQUIRE(part3_output_set_transform(left.get(), WL_OUTPUT_TRANSFORM_270));
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_270));
    const auto rotated_hints = game.transform_hints.size();
    for (int i = 0; i < 35; ++i) {
        REQUIRE(connection.paint_corners(game, false));
    }
    REQUIRE(game.transform_hints.size() == rotated_hints && presented(portrait, "composed"));
    REQUIRE(connection.paint_corners(game, true) && presented(portrait, "scanout"));
    REQUIRE(wait_pixel(connection, game, left.get(), 2, 3, blue));
    REQUIRE(wait_pixel(connection, game, left.get(), 157, 86, green));
    Layer overlay;
    overlay.create(game, game.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, 12, 12, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        overlay.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    REQUIRE(map_overlay_on_scanout_retry(fixture, connection, game, overlay, portrait));
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_NORMAL) && presented(portrait, "composed"));
    REQUIRE(connection.paint_corners(game, true));
    REQUIRE(wait_pixel(connection, game, left.get(), 157, 3, 0xffffff));
    overlay.destroy();
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_270));
    REQUIRE(connection.paint_corners(game, true) && presented(portrait, "scanout"));
    REQUIRE(wait_pixel(connection, game, left.get(), 157, 3, red));

    // Give an opaque subsurface the entire output. The hint belongs to
    // the scene buffer that can scan out, even when the XDG root is hidden.
    {
        std::vector<wl_output_transform> child_hints;
        Subsurface child;
        child.surface = wl_compositor_create_surface(game.compositor);
        watch_transforms(child.surface, child_hints);
        child.role =
            wl_subcompositor_get_subsurface(game.subcompositor, child.surface, game.surface);
        wl_subsurface_set_desync(child.role);
        REQUIRE(connection.attach_subsurface(game, child, 90, 160, green));
        wl_surface_commit(game.surface);
        REQUIRE(connection.wait(game, [&] {
            return !child_hints.empty() && child_hints.back() == WL_OUTPUT_TRANSFORM_270;
        }));
        REQUIRE(hint(WL_OUTPUT_TRANSFORM_NORMAL));
        wl_surface_set_buffer_transform(child.surface, child_hints.back());
        REQUIRE(connection.attach_subsurface(game, child, 160, 90, green));
        REQUIRE(presented(portrait, "scanout"));
        REQUIRE(wait_pixel(connection, game, left.get(), 2, 3, green));
    }
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_270));

    REQUIRE(desktop.action(workspace_on(ActionKind::move_to_workspace, 1, "landscape")));
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_NORMAL));
    REQUIRE(connection.wait(game, [&] {
        return game.configured.fullscreen && game.configured.width == 160 &&
               game.configured.height == 90;
    }));
    REQUIRE(connection.paint_corners(game, true) && presented(landscape, "scanout"));
    REQUIRE(wait_pixel(connection, game, right.get(), 2, 3, red));
    REQUIRE(wait_pixel(connection, game, right.get(), 157, 86, 0xffffff));
    REQUIRE(desktop.action(workspace_on(ActionKind::move_to_workspace, 1, "portrait")));
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_270));
    fixture.scene.set_render_policy(false, SEASIDE_TEARING_OFF, false, 4500);
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_NORMAL));
    fixture.scene.set_render_policy(true, SEASIDE_TEARING_OFF, false, 4500);
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_270));
    xdg_toplevel_unset_fullscreen(game.toplevel);
    xdg_toplevel_unset_maximized(game.toplevel);
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_NORMAL));
    xdg_toplevel_set_fullscreen(game.toplevel, nullptr);
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_270));
    desktop.remove_output(portrait);
    REQUIRE(hint(WL_OUTPUT_TRANSFORM_NORMAL));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

std::optional<seaside::Resolution> read_solid_png(const std::filesystem::path &file,
                                                  std::uint32_t rgb) {
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    const std::unique_ptr<png_image, decltype(&png_image_free)> cleanup(&image, png_image_free);
    if (!png_image_begin_read_from_file(&image, file.c_str())) {
        return {};
    }
    image.format = PNG_FORMAT_RGB;
    std::vector<std::uint8_t> pixels(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr)) {
        return {};
    }
    for (std::size_t i = 0; i < pixels.size(); i += 3) {
        const auto color =
            (std::uint32_t{pixels[i]} << 16) | (std::uint32_t{pixels[i + 1]} << 8) | pixels[i + 2];
        if (color != rgb) {
            return {};
        }
    }
    return seaside::Resolution{static_cast<int>(image.width), static_cast<int>(image.height)};
}

// Run the installed screenshot script with the real seasidectl and grim against
// two monitors that differ in size, scale, rotation and colour.
bool run_monitor_screenshot(const Fixture &fixture, const std::filesystem::path &script,
                            const std::filesystem::path &seasidectl) try {
    auto &desktop = fixture.desktop;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    REQUIRE(part3_output_set_mode(right.get(), 200, 120) &&
            part3_output_set_transform(right.get(), WL_OUTPUT_TRANSFORM_90) &&
            part3_output_set_scale(right.get(), 2));
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 60, 100}));
    auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && capture->add_output(left_output, 0, 0) &&
            capture->add_output(right_output, 160, 0));

    const seaside::test::Directory home;
    const auto socket = home.path() / "wayland";
    REQUIRE(wl_display_add_socket(fixture.display, socket.c_str()) == 0);
    const auto bin = home.path() / "bin";
    REQUIRE(std::filesystem::create_directory(bin));
    // The clipboard needs a session of its own; record what the script offers it.
    REQUIRE(std::ofstream(bin / "wl-copy") << "#!/bin/sh\ncat > \"$HOME/clipboard\"\n");
    std::filesystem::permissions(bin / "wl-copy", std::filesystem::perms::owner_all);
    const char *path = std::getenv("PATH");
    REQUIRE(path && setenv("XDG_RUNTIME_DIR", home.path().c_str(), 1) == 0 &&
            setenv("HOME", home.path().c_str(), 1) == 0 &&
            setenv("WAYLAND_DISPLAY", socket.c_str(), 1) == 0 &&
            setenv("PATH",
                   (bin.string() + ":" +
                    std::filesystem::absolute(seasidectl).parent_path().string() + ":" + path)
                       .c_str(),
                   1) == 0);

    std::optional<std::string> reported;
    const auto connector = [&](wlr_output *output) {
        return seaside::IpcJson{
            {"connector", output->name},
            {"focused", !reported && desktop.focused_output_handle() == output}};
    };
    auto ipc = seaside::IpcServer::create(
        wl_display_get_event_loop(fixture.display), "wayland-0",
        [&](std::string_view method, const seaside::IpcJson &) -> seaside::IpcResult {
            if (method != "query.outputs") {
                return std::unexpected(seaside::IpcError{"unknown_method", "Unexpected query"});
            }
            auto rows = seaside::IpcJson::array({connector(left_output), connector(right_output)});
            if (reported && !reported->empty()) {
                rows.push_back({{"connector", *reported}, {"focused", true}});
            }
            return seaside::IpcJson{{"outputs", std::move(rows)}};
        },
        [] {});
    REQUIRE(ipc && setenv("SEASIDE_SOCKET", (*ipc)->path().c_str(), 1) == 0);

    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && client.layers && client.outputs[0] && client.outputs[1]);
    constexpr auto all_edges =
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    Layer wallpapers[2];
    seat.click(10, 80);
    wallpapers[0].create(client, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, all_edges, 0, 0,
                         -1);
    REQUIRE(map_layer(connection, client, wallpapers[0], 160, 90, red));
    seat.click(170, 50);
    wallpapers[1].create(client, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, all_edges, 0, 0,
                         -1);
    REQUIRE(map_layer(connection, client, wallpapers[1], 60, 100, blue));
    REQUIRE(wait_pixel(connection, client, left.get(), 80, 45, red));

    const auto directory = home.path() / "Pictures/Screenshots";
    const auto files = [&] {
        std::vector<std::filesystem::path> found;
        if (std::filesystem::exists(directory)) {
            for (const auto &entry : std::filesystem::directory_iterator(directory)) {
                found.push_back(entry.path());
            }
        }
        return found;
    };
    // Returns the script's exit status, or -1 if it did not finish.
    const auto run = [&](const char *mode) {
        const pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/sh", "sh", script.c_str(), mode, nullptr);
            _exit(127);
        }
        int status = 0;
        bool finished = false;
        if (pid > 0 && !connection.wait(client, [&] {
                return finished = finished || waitpid(pid, &status, WNOHANG) == pid;
            })) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
        return finished && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    };
    // Takes the only picture in the directory, checks the clipboard and clears it.
    const auto shoot = [&](const char *mode,
                           const auto &read) -> std::optional<seaside::Resolution> {
        if (run(mode) != 0) {
            return {};
        }
        const auto pictures = files();
        if (pictures.size() != 1) {
            return {};
        }
        const auto contents = [](const std::filesystem::path &file) {
            std::ifstream stream(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(stream), {});
        };
        const auto size = read(pictures.front());
        const bool copied = contents(pictures.front()) == contents(home.path() / "clipboard");
        std::filesystem::remove(pictures.front());
        return copied ? size : std::nullopt;
    };
    const auto shows = [&](std::uint32_t rgb, seaside::Resolution size) {
        return shoot("screen", [rgb](const std::filesystem::path &file) {
                   return read_solid_png(file, rgb);
               }) == size;
    };
    constexpr seaside::Resolution left_size{160, 90}, right_size{120, 200};

    REQUIRE(shows(blue, right_size));
    seat.click(10, 80);
    REQUIRE(shows(red, left_size));
    // Crossing to the other monitor moves neither the keyboard nor the target.
    REQUIRE(seat.place_pointer(170, 50));
    REQUIRE(shows(red, left_size));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "right"), 0));
    REQUIRE(desktop.focused_output_handle() == right_output && shows(blue, right_size));

    // Both monitors are drawn at the larger of their two scales.
    REQUIRE(
        shoot("all", [](const std::filesystem::path &file) -> std::optional<seaside::Resolution> {
            png_image image{};
            image.version = PNG_IMAGE_VERSION;
            if (!png_image_begin_read_from_file(&image, file.c_str())) {
                return {};
            }
            png_image_free(&image);
            return seaside::Resolution{static_cast<int>(image.width),
                                       static_cast<int>(image.height)};
        }) == (seaside::Resolution{440, 200}));

    // No focused monitor, then one grim cannot see. Neither leaves a file behind.
    for (const auto *name : {"", "HEADLESS-9"}) {
        reported = name;
        REQUIRE(run("screen") > 0 && files().empty());
    }
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
} catch (const std::exception &error) {
    std::fprintf(stderr, "Monitor screenshot fixture: %s\n", error.what());
    return false;
}

// Every global on the isolated-workspace allow-list is one Seaside creates.
// A client that waits for a frame callback before each frame has to read the
// focus loss after a workspace switch, and must then stop drawing.
bool run_parting_frames(const Fixture &fixture) {
    using namespace std::chrono_literals;
    auto output = fixture.output();
    REQUIRE(output);
    auto &desktop = fixture.desktop;
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "output", output_bounds));
    Connection connection(fixture.display);
    Client game;
    REQUIRE(connection.connect(game) && connection.open(game));
    REQUIRE(connection.attach(game, ordinary_width, ordinary_height, true, green));
    REQUIRE(connection.wait(game, [&] { return game.configured.activated; }));

    unsigned drawn = game.frames;
    const auto draw = [&] {
        wl_callback_add_listener(wl_surface_frame(game.surface), &frame_listener, &game);
        wl_surface_commit(game.surface);
    };
    // Draw a frame for each callback until the deadline.
    const auto play = [&](std::chrono::milliseconds time) {
        const auto deadline = std::chrono::steady_clock::now() + time;
        while (std::chrono::steady_clock::now() < deadline) {
            if (!connection.pump(game)) {
                return false;
            }
            if (game.frames != drawn) {
                drawn = game.frames;
                draw();
            }
        }
        return true;
    };
    draw();
    REQUIRE(play(100ms) && game.frames > 2);

    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    const auto hidden = game.frames;
    REQUIRE(play(200ms) && !game.configured.activated);
    const auto parting = game.frames - hidden;
    REQUIRE(parting >= 2 && parting <= 5);
    REQUIRE(play(200ms) && game.frames - hidden == parting);

    // Coming back before they are all sent leaves only the output's callbacks.
    REQUIRE(desktop.action(action(ActionKind::workspace, 1)));
    REQUIRE(play(100ms) && game.configured.activated && game.frames - hidden > parting + 2);
    const auto shown = game.frames;
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(desktop.action(action(ActionKind::workspace, 1)));
    REQUIRE(play(200ms) && game.frames > shown && game.frames - shown <= 14);

    // The timer may outlive the window it was started for.
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    game.destroy_window();
    return connection.roundtrip(game) && play(50ms);
}

// The X11 bridge learns which of its windows are hidden. Native apps do not.
// Hiding a floating window must not undo a size that the client chose itself.
bool run_suspended_size(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    auto &desktop = fixture.desktop;
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "output", output_bounds));
    desktop.scene().set_xwayland([](void *, pid_t pid) { return pid == getpid(); }, nullptr);
    Connection connection(fixture.display);
    Client game;
    REQUIRE(connection.connect(game) && connection.open(game));
    REQUIRE(connection.attach(game, ordinary_width, ordinary_height, true, green));
    REQUIRE(connection.wait(game, [&] { return game.configured.activated; }));
    REQUIRE(desktop.action(directional_action(ActionKind::resize_window, Direction::right, 20)));
    REQUIRE(connection.wait(game, [&] { return game.configured.width > ordinary_width; }));
    REQUIRE(connection.attach_configured(game, green));
    const int requested = game.configured.width;

    // Take the focus away first, so that only the suspended state changes later.
    Client other;
    REQUIRE(connection.connect(other) && connection.open(other));
    REQUIRE(connection.attach(other, ordinary_width, ordinary_height, true, blue));
    REQUIRE(connection.wait(game, [&] { return !game.configured.activated; }));
    REQUIRE(game.configured.width == requested);
    REQUIRE(connection.attach(game, requested + 20, ordinary_height + 10, true, green));
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(connection.wait(game, [&] { return game.configured.suspended; }));
    REQUIRE(!game.configured.width && !game.configured.height);
    REQUIRE(desktop.action(action(ActionKind::workspace, 1)));
    REQUIRE(connection.wait(game, [&] { return !game.configured.suspended; }));
    REQUIRE(!game.configured.width && !game.configured.height);
    desktop.scene().set_xwayland(nullptr, nullptr);
    return true;
}

bool run_suspended_xwayland(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    auto &desktop = fixture.desktop;
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "output", output_bounds));
    bool bridge = true;
    desktop.scene().set_xwayland(
        [](void *data, pid_t pid) { return *static_cast<bool *>(data) && pid == getpid(); },
        &bridge);
    Connection connection(fixture.display);
    Client game;
    REQUIRE(connection.connect(game) && connection.open(game));
    REQUIRE(connection.attach(game, ordinary_width, ordinary_height, true, green));
    REQUIRE(connection.wait(game, [&] { return game.configured.activated; }));
    REQUIRE(!game.configured.suspended);
    const auto hidden = [&](bool yes) {
        return connection.wait(game, [&, yes] {
            return game.configured.suspended == yes && game.configured.activated != yes;
        });
    };
    const auto workspace = [&](int id) {
        return desktop.action(action(ActionKind::workspace, id)) && connection.roundtrip(game);
    };
    REQUIRE(workspace(2) && hidden(true));
    REQUIRE(workspace(1) && hidden(false));
    REQUIRE(desktop.action(action(ActionKind::toggle_window_pin)));
    REQUIRE(workspace(2) && !game.configured.suspended);
    REQUIRE(workspace(1) && desktop.action(action(ActionKind::toggle_window_pin)) && hidden(false));
    REQUIRE(desktop.action(action(ActionKind::move_to_scratchpad)) && hidden(true));
    REQUIRE(desktop.action(action(ActionKind::toggle_scratchpad)) && hidden(false));

    bridge = false;
    Client app;
    REQUIRE(connection.connect(app) && connection.open(app));
    REQUIRE(connection.attach(app, ordinary_width, ordinary_height, true, green));
    REQUIRE(connection.wait(app, [&] { return app.configured.activated; }));
    // Another window taking the focus does not hide the first.
    REQUIRE(connection.roundtrip(game) && !game.configured.activated && !game.configured.suspended);
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(connection.wait(app, [&] { return !app.configured.activated; }));
    REQUIRE(connection.roundtrip(app) && !app.configured.suspended);
    desktop.scene().set_xwayland(nullptr, nullptr);
    return true;
}

bool run_workspace_globals(const Fixture &fixture) {
    auto output = fixture.output();
    REQUIRE(output);
    auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture);
    REQUIRE(fixture.desktop.add_output(part3_output_handle(output.get()), "left", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start(true));
    Connection connection(fixture.display);
    Client app;
    REQUIRE(connection.connect_background(app, 2, [](auto) {}));
    // The software renderer has no DRM device for DMA-BUF and explicit sync.
    const bool drm = wlr_renderer_get_drm_fd(fixture.renderer) >= 0;
    for (const auto name : seaside::ordinary_app_globals()) {
        if (!drm && (name == "zwp_linux_dmabuf_v1" || name == "wp_linux_drm_syncobj_manager_v1")) {
            continue;
        }
        if (std::ranges::find(app.interfaces, name) == app.interfaces.end()) {
            std::fprintf(stderr, "Workspace client is not offered %.*s\n",
                         static_cast<int>(name.size()), name.data());
            return false;
        }
    }
    // Ordinary clients see the same protocol additions.
    Client ordinary;
    REQUIRE(connection.connect(ordinary));
    for (const std::string_view name : {"wp_single_pixel_buffer_manager_v1",
                                        "wp_tearing_control_manager_v1", "wp_alpha_modifier_v1"}) {
        REQUIRE(std::ranges::find(ordinary.interfaces, name) != ordinary.interfaces.end());
    }
    // Versions whose additions Seaside honours.
    REQUIRE(ordinary.versions.at("xdg_wm_base") == 7);
    REQUIRE(ordinary.versions.at("wp_cursor_shape_manager_v1") == 2);
    fixture.desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

// Leaves every monitor unconfigured, for tests of what the socket says about windows.
struct NoOutputs final : seaside::DrmOutputControl {
    seaside::DrmOutputDescription describe_output(wlr_output &) const override { return {}; }
    bool output_status(wlr_output &, seaside::DrmOutputStatus &) override { return false; }
    bool select_mode(wlr_output &, seaside::DrmOutputSettings &) const override { return false; }
    bool check_settings(wlr_output &, const seaside::DrmOutputSettings &) const override {
        return false;
    }
    bool apply_settings(wlr_output &, const seaside::DrmOutputSettings &) override { return false; }
    void set_direct_scanout(wlr_output &, bool) override {}
    void reject_unrestorable(wlr_output &) override {}
    void reconcile_cursor() override {}
};

// A sandbox hands its app a socket of its own, as Flatpak does.
bool run_sandboxed_app(const Fixture &fixture) {
    auto output = fixture.output();
    auto capture = seaside::OutputCapture::create(fixture.display);
    const auto list = seaside::WindowList::create(fixture.display, fixture.desktop);
    const auto workspaces = seaside::WorkspaceList::create(fixture.display, fixture.desktop);
    const auto effect = seaside::BackgroundEffect::create(fixture.display);
    REQUIRE(output && capture && list && workspaces && effect &&
            wlr_idle_inhibit_v1_create(fixture.display) &&
            wlr_idle_notifier_v1_create(fixture.display) &&
            wlr_session_lock_manager_v1_create(fixture.display));
    REQUIRE(fixture.scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                capture->copy_manager()));
    REQUIRE(fixture.desktop.add_output(part3_output_handle(output.get()), "left", output_bounds));
    LayerSeat seat(fixture);
    REQUIRE(seat.start(true));
    Connection connection(fixture.display);
    Client sandbox;
    REQUIRE(connection.connect(sandbox) && sandbox.sandbox_global && sandbox.window_list_global);

    const seaside::test::Directory temporary;
    const auto path = temporary.path() / "wayland";
    sockaddr_un address{.sun_family = AF_UNIX, .sun_path = {}};
    REQUIRE(path.string().size() < sizeof(address.sun_path));
    std::ranges::copy(path.string(), address.sun_path);
    const int listening = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int alive[2];
    REQUIRE(listening >= 0 && pipe2(alive, O_CLOEXEC) == 0);
    REQUIRE(bind(listening, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(listen(listening, 8) == 0);
    auto *manager = static_cast<wp_security_context_manager_v1 *>(wl_registry_bind(
        sandbox.registry, sandbox.sandbox_global, &wp_security_context_manager_v1_interface, 1));
    auto *context = wp_security_context_manager_v1_create_listener(manager, listening, alive[0]);
    wp_security_context_v1_set_sandbox_engine(context, "org.flatpak");
    wp_security_context_v1_set_app_id(context, "org.example.App");
    wp_security_context_v1_set_instance_id(context, "1");
    wp_security_context_v1_commit(context);
    wp_security_context_v1_destroy(context);
    wp_security_context_manager_v1_destroy(manager);
    REQUIRE(connection.roundtrip(sandbox));
    close(listening);
    close(alive[0]);

    // The app is offered exactly the listed part of what the desktop has.
    const auto allowed = [](std::string_view name) {
        return std::ranges::contains(seaside::ordinary_app_globals(), name) ||
               std::ranges::contains(seaside::sandboxed_app_globals(), name);
    };
    const auto restricted = [&](const Client &client) {
        for (const auto &name : sandbox.interfaces) {
            if (std::ranges::contains(client.interfaces, name) != allowed(name)) {
                std::fprintf(stderr, "Wrong access to %s from a sandbox\n", name.c_str());
                return false;
            }
        }
        return true;
    };
    for (const std::string_view name :
         {"zwlr_layer_shell_v1", "zwlr_foreign_toplevel_manager_v1", "ext_foreign_toplevel_list_v1",
          "ext_workspace_manager_v1", "ext_idle_notifier_v1", "ext_session_lock_manager_v1",
          "zwlr_screencopy_manager_v1", "ext_image_copy_capture_manager_v1",
          "ext_output_image_capture_source_manager_v1",
          "ext_foreign_toplevel_image_capture_source_manager_v1", "ext_data_control_manager_v1",
          "zwlr_data_control_manager_v1", "wp_security_context_manager_v1",
          "ext_background_effect_manager_v1"}) {
        REQUIRE(std::ranges::contains(sandbox.interfaces, name) && !allowed(name));
    }
    for (const auto name : seaside::sandboxed_app_globals()) {
        REQUIRE(std::ranges::contains(sandbox.interfaces, name));
    }
    Client app;
    REQUIRE(connection.connect_socket(app, path) && restricted(app));

    // It still works as an ordinary app, and the socket names its sandbox.
    NoOutputs drm;
    seaside::OutputConfig outputs(drm, fixture.desktop);
    seaside::SessionControl control(fixture.scene, fixture.desktop, outputs);
    control.set_sandboxes(capture->sandboxes());
    REQUIRE(connection.open(app));
    xdg_toplevel_set_app_id(app.toplevel, "org.example.Disguise");
    REQUIRE(control.windows().front()["sandbox"].is_null());
    REQUIRE(connection.attach(app, ordinary_width, ordinary_height, true, green));
    REQUIRE(fixture.desktop.keyboard_window());
    REQUIRE(connection.open(sandbox));
    REQUIRE(connection.attach(sandbox, ordinary_width, ordinary_height, true, red));
    const auto rows = control.windows();
    REQUIRE(rows.size() == 2 && rows[0]["app_id"] == "org.example.Disguise");
    REQUIRE(rows[0]["sandbox"] ==
            (seaside::IpcJson{{"engine", "org.flatpak"}, {"app_id", "org.example.App"}}));
    REQUIRE(rows[1]["sandbox"].is_null());

    // Knowing the number of a hidden global does not help.
    for (const auto name : {sandbox.window_list_global, sandbox.sandbox_global}) {
        Client curious;
        REQUIRE(connection.connect_socket(curious, path) && restricted(curious));
        auto *bound = static_cast<wl_proxy *>(wl_registry_bind(
            curious.registry, name, &zwlr_foreign_toplevel_manager_v1_interface, 1));
        REQUIRE(!connection.roundtrip(curious));
        REQUIRE(wl_display_get_error(curious.display) == EPROTO);
        wl_proxy_destroy(bound);
    }

    // When the sandbox ends, nothing new connects and the app stays restricted.
    close(alive[1]);
    REQUIRE(connection.roundtrip(sandbox));
    Client late, again;
    REQUIRE(!connection.connect_socket(late, path));
    REQUIRE(connection.connect_sibling(again, app) && restricted(again));
    fixture.desktop.remove_output(part3_output_handle(output.get()));
    return true;
}

bool run_background_acceptance(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                   capture->copy_manager()));
    REQUIRE(capture->add_output(left_output, 0, 0) && capture->add_output(right_output, 160, 0));
    const seaside::test::Directory temporary;
    const auto socket = temporary.path() / "wayland";
    REQUIRE(wl_display_add_socket(fixture.display, socket.c_str()) == 0);
    LayerSeat seat(fixture);
    REQUIRE(seat.start());

    Connection connection(fixture.display);
    Client foreground;
    REQUIRE(connection.connect(foreground) && connection.open(foreground));
    REQUIRE(connection.attach(foreground, 56, 44, true, red));
    const auto foreground_id = desktop.keyboard_window();
    REQUIRE(foreground_id);
    const auto &windows = desktop.windows();
    const auto foreground_bounds = windows.view(*foreground_id).geometry;
    seat.click(foreground_bounds.x + 5, foreground_bounds.y + 5);
    REQUIRE(connection.roundtrip(foreground) && foreground.pointer_surface == foreground.surface);
    const auto physical_serial = foreground.button_serial;
    const auto physical_position = std::pair{seat.x, seat.y};

    struct Selection {
        wlr_data_source source{};
        bool destroyed = false;
        Selection() {
            static const wlr_data_source_impl impl{
                .send =
                    [](wlr_data_source *, const char *, std::int32_t fd) {
                        constexpr char text[] = "foreground selection";
                        [[maybe_unused]] const auto written = write(fd, text, sizeof(text) - 1);
                        close(fd);
                    },
                .accept = nullptr,
                .destroy =
                    [](wlr_data_source *source) {
                        reinterpret_cast<Selection *>(source)->destroyed = true;
                    },
                .dnd_drop = nullptr,
                .dnd_finish = nullptr,
                .dnd_action = nullptr,
            };
            wlr_data_source_init(&source, &impl);
        }
        ~Selection() {
            if (!destroyed) {
                wlr_data_source_destroy(&source);
            }
        }
    } selection;
    auto *mime = static_cast<char **>(wl_array_add(&selection.source.mime_types, sizeof(char *)));
    REQUIRE(mime);
    *mime = strdup("text/plain");
    REQUIRE(*mime);
    auto *physical = seat.input->seat();
    wlr_seat_set_selection(physical, &selection.source, wl_display_next_serial(fixture.display));
    const auto scope_intact = [&] {
        return desktop.keyboard_window() == foreground_id &&
               desktop.focused_output_handle() == left_output &&
               windows.state().output("left")->shown == 1 &&
               windows.state().output("right")->shown == seaside::slot_workspace(1, 1) &&
               !windows.workspace_visible(seaside::slot_workspace(1, 3)) &&
               physical->selection_source == &selection.source &&
               std::pair{seat.x, seat.y} == physical_position;
    };
    bool scope_changed = false;
    seaside::Automation automation(fixture.display, desktop, scene);
    desktop.on_projection([&] {
        scope_changed |= !scope_intact();
        automation.projection_changed();
    });
    struct ResetProjection {
        seaside::Desktop &desktop;
        ~ResetProjection() { desktop.on_projection({}); }
    } reset{desktop};

    auto launched = std::make_shared<std::optional<seaside::WorkspaceLaunchResult>>();
    Client app;
    REQUIRE(connection.connect_background(app, seaside::slot_workspace(1, 3),
                                          [launched](auto answer) { *launched = answer; }));
    REQUIRE(connection.open(app));
    REQUIRE(!launched->has_value() &&
            windows.state().workspace(seaside::slot_workspace(1, 3))->windows.size() == 1);
    REQUIRE(connection.attach(app, 52, 36, true, green));
    REQUIRE(launched->has_value() && launched->value());
    const auto id = *launched->value();
    REQUIRE(windows.state().window(id)->home_workspace == seaside::slot_workspace(1, 3) &&
            !windows.view(id).visible);

    const auto info = scene.window_capture_info(id);
    REQUIRE(info && info->width == 52 && info->height == 36);
    const auto save_frame = [&](const std::filesystem::path &filename, std::uint32_t rgb,
                                std::uint32_t physical_key) -> std::optional<seaside::Resolution> {
        std::atomic<bool> done = false;
        bool saved = false;
        const auto foreground_keys = foreground.keys;
        std::jthread screenshot([&] {
            const auto captured = seaside::save_window_screenshot(
                socket.string(), info->identifier, info->width, info->height, filename.string(),
                [] { return std::expected<void, std::string>{}; });
            saved = captured.has_value();
            if (!captured) {
                std::fprintf(stderr, "%s\n", captured.error().c_str());
            }
            done = true;
        });
        seat.key(physical_key);
        const bool received = connection.wait(
            foreground, [&] { return done && foreground.keys == foreground_keys + 1; });
        screenshot.join();
        if (!received || !saved || scene.window_capture_frame_id(id) != info->frame_id) {
            return {};
        }
        return read_solid_png(filename, rgb);
    };
    const auto before = save_frame(temporary.path() / "before.png", green, KEY_A);
    REQUIRE(before && before->width == info->width && before->height == info->height);

    using seaside::IpcJson;
    REQUIRE(automation.request(42, "automation.open", {{"window_id", id}}));
    Client automated;
    automated.seat_index = 2;
    REQUIRE(connection.connect_sibling(automated, app));
    REQUIRE(connection.wait(automated, [&] {
        const auto status = automation.request(42, "automation.status", IpcJson::object());
        return status && status->at("state") == "ready";
    }));
    REQUIRE(automated.seat_globals == 2 && foreground.seat_globals == 1);
    const auto click_x =
        info->surface.x + info->surface.width * (before->width / 2) / before->width;
    const auto click_y =
        info->surface.y + info->surface.height * (before->height / 2) / before->height;
    bool changed = false;
    automated.on_button_release = [&] {
        if (automated.pointer_surface == app.surface && automated.pointer_x == click_x &&
            automated.pointer_y == click_y) {
            changed = connection.queue_paint(app, before->width, before->height, blue);
        }
    };
    REQUIRE(automation.request(
        42, "automation.click",
        {{"frame_id", info->frame_id}, {"x", click_x}, {"y", click_y}, {"button", BTN_LEFT}}));
    REQUIRE(connection.roundtrip(automated) && changed && automated.button_releases == 1);
    REQUIRE(connection.roundtrip(app));
    const auto after = save_frame(temporary.path() / "after.png", blue, KEY_B);
    REQUIRE(after == before && foreground.keys == 2 && automated.keys == 0 && app.keys == 0);
    REQUIRE(foreground.button_serial == physical_serial && scope_intact() && !scope_changed);
    seat.key(KEY_F8);
    REQUIRE(windows.view(*foreground_id).fullscreen && seat.shortcuts == 1 && scope_intact());
    seat.key(KEY_F8);
    REQUIRE(!windows.view(*foreground_id).fullscreen && scope_intact() && !scope_changed);
    REQUIRE(automation.request(42, "automation.cancel", IpcJson::object()));
    REQUIRE(!selection.destroyed && physical->selection_source == &selection.source);
    int clipboard_pipe[2];
    REQUIRE(pipe2(clipboard_pipe, O_CLOEXEC) == 0);
    const seaside::StorageFd reader(clipboard_pipe[0]);
    wlr_data_source_send(physical->selection_source, "text/plain", clipboard_pipe[1]);
    constexpr std::string_view expected_selection = "foreground selection";
    std::array<char, expected_selection.size()> contents{};
    REQUIRE(read(reader.get(), contents.data(), contents.size()) ==
            static_cast<ssize_t>(contents.size()));
    REQUIRE(std::ranges::equal(contents, expected_selection));
    desktop.on_projection({});
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

bool run_background_automation(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    const auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                   capture->copy_manager()));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());

    Connection connection(fixture.display);
    Client background, foreground, automated, dialog, sibling;
    automated.seat_index = 2;
    seat.click(165, 30);
    REQUIRE(connection.connect(background) && connection.open(background));
    REQUIRE(connection.attach(background, 52, 36, true, green));
    const auto background_id = desktop.keyboard_window().value_or(0);
    REQUIRE(background_id && connection.connect_sibling(automated, background));
    seat.click(5, 30);
    REQUIRE(connection.connect(foreground) && connection.open(foreground));
    REQUIRE(connection.attach(foreground, 56, 44, true, red));
    const auto foreground_id = desktop.keyboard_window();
    REQUIRE(foreground_id && foreground_id != background_id);
    const auto foreground_geometry = desktop.windows().view(*foreground_id).geometry;

    seaside::Automation automation(fixture.display, desktop, scene, {}, seat.input.get());
    desktop.on_projection([&] { automation.projection_changed(); });
    struct ResetProjection {
        seaside::Desktop &desktop;
        ~ResetProjection() { desktop.on_projection({}); }
    } reset{desktop};
    using seaside::IpcJson;
    const auto request = [&](std::string_view method, const IpcJson &params = IpcJson::object()) {
        return automation.request(42, method, params);
    };
    const auto status = [&](std::string_view expected) {
        const auto result = request("automation.status");
        return result && result->at("state") == expected;
    };
    const auto failed = [](const seaside::IpcResult &result, std::string_view code) {
        return !result && result.error().code == code;
    };
    const IpcJson open{{"window_id", background_id}};
    REQUIRE(failed(request("automation.open", open), "paused"));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 2, "right")));
    seat.click(foreground_geometry.x + 5, foreground_geometry.y + 5);
    REQUIRE(desktop.keyboard_window() == foreground_id);
    REQUIRE(request("automation.open", open) && status("awaiting_devices"));
    REQUIRE(connection.wait(automated, [&] { return status("ready"); }));
    REQUIRE(automated.seat_globals == 2);
    REQUIRE(connection.roundtrip(foreground) && foreground.seat_globals == 1);
    REQUIRE(failed(automation.request(43, "automation.open", open), "already_open"));

    const auto frame = scene.window_capture_frame_id(background_id);
    REQUIRE(frame);
    const IpcJson click{{"frame_id", *frame}, {"x", 4}, {"y", 6}, {"button", BTN_LEFT}};
    REQUIRE(request("automation.click", click));
    REQUIRE(connection.roundtrip(automated) && automated.button_serial &&
            automated.button_releases == 1 && automated.pointer_surface == background.surface);
    const auto private_button = automated.button_serial;
    REQUIRE(connection.attach(background, 58, 40, true, blue));
    const auto resized_frame = scene.window_capture_frame_id(background_id);
    REQUIRE(resized_frame && resized_frame != frame);
    REQUIRE(failed(request("automation.click", click), "stale_frame"));
    REQUIRE(connection.roundtrip(automated) && automated.button_serial == private_button);

    IpcJson pointer = click;
    pointer["frame_id"] = *resized_frame;
    pointer["pressed"] = true;
    REQUIRE(request("automation.button", pointer));
    const IpcJson scroll{
        {"frame_id", *resized_frame}, {"x", 7}, {"y", 8}, {"axis", "vertical"}, {"steps", -1}};
    REQUIRE(request("automation.scroll", scroll));
    const IpcJson shift{
        {"frame_id", *resized_frame}, {"keycode", KEY_LEFTSHIFT}, {"pressed", true}};
    REQUIRE(request("automation.key", shift));
    REQUIRE(connection.roundtrip(automated) && automated.axis_events &&
            automated.depressed_modifiers != 0);

    // A client that stops reading for a while must not lose its connection.
    IpcJson move = pointer;
    move.erase("button");
    move.erase("pressed");
    auto moved = request("automation.move", move);
    for (int i = 0; i < 100000 && moved; ++i) {
        move["x"] = 7 + i % 2;
        moved = request("automation.move", move);
        wl_display_flush_clients(fixture.display);
    }
    REQUIRE(failed(moved, seaside::ipc_busy) && status("ready"));
    REQUIRE(connection.roundtrip(automated) && request("automation.move", move));

    seat.key(KEY_A);
    REQUIRE(connection.roundtrip(foreground) && foreground.keys == 1 &&
            foreground.depressed_modifiers == 0 && desktop.keyboard_window() == foreground_id);
    REQUIRE(automated.keys == 1 && automated.keyboard_surface == background.surface);
    REQUIRE(seat.x == foreground_geometry.x + 5 && seat.y == foreground_geometry.y + 5);

    // Showing the target on the other output pauses routing immediately,
    // releases both devices, and leaves it ready to resume when hidden again.
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "right")));
    REQUIRE(status("paused") && failed(request("automation.key", shift), "paused"));
    REQUIRE(connection.roundtrip(automated) && automated.key_releases == 1 &&
            automated.button_releases == 2 && automated.depressed_modifiers == 0 &&
            !automated.keyboard_surface && !automated.pointer_surface);
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 2, "right")));
    seat.click(foreground_geometry.x + 5, foreground_geometry.y + 5);
    REQUIRE(status("ready"));

    // Letting go of everything keeps the connection ready for more.
    REQUIRE(request("automation.key", shift) && request("automation.button", pointer));
    REQUIRE(connection.roundtrip(automated) && automated.depressed_modifiers != 0);
    automation.release_all();
    REQUIRE(connection.roundtrip(automated) && automated.key_releases == 2 &&
            automated.button_releases == 3 && automated.depressed_modifiers == 0 &&
            !automated.keyboard_surface && !automated.pointer_surface && status("ready"));

    // Unrelated toplevels on a Wayland connection can share toolkit focus.
    REQUIRE(connection.connect_sibling(sibling, background) && connection.open(sibling));
    REQUIRE(connection.attach(sibling, 30, 24, true, blue));
    const auto sibling_id = desktop.keyboard_window();
    REQUIRE(sibling_id && sibling_id != foreground_id && status("paused"));
    REQUIRE(!desktop.windows().view(background_id).visible);
    for (unsigned i = 0; i < 4; ++i) {
        REQUIRE(desktop.dispatch(directional_action(ActionKind::move_window, Direction::left))
                    .value_or(false));
    }
    const auto sibling_geometry = desktop.windows().view(*sibling_id).geometry;
    seat.click(foreground_geometry.x + 5, foreground_geometry.y + 5);
    REQUIRE(desktop.keyboard_window() == foreground_id && status("ready"));
    REQUIRE(request("automation.key", shift));
    seat.x = sibling_geometry.x + 5;
    seat.y = sibling_geometry.y + 5;
    seat.input->refresh_pointer();
    REQUIRE(desktop.keyboard_window() == foreground_id && status("paused"));
    REQUIRE(connection.roundtrip(automated) && automated.key_releases == 3);
    sibling.destroy_window();
    REQUIRE(connection.roundtrip(sibling) && desktop.keyboard_window() == foreground_id &&
            status("ready"));
    {
        // A menu that automation opens on the app's own bar leaves the user's keyboard alone.
        Layer bar;
        bar.create(automated, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, 40, 10, 0);
        REQUIRE(map_layer(connection, automated, bar, 40, 10, blue));
        Popup menu;
        (void)connection.open_popup(automated, menu, &bar, automated.button_serial);
        REQUIRE(connection.roundtrip(automated) && connection.roundtrip(foreground));
        REQUIRE(desktop.keyboard_window() == foreground_id &&
                foreground.keyboard_surface == foreground.surface);
    }
    REQUIRE(connection.roundtrip(automated) && status("ready"));

    REQUIRE(connection.connect_sibling(dialog, background) && connection.open(dialog));
    xdg_toplevel_set_parent(dialog.toplevel, background.toplevel);
    REQUIRE(connection.attach(dialog, 21, 16, true, green));
    WindowId dialog_id = 0;
    for (const auto &[id, entry] : desktop.windows().state().windows()) {
        if (desktop.windows().is_descendant(id, background_id)) {
            dialog_id = id;
        }
    }
    REQUIRE(dialog_id && desktop.keyboard_window() == foreground_id);
    const auto dialog_frame = scene.window_capture_frame_id(dialog_id);
    REQUIRE(dialog_frame && dialog_frame != frame);
    auto dialog_click = click;
    dialog_click["window_id"] = dialog_id;
    REQUIRE(failed(request("automation.click", dialog_click), "stale_frame"));
    dialog_click["frame_id"] = *dialog_frame;
    REQUIRE(request("automation.click", dialog_click));
    REQUIRE(connection.roundtrip(automated) && automated.pointer_surface == dialog.surface &&
            automated.keyboard_surface == dialog.surface);
    dialog_click["window_id"] = *foreground_id;
    REQUIRE(failed(request("automation.click", dialog_click), "invalid_target"));

    // Cancellation and a lost target each remove the private seat while the
    // regular client still receives actual keyboard input.
    REQUIRE(request("automation.key", shift));
    automation.disconnect(42);
    REQUIRE(connection.roundtrip(automated) && automated.key_releases == 4);
    REQUIRE(failed(request("automation.status"), "not_found"));
    REQUIRE(request("automation.open", open));
    background.destroy_window();
    REQUIRE(connection.roundtrip(automated) && status("target_lost"));
    REQUIRE(failed(request("automation.click", click), "target_lost"));
    REQUIRE(request("automation.cancel"));
    seat.key(KEY_B);
    REQUIRE(connection.roundtrip(foreground) && foreground.keys == 2 &&
            desktop.keyboard_window() == foreground_id);
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

// Runs seaside-part7-x11-client and collects the lines it prints.
class X11Client {
  public:
    ~X11Client() {
        if (pid_ > 0) {
            kill(pid_, SIGKILL);
            waitpid(pid_, nullptr, 0);
        }
        close(input_);
        close(output_);
    }

    bool start(const char *executable, const char *title, const char *size,
               const std::string &display, std::string_view authority) {
        int in[2], out[2];
        if (pipe2(in, O_CLOEXEC) < 0) {
            return false;
        }
        input_ = in[1];
        if (pipe2(out, O_CLOEXEC) < 0) {
            close(in[0]);
            return false;
        }
        output_ = out[0];
        std::vector<std::string> environment{"DISPLAY=" + display,
                                             "XAUTHORITY=" + std::string(authority)};
        std::vector<std::string> arguments{executable, "--pointer-probe",
                                           std::string("--title=") + title,
                                           std::string("--size=") + size};
        std::vector<char *> argv, envp;
        for (auto &value : arguments) {
            argv.push_back(value.data());
        }
        for (auto &value : environment) {
            envp.push_back(value.data());
        }
        argv.push_back(nullptr);
        envp.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
        const int failed =
            posix_spawn(&pid_, executable, &actions, nullptr, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&actions);
        close(in[0]);
        close(out[1]);
        if (failed) {
            pid_ = 0;
        }
        return !failed && fcntl(output_, F_SETFL, O_NONBLOCK) == 0;
    }

    bool send(std::string line) const {
        line += '\n';
        return write(input_, line.data(), line.size()) == static_cast<ssize_t>(line.size());
    }

    void read_lines() {
        char buffer[4096];
        for (ssize_t length; (length = read(output_, buffer, sizeof(buffer))) > 0;) {
            pending_.append(buffer, static_cast<std::size_t>(length));
        }
        for (std::size_t end; (end = pending_.find('\n')) != std::string::npos;) {
            lines.push_back(pending_.substr(0, end));
            pending_.erase(0, end + 1);
        }
    }

    // Lines with this prefix, without event times, which differ on each run.
    std::vector<std::string> having(std::string_view prefix) const {
        std::vector<std::string> found;
        for (const auto &line : lines) {
            if (line.starts_with(prefix)) {
                auto text = line;
                if (line.starts_with("pointer-")) {
                    const auto time = text.find(' ');
                    text.erase(time, text.find(' ', time + 1) - time);
                }
                found.push_back(std::move(text));
            }
        }
        return found;
    }

    std::string last(std::string_view prefix) const {
        const auto found = having(prefix);
        return found.empty() ? std::string() : found.back();
    }

    std::vector<std::string> lines;

  private:
    pid_t pid_ = 0;
    int input_ = -1;
    int output_ = -1;
    std::string pending_;
};

// Background input for X11 windows, through the real bridge and Xwayland. The
// user works in a Wayland window or in an X11 window on the same X server.
bool run_x11_automation(const Fixture &fixture, const char *bridge, const char *x11_client) {
    using Lines = std::vector<std::string>;
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    const seaside::test::Directory runtime;
    REQUIRE(setenv("XDG_RUNTIME_DIR", runtime.path().c_str(), true) == 0);
    const char *socket = wl_display_add_socket_auto(fixture.display);
    REQUIRE(socket);
    // A private root for the X11 sockets needs no access to the shared one.
    const auto root = runtime.path().string();
    auto created = seaside::Satellite::reserve(wl_display_get_event_loop(fixture.display), socket,
                                               root, bridge, root);
    REQUIRE(created && (*created)->enable());
    const auto &satellite = **created;
    const auto display = root + "/.X11-unix/X" + std::string(satellite.display_name().substr(1));

    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right && wlr_data_device_manager_create(fixture.display));
    auto *left_output = part3_output_handle(left.get());
    auto *right_output = part3_output_handle(right.get());
    REQUIRE(desktop.add_output(left_output, "left", output_bounds));
    REQUIRE(desktop.add_output(right_output, "right", {160, 0, 160, 90}));
    auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                   capture->copy_manager()));
    REQUIRE(capture->add_output(left_output, 0, 0) && capture->add_output(right_output, 160, 0));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    seaside::Automation automation(
        fixture.display, desktop, scene, [&](pid_t pid) { return satellite.is_peer(pid); },
        seat.input.get());
    seat.automation = &automation;
    desktop.on_projection([&] { automation.projection_changed(); });
    struct Reset {
        seaside::Desktop &desktop;
        LayerSeat &seat;
        ~Reset() {
            desktop.on_projection({});
            seat.automation = nullptr;
        }
    } reset{desktop, seat};

    Connection connection(fixture.display);
    Client typist;
    REQUIRE(connection.connect(typist));
    X11Client user, target;
    const auto wait = [&](auto ready, std::chrono::milliseconds limit = std::chrono::seconds(5)) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        for (;;) {
            user.read_lines();
            target.read_lines();
            if (ready()) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline || !connection.pump(typist)) {
                for (const auto &line : target.lines) {
                    std::fprintf(stderr, "target: %s\n", line.c_str());
                }
                for (const auto &line : user.lines) {
                    std::fprintf(stderr, "user: %s\n", line.c_str());
                }
                return false;
            }
        }
    };
    const auto reply = [&](X11Client &client, const char *command, std::string_view prefix) {
        const auto before = client.having(prefix).size();
        client.send(command);
        wait([&] { return client.having(prefix).size() > before; });
        return client.last(prefix);
    };
    const auto clear = [&] {
        user.lines.clear();
        target.lines.clear();
    };

    // The target maps on a workspace that is hidden again afterwards.
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(target.start(x11_client, "target", "60x40", display, satellite.authority_path()));
    REQUIRE(wait([&] { return desktop.keyboard_window().has_value(); }));
    const auto target_id = *desktop.keyboard_window();
    REQUIRE(wait([&] { return target.last("focus") == "focus-in"; }));
    seat.click(165, 30);
    REQUIRE(user.start(x11_client, "user", "60x40", display, satellite.authority_path()));
    REQUIRE(wait([&] { return desktop.keyboard_window().value_or(target_id) != target_id; }));
    const auto user_id = *desktop.keyboard_window();
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "left")));
    REQUIRE(connection.open(typist) && connection.attach(typist, 56, 44, true, red));
    const auto typist_id = desktop.keyboard_window();
    REQUIRE(typist_id && *typist_id != target_id && *typist_id != user_id);
    REQUIRE(wait([&] { return target.last("focus") == "focus-out"; }));
    const auto devices = reply(target, "devices", "devices");
    REQUIRE(reply(target, "raw", "raw ") == "raw ok");

    using seaside::IpcJson;
    int owner = 42;
    const auto request = [&](std::string_view method, const IpcJson &params = IpcJson::object()) {
        const auto result = automation.request(owner, method, params);
        if (!result) {
            std::fprintf(stderr, "%.*s: %s\n", static_cast<int>(method.size()), method.data(),
                         result.error().code.c_str());
        }
        return result.has_value();
    };
    const auto status = [&](std::string_view expected) {
        const auto result = automation.request(owner, "automation.status", IpcJson::object());
        return result && result->at("state") == expected;
    };
    const auto pointer = [&](int x, int y) {
        return IpcJson{
            {"frame_id", scene.window_capture_frame_id(target_id).value_or(0)}, {"x", x}, {"y", y}};
    };
    const auto click = [&](int x, int y) {
        auto params = pointer(x, y);
        params["button"] = BTN_LEFT;
        return request("automation.click", params);
    };
    const auto turn = [&](int x, int y) {
        auto params = pointer(x, y);
        params["relative"] = true;
        return request("automation.move", params);
    };
    const auto key = [&](unsigned code, bool pressed) {
        auto params = pointer(0, 0);
        params.erase("x");
        params.erase("y");
        params["keycode"] = code;
        params["pressed"] = pressed;
        return request("automation.key", params);
    };
    const IpcJson open{{"window_id", target_id}};

    // The user types in a Wayland window.
    clear();
    REQUIRE(request("automation.open", open) && status("awaiting_devices"));
    REQUIRE(wait([&] { return status("ready"); }));
    REQUIRE(click(14, 16) && key(KEY_W, true));
    REQUIRE(wait([&] { return target.last("key") == "key 25 press state=0"; }));
    REQUIRE((target.having("pointer-button") ==
             Lines{"pointer-button 1 press 14 16", "pointer-button 1 release 14 16"}));
    REQUIRE((target.having("focus") == Lines{"focus-in"}));
    REQUIRE(reply(target, "state", "state") == "state focused=1 pointer=14,16 mask=0 keys=1");
    REQUIRE(reply(user, "state", "state").contains("focused=0") &&
            user.last("state").ends_with("mask=0 keys=0"));
    seat.key(KEY_A);
    REQUIRE(connection.roundtrip(typist) && typist.keys == 1 &&
            desktop.keyboard_window() == typist_id);

    // The user types and clicks in another X11 window. The two windows are at
    // the same place in the X11 screen, and even the pointers can be.
    const auto box = desktop.windows().view(user_id).geometry;
    clear();
    seat.click(box.x + 14, box.y + 16);
    REQUIRE(wait([&] { return user.last("focus") == "focus-in"; }));
    REQUIRE(status("ready"));
    REQUIRE(wait([&] { return user.having("pointer-button").size() == 2; }));
    clear();
    seat.key_state(KEY_LEFTSHIFT, true);
    for (int i = 0; i < 20; ++i) {
        REQUIRE(click(10 + i, 16));
        seat.click(box.x + 29 - i, box.y + 16);
        REQUIRE(key(KEY_D, true));
        seat.key(KEY_B);
        REQUIRE(key(KEY_D, false));
    }
    seat.key_state(KEY_LEFTSHIFT, false);
    REQUIRE(wait([&] {
        return user.last("key") == "key 50 release state=1" && target.having("key").size() == 40;
    }));
    REQUIRE(user.having("key").size() == 42 && user.having("pointer-button").size() == 40);
    REQUIRE(target.having("pointer-button").size() == 40);
    for (const auto &line : target.having("key")) {
        REQUIRE(line == "key 40 press state=0" || line == "key 40 release state=0");
    }
    for (const auto &line : user.having("key")) {
        REQUIRE(line.starts_with("key 56 ") || line.starts_with("key 50 "));
    }
    for (int i = 0; i < 20; ++i) {
        const auto at = std::to_string(10 + i) + " 16";
        REQUIRE(target.having("pointer-button")[i * 2] == "pointer-button 1 press " + at);
    }
    REQUIRE(user.having("focus").empty() && target.having("focus").empty());
    REQUIRE(desktop.keyboard_window() == user_id);

    // A game captures the pointer. Motion is no longer bound to the window.
    const auto raw_sum = [&] {
        double sum = 0;
        for (const auto &line : target.having("raw-motion")) {
            sum += std::atof(line.c_str() + sizeof("raw-motion"));
        }
        return sum;
    };
    clear();
    REQUIRE(reply(target, "capture", "grab") == "grab confine status=0 error=0");
    REQUIRE(target.having("warp") == std::vector<std::string>{"warp ok 30 20"});
    // The client would take another enter for motion.
    REQUIRE(target.having("pointer-enter").empty() && raw_sum() == 0);
    for (int i = 0; i < 10; ++i) {
        REQUIRE(turn(500, 0));
        part3_input_relative(seat.devices.get(), i % 2 ? 3 : -3, 0, i % 2 ? 3 : -3, 0);
    }
    REQUIRE(wait([&] { return raw_sum() >= 5000; }));
    seat.click(box.x + 20, box.y + 20);
    REQUIRE(wait([&] { return user.last("pointer-button") == "pointer-button 1 release 20 20"; }));
    REQUIRE(raw_sum() == 5000);
    REQUIRE(target.having("pointer-button").empty() && target.having("focus").empty());
    REQUIRE(click(5, 5));
    REQUIRE(wait([&] { return target.having("pointer-button").size() == 2; }));
    REQUIRE(raw_sum() == 5000);

    // Raw motion cannot be kept apart once the user captures the pointer too.
    REQUIRE(status("ready") && !seat.input->pointer_constrained());
    clear();
    REQUIRE(reply(user, "grab", "grab") == "grab confine status=0 error=0");
    REQUIRE(wait([&] { return status("paused"); }));
    REQUIRE(wait([&] { return target.last("key") == "key 25 release state=0"; }));
    REQUIRE(wait([&] { return target.last("focus") == "focus-out"; }));
    REQUIRE(reply(user, "ungrab", "ungrab") == "ungrab ok");
    REQUIRE(wait([&] { return status("ready"); }));
    REQUIRE(reply(target, "release", "release") == "release ok");
    REQUIRE(user.having("focus").empty() && desktop.keyboard_window() == user_id);

    // A menu of the target takes private clicks and none of the user's.
    REQUIRE(click(5, 5));
    clear();
    REQUIRE(reply(target, "popup 10 10 30 20", "popup") == "popup ok");
    REQUIRE(wait([&] { return scene.window_capture_frame_id(target_id).has_value(); }));
    REQUIRE(wait([&] {
        if (target.last("pointer-button") == "pointer-button 1 release 5 6 popup") {
            return true;
        }
        target.lines.clear();
        click(15, 16);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (std::chrono::steady_clock::now() < deadline) {
            connection.pump(typist);
        }
        return false;
    }));
    seat.click(box.x + 20, box.y + 20);
    REQUIRE(wait([&] { return user.last("pointer-button") == "pointer-button 1 release 20 20"; }));
    REQUIRE(reply(target, "popdown", "popdown") == "popdown ok");

    // The devices go away with the seat, and the target learns its real state.
    REQUIRE(key(KEY_W, true));
    REQUIRE(wait([&] { return target.last("key").starts_with("key 25 press"); }));
    automation.disconnect(owner);
    REQUIRE(wait([&] { return target.last("focus") == "focus-out"; }));
    REQUIRE(target.last("key") == "key 25 release state=0");
    for (int i = 0; i < 5; ++i) {
        ++owner;
        REQUIRE(request("automation.open", open));
        REQUIRE(wait([&] { return status("ready"); }));
        REQUIRE(click(6 + i, 7));
        const auto expected = "pointer-button 1 release " + std::to_string(6 + i) + " 7";
        REQUIRE(wait([&] { return target.last("pointer-button") == expected; }));
        // The seats closed before this one still exist, but must leave the window alone.
        for (int step = 0; step < 30; ++step) {
            REQUIRE(connection.pump(typist));
            REQUIRE(request("automation.move", pointer(20 + step, 10 + i)));
            REQUIRE(connection.pump(typist));
        }
        automation.disconnect(owner);
    }
    REQUIRE(wait([&] { return reply(target, "devices", "devices") == devices; },
                 std::chrono::seconds(8)));
    REQUIRE(reply(target, "state", "state").contains("focused=0"));

    // Requests in a tight loop. A refused one is repeated, as the IPC server does.
    ++owner;
    REQUIRE(request("automation.open", open));
    REQUIRE(wait([&] { return status("ready"); }));
    clear();
    unsigned refused = 0;
    const auto insist = [&](std::string_view method, const IpcJson &params) {
        auto result = automation.request(owner, method, params);
        while (!result && result.error().code == seaside::ipc_busy && ++refused &&
               connection.pump(typist)) {
            target.read_lines();
            result = automation.request(owner, method, params);
        }
        wl_display_flush_clients(fixture.display);
        return result.has_value();
    };
    auto step = pointer(1, 0);
    step["relative"] = true;
    auto press = pointer(5, 5);
    press["button"] = BTN_LEFT;
    for (int i = 0; i < 3000; ++i) {
        REQUIRE(insist("automation.move", step));
        REQUIRE(i % 6 || insist("automation.click", press));
    }
    REQUIRE(wait([&] { return raw_sum() >= 3000; }, std::chrono::seconds(20)));
    REQUIRE(refused && raw_sum() == 3000);
    REQUIRE(target.having("pointer-button").size() == 1000);
    automation.disconnect(owner);

    // Connections that close while Xwayland still sets up their devices.
    for (int i = 0; i < 40; ++i) {
        ++owner;
        REQUIRE(request("automation.open", open));
        for (int turns = 0; turns < i % 8; ++turns) {
            REQUIRE(connection.pump(typist));
        }
        automation.disconnect(owner);
    }
    REQUIRE(wait([&] { return reply(target, "devices", "devices") == devices; },
                 std::chrono::seconds(8)));

    // The target goes away while a key is held.
    ++owner;
    REQUIRE(request("automation.open", open));
    REQUIRE(wait([&] { return status("ready"); }));
    REQUIRE(key(KEY_W, true));
    REQUIRE(target.send("quit"));
    REQUIRE(wait([&] { return status("target_lost"); }));
    clear();
    seat.key(KEY_C);
    REQUIRE(wait([&] { return user.last("key") == "key 54 release state=0"; }));
    REQUIRE(user.having("key").size() == 2);
    automation.disconnect(owner);
    desktop.remove_output(right_output);
    desktop.remove_output(left_output);
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

bool run_fullscreen_lock(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto primary = fixture.output();
    auto secondary = fixture.output();
    constexpr WindowRect neighbor{160, 0, 160, 90};
    REQUIRE(primary && secondary);
    REQUIRE(desktop.add_output(part3_output_handle(primary.get()), "main", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(secondary.get()), "neighbor", neighbor));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    seat.input->set_auto_center_on_lock(true);
    Connection connection(fixture.display);
    Client passive, capture;
    REQUIRE(map_pointer_clients(fixture, connection, passive, capture, 300, 300));
    REQUIRE(passive.relative_manager && capture.relative_manager);

    seat.x = 155;
    seat.y = 45;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(passive, [&] { return passive.pointer_surface == passive.surface; }));
    REQUIRE(seat.placements == 0 && !seat.locked);

    const zwp_relative_pointer_v1_listener relative_listener{
        .relative_motion = [](void *data, zwp_relative_pointer_v1 *, std::uint32_t, std::uint32_t,
                              wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t raw_x, wl_fixed_t raw_y) {
            auto &trace = *static_cast<RelativeEvents *>(data);
            trace = {trace.count + 1, wl_fixed_to_double(dx), wl_fixed_to_double(dy),
                     wl_fixed_to_double(raw_x), wl_fixed_to_double(raw_y)};
        }};
    RelativeEvents capture_relative, passive_relative;
    using RelativePointer =
        std::unique_ptr<zwp_relative_pointer_v1, decltype(&zwp_relative_pointer_v1_destroy)>;
    const auto subscribe = [&](Client &client, RelativeEvents &trace) {
        RelativePointer relative(zwp_relative_pointer_manager_v1_get_relative_pointer(
                                     client.relative_manager, client.pointer),
                                 zwp_relative_pointer_v1_destroy);
        zwp_relative_pointer_v1_add_listener(relative.get(), &relative_listener, &trace);
        return relative;
    };
    const auto capture_stream = subscribe(capture, capture_relative);
    const auto passive_stream = subscribe(passive, passive_relative);
    REQUIRE(connection.roundtrip(passive));

    const std::unique_ptr<wl_region, decltype(&wl_region_destroy)> region(
        wl_compositor_create_region(capture.compositor), wl_region_destroy);
    wl_region_add(region.get(), 0, 0, 40, 300);
    LockEvents trace{capture};
    const std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
        zwp_pointer_constraints_v1_lock_pointer(capture.constraints, capture.surface,
                                                capture.pointer, region.get(),
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
        zwp_locked_pointer_v1_destroy);
    const zwp_locked_pointer_v1_listener listener{
        .locked =
            [](void *data, zwp_locked_pointer_v1 *) {
                auto &events = *static_cast<LockEvents *>(data);
                ++events.entered;
                events.entered_after_pointer =
                    events.client.pointer_surface == events.client.surface;
            },
        .unlocked = [](void *data,
                       zwp_locked_pointer_v1 *) { ++static_cast<LockEvents *>(data)->exited; }};
    zwp_locked_pointer_v1_add_listener(lock.get(), &listener, &trace);
    REQUIRE(connection.roundtrip(capture));
    REQUIRE(seat.x == 155 && trace.entered == 0);
    zwp_locked_pointer_v1_set_region(lock.get(), nullptr);
    REQUIRE(connection.roundtrip(capture) && trace.entered == 0);
    wl_surface_commit(capture.surface);
    REQUIRE(connection.wait(capture, [&] { return trace.entered == 1; }));
    REQUIRE(trace.entered_after_pointer && seat.locked && seat.placements == 1 && seat.x == 240 &&
            seat.y == 45 && capture_relative.count == 0);

    const auto regular = capture.pointer_motions;
    part3_input_relative(seat.devices.get(), -250, -40, -201, -28);
    part3_input_absolute(seat.devices.get(), 0.1, 0.8);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.roundtrip(capture) && connection.roundtrip(passive));
    REQUIRE(seat.x == 240 && seat.y == 45 && seat.placements == 1 &&
            capture.pointer_motions == regular && capture_relative.count == 1 &&
            capture_relative.dx == -250 && capture_relative.dy == -40 &&
            capture_relative.raw_x == -201 && capture_relative.raw_y == -28 &&
            passive_relative.count == 0 && passive.pointer_surface == nullptr &&
            passive.button_serial == 0 && capture.button_serial != 0);

    {
        Popup popup;
        REQUIRE(connection.open_popup(capture, popup, nullptr, capture.button_serial));
        REQUIRE(connection.roundtrip(capture) && trace.exited == 1 && !seat.locked);
        seat.input->refresh_pointer();
        REQUIRE(connection.roundtrip(capture) && trace.entered == 1 && seat.placements == 1);
        seat.input->set_auto_center_on_lock(false);
    }
    REQUIRE(connection.wait(capture, [&] { return trace.entered == 2; }));
    REQUIRE(seat.x == 240 && seat.placements == 1);
    zwp_locked_pointer_v1_set_region(lock.get(), region.get());
    wl_surface_commit(capture.surface);
    REQUIRE(connection.wait(capture, [&] { return trace.exited == 2; }));
    part3_input_relative(seat.devices.get(), -40, 0, -36, 0);
    REQUIRE(connection.wait(capture, [&] { return trace.entered == 3; }));
    REQUIRE(seat.x == 200 && seat.placements == 1 && seat.locked);
    seat.input->set_auto_center_on_lock(true);
    seat.input->refresh_pointer();
    REQUIRE(connection.roundtrip(capture) && seat.x == 200 && seat.placements == 1 &&
            trace.entered == 3 && trace.exited == 2);

    seat.key(KEY_F8);
    REQUIRE(connection.wait(capture, [&] { return !capture.configured.fullscreen; }));
    REQUIRE(connection.attach(capture, ordinary_width, ordinary_height));
    REQUIRE(trace.exited == 3 && !seat.locked);
    zwp_locked_pointer_v1_set_region(lock.get(), nullptr);
    wl_surface_commit(capture.surface);
    REQUIRE(connection.roundtrip(capture) && trace.entered == 3 && seat.placements == 1);

    const auto focused = desktop.keyboard_window();
    REQUIRE(focused);
    const auto window = desktop.windows().view(*focused).geometry;
    part3_input_relative(seat.devices.get(), window.x + 2 - seat.x, window.y + 2 - seat.y, 8, 3);
    REQUIRE(connection.wait(capture, [&] { return trace.entered == 4; }));
    REQUIRE(seat.placements == 2 && seat.x == window.x + window.width / 2.0 &&
            seat.y == window.y + window.height / 2.0);
    seat.input->set_auto_center_on_lock(false);
    desktop.remove_output(part3_output_handle(secondary.get()));
    REQUIRE(connection.wait(capture, [&] { return trace.exited == 4; }));
    REQUIRE(!seat.locked);
    return true;
}

bool run_fullscreen_lock_cycle(const Fixture &fixture, bool centered) {
    auto &desktop = fixture.desktop;
    auto left = fixture.output();
    auto right = fixture.output();
    REQUIRE(left && right);
    REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    seat.input->set_auto_center_on_lock(centered);
    Connection connection(fixture.display);
    Client passive, game;
    REQUIRE(map_pointer_clients(fixture, connection, passive, game, 160, 90));
    const auto game_window = desktop.keyboard_window();
    const auto alt = [&](bool down) { seat.key_state(KEY_LEFTALT, down); };

    LockEvents events{game};
    const zwp_locked_pointer_v1_listener listener{
        .locked =
            [](void *data, zwp_locked_pointer_v1 *) {
                auto &trace = *static_cast<LockEvents *>(data);
                ++trace.entered;
                trace.entered_after_pointer = trace.client.pointer_surface == trace.client.surface;
            },
        .unlocked = [](void *data,
                       zwp_locked_pointer_v1 *) { ++static_cast<LockEvents *>(data)->exited; },
    };
    const std::unique_ptr<wl_region, decltype(&wl_region_destroy)> region(
        wl_compositor_create_region(game.compositor), wl_region_destroy);
    wl_region_add(region.get(), 10, 10, 135, 70);
    const auto request_lock = [&](std::uint32_t lifetime) {
        std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
            zwp_pointer_constraints_v1_lock_pointer(game.constraints, game.surface, game.pointer,
                                                    region.get(), lifetime),
            zwp_locked_pointer_v1_destroy);
        zwp_locked_pointer_v1_add_listener(lock.get(), &listener, &events);
        return lock;
    };
    const auto persistent = ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT;
    const auto one_shot = ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT;
    seat.x = 205;
    seat.y = 40;
    seat.input->refresh_pointer();
    auto lock = request_lock(persistent);
    REQUIRE(connection.wait(game, [&] { return events.entered == 1; }));
    const double locked_x = centered ? 240 : 205;
    const double locked_y = centered ? 45 : 40;
    REQUIRE(seat.locked && seat.x == locked_x && seat.y == locked_y);
    const auto original_placements = seat.placements;

    alt(true);
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() != game_window && !seat.locked);
    REQUIRE(connection.wait(game, [&] { return events.exited == 1; }));
    part3_input_relative(seat.devices.get(), 50 - seat.x, 50 - seat.y, -100, 5);
    REQUIRE(connection.wait(passive, [&] { return passive.pointer_surface == passive.surface; }));
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == game_window);
    REQUIRE(connection.roundtrip(game) && !seat.locked && events.entered == 1 && seat.x == 50 &&
            seat.y == 50 && seat.placements == original_placements);
    alt(false);
    REQUIRE(connection.wait(game, [&] { return events.entered == 2; }));
    REQUIRE(seat.locked && events.entered_after_pointer && seat.x == locked_x &&
            seat.y == locked_y && seat.placements == original_placements + 1);

    RelativeEvents relative;
    const std::unique_ptr<zwp_relative_pointer_v1, decltype(&zwp_relative_pointer_v1_destroy)>
        stream(zwp_relative_pointer_manager_v1_get_relative_pointer(game.relative_manager,
                                                                    game.pointer),
               zwp_relative_pointer_v1_destroy);
    const zwp_relative_pointer_v1_listener relative_listener{
        .relative_motion = [](void *data, zwp_relative_pointer_v1 *, std::uint32_t, std::uint32_t,
                              wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t raw_x, wl_fixed_t raw_y) {
            auto &trace = *static_cast<RelativeEvents *>(data);
            trace = {trace.count + 1, wl_fixed_to_double(dx), wl_fixed_to_double(dy),
                     wl_fixed_to_double(raw_x), wl_fixed_to_double(raw_y)};
        }};
    zwp_relative_pointer_v1_add_listener(stream.get(), &relative_listener, &relative);
    REQUIRE(connection.roundtrip(game) && connection.roundtrip(passive));
    const auto passive_motions = passive.pointer_motions;
    const auto passive_buttons = passive.button_serial;
    part3_input_relative(seat.devices.get(), -200, 2, -160, 2);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.roundtrip(game) && connection.roundtrip(passive));
    REQUIRE(relative.count == 1 && relative.raw_x == -160 && seat.x == locked_x &&
            passive.pointer_surface == nullptr && passive.pointer_motions == passive_motions &&
            passive.button_serial == passive_buttons);

    alt(true);
    seat.key(KEY_TAB);
    alt(false);
    REQUIRE(connection.wait(game, [&] { return events.exited == 2; }));
    part3_input_relative(seat.devices.get(), 50 - seat.x, 50 - seat.y, -100, 5);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(connection.wait(passive, [&] { return passive.button_serial != passive_buttons; }));
    const auto before_grab = seat.placements;
    alt(true);
    seat.key(KEY_TAB);
    alt(false);
    REQUIRE(connection.roundtrip(game) && desktop.keyboard_window() == game_window &&
            !seat.locked && seat.placements == before_grab && seat.x == 50 && seat.y == 50);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    REQUIRE(connection.wait(game, [&] { return events.entered == 3; }));
    REQUIRE(seat.locked && events.entered_after_pointer && seat.placements == before_grab + 1 &&
            seat.x == locked_x && seat.y == locked_y);

    alt(true);
    seat.key(KEY_TAB);
    REQUIRE(connection.wait(game, [&] { return events.exited == 3; }));
    lock.reset();
    seat.key(KEY_TAB);
    REQUIRE(desktop.keyboard_window() == game_window);
    lock = request_lock(one_shot);
    REQUIRE(connection.roundtrip(game) && !seat.locked && events.entered == 3);
    alt(false);
    REQUIRE(connection.wait(game, [&] { return events.entered == 4; }));
    REQUIRE(seat.locked && events.entered_after_pointer && seat.x == locked_x);
    if (!centered) {
        REQUIRE(seat.placements == before_grab + 1);
    }
    alt(true);
    seat.key(KEY_TAB);
    seat.key(KEY_TAB);
    alt(false);
    REQUIRE(connection.roundtrip(game) && desktop.keyboard_window() == game_window &&
            events.exited == 4 && events.entered == 4 && !seat.locked);
    lock.reset();
    lock = request_lock(one_shot);
    REQUIRE(connection.wait(game, [&] { return events.entered == 5; }));
    REQUIRE(seat.locked && events.entered_after_pointer);
    return true;
}

bool run_lock_around_compositor_drag(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto primary = fixture.output();
    auto secondary = fixture.output();
    REQUIRE(primary && secondary);
    REQUIRE(desktop.add_output(part3_output_handle(primary.get()), "main", output_bounds));
    REQUIRE(
        desktop.add_output(part3_output_handle(secondary.get()), "neighbor", {160, 0, 160, 90}));
    LayerSeat seat(fixture);
    REQUIRE(seat.start());
    seat.input->set_auto_center_on_lock(true);
    Connection connection(fixture.display);
    Client passive, capture;
    REQUIRE(connection.connect(passive) && connection.open(passive));
    REQUIRE(connection.attach(passive, ordinary_width, ordinary_height));
    const auto first = desktop.keyboard_window();
    REQUIRE(first);
    seat.click(240, 45);
    REQUIRE(connection.connect(capture) && connection.open(capture));
    REQUIRE(connection.attach(capture, ordinary_width, ordinary_height));
    const auto second = desktop.keyboard_window();
    REQUIRE(second && second != first && capture.constraints && capture.pointer);
    const auto passive_box = desktop.windows().view(*first).geometry;
    seat.click(passive_box.x + 2, passive_box.y + 2);
    REQUIRE(desktop.keyboard_window() == first);

    const auto original = desktop.windows().view(*second).geometry;
    seat.x = original.x + 2;
    seat.y = original.y + 2;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(capture, [&] { return capture.pointer_surface == capture.surface; }));
    unsigned activations = 0;
    const zwp_locked_pointer_v1_listener listener{
        .locked = [](void *data, zwp_locked_pointer_v1 *) { ++*static_cast<unsigned *>(data); },
        .unlocked = [](void *, zwp_locked_pointer_v1 *) {},
    };
    std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
        zwp_pointer_constraints_v1_lock_pointer(capture.constraints, capture.surface,
                                                capture.pointer, nullptr,
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
        zwp_locked_pointer_v1_destroy);
    zwp_locked_pointer_v1_add_listener(lock.get(), &listener, &activations);
    REQUIRE(connection.roundtrip(capture) && activations == 0);

    seat.key_state(KEY_LEFTMETA, true);
    part3_input_button(seat.devices.get(), BTN_LEFT, true);
    REQUIRE(desktop.keyboard_window() == second);
    REQUIRE(seat.placements == 0 && desktop.windows().view(*second).geometry == original);
    part3_input_relative(seat.devices.get(), 5, 0, 5, 0);
    REQUIRE(connection.roundtrip(capture) && activations == 0 && capture.button_serial == 0);
    auto moved = original;
    moved.x += 5;
    REQUIRE(desktop.windows().view(*second).geometry == moved);
    part3_input_button(seat.devices.get(), BTN_LEFT, false);
    seat.key_state(KEY_LEFTMETA, false);
    REQUIRE(connection.wait(capture, [&] { return activations == 1; }));
    REQUIRE(seat.placements == 1 && seat.locked && capture.button_serial == 0);
    REQUIRE(seat.x == moved.x + moved.width / 2.0 && seat.y == moved.y + moved.height / 2.0);
    REQUIRE(desktop.windows().view(*second).geometry == moved);

    REQUIRE(desktop.action(action(ActionKind::cycle_focus_mru)));
    REQUIRE(desktop.keyboard_window() == first && !seat.locked);
    seat.click(moved.x + 2, moved.y + 2);
    REQUIRE(
        connection.wait(capture, [&] { return activations == 2 && capture.button_serial > 0; }));
    REQUIRE(seat.placements == 2 && seat.locked);
    lock.reset();
    REQUIRE(connection.roundtrip(capture) && !seat.locked);
    return true;
}

bool run_dwindle(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    const auto &windows = desktop.windows();
    Connection connection(fixture.display);
    Client first, second;
    WindowId a{}, b{};
    constexpr WindowRect full{6, 6, 148, 78};
    REQUIRE(map_tiled(fixture, connection, first, a, full.width, full.height, 0, red));
    REQUIRE(windows.view(a).geometry == full);
    REQUIRE(map_tiled(fixture, connection, second, b, 69, 78, 0, green));
    REQUIRE(b != a);
    REQUIRE(windows.view(a).geometry == (WindowRect{6, 6, 69, 78}));
    REQUIRE(windows.view(b).geometry == (WindowRect{85, 6, 69, 78}));

    REQUIRE(wait_tiled(connection, first, 69, 78));
    // The previous acknowledged size remains legal until the new configure is
    // acknowledged. A late commit cannot resize the allocated tile.
    REQUIRE(connection.attach(first, full.width, full.height, false, red));
    REQUIRE(windows.view(a).geometry == (WindowRect{6, 6, 69, 78}));
    REQUIRE(wait_pixel(connection, first, output.get(), 74, 45, red));
    REQUIRE(wait_pixel(connection, first, output.get(), 80, 45, 0));
    REQUIRE(wait_pixel(connection, first, output.get(), 100, 45, green));
    seaside_scene_target border{};
    REQUIRE(fixture.scene.window_at(75, 45, border) && border.id == a && !border.surface);
    REQUIRE(connection.attach_configured(first, red));
    constexpr std::uint32_t inactive_border = 0x595959;
    constexpr std::uint32_t active_border = 0xbfbfbf;
    REQUIRE(wait_pixel(connection, first, output.get(), 5, 45, inactive_border));
    REQUIRE(wait_pixel(connection, first, output.get(), 84, 45, active_border));

    xdg_toplevel_set_maximized(second.toplevel);
    REQUIRE(connection.wait(second, [&] { return second.configured.maximized; }));
    REQUIRE(connection.attach_configured(second, green));
    REQUIRE(wait_pixel(connection, first, output.get(), 20, 45, green));
    REQUIRE(wait_pixel(connection, first, output.get(), 80, 4, active_border));
    REQUIRE(desktop.action(action(ActionKind::cycle_focus_mru)));
    REQUIRE(windows.focused_window() == a && windows.view(b).maximized);
    REQUIRE(wait_pixel(connection, first, output.get(), 20, 45, red));
    REQUIRE(wait_pixel(connection, first, output.get(), 5, 45, active_border));
    REQUIRE(wait_pixel(connection, first, output.get(), 80, 4, inactive_border));
    REQUIRE(desktop.action(action(ActionKind::cycle_focus_mru)));
    REQUIRE(windows.focused_window() == b && windows.view(b).maximized);
    REQUIRE(wait_pixel(connection, first, output.get(), 20, 45, green));
    REQUIRE(wait_pixel(connection, first, output.get(), 80, 4, active_border));
    xdg_toplevel_unset_maximized(second.toplevel);
    REQUIRE(wait_tiled(connection, second, 69, 78));
    REQUIRE(connection.attach_configured(second, green));

    REQUIRE(begin_drag(fixture, b, BTN_RIGHT, 119, 45));
    desktop.motion(131, 45);
    const auto resized_a = windows.view(a).geometry;
    const auto resized_b = windows.view(b).geometry;
    REQUIRE(resized_a.width != 69 && resized_a.width + resized_b.width == 138);
    REQUIRE(wait_tiled(connection, first, resized_a.width, 78));
    REQUIRE(wait_tiled(connection, second, resized_b.width, 78));
    REQUIRE(second.configured.resizing);
    // Both clients still have their earlier sized buffers. The new split
    // must already be fully covered up to its configured gap.
    const auto left_edge = static_cast<unsigned>(resized_a.x + resized_a.width - 1);
    const auto right_edge = static_cast<unsigned>(resized_b.x);
    REQUIRE(wait_pixel(connection, first, output.get(), left_edge, 45, red));
    REQUIRE(wait_pixel(connection, first, output.get(), right_edge, 45, green));
    REQUIRE(connection.attach_configured(first) && connection.attach_configured(second));
    desktop.button(0, BTN_RIGHT, false, super, 131, 45);
    REQUIRE(connection.wait(second, [&] { return !second.configured.resizing; }));

    REQUIRE(begin_drag(fixture, b, BTN_LEFT, resized_b.x + 3, 45));
    REQUIRE(windows.view(b).tile_layout);
    desktop.button(0, BTN_LEFT, false, super, resized_b.x + 3, 45);
    REQUIRE(windows.view(a).geometry == resized_a && windows.view(b).geometry == resized_b);

    REQUIRE(begin_drag(fixture, b, BTN_LEFT, resized_b.x + 3, 45));
    desktop.motion(14, 45);
    REQUIRE(windows.view(a).geometry == full);
    const auto detached = fixture.scene.snapshot().window_placements;
    desktop.motion(16, 45);
    REQUIRE(fixture.scene.snapshot().window_placements - detached == 1);
    REQUIRE(windows.view(a).geometry == full && !windows.view(b).tile_layout);
    desktop.button(0, BTN_LEFT, false, super, 16, 45);
    const auto reinserted_a = windows.view(a).geometry;
    const auto reinserted_b = windows.view(b).geometry;
    REQUIRE(reinserted_b.x < reinserted_a.x);
    REQUIRE(wait_tiled(connection, first, reinserted_a.width, 78));
    REQUIRE(wait_tiled(connection, second, reinserted_b.width, 78));
    REQUIRE(connection.attach_configured(first) && connection.attach_configured(second));

    REQUIRE(begin_drag(fixture, b, BTN_LEFT, reinserted_b.x + 3, 45));
    desktop.motion(200, 110);
    REQUIRE(connection.wait(second, [&] { return !second.configured.tiled_edges; }));
    desktop.button(0, BTN_LEFT, false, super, 200, 110);
    REQUIRE(windows.view(a).geometry == reinserted_a);
    REQUIRE(windows.view(b).geometry == reinserted_b);
    REQUIRE(wait_tiled(connection, second, reinserted_b.width, 78));
    REQUIRE(connection.attach_configured(second));

    REQUIRE(begin_drag(fixture, b, BTN_LEFT, reinserted_b.x + 3, 45));
    desktop.motion(reinserted_b.x + 6, 45);
    second.destroy_window();
    REQUIRE(connection.roundtrip(second));
    desktop.button(0, BTN_LEFT, false, super, 14, 45);
    REQUIRE(!windows.state().window(b) && windows.focused_window() == a);
    REQUIRE(windows.view(a).geometry == full);
    REQUIRE(wait_tiled(connection, first, full.width, full.height));
    REQUIRE(connection.attach_configured(first));

    REQUIRE(desktop.action(action(ActionKind::toggle_window_tiling)));
    REQUIRE(connection.wait(first, [&] { return !first.configured.tiled_edges; }));
    REQUIRE(first.configured.width == 0 && first.configured.height == 0);
    REQUIRE(connection.attach(first, full.width, full.height, false));
    REQUIRE(windows.view(a).geometry.width == 0 && windows.view(a).geometry.height == 0);
    REQUIRE(hit(fixture.scene, full, a));
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));
    REQUIRE(hit(fixture.scene, windows.view(a).geometry, a));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

// Two gapped tiles whose clients stop redrawing, as a stopped or slow client
// would. Opening and dragging must still present a covered, moving split.
bool run_paused_client_resize(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    const auto &windows = desktop.windows();
    OpeningDeadline deadline;
    auto output = fixture.output();
    REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), "main", output_bounds));
    desktop.enable_frame_paced_resize();
    // The session publishes window.focused from projections when the
    // keyboard focus differs from the last published value.
    std::vector<std::optional<WindowId>> focus_events;
    std::optional<WindowId> published;
    const auto observe_focus = [&] {
        if (const auto focused = desktop.keyboard_window(); focused != published) {
            focus_events.push_back(focused);
            published = focused;
        }
    };
    desktop.on_projection(observe_focus);
    struct ResetProjection {
        seaside::Desktop &desktop;
        ~ResetProjection() { desktop.on_projection({}); }
    } reset{desktop};

    constexpr int outer = 4, inner = 6;
    constexpr int full_width = output_bounds.width - 2 * outer;
    constexpr int height = output_bounds.height - 2 * outer;
    constexpr int half = (full_width - inner) / 2;
    Connection connection(fixture.display);
    Client first, second;
    WindowId a{};
    REQUIRE(map_tiled(fixture, connection, first, a, full_width, height, 0, red));
    observe_focus();
    REQUIRE(published == a);
    focus_events.clear();

    // The first client is paused: it never acknowledges the split. The new
    // client's first buffer already has its layout size.
    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(second.configured.width == half && second.configured.height == height);
    REQUIRE(connection.attach_configured(second, green));
    REQUIRE(connection.roundtrip(second) && second.configured.activated);
    const auto b = desktop.keyboard_window();
    REQUIRE(b && *b != a && windows.focused_window() == b);
    REQUIRE(deadline.arms == 0);
    const auto workspace = windows.focused_workspace();
    REQUIRE(workspace);
    const auto unchanged = desktop.dispatch(action(ActionKind::workspace, *workspace));
    REQUIRE(unchanged && !*unchanged);
    observe_focus();
    REQUIRE(focus_events == std::vector<std::optional<WindowId>>{b});
    REQUIRE(windows.view(a).geometry == (WindowRect{outer, outer, half, height}));
    REQUIRE(windows.view(*b).geometry == (WindowRect{outer + half + inner, outer, half, height}));
    REQUIRE(wait_tiled(connection, first, half, height) && first.acked_serial != first.serial);

    // Every tile column shows its client; only the gaps show the wallpaper.
    const auto check_split = [&](int split) {
        const unsigned left_edge = static_cast<unsigned>(outer + split - 1);
        const unsigned right_edge = static_cast<unsigned>(outer + split + inner);
        REQUIRE(wait_pixel(connection, first, output.get(), outer, 45, red));
        REQUIRE(wait_pixel(connection, first, output.get(), (outer + left_edge) / 2, 45, red));
        REQUIRE(wait_pixel(connection, first, output.get(), left_edge, 45, red));
        REQUIRE(wait_pixel(connection, first, output.get(), left_edge + 1, 45, 0));
        REQUIRE(wait_pixel(connection, first, output.get(), right_edge - 1, 45, 0));
        REQUIRE(wait_pixel(connection, first, output.get(), right_edge, 45, green));
        REQUIRE(wait_pixel(connection, first, output.get(), output_bounds.width - outer - 1, 45,
                           green));
        return true;
    };
    REQUIRE(check_split(half));
    REQUIRE(first.acked_serial != first.serial);

    // The neighbor's late redraw changes neither focus nor the split.
    REQUIRE(connection.attach_configured(first, red));
    REQUIRE(check_split(half));
    observe_focus();
    REQUIRE(focus_events == std::vector<std::optional<WindowId>>{b});

    const auto drag = [&](int from, int to) {
        const double y = 45;
        const double start = outer + from + inner + 10;
        REQUIRE(begin_drag(fixture, *b, BTN_RIGHT, start, y));
        std::vector<int> widths;
        const int step = to > from ? 2 : -2;
        for (int offset = step; std::abs(offset) <= std::abs(to - from); offset += step) {
            desktop.motion(start + offset, y);
            REQUIRE(pump_frames(connection, first));
            const int width = windows.view(a).geometry.width;
            widths.push_back(width);
            // Neither client acknowledges or redraws during the drag.
            REQUIRE(check_split(width));
        }
        desktop.button(0, BTN_RIGHT, false, super, start + (to - from), y);
        const auto low = std::min(from, to), high = std::max(from, to);
        const bool moved = std::ranges::any_of(
            widths, [&](int width) { return low + 3 < width && width < high - 3; });
        if (!moved) {
            std::fprintf(stderr, "The divider jumped from %d to %d:", from, to);
            for (const int width : widths) {
                std::fprintf(stderr, " %d", width);
            }
            std::fputc('\n', stderr);
        }
        REQUIRE(moved);
        REQUIRE(windows.view(a).geometry.width == to);
        // Resume both clients with their final configured sizes.
        REQUIRE(connection.wait(second, [&] { return !second.configured.resizing; }));
        REQUIRE(wait_tiled(connection, first, to, height));
        REQUIRE(connection.attach_configured(first, red));
        REQUIRE(connection.attach_configured(second, green));
        const auto left = windows.view(a).geometry, right = windows.view(*b).geometry;
        REQUIRE(second.configured.width == right.width && first.configured.width == left.width);
        REQUIRE(left.x == outer && right.x == left.x + left.width + inner);
        REQUIRE(outer + left.width + inner + right.width + outer == output_bounds.width);
        REQUIRE(check_split(to));
        return true;
    };
    constexpr int span = output_bounds.width / 7;
    REQUIRE(drag(half, half + span));
    REQUIRE(drag(half + span, half));
    observe_focus();
    REQUIRE(focus_events == std::vector<std::optional<WindowId>>{b});
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_scrolling(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto &scene = fixture.scene;
    auto primary = fixture.output();
    auto neighbor = fixture.output();
    REQUIRE(primary && neighbor);
    REQUIRE(desktop.add_output(part3_output_handle(primary.get()), "main", output_bounds));
    constexpr WindowRect adjacent{160, 0, 160, 90};
    REQUIRE(desktop.add_output(part3_output_handle(neighbor.get()), "adjacent", adjacent));
    const auto &windows = desktop.windows();
    const auto workspace = windows.focused_workspace();
    REQUIRE(workspace);
    Connection connection(fixture.display);
    Client first, second, third;
    WindowId a{}, b{}, c{};
    REQUIRE(map_tiled(fixture, connection, first, a, 80, 90, 0, red));
    REQUIRE(windows.view(a).geometry == (WindowRect{0, 0, 80, 90}));
    REQUIRE(map_tiled(fixture, connection, second, b, 100, 90, 100, green));
    REQUIRE(windows.view(a).geometry.x == -20);
    REQUIRE(windows.view(b).geometry == (WindowRect{60, 0, 100, 90}));
    seaside_scene_target clipped{};
    REQUIRE(scene.window_at(5, 45, clipped) && clipped.id == a && clipped.sx == 25.0);
    seaside_scene_target grabbed{};
    grabbed.surface = clipped.surface;
    REQUIRE(scene.window_at(170, 45, grabbed) && grabbed.id == a && grabbed.sx == 190.0);
    REQUIRE(map_tiled(fixture, connection, third, c, 80, 90, 0, blue));
    REQUIRE(a != b && b != c && c != a);
    REQUIRE(windows.view(c).geometry == (WindowRect{80, 0, 80, 90}));

    REQUIRE(desktop.action(directional_action(ActionKind::focus, Direction::right)));
    REQUIRE(windows.focused_window() == c);
    REQUIRE(windows.view(c).geometry == (WindowRect{80, 0, 80, 90}));
    REQUIRE(desktop.action(directional_action(ActionKind::focus, Direction::left)));
    REQUIRE(windows.focused_window() == b);
    REQUIRE(desktop.action(directional_action(ActionKind::focus, Direction::left)));
    REQUIRE(windows.focused_window() == a);
    REQUIRE(desktop.action(directional_action(ActionKind::focus, Direction::left)));
    REQUIRE(windows.focused_window() == a);
    REQUIRE(windows.view(a).geometry == (WindowRect{0, 0, 80, 90}));
    REQUIRE(windows.view(b).geometry == (WindowRect{80, 0, 100, 90}));
    REQUIRE(windows.view(c).geometry == (WindowRect{180, 0, 80, 90}));
    seaside_scene_target inside{};
    seaside_scene_target across{};
    REQUIRE(scene.window_at(150, 45, inside) && inside.id == b && inside.sx == 70.0);
    REQUIRE(!scene.window_at(165, 45, across));
    REQUIRE(wait_pixel(connection, first, primary.get(), 150, 45, green));
    REQUIRE(wait_pixel(connection, first, neighbor.get(), 5, 45, 0));

    REQUIRE(desktop.action(directional_action(ActionKind::focus, Direction::right)));
    REQUIRE(windows.focused_window() == b);
    REQUIRE(windows.view(b).geometry.x == 60);
    REQUIRE(desktop.action(directional_action(ActionKind::resize_window, Direction::right, 20)));
    REQUIRE(wait_tiled(connection, second, 120, 90));
    REQUIRE(connection.attach_configured(second, green));
    const auto width_a = windows.view(a).geometry.width;
    const auto width_c = windows.view(c).geometry.width;
    const auto custom_column = windows.view(b).geometry;
    REQUIRE(width_a == 80 && width_c == 80 && custom_column.width == 120);

    REQUIRE(desktop.action(action(ActionKind::workspace, 4)));
    REQUIRE(!windows.view(a).visible && !windows.view(b).visible && !windows.view(c).visible);
    REQUIRE(desktop.action(action(ActionKind::workspace, *workspace)));
    REQUIRE(windows.focused_window() == b && windows.view(b).geometry == custom_column);
    second.destroy_window();
    REQUIRE(connection.roundtrip(second));
    REQUIRE(!windows.state().window(b) && windows.focused_window() == c);
    REQUIRE(windows.view(a).geometry.width == width_a && windows.view(c).geometry.width == width_c);
    REQUIRE(windows.view(a).geometry.x + width_a == windows.view(c).geometry.x);
    REQUIRE(!desktop.failed() && !scene.snapshot().failed);
    return true;
}

void token_created(void *data, xdg_activation_token_v1 *, const char *token) {
    *static_cast<std::string *>(data) = token;
}

bool run_attention(const Fixture &fixture) {
    auto &scene = fixture.scene;
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    const auto &windows = desktop.windows();
    const auto original_workspace = windows.focused_workspace();
    REQUIRE(original_workspace);

    Connection connection(fixture.display);
    Client first, second;
    REQUIRE(connection.connect(first) && first.activation && connection.open(first));
    xdg_toplevel_set_app_id(first.toplevel, "org.example.Attention");
    xdg_toplevel_set_title(first.toplevel, "Attention café");
    REQUIRE(connection.attach(first, ordinary_width, ordinary_height));
    const auto first_id = windows.focused_window();
    REQUIRE(first_id);
    const auto metadata = scene.window_metadata(*first_id);
    REQUIRE(metadata.app_id && std::string_view(metadata.app_id) == "org.example.Attention");
    REQUIRE(metadata.title && std::string_view(metadata.title) == "Attention café");
    REQUIRE(connection.connect(second) && connection.open(second));
    REQUIRE(connection.attach(second, ordinary_width, ordinary_height));
    const auto second_id = windows.focused_window();
    REQUIRE(second_id && second_id != first_id);
    REQUIRE(desktop.action(action(ActionKind::move_to_workspace, 4)));
    REQUIRE(!windows.view(*first_id).visible);

    struct Attention {
        WindowId target = 0;
        seaside::WorkspaceId workspace = 0;
        unsigned count = 0;
    };
    const auto attention = std::make_shared<Attention>();
    desktop.on_attention([attention](WindowId target, seaside::WorkspaceId workspace) {
        *attention = {target, workspace, attention->count + 1};
    });
    const xdg_activation_token_v1_listener listener{.done = token_created};
    std::string token;
    auto *request = xdg_activation_v1_get_activation_token(first.activation);
    xdg_activation_token_v1_add_listener(request, &listener, &token);
    xdg_activation_token_v1_set_surface(request, first.surface);
    xdg_activation_token_v1_commit(request);
    const bool issued = connection.wait(first, [&] { return !token.empty(); });
    xdg_activation_token_v1_destroy(request);
    REQUIRE(issued);
    xdg_activation_v1_activate(first.activation, token.c_str(), first.surface);
    REQUIRE(connection.roundtrip(first));
    REQUIRE(attention->count == 1 && attention->target == *first_id &&
            attention->workspace == *original_workspace);
    REQUIRE(windows.focused_window() == second_id && windows.focused_workspace() == 4);
    REQUIRE(windows.window_flags(*first_id).attention);
    xdg_activation_v1_activate(first.activation, token.c_str(), first.surface);
    REQUIRE(connection.roundtrip(first) && attention->count == 1);
    desktop.on_attention({});

    REQUIRE(desktop.focus_window(*first_id).value_or(false));
    REQUIRE(desktop.keyboard_window() == first_id &&
            windows.focused_workspace() == original_workspace);
    REQUIRE(windows.view(*first_id).visible && !windows.window_flags(*first_id).attention);
    REQUIRE(connection.wait(first, [&] { return first.configured.activated; }));
    REQUIRE(connection.wait(second, [&] { return !second.configured.activated; }));
    const auto repeated = desktop.focus_window(*first_id);
    REQUIRE(repeated && !*repeated);
    const auto missing = desktop.focus_window(9999);
    REQUIRE(!missing && missing.error() == seaside::DesktopActionError::not_found);
    REQUIRE(desktop.action(action(ActionKind::workspace, 4)));

    const seaside::Diagnostic error{.path = "/tmp/café.toml",
                                    .line = 4,
                                    .column = 1,
                                    .field = "window.layout",
                                    .message = "Invalid value"};
    scene.set_config_error(error);
    const auto banner = seaside::render_config_banner("color sample", output_bounds.width, 1);
    REQUIRE(banner);
    const auto &pixel = banner->pixels;
    const auto color = static_cast<std::uint32_t>(pixel[0] | pixel[1] << 8 | pixel[2] << 16);
    REQUIRE(wait_pixel(connection, second, output.get(), 0, 0, color));
    REQUIRE(windows.view(*second_id).geometry.y > 0);
    xdg_toplevel_set_fullscreen(second.toplevel, nullptr);
    REQUIRE(connection.wait(second, [&] { return second.configured.fullscreen; }));
    REQUIRE(connection.attach_configured(second, blue));
    REQUIRE(wait_pixel(connection, second, output.get(), 0, 0, blue));
    seaside_scene_target target{};
    REQUIRE(scene.window_at(1, 1, target) && target.id == *second_id);
    xdg_toplevel_unset_fullscreen(second.toplevel);
    REQUIRE(connection.wait(second, [&] { return !second.configured.fullscreen; }));
    REQUIRE(wait_pixel(connection, second, output.get(), 0, 0, color));
    scene.set_config_error(std::nullopt);
    REQUIRE(wait_pixel(connection, second, output.get(), 0, 0, 0));
    return true;
}

// Publishes the window and workspace lists the way the session does.
struct PublishedLists {
    explicit PublishedLists(const Fixture &fixture)
        : desktop(fixture.desktop),
          windows(seaside::WindowList::create(fixture.display, fixture.desktop,
                                              [this] { return accepting; })),
          workspaces(seaside::WorkspaceList::create(fixture.display, fixture.desktop,
                                                    [this] { return accepting; })) {
        desktop.on_projection([this] {
            ++projections;
            windows->sync();
            workspaces->sync();
        });
        desktop.on_metadata([this](WindowId id) { windows->update_metadata(id); });
        desktop.on_attention([this](WindowId, seaside::WorkspaceId) { workspaces->sync(); });
    }
    ~PublishedLists() { clear(); }
    PublishedLists(const PublishedLists &) = delete;
    PublishedLists &operator=(const PublishedLists &) = delete;
    void clear() {
        desktop.on_projection({});
        desktop.on_metadata({});
        desktop.on_attention({});
        windows.reset();
        workspaces.reset();
    }

    seaside::Desktop &desktop;
    std::unique_ptr<seaside::WindowList> windows;
    std::unique_ptr<seaside::WorkspaceList> workspaces;
    unsigned projections = 0;
    bool accepting = true;
};

// A taskbar that knows the desktop only through window list events.
struct Taskbar {
    struct Window {
        zwlr_foreign_toplevel_handle_v1 *handle = nullptr;
        std::string title, app_id;
        std::set<wl_output *> outputs;
        std::set<std::uint32_t> states;
        zwlr_foreign_toplevel_handle_v1 *parent = nullptr;
        unsigned titles = 0, app_ids = 0, dones = 0;
        bool pending = true;
        bool closed = false;

        bool active() const {
            return states.contains(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED);
        }
        bool maximized() const {
            return states.contains(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED);
        }
        bool fullscreen() const {
            return states.contains(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN);
        }
    };

    ~Taskbar() { release(); }

    bool start(Connection &connection) { return connection.connect(client) && bind(client); }
    bool bind(const Client &through) {
        REQUIRE(through.window_list_global);
        manager = static_cast<zwlr_foreign_toplevel_manager_v1 *>(
            wl_registry_bind(through.registry, through.window_list_global,
                             &zwlr_foreign_toplevel_manager_v1_interface, 3));
        static const zwlr_foreign_toplevel_manager_v1_listener listener{
            .toplevel = added, .finished = [](void *data, zwlr_foreign_toplevel_manager_v1 *) {
                static_cast<Taskbar *>(data)->finished = true;
            }};
        zwlr_foreign_toplevel_manager_v1_add_listener(manager, &listener, this);
        return true;
    }
    void release() {
        for (const auto &window : windows) {
            zwlr_foreign_toplevel_handle_v1_destroy(window->handle);
        }
        windows.clear();
        if (manager) {
            zwlr_foreign_toplevel_manager_v1_destroy(manager);
            manager = nullptr;
        }
    }

    std::size_t open() const {
        return std::ranges::count(windows, false,
                                  [](const auto &window) { return window->closed; });
    }
    std::size_t active() const {
        return std::ranges::count_if(
            windows, [](const auto &window) { return !window->closed && window->active(); });
    }
    const Window *find(std::string_view title) const {
        const auto found = std::ranges::find_if(
            windows, [&](const auto &window) { return !window->closed && window->title == title; });
        return found == windows.end() ? nullptr : found->get();
    }
    zwlr_foreign_toplevel_handle_v1 *handle(std::string_view title) const {
        const auto *window = find(title);
        return window ? window->handle : nullptr;
    }
    bool settled() const {
        return std::ranges::none_of(windows, [](const auto &window) { return window->pending; });
    }

    static Window &changed(void *data) {
        auto &window = *static_cast<Window *>(data);
        window.pending = true;
        return window;
    }
    static void added(void *data, zwlr_foreign_toplevel_manager_v1 *,
                      zwlr_foreign_toplevel_handle_v1 *handle) {
        static const zwlr_foreign_toplevel_handle_v1_listener listener{
            .title =
                [](void *window, zwlr_foreign_toplevel_handle_v1 *, const char *title) {
                    auto &listed = changed(window);
                    listed.title = title;
                    ++listed.titles;
                },
            .app_id =
                [](void *window, zwlr_foreign_toplevel_handle_v1 *, const char *app_id) {
                    auto &listed = changed(window);
                    listed.app_id = app_id;
                    ++listed.app_ids;
                },
            .output_enter = [](void *window, zwlr_foreign_toplevel_handle_v1 *,
                               wl_output *output) { changed(window).outputs.insert(output); },
            .output_leave = [](void *window, zwlr_foreign_toplevel_handle_v1 *,
                               wl_output *output) { changed(window).outputs.erase(output); },
            .state =
                [](void *window, zwlr_foreign_toplevel_handle_v1 *, wl_array *states) {
                    const auto *first = static_cast<const std::uint32_t *>(states->data);
                    changed(window).states = {first, first + states->size / sizeof(*first)};
                },
            .done =
                [](void *data, zwlr_foreign_toplevel_handle_v1 *) {
                    auto &window = *static_cast<Window *>(data);
                    window.pending = false;
                    ++window.dones;
                },
            .closed =
                [](void *data, zwlr_foreign_toplevel_handle_v1 *) {
                    auto &window = *static_cast<Window *>(data);
                    window.closed = true;
                    window.pending = false;
                },
            .parent =
                [](void *window, zwlr_foreign_toplevel_handle_v1 *,
                   zwlr_foreign_toplevel_handle_v1 *parent) { changed(window).parent = parent; }};
        auto &bar = *static_cast<Taskbar *>(data);
        auto &window = *bar.windows.emplace_back(std::make_unique<Window>());
        window.handle = handle;
        zwlr_foreign_toplevel_handle_v1_add_listener(handle, &listener, &window);
    }

    Client client;
    zwlr_foreign_toplevel_manager_v1 *manager = nullptr;
    std::vector<std::unique_ptr<Window>> windows;
    bool finished = false;
};

// A bar that knows the desktop only through workspace events.
struct WorkspaceBar {
    struct Group {
        WorkspaceBar &bar;
        ext_workspace_group_handle_v1 *handle;
        std::set<wl_output *> outputs{};
        std::size_t members = 0;
        std::optional<std::uint32_t> capabilities{};
        bool removed = false;
    };
    struct Workspace {
        WorkspaceBar &bar;
        ext_workspace_handle_v1 *handle;
        std::string id{}, name{};
        std::vector<std::uint32_t> coordinates{};
        std::uint32_t state = 0, capabilities = 0;
        Group *group = nullptr;
        unsigned states = 0;
        bool removed = false;

        bool active() const { return state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE; }
        bool urgent() const { return state & EXT_WORKSPACE_HANDLE_V1_STATE_URGENT; }
    };

    ~WorkspaceBar() { release(); }

    bool start(Connection &connection) {
        REQUIRE(connection.connect(client) && client.workspace_list_global);
        manager = static_cast<ext_workspace_manager_v1 *>(wl_registry_bind(
            client.registry, client.workspace_list_global, &ext_workspace_manager_v1_interface, 1));
        static const ext_workspace_manager_v1_listener listener{
            .workspace_group = group_added,
            .workspace = workspace_added,
            .done =
                [](void *data, ext_workspace_manager_v1 *) {
                    auto &bar = *static_cast<WorkspaceBar *>(data);
                    bar.pending = false;
                    ++bar.dones;
                },
            .finished =
                [](void *data, ext_workspace_manager_v1 *manager) {
                    auto &bar = *static_cast<WorkspaceBar *>(data);
                    ext_workspace_manager_v1_destroy(manager);
                    bar.manager = nullptr;
                }};
        ext_workspace_manager_v1_add_listener(manager, &listener, this);
        return true;
    }
    void release() {
        for (const auto &workspace : workspaces) {
            ext_workspace_handle_v1_destroy(workspace->handle);
        }
        for (const auto &group : groups) {
            ext_workspace_group_handle_v1_destroy(group->handle);
        }
        workspaces.clear();
        groups.clear();
        if (manager) {
            ext_workspace_manager_v1_destroy(std::exchange(manager, nullptr));
        }
    }

    std::size_t open() const {
        return std::ranges::count(workspaces, false,
                                  [](const auto &entry) { return entry->removed; });
    }
    std::size_t open_groups() const {
        return std::ranges::count(groups, false, [](const auto &entry) { return entry->removed; });
    }
    // The workspace with this WorkspaceId, which Seaside also sends as its ID.
    const Workspace *find(std::size_t id) const {
        const auto found = std::ranges::find_if(workspaces, [&](const auto &entry) {
            return !entry->removed && entry->id == std::to_string(id);
        });
        return found == workspaces.end() ? nullptr : found->get();
    }
    const Workspace &at(std::size_t id) const {
        const auto *found = find(id);
        if (!found) {
            throw std::out_of_range("No workspace " + std::to_string(id));
        }
        return *found;
    }
    void activate(std::size_t id) const { ext_workspace_handle_v1_activate(at(id).handle); }

    WorkspaceBar &changed() {
        pending = true;
        return *this;
    }
    // Each event must fit what the bar was told before it.
    void expect(bool valid) { broken = broken || !valid; }

    static void group_added(void *data, ext_workspace_manager_v1 *,
                            ext_workspace_group_handle_v1 *handle) {
        static const ext_workspace_group_handle_v1_listener listener{
            .capabilities =
                [](void *data, ext_workspace_group_handle_v1 *, std::uint32_t capabilities) {
                    auto &group = *static_cast<Group *>(data);
                    group.bar.changed();
                    group.capabilities = capabilities;
                },
            .output_enter =
                [](void *data, ext_workspace_group_handle_v1 *, wl_output *output) {
                    auto &group = *static_cast<Group *>(data);
                    group.bar.changed().expect(output && group.outputs.insert(output).second);
                },
            .output_leave =
                [](void *data, ext_workspace_group_handle_v1 *, wl_output *output) {
                    auto &group = *static_cast<Group *>(data);
                    group.bar.changed().expect(group.outputs.erase(output) == 1);
                },
            .workspace_enter =
                [](void *data, ext_workspace_group_handle_v1 *, ext_workspace_handle_v1 *handle) {
                    auto &group = *static_cast<Group *>(data);
                    auto &workspace =
                        *static_cast<Workspace *>(ext_workspace_handle_v1_get_user_data(handle));
                    group.bar.changed().expect(!workspace.group && !workspace.removed);
                    workspace.group = &group;
                    ++group.members;
                },
            .workspace_leave =
                [](void *data, ext_workspace_group_handle_v1 *, ext_workspace_handle_v1 *handle) {
                    auto &group = *static_cast<Group *>(data);
                    auto &workspace =
                        *static_cast<Workspace *>(ext_workspace_handle_v1_get_user_data(handle));
                    group.bar.changed().expect(workspace.group == &group);
                    workspace.group = nullptr;
                    --group.members;
                },
            .removed =
                [](void *data, ext_workspace_group_handle_v1 *) {
                    auto &group = *static_cast<Group *>(data);
                    group.bar.changed().expect(!group.members && !group.removed);
                    group.removed = true;
                }};
        auto &bar = static_cast<WorkspaceBar *>(data)->changed();
        auto &group = *bar.groups.emplace_back(new Group{.bar = bar, .handle = handle});
        ext_workspace_group_handle_v1_add_listener(handle, &listener, &group);
    }
    static void workspace_added(void *data, ext_workspace_manager_v1 *,
                                ext_workspace_handle_v1 *handle) {
        static const ext_workspace_handle_v1_listener listener{
            .id =
                [](void *data, ext_workspace_handle_v1 *, const char *id) {
                    auto &workspace = *static_cast<Workspace *>(data);
                    workspace.bar.changed().expect(workspace.id.empty());
                    workspace.id = id;
                },
            .name =
                [](void *data, ext_workspace_handle_v1 *, const char *name) {
                    auto &workspace = *static_cast<Workspace *>(data);
                    workspace.bar.changed();
                    workspace.name = name;
                },
            .coordinates =
                [](void *data, ext_workspace_handle_v1 *, wl_array *coordinates) {
                    auto &workspace = *static_cast<Workspace *>(data);
                    const auto *first = static_cast<const std::uint32_t *>(coordinates->data);
                    workspace.bar.changed();
                    workspace.coordinates = {first, first + coordinates->size / sizeof(*first)};
                },
            .state =
                [](void *data, ext_workspace_handle_v1 *, std::uint32_t state) {
                    auto &workspace = *static_cast<Workspace *>(data);
                    workspace.bar.changed().expect(!workspace.states++ || workspace.state != state);
                    workspace.state = state;
                },
            .capabilities =
                [](void *data, ext_workspace_handle_v1 *, std::uint32_t capabilities) {
                    auto &workspace = *static_cast<Workspace *>(data);
                    workspace.bar.changed();
                    workspace.capabilities = capabilities;
                },
            .removed =
                [](void *data, ext_workspace_handle_v1 *) {
                    auto &workspace = *static_cast<Workspace *>(data);
                    workspace.bar.changed().expect(!workspace.group && !workspace.removed);
                    workspace.removed = true;
                }};
        auto &bar = static_cast<WorkspaceBar *>(data)->changed();
        auto &workspace = *bar.workspaces.emplace_back(new Workspace{.bar = bar, .handle = handle});
        ext_workspace_handle_v1_add_listener(handle, &listener, &workspace);
    }

    Client client;
    ext_workspace_manager_v1 *manager = nullptr;
    std::vector<std::unique_ptr<Group>> groups;
    std::vector<std::unique_ptr<Workspace>> workspaces;
    unsigned dones = 0;
    bool pending = true;
    bool broken = false;
};

struct WindowListTest {
    explicit WindowListTest(const Fixture &fixture)
        : fixture(fixture), desktop(fixture.desktop), left(fixture.output()),
          right(fixture.output()), seat(fixture), published(fixture), connection(fixture.display) {}

    bool start() {
        REQUIRE(left && right && published.windows && published.workspaces && seat.start());
        REQUIRE(desktop.add_output(part3_output_handle(left.get()), "left", output_bounds));
        REQUIRE(desktop.add_output(part3_output_handle(right.get()), "right", {160, 0, 160, 90}));
        return true;
    }

    // Maps a window on the focused workspace and returns it with the keyboard.
    bool map(Client &client, WindowId &id, const char *title) {
        REQUIRE(client.display || connection.connect(client));
        REQUIRE(connection.open(client));
        xdg_toplevel_set_title(client.toplevel, title);
        xdg_toplevel_set_app_id(client.toplevel, "org.example.Window");
        REQUIRE(connection.attach(client, ordinary_width, ordinary_height, true, red));
        id = desktop.keyboard_window().value_or(0);
        REQUIRE(id);
        return true;
    }

    bool settle(Taskbar &bar) {
        return connection.roundtrip(bar.client) && connection.roundtrip(bar.client) &&
               bar.settled();
    }

    // The list has exactly the mapped windows, each with its current state.
    bool agrees(const Taskbar &bar, std::span<const wlr_output *const> monitors) const {
        const auto &windows = desktop.windows();
        std::size_t mapped = 0;
        for (const auto &[id, state] : windows.state().windows()) {
            if (!state.mapped) {
                continue;
            }
            ++mapped;
            const auto title = [&](WindowId window) {
                const char *text = fixture.scene.window_metadata(window).title;
                return std::string_view(text ? text : "");
            };
            const auto *shown = bar.find(title(id));
            if (!shown) {
                return false;
            }
            const auto flags = windows.window_flags(id);
            const auto parent = windows.parent(id);
            const bool parent_listed = parent && windows.state().window(*parent)->mapped;
            const auto *monitor = desktop.window_output_handle(id);
            std::set<wl_output *> outputs;
            for (std::size_t i = 0; i < monitors.size(); ++i) {
                if (monitor && monitors[i] == monitor) {
                    outputs.insert(bar.client.outputs[i]);
                }
            }
            if (outputs.empty() != !monitor || shown->outputs != outputs ||
                shown->active() != (desktop.keyboard_window() == id) ||
                shown->maximized() != flags.maximized || shown->fullscreen() != flags.fullscreen ||
                shown->parent != (parent_listed ? bar.handle(title(*parent)) : nullptr)) {
                return false;
            }
        }
        return bar.open() == mapped && bar.settled();
    }
    bool agrees(const Taskbar &bar) const {
        const std::array<const wlr_output *, 2> monitors{part3_output_handle(left.get()),
                                                         part3_output_handle(right.get())};
        return agrees(bar, monitors);
    }
    bool start_bar(Taskbar &bar) { return bar.start(connection) && wait_agreement(bar); }
    bool wait_agreement(Taskbar &bar) {
        return connection.wait(bar.client, [&] { return agrees(bar); });
    }

    const Fixture &fixture;
    seaside::Desktop &desktop;
    Output left, right;
    LayerSeat seat;
    PublishedLists published;
    Connection connection;
};

bool run_window_list_details(const Fixture &fixture) {
    WindowListTest test(fixture);
    REQUIRE(test.start());
    auto &desktop = test.desktop;
    auto &connection = test.connection;
    Client one, two, untitled;
    WindowId one_id{}, two_id{}, untitled_id{};
    REQUIRE(test.map(one, one_id, "one"));

    // A new taskbar learns about existing windows, then about later ones.
    Taskbar bar;
    REQUIRE(test.start_bar(bar));
    const auto *first = bar.find("one");
    REQUIRE(first && first->app_id == "org.example.Window" && first->active() && first->dones &&
            first->outputs == std::set{bar.client.outputs[0]});
    REQUIRE(test.map(two, two_id, "two") && test.wait_agreement(bar));
    REQUIRE(bar.open() == 2 && bar.active() == 1 && bar.find("two")->active());

    // Titles arrive without waiting for a layout change.
    const auto projections = test.published.projections;
    const auto rename = [&](const std::string &title, std::string_view shown) {
        xdg_toplevel_set_title(one.toplevel, title.c_str());
        return connection.roundtrip(one) &&
               connection.wait(bar.client, [&] { return first->title == shown && bar.settled(); });
    };
    const auto sent = [&] { return std::array{first->titles, first->app_ids}; };
    REQUIRE((sent() == std::array{1U, 1U}));
    REQUIRE(rename("renamed", "renamed") && (sent() == std::array{2U, 1U}));
    xdg_toplevel_set_app_id(one.toplevel, "org.example.Renamed");
    REQUIRE(connection.roundtrip(one));
    REQUIRE(connection.wait(bar.client, [&] { return first->app_id == "org.example.Renamed"; }));
    REQUIRE(test.settle(bar) && (sent() == std::array{2U, 2U}));
    REQUIRE(rename("a\nb\x1b[31m\u2028caf\u00e9", "a b [31m caf\u00e9"));
    REQUIRE(rename(std::string(3000, 'x'), std::string(512, 'x')));
    // Only a visible difference is worth waking every taskbar for.
    const auto before = sent();
    const auto quiet = first->dones;
    for (const std::size_t length : {3000, 2000}) {
        xdg_toplevel_set_title(one.toplevel, std::string(length, 'x').c_str());
        xdg_toplevel_set_app_id(one.toplevel, "org.example.Renamed");
        REQUIRE(connection.roundtrip(one) && test.settle(bar));
        REQUIRE(sent() == before && first->dones == quiet);
    }
    REQUIRE(rename(std::string(511, 'x') + "\u00e9", std::string(511, 'x')));
    REQUIRE(test.published.projections == projections);
    REQUIRE(rename("one", "one"));
    const auto dones = first->dones;
    REQUIRE(connection.attach(two, ordinary_width + 4, ordinary_height, true, green));
    REQUIRE(test.settle(bar) && first->dones == dones);

    REQUIRE(connection.connect(untitled) && connection.open(untitled));
    REQUIRE(connection.attach(untitled, ordinary_width, ordinary_height));
    untitled_id = desktop.keyboard_window().value_or(0);
    REQUIRE(untitled_id && test.wait_agreement(bar) && bar.find("") && bar.open() == 3);
    untitled.destroy_window();
    REQUIRE(connection.roundtrip(untitled) && test.wait_agreement(bar) && bar.open() == 2);

    // Only the window with the keyboard is active, so a panel can take it away.
    REQUIRE(desktop.focus_window(one_id).value_or(false) && test.wait_agreement(bar));
    REQUIRE(first->active() && bar.active() == 1);
    {
        Client panel;
        REQUIRE(connection.connect(panel) && panel.layers);
        Layer layer;
        layer.create(panel, panel.outputs[0], ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                     ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, 40, 10, 0);
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            layer.role, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        zwlr_layer_surface_v1_add_listener(layer.role, &layer_listener, &layer);
        wl_surface_commit(layer.surface);
        REQUIRE(connection.wait(panel, [&] { return layer.serial != 0; }));
        REQUIRE(connection.attach_layer(panel, layer, blue) && !desktop.keyboard_window());
        REQUIRE(test.wait_agreement(bar) && bar.active() == 0);
        layer.destroy();
        REQUIRE(connection.roundtrip(panel));
    }
    REQUIRE(desktop.keyboard_window() == one_id && test.wait_agreement(bar) && first->active());

    // Dialogs name their parent only while it is mapped.
    Client dialog;
    WindowId dialog_id{};
    REQUIRE(connection.connect_sibling(dialog, one));
    REQUIRE(connection.open(dialog));
    xdg_toplevel_set_title(dialog.toplevel, "dialog");
    xdg_toplevel_set_parent(dialog.toplevel, one.toplevel);
    REQUIRE(connection.attach(dialog, ordinary_width, ordinary_height, true, blue));
    dialog_id = desktop.keyboard_window().value_or(0);
    REQUIRE(desktop.windows().parent(dialog_id) == one_id && test.wait_agreement(bar));
    const auto *child = bar.find("dialog");
    REQUIRE(child && child->parent == first->handle);
    Taskbar late;
    REQUIRE(test.start_bar(late) && late.find("dialog")->parent == late.handle("one"));
    late.release();
    xdg_toplevel_set_parent(dialog.toplevel, nullptr);
    REQUIRE(connection.roundtrip(dialog) && test.wait_agreement(bar) && !child->parent);
    xdg_toplevel_set_parent(dialog.toplevel, one.toplevel);
    REQUIRE(connection.roundtrip(dialog) && test.wait_agreement(bar) && child->parent);

    // Unmapping closes the handle for good. Mapping again makes a new one.
    wl_surface_attach(one.surface, nullptr, 0, 0);
    wl_surface_commit(one.surface);
    REQUIRE(connection.roundtrip(one) && test.wait_agreement(bar));
    REQUIRE(first->closed && !child->parent && bar.open() == 2);
    auto *stale = first->handle;
    zwlr_foreign_toplevel_handle_v1_activate(stale, bar.client.seat);
    zwlr_foreign_toplevel_handle_v1_set_maximized(stale);
    zwlr_foreign_toplevel_handle_v1_set_fullscreen(stale, bar.client.outputs[1]);
    zwlr_foreign_toplevel_handle_v1_close(stale);
    REQUIRE(test.settle(bar) && test.agrees(bar) && !one.close_requested);
    REQUIRE(!desktop.windows().window_flags(one_id).maximized);
    const auto unmapped = desktop.set_window_maximized(one_id, true);
    REQUIRE(!unmapped && unmapped.error() == seaside::DesktopActionError::invalid_state);
    const auto configures = one.configures;
    wl_surface_commit(one.surface);
    REQUIRE(connection.wait(one, [&] { return one.configures > configures; }));
    REQUIRE(connection.attach(one, ordinary_width, ordinary_height, true, red));
    REQUIRE(test.wait_agreement(bar) && bar.open() == 3 && bar.handle("one") != stale);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_window_list_monitors(const Fixture &fixture) {
    WindowListTest test(fixture);
    REQUIRE(test.start());
    auto &desktop = test.desktop;
    auto &connection = test.connection;
    Client one, two;
    WindowId one_id{}, two_id{};
    REQUIRE(test.map(one, one_id, "one") && test.map(two, two_id, "two"));
    Taskbar bar;
    REQUIRE(test.start_bar(bar));
    const auto on = [&](std::string_view title, std::size_t monitor) {
        const auto *window = bar.find(title);
        return window && window->outputs == std::set{bar.client.outputs[monitor]};
    };

    // Hidden windows still belong to the monitor that owns their workspace.
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(!desktop.windows().view(one_id).visible && test.wait_agreement(bar));
    REQUIRE(on("one", 0) && on("two", 0) && bar.active() == 0);
    REQUIRE(desktop.focus_window(two_id));
    REQUIRE(desktop.action(workspace_on(ActionKind::move_to_workspace, 3, "right")));
    REQUIRE(test.wait_agreement(bar) && on("one", 0) && on("two", 1));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "right")));
    REQUIRE(!desktop.windows().view(two_id).visible && test.wait_agreement(bar) && on("two", 1));

    // Unplug and replug the right monitor, then both.
    const auto unplug = [&](Output &output, std::size_t index) {
        desktop.remove_output(part3_output_handle(output.get()));
        const bool agreed = connection.wait(bar.client, [&] {
            const std::array<const wlr_output *, 2> left_only{part3_output_handle(test.left.get()),
                                                              nullptr};
            return test.agrees(bar, index ? left_only : decltype(left_only){});
        });
        output.reset();
        REQUIRE(agreed && test.settle(bar));
        wl_output_destroy(std::exchange(bar.client.outputs[index], nullptr));
        return true;
    };
    const auto plug = [&](Output &output, const char *id, WindowRect bounds) {
        output = fixture.output();
        REQUIRE(output && desktop.add_output(part3_output_handle(output.get()), id, bounds));
        return test.wait_agreement(bar);
    };
    REQUIRE(unplug(test.right, 1));
    REQUIRE(plug(test.right, "right", {160, 0, 160, 90}) && on("one", 0) && on("two", 1));
    REQUIRE(unplug(test.right, 1) && unplug(test.left, 0));
    REQUIRE(bar.open() == 2 && bar.find("one")->outputs.empty() &&
            bar.find("two")->outputs.empty());
    REQUIRE(plug(test.left, "left", output_bounds));
    REQUIRE(plug(test.right, "right", {160, 0, 160, 90}) && on("one", 0) && on("two", 1));
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_window_list_requests(const Fixture &fixture) {
    WindowListTest test(fixture);
    REQUIRE(test.start());
    auto &desktop = test.desktop;
    auto &connection = test.connection;
    const auto &windows = desktop.windows();
    const auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && fixture.scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                           capture->copy_manager()));
    Client hidden, remote, front;
    WindowId hidden_id{}, remote_id{}, front_id{};
    REQUIRE(desktop.action(action(ActionKind::workspace, 3)));
    REQUIRE(test.map(hidden, hidden_id, "hidden"));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "right")));
    REQUIRE(test.map(remote, remote_id, "remote"));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 1, "left")));
    REQUIRE(test.map(front, front_id, "front"));
    Taskbar bar;
    REQUIRE(test.start_bar(bar) && bar.open() == 3);
    auto *seat = bar.client.seat;
    REQUIRE(seat);
    const auto activate = [&](std::string_view title) {
        zwlr_foreign_toplevel_handle_v1_activate(bar.handle(title), seat);
        return connection.roundtrip(bar.client) && test.wait_agreement(bar);
    };

    REQUIRE(activate("hidden") && desktop.keyboard_window() == hidden_id);
    REQUIRE(windows.focused_workspace() == 3 && bar.find("hidden")->active());
    REQUIRE(activate("remote") && desktop.keyboard_window() == remote_id);
    REQUIRE(windows.focused_output() == "right" && windows.workspace_visible(3));
    REQUIRE(activate("front") && desktop.keyboard_window() == front_id);
    REQUIRE(!windows.view(hidden_id).visible);

    // While the session refuses requests, the list still follows the desktop.
    test.published.accepting = false;
    auto *refused = bar.handle("hidden");
    zwlr_foreign_toplevel_handle_v1_activate(refused, seat);
    zwlr_foreign_toplevel_handle_v1_set_maximized(refused);
    zwlr_foreign_toplevel_handle_v1_set_fullscreen(refused, nullptr);
    zwlr_foreign_toplevel_handle_v1_close(refused);
    REQUIRE(test.settle(bar) && connection.roundtrip(hidden) && test.agrees(bar));
    REQUIRE(desktop.keyboard_window() == front_id && !hidden.close_requested);
    REQUIRE(!windows.window_flags(hidden_id).maximized &&
            !windows.window_flags(hidden_id).fullscreen);
    xdg_toplevel_set_title(hidden.toplevel, "still listed");
    REQUIRE(connection.roundtrip(hidden) && desktop.focus_window(hidden_id).value_or(false));
    REQUIRE(test.wait_agreement(bar) && bar.find("still listed")->active());
    xdg_toplevel_set_title(hidden.toplevel, "hidden");
    REQUIRE(connection.roundtrip(hidden) && test.wait_agreement(bar));
    test.published.accepting = true;
    REQUIRE(activate("front") && desktop.keyboard_window() == front_id);

    // On and off are absolute, so a repeated request changes nothing. Windows
    // elsewhere change in place and leave the keyboard where it is.
    struct Mode {
        void (*on)(zwlr_foreign_toplevel_handle_v1 *);
        void (*off)(zwlr_foreign_toplevel_handle_v1 *);
        bool (Taskbar::Window::*shown)() const;
        bool seaside::WindowFlags::*flag;
    };
    const Mode maximize{
        [](auto *handle) { zwlr_foreign_toplevel_handle_v1_set_maximized(handle); },
        [](auto *handle) { zwlr_foreign_toplevel_handle_v1_unset_maximized(handle); },
        &Taskbar::Window::maximized, &seaside::WindowFlags::maximized};
    const Mode fullscreen{
        [](auto *handle) { zwlr_foreign_toplevel_handle_v1_set_fullscreen(handle, nullptr); },
        [](auto *handle) { zwlr_foreign_toplevel_handle_v1_unset_fullscreen(handle); },
        &Taskbar::Window::fullscreen, &seaside::WindowFlags::fullscreen};
    for (const auto &mode : {maximize, fullscreen}) {
        for (const auto &[title, id] :
             {std::pair{"front", front_id}, std::pair{"remote", remote_id},
              std::pair{"hidden", hidden_id}}) {
            const auto *window = bar.find(title);
            for (const bool enabled : {true, true, false, false}) {
                const bool repeated = windows.window_flags(id).*mode.flag == enabled;
                const auto placements = fixture.scene.snapshot().window_placements;
                (enabled ? mode.on : mode.off)(window->handle);
                REQUIRE(connection.roundtrip(bar.client) && test.wait_agreement(bar));
                REQUIRE((window->*mode.shown)() == enabled);
                REQUIRE(windows.window_flags(id).*mode.flag == enabled);
                REQUIRE(!repeated || fixture.scene.snapshot().window_placements == placements);
                REQUIRE(desktop.keyboard_window() == front_id && windows.focused_workspace() == 1);
                REQUIRE(windows.workspace_visible(*windows.workspace_on("right", 1)) &&
                        !windows.workspace_visible(3));
            }
        }
    }
    REQUIRE(connection.wait(hidden, [&] { return !hidden.configured.fullscreen; }));

    // Seaside has no minimize, and keeps a fullscreen window on its monitor.
    const auto *shown = bar.find("front");
    const auto dones = shown->dones;
    zwlr_foreign_toplevel_handle_v1_set_minimized(shown->handle);
    zwlr_foreign_toplevel_handle_v1_unset_minimized(shown->handle);
    auto *button = wl_compositor_create_surface(bar.client.compositor);
    zwlr_foreign_toplevel_handle_v1_set_rectangle(shown->handle, button, 1, 2, 3, 4);
    wl_surface_destroy(button);
    REQUIRE(test.settle(bar) && test.agrees(bar) && shown->dones == dones);
    zwlr_foreign_toplevel_handle_v1_set_fullscreen(shown->handle, bar.client.outputs[1]);
    REQUIRE(connection.roundtrip(bar.client) && test.wait_agreement(bar) && shown->fullscreen());
    REQUIRE(windows.window_output(front_id) == "left");
    zwlr_foreign_toplevel_handle_v1_unset_fullscreen(shown->handle);
    REQUIRE(connection.roundtrip(bar.client) && test.wait_agreement(bar));

    using Error = seaside::DesktopActionError;
    const auto unknown = desktop.set_window_fullscreen(9999, true);
    REQUIRE(!unknown && unknown.error() == Error::not_found);
    REQUIRE(desktop.set_window_maximized(front_id, true) == true);
    REQUIRE(desktop.set_window_maximized(front_id, true) == false);
    REQUIRE(desktop.set_window_maximized(front_id, false) == true && test.wait_agreement(bar));

    zwlr_foreign_toplevel_handle_v1_close(bar.handle("hidden"));
    REQUIRE(connection.roundtrip(bar.client));
    REQUIRE(connection.wait(hidden, [&] { return hidden.close_requested; }));
    REQUIRE(!front.close_requested && !remote.close_requested && bar.open() == 3);
    hidden.destroy_window();
    REQUIRE(connection.roundtrip(hidden) && test.wait_agreement(bar) && bar.open() == 2);

    // An automated app gets a private seat. It cannot use it to take the screen.
    seaside::Automation automation(fixture.display, desktop, fixture.scene, {},
                                   test.seat.input.get());
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 2, "right")) && activate("front"));
    REQUIRE(automation.request(42, "automation.open", {{"window_id", remote_id}}));
    Client automated;
    automated.seat_index = 2;
    REQUIRE(connection.connect_sibling(automated, remote));
    REQUIRE(automated.seat && automated.seat_globals == 2);
    Taskbar inside;
    REQUIRE(inside.bind(remote));
    REQUIRE(connection.wait(remote, [&] { return inside.open() == 2 && inside.settled(); }));
    zwlr_foreign_toplevel_handle_v1_activate(inside.handle("remote"), automated.seat);
    REQUIRE(connection.roundtrip(remote) && desktop.keyboard_window() == front_id);
    REQUIRE(!windows.view(remote_id).visible);
    zwlr_foreign_toplevel_handle_v1_activate(inside.handle("remote"), remote.seat);
    REQUIRE(connection.roundtrip(remote) && desktop.keyboard_window() == remote_id);
    inside.release();
    automation.disconnect(42);
    REQUIRE(activate("front"));

    // Taskbars list a window launched into a hidden workspace, but the app
    // itself gets no window list.
    auto launched = std::make_shared<std::optional<seaside::WorkspaceLaunchResult>>();
    Client app;
    REQUIRE(connection.connect_background(app, 4, [launched](auto result) { *launched = result; }));
    REQUIRE(!app.window_list_global && !app.workspace_list_global && connection.open(app));
    xdg_toplevel_set_title(app.toplevel, "launched");
    REQUIRE(connection.attach(app, ordinary_width, ordinary_height, true, green));
    REQUIRE(*launched && launched->value());
    const auto app_id = *launched->value();
    REQUIRE(test.wait_agreement(bar) && bar.open() == 3 && !bar.find("launched")->active());
    REQUIRE(
        desktop.move_background_window(app_id, *windows.workspace_on("right", 4)).value_or(false));
    REQUIRE(test.wait_agreement(bar) &&
            bar.find("launched")->outputs == std::set{bar.client.outputs[1]});
    zwlr_foreign_toplevel_handle_v1_set_maximized(bar.handle("launched"));
    REQUIRE(connection.roundtrip(bar.client) && test.wait_agreement(bar));
    REQUIRE(bar.find("launched")->maximized() && desktop.keyboard_window() == front_id);
    REQUIRE(connection.wait(app, [&] { return app.configured.maximized; }));
    REQUIRE(!app.configured.activated);
    REQUIRE(activate("launched") && desktop.keyboard_window() == app_id);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_window_list_clients(const Fixture &fixture) {
    WindowListTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client one, two;
    WindowId one_id{}, two_id{};
    REQUIRE(test.map(one, one_id, "one"));
    Taskbar bar, stopping;
    auto leaving = std::make_unique<Taskbar>();
    REQUIRE(test.start_bar(bar) && test.start_bar(stopping) && test.start_bar(*leaving));

    // A stopped taskbar hears about no new windows, and another can vanish
    // with a request still in flight.
    zwlr_foreign_toplevel_manager_v1_stop(stopping.manager);
    REQUIRE(connection.wait(stopping.client, [&] { return stopping.finished; }));
    zwlr_foreign_toplevel_handle_v1_set_maximized(leaving->handle("one"));
    REQUIRE(wl_display_flush(leaving->client.display) >= 0);
    leaving.reset();
    REQUIRE(test.map(two, two_id, "two") && test.wait_agreement(bar));
    REQUIRE(connection.roundtrip(stopping.client) && stopping.windows.size() == 1);

    // Destroying the list closes every handle but leaves the client connected.
    test.published.clear();
    REQUIRE(connection.wait(bar.client, [&] { return bar.open() == 0; }));
    zwlr_foreign_toplevel_handle_v1_close(bar.windows.front()->handle);
    REQUIRE(connection.roundtrip(bar.client) && !one.close_requested);
    one.destroy_window();
    REQUIRE(connection.roundtrip(one) && connection.roundtrip(bar.client));
    REQUIRE(!test.desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

// A neighbour that never redraws delays a new tile, but not for long.
bool run_window_list_opening(const Fixture &fixture) {
    WindowListTest test(fixture);
    REQUIRE(test.start());
    Client one, two;
    WindowId one_id{};
    REQUIRE(test.map(one, one_id, "one"));
    Taskbar bar;
    REQUIRE(test.start_bar(bar) && test.connection.connect(two) && test.connection.open(two));
    xdg_toplevel_set_title(two.toplevel, "two");
    REQUIRE(test.connection.attach(two, ordinary_width, ordinary_height));
    REQUIRE(test.wait_agreement(bar) && bar.open() == 2);
    return true;
}

// Follows one window in the list that thumbnails use.
struct CaptureList {
    ~CaptureList() {
        if (handle) {
            ext_foreign_toplevel_handle_v1_destroy(handle);
        }
        if (list) {
            ext_foreign_toplevel_list_v1_destroy(list);
        }
    }
    void bind(const Client &client) {
        static const ext_foreign_toplevel_handle_v1_listener window_listener{
            .closed = [](void *, ext_foreign_toplevel_handle_v1 *) {},
            .done = [](void *, ext_foreign_toplevel_handle_v1 *) {},
            .title =
                [](void *data, ext_foreign_toplevel_handle_v1 *, const char *title) {
                    auto &self = *static_cast<CaptureList *>(data);
                    self.title = title;
                    ++self.titles;
                },
            .app_id = [](void *data, ext_foreign_toplevel_handle_v1 *,
                         const char *app_id) { static_cast<CaptureList *>(data)->app_id = app_id; },
            .identifier =
                [](void *data, ext_foreign_toplevel_handle_v1 *, const char *id) {
                    static_cast<CaptureList *>(data)->identifier = id;
                }};
        static const ext_foreign_toplevel_list_v1_listener listener{
            .toplevel =
                [](void *data, ext_foreign_toplevel_list_v1 *,
                   ext_foreign_toplevel_handle_v1 *handle) {
                    static_cast<CaptureList *>(data)->handle = handle;
                    ext_foreign_toplevel_handle_v1_add_listener(handle, &window_listener, data);
                },
            .finished = [](void *, ext_foreign_toplevel_list_v1 *) {}};
        list = static_cast<ext_foreign_toplevel_list_v1 *>(
            wl_registry_bind(client.registry, client.capture_list_global,
                             &ext_foreign_toplevel_list_v1_interface, 1));
        ext_foreign_toplevel_list_v1_add_listener(list, &listener, this);
    }

    ext_foreign_toplevel_list_v1 *list = nullptr;
    ext_foreign_toplevel_handle_v1 *handle = nullptr;
    std::string title, app_id, identifier;
    unsigned titles = 0;
};

// A window that rewrites its title without pause must not flood its listeners.
bool run_window_list_titles(const Fixture &fixture) {
    WindowListTest test(fixture);
    REQUIRE(test.start());
    const auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && fixture.scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                           capture->copy_manager()));
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, "first"));
    Taskbar bar;
    REQUIRE(test.start_bar(bar) && bar.client.capture_list_global);
    CaptureList thumbnails;
    thumbnails.bind(bar.client);
    REQUIRE(connection.wait(bar.client, [&] { return thumbnails.title == "first"; }));
    const auto &shown = *bar.windows.front();

    // One change arrives without waiting for a timer.
    xdg_toplevel_set_title(window.toplevel, "second");
    REQUIRE(connection.roundtrip(window) && test.settle(bar));
    REQUIRE(shown.title == "second" && thumbnails.title == "second");

    using Clock = std::chrono::steady_clock;
    const auto before = shown.titles;
    const auto thumbnails_before = thumbnails.titles;
    const auto start = Clock::now();
    unsigned changes = 0;
    while (Clock::now() - start < std::chrono::milliseconds(350)) {
        for (unsigned i = 0; i < 50; ++i) {
            xdg_toplevel_set_title(window.toplevel, std::to_string(++changes).c_str());
        }
        REQUIRE(connection.roundtrip(window) && connection.roundtrip(bar.client));
    }
    xdg_toplevel_set_title(window.toplevel, "last");
    xdg_toplevel_set_app_id(window.toplevel, "org.example.Last");
    REQUIRE(connection.roundtrip(window));
    REQUIRE(connection.wait(bar.client, [&] {
        return shown.title == "last" && shown.app_id == "org.example.Last" &&
               thumbnails.title == "last" && thumbnails.app_id == "org.example.Last";
    }));
    const auto passed = Clock::now() - start;
    const auto limit = static_cast<unsigned>(passed / seaside::UpdateLimiter::interval) + 1;
    REQUIRE(changes > 100 && shown.titles - before <= limit && shown.titles - before >= 3);
    REQUIRE(thumbnails.titles - thumbnails_before <= limit);

    // A waiting change does not outlive its window.
    xdg_toplevel_set_title(window.toplevel, "late");
    window.destroy_window();
    REQUIRE(connection.roundtrip(window));
    REQUIRE(connection.wait(bar.client, [&] { return bar.open() == 0; }));
    REQUIRE(!test.desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

// The session's socket on a desktop whose monitors are not configured.
struct SocketTest : WindowListTest {
    explicit SocketTest(const Fixture &fixture)
        : WindowListTest(fixture), outputs(drm, desktop), control(fixture.scene, desktop, outputs) {
    }
    ~SocketTest() {
        published.clear();
        if (fd >= 0) {
            close(fd);
        }
    }

    bool start() {
        REQUIRE(WindowListTest::start());
        REQUIRE(setenv("XDG_RUNTIME_DIR", runtime.path().c_str(), 1) == 0);
        auto created = seaside::IpcServer::create(
            fixture.scene.event_loop(), "wayland-0",
            [this](std::string_view method, const seaside::IpcJson &) -> seaside::IpcResult {
                control.publish_before(method, *ipc);
                return seaside::IpcJson{{"windows", control.windows()}};
            },
            [] {});
        REQUIRE(created);
        ipc = std::move(*created);
        desktop.on_projection([this] {
            if (!paused) {
                control.publish(*ipc);
            }
        });
        desktop.on_metadata([this](WindowId id) { control.publish_metadata(*ipc, id); });
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        sockaddr_un address{.sun_family = AF_UNIX, .sun_path = {}};
        REQUIRE(ipc->path().size() < sizeof(address.sun_path));
        std::ranges::copy(ipc->path(), address.sun_path);
        REQUIRE(connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0);
        return request("events.subscribe").has_value();
    }

    // Returns the result. Events that arrive before it stay in received.
    std::optional<seaside::IpcJson> request(std::string_view method) {
        const auto line = seaside::IpcJson{{"v", 1},
                                           {"id", ++last_request},
                                           {"method", method},
                                           {"params", seaside::IpcJson::object()}}
                              .dump() +
                          '\n';
        if (send(fd, line.data(), line.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(line.size())) {
            return std::nullopt;
        }
        std::optional<seaside::IpcJson> result;
        wait([&] {
            const auto reply = std::ranges::find_if(received, [&](const auto &record) {
                return record.contains("id") && record["id"] == last_request;
            });
            if (reply != received.end() && reply->at("ok") == true) {
                result = reply->at("result");
                received.erase(reply);
            }
            return result.has_value();
        });
        return result;
    }

    // Runs the session until the condition holds. Events collect in received.
    bool wait(const std::function<bool()> &condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!condition()) {
            wl_display_flush_clients(fixture.display);
            if (std::chrono::steady_clock::now() > deadline ||
                wl_event_loop_dispatch(fixture.scene.event_loop(), 5) < 0) {
                return false;
            }
            std::array<char, 4096> bytes;
            for (ssize_t size; (size = recv(fd, bytes.data(), bytes.size(), 0)) > 0;) {
                unread.append(bytes.data(), static_cast<std::size_t>(size));
            }
            for (std::size_t end; (end = unread.find('\n')) != std::string::npos;) {
                received.push_back(seaside::IpcJson::parse(unread.substr(0, end)));
                unread.erase(0, end + 1);
            }
        }
        return true;
    }
    // The data of every event with this name since the last clear.
    std::vector<seaside::IpcJson> events(std::string_view name) const {
        std::vector<seaside::IpcJson> found;
        for (const auto &record : received) {
            if (record.value("event", "") == name) {
                found.push_back(record.at("data"));
            }
        }
        return found;
    }
    bool wait_event(std::string_view name) {
        return wait([&] { return !events(name).empty(); });
    }
    seaside::IpcJson row(WindowId id) const {
        for (auto &window : control.windows()) {
            if (window.at("id") == id) {
                return window;
            }
        }
        return nullptr;
    }

    const seaside::test::Directory runtime;
    NoOutputs drm;
    seaside::OutputConfig outputs;
    seaside::SessionControl control;
    std::unique_ptr<seaside::IpcServer> ipc;
    // Like a session whose monitors are away.
    bool paused = false;
    int fd = -1;
    std::uint64_t last_request = 0;
    std::string unread;
    std::vector<seaside::IpcJson> received;
};

bool run_socket_metadata(const Fixture &fixture) {
    SocketTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, "first") && test.wait_event("window.mapped"));
    REQUIRE(test.events("window.metadata_changed").empty() && window.icon_global);
    const auto expect = [&](const seaside::IpcJson &expected) {
        REQUIRE(test.wait_event("window.metadata_changed"));
        const auto events = test.events("window.metadata_changed");
        REQUIRE(events.size() == 1 && events.front() == expected);
        auto row = test.row(id);
        for (const auto &[key, value] : expected.items()) {
            REQUIRE(row.at(key == "window_id" ? "id" : key) == value);
        }
        test.received.clear();
        return true;
    };
    seaside::IpcJson expected{{"window_id", id},
                              {"title", "second"},
                              {"app_id", "org.example.Window"},
                              {"icon_name", nullptr},
                              {"has_icon_bitmap", false}};
    test.received.clear();
    xdg_toplevel_set_title(window.toplevel, "second");
    REQUIRE(connection.roundtrip(window) && expect(expected));

    // Changes close together arrive as one event.
    xdg_toplevel_set_title(window.toplevel, "third");
    xdg_toplevel_set_app_id(window.toplevel, "org.example.Other");
    expected["title"] = "third";
    expected["app_id"] = "org.example.Other";
    REQUIRE(connection.roundtrip(window) && expect(expected));

    // An icon counts from the next commit. Setting the same one again is no change.
    auto *icons = static_cast<xdg_toplevel_icon_manager_v1 *>(wl_registry_bind(
        window.registry, window.icon_global, &xdg_toplevel_icon_manager_v1_interface, 1));
    const auto set_icon = [&](const char *name) {
        auto *icon = xdg_toplevel_icon_manager_v1_create_icon(icons);
        xdg_toplevel_icon_v1_set_name(icon, name);
        xdg_toplevel_icon_manager_v1_set_icon(icons, window.toplevel, icon);
        xdg_toplevel_icon_v1_destroy(icon);
        wl_surface_commit(window.surface);
        return connection.roundtrip(window);
    };
    expected["icon_name"] = "folder";
    REQUIRE(set_icon("folder") && expect(expected));
    REQUIRE(set_icon("folder"));
    xdg_toplevel_set_title(window.toplevel, "third");
    REQUIRE(connection.roundtrip(window));
    const auto quiet = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    REQUIRE(test.wait([&] { return std::chrono::steady_clock::now() > quiet; }));
    REQUIRE(test.events("window.metadata_changed").empty());
    xdg_toplevel_icon_manager_v1_destroy(icons);

    // Nothing follows the window's own end.
    xdg_toplevel_set_title(window.toplevel, "fourth");
    REQUIRE(connection.roundtrip(window) && test.wait_event("window.metadata_changed"));
    xdg_toplevel_set_title(window.toplevel, "late");
    window.destroy_window();
    REQUIRE(connection.roundtrip(window) && test.wait_event("window.destroyed"));
    REQUIRE(test.wait(
        [&] { return std::chrono::steady_clock::now() > quiet + std::chrono::milliseconds(300); }));
    REQUIRE(test.received.back().at("event") != "window.metadata_changed");
    REQUIRE(!test.desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

// What a query told must not become wrong without an event.
bool run_socket_queries(const Fixture &fixture) {
    SocketTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    const auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && fixture.scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                           capture->copy_manager()));
    Client window;
    WindowId id{};
    REQUIRE(test.map(window, id, "start") && test.wait_event("window.mapped"));
    const auto query = [&]() -> seaside::IpcJson {
        const auto result = test.request("query.windows");
        return result && result->at("windows").size() == 1 ? result->at("windows")[0] : nullptr;
    };

    // The title returns to the reported one after a query saw another.
    xdg_toplevel_set_title(window.toplevel, "first");
    REQUIRE(connection.roundtrip(window) && test.wait_event("window.metadata_changed"));
    test.received.clear();
    xdg_toplevel_set_title(window.toplevel, "second");
    REQUIRE(connection.roundtrip(window) && query()["title"] == "second");
    REQUIRE(test.events("window.metadata_changed").empty());
    xdg_toplevel_set_title(window.toplevel, "first");
    REQUIRE(connection.roundtrip(window) && test.wait_event("window.metadata_changed"));
    REQUIRE(test.events("window.metadata_changed").front()["title"] == "first");

    // The window hides and returns while nothing is reported.
    const auto old = query();
    test.received.clear();
    test.paused = true;
    wl_surface_attach(window.surface, nullptr, 0, 0);
    wl_surface_commit(window.surface);
    REQUIRE(connection.roundtrip(window));
    wl_surface_commit(window.surface);
    REQUIRE(connection.roundtrip(window) &&
            connection.attach(window, ordinary_width, ordinary_height, true, green));
    REQUIRE(test.desktop.windows().state().window(id)->mapped && test.received.empty());
    const auto fresh = query();
    REQUIRE(fresh["identifier"].is_string() && fresh["identifier"] != old["identifier"]);
    REQUIRE(test.events("window.unmapped").size() == 1);
    REQUIRE(test.events("window.mapped").size() == 1 &&
            test.events("window.mapped")[0]["identifier"] == fresh["identifier"]);

    // A window that only a query saw still gets its end reported.
    Client brief;
    WindowId brief_id{};
    REQUIRE(test.map(brief, brief_id, "brief"));
    REQUIRE(test.request("query.windows")->at("windows").size() == 2);
    brief.destroy_window();
    REQUIRE(connection.roundtrip(brief));
    test.paused = false;
    test.control.publish(*test.ipc);
    REQUIRE(test.wait_event("window.destroyed"));
    REQUIRE(test.events("window.destroyed").front()["window_id"] == brief_id);
    REQUIRE(!test.desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_socket_rows(const Fixture &fixture) {
    SocketTest test(fixture);
    REQUIRE(test.start());
    auto &desktop = test.desktop;
    auto &connection = test.connection;
    const auto capture = seaside::OutputCapture::create(fixture.display);
    REQUIRE(capture && fixture.scene.enable_window_capture(fixture.allocator, fixture.renderer,
                                                           capture->copy_manager()));
    // A new window arrives as a whole row.
    Client window, watcher;
    WindowId id{};
    REQUIRE(connection.connect(watcher) && watcher.capture_list_global);
    CaptureList thumbnails;
    thumbnails.bind(watcher);
    REQUIRE(connection.roundtrip(watcher));
    REQUIRE(test.map(window, id, "row") && test.wait_event("window.mapped"));
    auto row = test.row(id);
    row["window_id"] = row["id"];
    row.erase("id");
    REQUIRE(test.events("window.mapped") == std::vector{row});
    REQUIRE(row["title"] == "row" && row["output_id"] == "left" && row["mapped"] == true);
    REQUIRE(connection.wait(watcher, [&] { return !thumbnails.identifier.empty(); }));
    REQUIRE(row["identifier"] == thumbnails.identifier);

    // Its monitor follows the workspace, also while hidden and unplugged.
    const auto moved = [&](const char *output) {
        REQUIRE(test.wait([&] { return test.row(id)["output_id"] == output; }));
        REQUIRE(test.wait_event("window.changed"));
        const auto last = test.events("window.changed").back();
        REQUIRE(last["window_id"] == id && last["output_id"] == output);
        test.received.clear();
        return true;
    };
    test.received.clear();
    REQUIRE(desktop.action(workspace_on(ActionKind::move_to_workspace, 3, "right")) &&
            moved("right"));
    REQUIRE(desktop.action(workspace_on(ActionKind::workspace, 2, "right")));
    REQUIRE(!desktop.windows().view(id).visible && test.row(id)["output_id"] == "right");
    desktop.remove_output(part3_output_handle(test.right.get()));
    REQUIRE(moved("left"));
    desktop.remove_output(part3_output_handle(test.left.get()));
    REQUIRE(test.wait_event("window.changed") && test.row(id)["output_id"].is_null());
    REQUIRE(test.events("window.changed").back()["output_id"].is_null());

    // The thumbnail belongs to one mapping.
    test.received.clear();
    wl_surface_attach(window.surface, nullptr, 0, 0);
    wl_surface_commit(window.surface);
    REQUIRE(connection.roundtrip(window) && test.wait_event("window.unmapped"));
    REQUIRE(test.events("window.unmapped").front() ==
            (seaside::IpcJson{{"window_id", id}, {"workspace_id", 3}}));
    REQUIRE(test.row(id)["identifier"].is_null() && test.row(id)["mapped"] == false);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_window_list_after_display(const seaside::Config &config) {
    auto server = seaside::Server::create();
    REQUIRE(server && start_fixture_server(**server, false, nullptr));
    auto *display = (*server)->display();
    auto scene = seaside::Scene::create(display, (*server)->compositor());
    REQUIRE(scene);
    seaside::Desktop desktop(**scene, config);
    const Fixture fixture{display,
                          **scene,
                          desktop,
                          (*server)->backend(),
                          (*server)->allocator(),
                          (*server)->renderer()};
    PublishedLists published(fixture);
    REQUIRE(published.windows && published.workspaces);
    Client one;
    Taskbar bar;
    WorkspaceBar buttons;
    {
        auto output = fixture.output();
        REQUIRE(output);
        REQUIRE(desktop.add_output(part3_output_handle(output.get()), "only", output_bounds));
        Connection connection(display);
        REQUIRE(connection.connect(one) && connection.open(one));
        REQUIRE(connection.attach(one, ordinary_width, ordinary_height));
        REQUIRE(bar.start(connection));
        REQUIRE(connection.wait(bar.client, [&] { return bar.open() == 1 && bar.settled(); }));
        REQUIRE(buttons.start(connection));
        REQUIRE(connection.wait(buttons.client, [&] { return buttons.open() == 10; }));
        desktop.remove_output(part3_output_handle(output.get()));
    }
    server->reset();
    published.windows->sync();
    published.windows->update_metadata(1);
    published.workspaces->sync();
    return !desktop.failed();
}

struct WorkspaceListTest : WindowListTest {
    using WindowListTest::WindowListTest;

    // The bar has the ten workspaces of each monitor that is plugged in, each
    // with its monitor and current state.
    bool agrees(const WorkspaceBar &bar) const {
        const auto &windows = desktop.windows();
        std::set<const wlr_output *> owners;
        std::size_t listed = 0;
        for (const auto &[number, workspace] : windows.state().workspaces()) {
            const auto *owner = desktop.workspace_output_handle(number);
            const auto *shown = bar.find(number);
            if (!owner || !shown) {
                if (owner || shown) {
                    return false;
                }
                continue;
            }
            ++listed;
            const bool urgent = std::ranges::any_of(windows.state().windows(), [&](auto &entry) {
                return entry.second.mapped && entry.second.home_workspace == number &&
                       windows.window_flags(entry.first).attention;
            });
            const auto position = seaside::workspace_number(number);
            if (shown->name != std::to_string(position) ||
                shown->coordinates != std::vector{position} ||
                shown->capabilities != EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE ||
                shown->active() != windows.workspace_visible(number) || shown->urgent() != urgent ||
                !shown->group) {
                return false;
            }
            owners.insert(owner);
            const auto *monitor =
                bar.client.outputs[owner == handle(right) ? right_slot : left_slot];
            if (!monitor || shown->group->removed || shown->group->capabilities != 0U ||
                shown->group->outputs != std::set{const_cast<wl_output *>(monitor)}) {
                return false;
            }
        }
        return bar.open() == listed && bar.open_groups() == owners.size() && !bar.pending &&
               !bar.broken;
    }
    bool start_bar(WorkspaceBar &bar) { return bar.start(connection) && wait_agreement(bar); }
    bool wait_agreement(WorkspaceBar &bar) {
        return connection.wait(bar.client, [&] { return agrees(bar); });
    }
    // Sends what the bar queued and checks that it learns the outcome.
    bool commit(WorkspaceBar &bar) {
        ext_workspace_manager_v1_commit(bar.manager);
        return connection.roundtrip(bar.client) && wait_agreement(bar);
    }
    bool activate(WorkspaceBar &bar, std::size_t id) {
        bar.activate(id);
        return commit(bar);
    }

    bool plug(Output &output, WorkspaceBar &bar) {
        // The client keeps a new monitor in its first free slot.
        const bool is_left = &output == &left;
        const auto free = std::ranges::find(bar.client.outputs, nullptr);
        (is_left ? left_slot : right_slot) = free - bar.client.outputs.begin();
        output = fixture.output();
        REQUIRE(output &&
                desktop.add_output(handle(output), is_left ? "left" : "right",
                                   is_left ? output_bounds : WindowRect{160, 0, 160, 90}));
        return wait_agreement(bar);
    }
    bool unplug(Output &output, WorkspaceBar &bar) {
        auto &bound = bar.client.outputs[&output == &left ? left_slot : right_slot];
        desktop.remove_output(handle(output));
        REQUIRE(wait_agreement(bar));
        output.reset();
        REQUIRE(connection.roundtrip(bar.client) && agrees(bar));
        wl_output_destroy(std::exchange(bound, nullptr));
        return true;
    }

    // Asks for attention as an app without the keyboard does.
    bool ask(Client &client) {
        const xdg_activation_token_v1_listener listener{.done = token_created};
        std::string token;
        auto *request = xdg_activation_v1_get_activation_token(client.activation);
        xdg_activation_token_v1_add_listener(request, &listener, &token);
        xdg_activation_token_v1_set_surface(request, client.surface);
        xdg_activation_token_v1_commit(request);
        const bool issued = connection.wait(client, [&] { return !token.empty(); });
        xdg_activation_token_v1_destroy(request);
        REQUIRE(issued);
        xdg_activation_v1_activate(client.activation, token.c_str(), client.surface);
        return connection.roundtrip(client);
    }

    static wlr_output *handle(const Output &output) {
        return output ? part3_output_handle(output.get()) : nullptr;
    }

    std::size_t left_slot = 0, right_slot = 1;
};

bool run_workspace_list_monitors(const Fixture &fixture) {
    WorkspaceListTest test(fixture);
    auto &desktop = test.desktop;
    const auto &windows = desktop.windows();
    test.left.reset();
    test.right.reset();
    REQUIRE(test.seat.start() && test.published.workspaces);
    WorkspaceBar bar;
    const auto group_of = [&](std::size_t id) { return bar.at(id).group; };
    const auto on = [&](const Output &output, std::size_t number) -> std::size_t {
        return *windows.workspace_on(&output == &test.left ? "left" : "right",
                                     static_cast<seaside::WorkspaceId>(number));
    };

    // Without a monitor there are no workspaces to show.
    REQUIRE(test.start_bar(bar) && bar.groups.empty() && bar.open() == 0);
    REQUIRE(test.plug(test.left, bar) && bar.open_groups() == 1 && bar.open() == 10);
    REQUIRE(bar.at(1).active() && group_of(1) == group_of(10));

    // A second monitor brings ten of its own, in a group of its own.
    REQUIRE(desktop.action(action(ActionKind::workspace, 8)) && test.wait_agreement(bar));
    REQUIRE(test.plug(test.right, bar) && bar.open_groups() == 2 && bar.open() == 20);
    const auto right_1 = on(test.right, 1);
    REQUIRE(group_of(1) == group_of(10) && group_of(right_1) == group_of(on(test.right, 10)) &&
            group_of(1) != group_of(right_1));
    REQUIRE(bar.at(8).active() && bar.at(right_1).active() && bar.at(right_1).name == "1");
    const auto *lower = group_of(1);
    desktop.set_primary_output("right");
    REQUIRE(test.wait_agreement(bar) && group_of(1) == lower);
    desktop.set_primary_output("left");
    REQUIRE(test.wait_agreement(bar) && group_of(1) == lower);

    // Moving or resizing a monitor changes no workspace.
    const auto dones = bar.dones;
    REQUIRE(desktop.update_output(test.handle(test.right), {160, 0, 120, 90}));
    REQUIRE(test.connection.roundtrip(bar.client) && bar.dones == dones);

    // An unplugged monitor's workspaces and group go, and come back with it.
    REQUIRE(test.unplug(test.right, bar) && bar.open_groups() == 1 && group_of(8) == lower);
    REQUIRE(bar.open() == 10 && !bar.find(right_1));
    REQUIRE(test.plug(test.right, bar) && bar.find(right_1) && test.unplug(test.left, bar));
    REQUIRE(bar.open_groups() == 1 && bar.open() == 10 && lower->removed && !bar.find(1));
    REQUIRE(test.unplug(test.right, bar) && bar.open_groups() == 0 && bar.open() == 0);

    // Plug, unplug and switch in changing order. A bar started late agrees too.
    for (unsigned round = 0; round < 24; ++round) {
        auto &first = round & 1 ? test.left : test.right;
        auto &second = round & 1 ? test.right : test.left;
        REQUIRE(test.plug(first, bar) && test.activate(bar, on(first, round % 10 + 1)));
        REQUIRE(test.plug(second, bar));
        REQUIRE(test.activate(bar, on(round & 4 ? first : second, (round * 7) % 10 + 1)));
        if (round % 8 == 0) {
            WorkspaceBar late;
            REQUIRE(late.start(test.connection) && test.connection.wait(late.client, [&] {
                return !late.pending && late.open() == 20 && late.open_groups() == 2;
            }));
        }
        REQUIRE(test.unplug(round & 2 ? first : second, bar));
        REQUIRE(test.unplug(round & 2 ? second : first, bar));
    }
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_workspace_list_states(const Fixture &fixture) {
    WorkspaceListTest test(fixture);
    REQUIRE(test.start());
    auto &desktop = test.desktop;
    Client one, two;
    WindowId one_id{}, two_id{};
    REQUIRE(test.map(one, one_id, "one") && test.map(two, two_id, "two"));
    WorkspaceBar bar;
    REQUIRE(test.start_bar(bar));
    const auto urgent = [&] {
        std::set<std::size_t> marked;
        for (std::size_t id = 1; id <= seaside::workspace_count; ++id) {
            if (bar.at(id).urgent()) {
                marked.insert(id);
            }
        }
        return marked;
    };
    using Ids = std::set<std::size_t>;

    // A window can ask while its workspace is shown, and stays marked until it
    // gets the keyboard.
    REQUIRE(test.ask(one) && test.wait_agreement(bar) && urgent() == Ids{1} && bar.at(1).active());
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(test.wait_agreement(bar) && urgent() == Ids{1} && !bar.at(1).active());
    REQUIRE(test.ask(two) && test.wait_agreement(bar) && urgent() == Ids{1});
    REQUIRE(desktop.move_background_window(one_id, 9).value_or(false));
    REQUIRE(test.wait_agreement(bar) && urgent() == (Ids{1, 9}));
    REQUIRE(desktop.focus_window(one_id).value_or(false));
    REQUIRE(test.wait_agreement(bar) && urgent() == Ids{1} && bar.at(9).active());
    two.destroy_window();
    REQUIRE(test.connection.roundtrip(two) && test.wait_agreement(bar) && urgent().empty());

    // The scratchpad is not listed. While it covers the primary monitor, no
    // workspace is shown there.
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)));
    REQUIRE(desktop.focus_window(one_id));
    REQUIRE(desktop.action(action(ActionKind::move_to_scratchpad)));
    REQUIRE(desktop.action(action(ActionKind::workspace, 2)) && test.ask(one));
    REQUIRE(desktop.windows().window_flags(one_id).attention);
    REQUIRE(test.wait_agreement(bar) && urgent().empty() && bar.at(2).active());
    REQUIRE(desktop.action(action(ActionKind::toggle_scratchpad)) && test.wait_agreement(bar));
    for (std::size_t id = 1; id <= 5; ++id) {
        REQUIRE(!bar.at(id).active());
    }
    REQUIRE(desktop.action(action(ActionKind::toggle_scratchpad)) && test.wait_agreement(bar));
    REQUIRE(bar.at(2).active());
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_workspace_list_requests(const Fixture &fixture) {
    WorkspaceListTest test(fixture);
    REQUIRE(test.start());
    auto &desktop = test.desktop;
    auto &connection = test.connection;
    const auto &windows = desktop.windows();
    Client one;
    WindowId one_id{};
    REQUIRE(test.map(one, one_id, "one"));
    WorkspaceBar bar;
    REQUIRE(test.start_bar(bar));

    // Requests wait for the commit.
    bar.activate(3);
    REQUIRE(connection.roundtrip(bar.client) && windows.focused_workspace() == 1);
    REQUIRE(test.commit(bar) && windows.focused_workspace() == 3 && !desktop.keyboard_window());
    REQUIRE(test.activate(bar, 1) && desktop.keyboard_window() == one_id);
    // The other monitor keeps its workspace, and one commit can set both.
    const std::size_t right_2 = *windows.workspace_on("right", 2);
    const std::size_t right_4 = *windows.workspace_on("right", 4);
    REQUIRE(test.activate(bar, right_2) && windows.focused_workspace() == right_2 &&
            bar.at(1).active());
    bar.activate(right_4);
    bar.activate(4);
    REQUIRE(test.commit(bar) && windows.focused_workspace() == 4 && bar.at(right_4).active());
    // Activating a shown workspace moves the focus to its monitor.
    REQUIRE(test.activate(bar, right_4) && windows.focused_workspace() == right_4 &&
            bar.at(4).active());

    // Nothing else is offered, so nothing else happens.
    const auto dones = bar.dones;
    ext_workspace_handle_v1_deactivate(bar.at(4).handle);
    ext_workspace_handle_v1_remove(bar.at(4).handle);
    ext_workspace_handle_v1_assign(bar.at(4).handle, bar.at(right_4).group->handle);
    ext_workspace_group_handle_v1_create_workspace(bar.at(4).group->handle, "eleventh");
    REQUIRE(test.commit(bar) && bar.dones == dones && bar.workspaces.size() == 20);

    // The session ignores requests while it starts and stops.
    test.published.accepting = false;
    REQUIRE(test.activate(bar, 2) && windows.focused_workspace() == right_4 && bar.dones == dones);
    test.published.accepting = true;
    REQUIRE(test.activate(bar, 2) && windows.focused_workspace() == 2);

    // Activating a workspace puts the scratchpad away.
    REQUIRE(desktop.action(action(ActionKind::toggle_scratchpad)) && test.wait_agreement(bar));
    REQUIRE(windows.focused_workspace() == seaside::scratchpad_workspace && !bar.at(2).active());
    REQUIRE(test.activate(bar, 2) && windows.focused_workspace() == 2 && bar.at(2).active());

    // The monitor, its group and its workspaces can go while requests wait
    // for their commit, and then do nothing.
    const auto &going = bar.at(*windows.workspace_on("right", 3));
    ext_workspace_handle_v1_assign(bar.at(2).handle, bar.at(right_4).group->handle);
    ext_workspace_handle_v1_activate(going.handle);
    REQUIRE(connection.roundtrip(bar.client) && test.unplug(test.right, bar));
    REQUIRE(test.commit(bar) && windows.focused_workspace() == 2 && bar.open_groups() == 1);
    REQUIRE(!desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_workspace_list_clients(const Fixture &fixture) {
    WorkspaceListTest test(fixture);
    REQUIRE(test.start());
    auto &connection = test.connection;
    const auto &windows = test.desktop.windows();
    WorkspaceBar bar, stopping;
    auto leaving = std::make_unique<WorkspaceBar>();
    REQUIRE(test.start_bar(bar) && test.start_bar(stopping) && test.start_bar(*leaving));

    // A stopped bar hears nothing more. Another can vanish with requests queued.
    ext_workspace_manager_v1_stop(stopping.manager);
    REQUIRE(connection.wait(stopping.client, [&] { return !stopping.manager; }));
    leaving->activate(5);
    REQUIRE(connection.roundtrip(leaving->client));
    leaving.reset();
    REQUIRE(test.activate(bar, 4) && windows.focused_workspace() == 4);
    stopping.activate(5);
    REQUIRE(connection.roundtrip(stopping.client) && stopping.at(1).active());
    REQUIRE(windows.focused_workspace() == 4 && !stopping.pending);

    // Destroying the list removes everything but leaves the client connected.
    bar.activate(2);
    REQUIRE(connection.roundtrip(bar.client));
    auto *removed = bar.at(3).handle;
    test.published.clear();
    REQUIRE(connection.wait(
        bar.client, [&] { return bar.open() == 0 && bar.open_groups() == 0 && !bar.pending; }));
    ext_workspace_handle_v1_activate(removed);
    ext_workspace_manager_v1_commit(bar.manager);
    REQUIRE(connection.roundtrip(bar.client) && !bar.broken && windows.focused_workspace() == 4);
    REQUIRE(!test.desktop.failed() && !fixture.scene.snapshot().failed);
    return true;
}

bool run_binding_reload(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    const auto &windows = desktop.windows();
    auto output = fixture.output();
    REQUIRE(output);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "reload", output_bounds));
    Connection connection(fixture.display);
    Client first, second;
    WindowId a{}, b{};
    REQUIRE(map_tiled(fixture, connection, first, a, 148, 78, 0, red));
    REQUIRE(map_tiled(fixture, connection, second, b, 69, 78, 0, blue));
    REQUIRE(wait_tiled(connection, first, 69, 78));
    REQUIRE(connection.attach_configured(first));
    const auto left = windows.view(a).geometry;
    const auto right = windows.view(b).geometry;

    const seaside::test::Directory directory;
    const seaside::ConfigPaths paths{directory.path() / "config.toml",
                                     directory.path() / "state/last-good.toml"};
    const seaside::ConfigStore store;
    const std::string initial = "[window]\ngaps_outer=4\ngaps_inner=6\n";
    REQUIRE(store.publish(paths.user, initial, seaside::PublishMode::create_user_file));
    seaside::LiveConfig *controller = nullptr;
    auto reload = seaside::LiveConfig::create(
        wl_display_get_event_loop(fixture.display), store, paths,
        seaside::load_startup_config(store, paths), {}, {},
        [&](seaside::LiveConfig::Change change, const auto &) {
            if (change == seaside::LiveConfig::Change::committed) {
                // The production session projects the committed binding map here.
                desktop.apply_config(controller->transaction().active());
            }
        });
    REQUIRE(reload);
    controller = reload->get();

    REQUIRE(begin_drag(fixture, b, BTN_LEFT, right.x + 6, 45));
    desktop.motion(20, 45);
    REQUIRE(!windows.view(b).tile_layout && windows.view(a).geometry.width == 148);
    const auto replacement = directory.path() / "editor.tmp";
    REQUIRE(static_cast<bool>(std::ofstream(replacement) << initial << "[keybinds]\n"));
    std::filesystem::rename(replacement, paths.user);
    REQUIRE(connection.wait(second,
                            [&] { return (*reload)->transaction().active().keybinds.empty(); }));
    REQUIRE(windows.view(a).geometry == left && windows.view(b).geometry == right);
    REQUIRE(wait_tiled(connection, second, right.width, right.height));

    desktop.button(0, BTN_LEFT, false, super, 20, 45);
    desktop.motion(27, 45);
    REQUIRE(windows.view(a).geometry == left && windows.view(b).geometry == right);
    REQUIRE(!desktop.button(b, BTN_LEFT, true, super, right.x + 6, 45));
    REQUIRE(!desktop.failed());
    return true;
}

} // namespace

extern "C" void __wrap_wlr_scene_subsurface_tree_set_clip(wlr_scene_node *node,
                                                          const wlr_box *box) {
    if (ClipTrace::active) {
        ClipTrace::active->nodes.push_back(node);
    }
    __real_wlr_scene_subsurface_tree_set_clip(node, box);
}

extern "C" wlr_scene_rect *__wrap_wlr_scene_rect_create(wlr_scene_tree *parent, int width,
                                                        int height, const float color[4]) {
    return std::exchange(reject_next_rect, false)
               ? nullptr
               : __real_wlr_scene_rect_create(parent, width, height, color);
}

extern "C" int __wrap_wl_event_source_remove(wl_event_source *source) {
    if (auto *deadline = OpeningDeadline::active) {
        std::erase(deadline->timers, source);
    }
    return __real_wl_event_source_remove(source);
}

extern "C" int __wrap_wl_event_source_timer_update(wl_event_source *source, int delay) {
    if (auto *deadline = OpeningDeadline::active; deadline && delay == OpeningDeadline::delay) {
        ++deadline->arms;
        deadline->timers.push_back(source);
        return 0;
    }
    return __real_wl_event_source_timer_update(source, delay);
}

// Benchmarks reuse these fixtures from their own entry point.
#ifndef SEASIDE_PART4_NO_MAIN
int main(int argc, char **argv) {
    auto config = seaside::default_config();
    if (argc == 1) {
        config.window.tiling = false;
        auto edge_drag = config;
        edge_drag.window.allow_edge_drag = true;
        return run_fixture(config, run_part4) && run_fixture(config, run_sparse_view_ids) &&
                       run_fixture(config, run_workspace_topology) &&
                       run_fixture(config, run_failure_report) &&
                       run_fixture(config, run_cross_output_cycle) &&
                       run_fixture(config, run_scratchpad) &&
                       run_fixture(config, run_floating_borders) &&
                       run_fixture(config, run_floating_resize_dialogs) &&
                       run_fixture(config, run_floating_resize_limits) &&
                       run_fixture(config, run_floating_delayed_commits) &&
                       run_fixture(config, run_floating_resize_edges) &&
                       run_fixture(config, run_paced_move) &&
                       run_fixture(edge_drag, run_paced_move_across_outputs) &&
                       run_fixture(config, run_client_gestures) &&
                       run_fixture(config, run_popup_shutdown<false>) &&
                       run_fixture(config, run_popup_shutdown<true>)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    const std::string_view scenario = argv[1];
    if ((argc == 3 && scenario == "scanout-transform-render-node") ||
        (argc == 2 && scenario == "scanout-transform")) {
        config.window.tiling = false;
        config.window.gaps_outer = config.window.border_width = 0;
        return run_fixture(
                   config, [](const Fixture &f) { return run_scanout_transform(f, 6); }, false,
                   SceneSetup::tty_order, argc == 3 ? argv[2] : nullptr) &&
                       (argc == 3 ||
                        run_fixture(config,
                                    [](const Fixture &f) { return run_scanout_transform(f, 4); }))
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "background-acceptance") {
        config.window.tiling = false;
        return run_fixture(config, run_background_acceptance) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 4 && scenario == "monitor-screenshot") {
        return run_fixture(config,
                           [&](const Fixture &fixture) {
                               return run_monitor_screenshot(fixture, argv[2], argv[3]);
                           })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "background-automation") {
        config.window.tiling = false;
        return run_fixture(config, run_background_automation) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 4 && scenario == "x11-automation") {
        config.window.tiling = false;
        config.window.titlebars = false;
        return run_fixture(config,
                           [&](const Fixture &fixture) {
                               try {
                                   // Meson passes paths relative to the build directory.
                                   const auto bridge = std::filesystem::absolute(argv[2]);
                                   const auto client = std::filesystem::absolute(argv[3]);
                                   return run_x11_automation(fixture, bridge.c_str(),
                                                             client.c_str());
                               } catch (const std::exception &exception) {
                                   std::fprintf(stderr, "%s\n", exception.what());
                                   return false;
                               }
                           })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 3 && scenario == "wayland-input") {
        config.window.tiling = false;
        return run_fixture(
                   config,
                   [&](const Fixture &fixture) { return run_wayland_input(fixture, argv[2]); })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "workspace-launch") {
        auto tiled = config;
        tiled.window.gaps_outer = 0;
        tiled.window.gaps_inner = 0;
        tiled.window.border_width = 0;
        config.window.tiling = false;
        return run_fixture(config, run_workspace_launch) &&
                       run_fixture(config, run_workspace_globals) &&
                       run_fixture(config, run_parting_frames) &&
                       run_fixture(config, run_suspended_xwayland) &&
                       run_fixture(config, run_suspended_size) &&
                       run_fixture(tiled, run_hidden_tile_configures)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "sandboxed-app") {
        return run_fixture(config, run_sandboxed_app) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "rounded-corners") {
        config.window.tiling = false;
        config.window.corner_radius = 12;
        return run_fixture(config, run_rounded_corners) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "titlebars") {
        return run_fixture(config, run_titlebars) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "layer-shell") {
        config.window.gaps_outer = 0;
        config.window.gaps_inner = 0;
        config.window.border_width = 0;
        return run_fixture(config, run_unplug_with_hidden_surface<Cover::window>) &&
                       run_fixture(config, run_unplug_with_hidden_surface<Cover::layer>) &&
                       run_fixture(config, run_unplug_with_hidden_surface<Cover::overlay>) &&
                       run_fixture(config, run_layer_shell)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "overlays-over-fullscreen") {
        config.window.tiling = false;
        return run_fixture(config,
                           [&](const Fixture &fixture) {
                               return run_overlays_over_fullscreen(fixture, config);
                           })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "fullscreen-stability") {
        config.window.gaps_outer = 0;
        config.window.gaps_inner = 0;
        config.window.border_width = 0;
        return run_fixture(config, run_fullscreen_work_area) &&
                       run_fixture(config, run_layer_changes_over_fullscreen)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 3 && scenario == "projection-drm") {
        config.window.tiling = false;
        return setenv("WLR_RENDER_DRM_DEVICE", argv[2], 1) == 0 &&
                       setenv("WLR_RENDERER", "gles2", 1) == 0 &&
                       run_fixture(config, run_projection_drm, true)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 4 && scenario == "viewport-drm") {
        config.window.tiling = false;
        return (std::string_view(argv[3]) == "gles2" || std::string_view(argv[3]) == "vulkan") &&
                       setenv("WLR_RENDER_DRM_DEVICE", argv[2], 1) == 0 &&
                       setenv("WLR_RENDERER", argv[3], 1) == 0 &&
                       run_viewport_checks(config, true, SceneSetup::server_first) &&
                       run_viewport_checks(config, true, SceneSetup::tty_order)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "projection-sync") {
        config.window.tiling = false;
        for (auto test : {SyncCase::applied, SyncCase::cached, SyncCase::live_detach}) {
            if (!run_fixture(config,
                             [test](const Fixture &f) { return run_projection_sync(f, test); }))
                return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }
    if (argc == 2 && scenario == "fullscreen-aspect") {
        config.window.tiling = false;
        return run_viewport_checks(config, false, SceneSetup::server_first) ? EXIT_SUCCESS
                                                                            : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "native-viewport") {
        config.window.tiling = false;
        return run_fixture(config, run_native_crop_edges, false, SceneSetup::tty_order) &&
                       run_fixture(config, run_rounded_crop, false, SceneSetup::tty_order) &&
                       run_viewport_checks(config, false, SceneSetup::tty_order) &&
                       run_fixture(config, run_fractional_viewport<true>, false,
                                   SceneSetup::watch_after_map)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "fullscreen-confinement") {
        config.window.tiling = false;
        auto stretch = config;
        stretch.render.fullscreen_aspect = seaside::FullscreenAspect::stretch;
        return run_fixture(config,
                           [](const Fixture &fixture) {
                               return run_fullscreen_confinement(fixture, 320, 180, 160, true);
                           }) &&
                       run_fixture(config,
                                   [](const Fixture &fixture) {
                                       return run_fullscreen_confinement(fixture, 60, 60, 195);
                                   }) &&
                       run_fixture(stretch,
                                   [](const Fixture &fixture) {
                                       return run_fullscreen_confinement(fixture, 320, 320, 160);
                                   })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "fullscreen-lock") {
        config.window.tiling = false;
        return run_fixture(config, run_fullscreen_lock) &&
                       run_fixture(config, run_lock_around_compositor_drag)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "fullscreen-lock-cycle") {
        config.window.tiling = false;
        return run_fixture(config,
                           [](const Fixture &fixture) {
                               return run_fullscreen_lock_cycle(fixture, false);
                           }) &&
                       run_fixture(config,
                                   [](const Fixture &fixture) {
                                       return run_fullscreen_lock_cycle(fixture, true);
                                   })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "window-stacking") {
        config.window.tiling = false;
        config.window.gaps_outer = 0;
        config.window.gaps_inner = 0;
        config.window.border_width = 0;
        auto scrolling = config;
        scrolling.window.layout = seaside::Layout::scrolling;
        return run_fixture(config, run_ordinary_focus_placement) &&
                       run_fixture(config, run_fullscreen_alpha) &&
                       run_fixture(config, run_window_stacking) &&
                       run_fixture(scrolling, run_window_stacking)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "attention") {
        config.window.tiling = false;
        return run_fixture(config, run_attention) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "window-list") {
        const auto tiled = config;
        config.window.tiling = false;
        return run_fixture(config, run_window_list_details) &&
                       run_fixture(config, run_window_list_monitors) &&
                       run_fixture(config, run_window_list_requests) &&
                       run_fixture(config, run_window_list_clients) &&
                       run_fixture(tiled, run_window_list_opening) &&
                       run_fixture(config, run_window_list_titles) &&
                       run_window_list_after_display(config)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "workspace-list") {
        config.window.tiling = false;
        return run_fixture(config, run_workspace_list_monitors) &&
                       run_fixture(config, run_workspace_list_states) &&
                       run_fixture(config, run_workspace_list_requests) &&
                       run_fixture(config, run_workspace_list_clients)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "socket-windows") {
        config.window.tiling = false;
        return run_fixture(config, run_socket_metadata) && run_fixture(config, run_socket_rows) &&
                       run_fixture(config, run_socket_queries)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "binding-reload") {
        config.window.gaps_outer = 4;
        config.window.gaps_inner = 6;
        return run_fixture(config, run_binding_reload) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "dwindle") {
        auto transaction = config;
        transaction.window.gaps_outer = 0;
        transaction.window.gaps_inner = 0;
        transaction.window.border_width = 0;
        auto edge_drag = transaction;
        edge_drag.window.allow_edge_drag = true;
        auto floating_edge_drag = edge_drag;
        floating_edge_drag.window.tiling = false;
        config.window.gaps_outer = 4;
        config.window.gaps_inner = 6;
        return run_fixture(config, run_dwindle) && run_fixture(edge_drag, run_edge_drag) &&
                       run_fixture(floating_edge_drag, run_edge_preview_family) &&
                       run_fixture(transaction, run_tile_popup) &&
                       run_fixture(transaction, run_opening_transaction) &&
                       run_fixture(transaction, run_workspace_during_opening) &&
                       run_fixture(transaction, run_reversed_tile_maps) &&
                       run_fixture(transaction, run_late_neighbor_after_close) &&
                       run_fixture(transaction,
                                   [&](const Fixture &fixture) {
                                       return run_remote_workspace_during_opening(fixture,
                                                                                  transaction);
                                   }) &&
                       run_fixture(transaction, run_pending_opening_focus) &&
                       run_fixture(transaction, run_superseded_opening) &&
                       run_fixture(transaction, run_alt_tab_during_opening) &&
                       run_fixture(transaction, run_fullscreen_idle_focus) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::right_first>) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::left_first>) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::right_ready>) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::left_ready>) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::remove_left>) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::close_right>) &&
                       run_fixture(transaction,
                                   run_overlapping_openings<OpeningFinish::close_focused>) &&
                       run_fixture(transaction, run_overlapping_openings<OpeningFinish::timeout>)
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "fixed-size") {
        config.window.gaps_outer = 0;
        config.window.gaps_inner = 0;
        config.window.border_width = 0;
        return run_fixture(
                   config,
                   [&](const Fixture &fixture) { return run_fixed_size_windows(fixture, config); })
                   ? EXIT_SUCCESS
                   : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "paused-resize") {
        config.window.gaps_outer = 4;
        config.window.gaps_inner = 6;
        config.window.border_width = 0;
        return run_fixture(config, run_paused_client_resize) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (argc == 2 && scenario == "scrolling") {
        config.window.layout = seaside::Layout::scrolling;
        config.window.gaps_outer = 0;
        config.window.gaps_inner = 0;
        config.window.border_width = 0;
        return run_fixture(config, run_scrolling) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    std::fprintf(stderr, "Unknown desktop fixture scenario: %s\n", argv[1]);
    return EXIT_FAILURE;
}
#endif
