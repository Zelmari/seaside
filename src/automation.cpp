#include "automation.hpp"

#include "automation_seat_visibility.hpp"
#include "desktop.hpp"
#include "scene.hpp"
#include "tty_input.hpp"
#include "wlr_compat.hpp"

#include <algorithm>
#include <bitset>
#include <chrono>
#include <limits>
#include <linux/input-event-codes.h>
#include <linux/sockios.h>
#include <span>
#include <sys/ioctl.h>
#include <sys/socket.h>

extern "C" {
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
}

namespace seaside {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto device_timeout = std::chrono::seconds(2);
constexpr wlr_keyboard_impl keyboard_impl{.name = "Seaside automation", .led_update = nullptr};

enum class Availability { ready, awaiting_devices, paused, target_lost, unsupported_client };

const char *state_name(Availability state) {
    switch (state) {
    case Availability::ready:
        return "ready";
    case Availability::awaiting_devices:
        return "awaiting_devices";
    case Availability::paused:
        return "paused";
    case Availability::target_lost:
        return "target_lost";
    case Availability::unsupported_client:
        return "unsupported_client";
    }
    return "internal_error";
}

std::unexpected<IpcError> error(std::string code, std::string reason) {
    return std::unexpected(IpcError{std::move(code), std::move(reason)});
}

std::uint32_t timestamp() noexcept {
    return static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count());
}

bool same_tree(wlr_surface *root, wlr_surface *surface) noexcept {
    while (surface) {
        surface = wlr_surface_get_root_surface(surface);
        if (surface == root) {
            return true;
        }
        auto *popup = wlr_xdg_popup_try_from_wlr_surface(surface);
        surface = popup ? popup->parent : nullptr;
    }
    return false;
}

// libwayland disconnects a client that no longer reads its events once the
// socket is full. Input for a slow client has to wait long before that, also
// because the bridge handles the user's own input to X11 windows in turn.
bool backlogged(wl_client *client) noexcept {
    const int fd = wl_client_get_fd(client);
    int unread = 0, capacity = 0;
    socklen_t size = sizeof(capacity);
    return ioctl(fd, SIOCOUTQ, &unread) == 0 &&
           getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, &size) == 0 && unread > capacity / 8;
}

std::unexpected<IpcError> busy() {
    return error(std::string(ipc_busy), "The app does not keep up with its input");
}

} // namespace

struct Automation::Connection {
    Connection(wl_client *peer, WindowId window, WindowId root, const TtyInput *physical, bool x11)
        : visibility(std::in_place, peer), client(peer), id(window), family(root), input(physical),
          x11(x11) {}

    ~Connection() { retire(); }

    bool initialize(wl_display *display, const char *name) noexcept {
        std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> context(
            xkb_context_new(XKB_CONTEXT_NO_FLAGS), xkb_context_unref);
        // X11 clients look keycodes up in the layout they already have, the user's.
        const auto *physical = x11 && input ? wlr_seat_get_keyboard(input->seat()) : nullptr;
        std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)> keymap(
            physical && physical->keymap ? xkb_keymap_ref(physical->keymap)
            : context
                ? xkb_keymap_new_from_names(context.get(), nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS)
                : nullptr,
            xkb_keymap_unref);
        if (!keymap || !(seat = wlr_seat_create(display, name))) {
            return false;
        }
        visibility->set_global(seat->global);
        wlr_keyboard_init(&keyboard, &keyboard_impl, "Seaside automation");
        if (!wlr_keyboard_set_keymap(&keyboard, keymap.get())) {
            return false;
        }
        wlr_keyboard_set_repeat_info(&keyboard, 0, 0);
        wlr_seat_set_keyboard(seat, &keyboard);
        wlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
        return true;
    }

    bool devices_bound() const noexcept {
        const auto *bound = wlr_seat_client_for_wl_client(seat, client);
        return bound && !wl_list_empty(&bound->pointers) && !wl_list_empty(&bound->keyboards);
    }

    void key(std::uint32_t code, bool pressed) noexcept {
        wlr_keyboard_key_event event{.time_msec = timestamp(),
                                     .keycode = code,
                                     .update_state = true,
                                     .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                                      : WL_KEYBOARD_KEY_STATE_RELEASED};
        wlr_keyboard_notify_key(&keyboard, &event);
        wlr_seat_keyboard_notify_key(seat, event.time_msec, code, event.state);
        wlr_seat_keyboard_notify_modifiers(seat, &keyboard.modifiers);
    }

    void button(std::uint32_t code, bool pressed) noexcept {
        wlr_seat_pointer_notify_button(seat, timestamp(), code,
                                       pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                               : WL_POINTER_BUTTON_STATE_RELEASED);
        buttons.set(code - BTN_MOUSE, pressed);
        wlr_seat_pointer_notify_frame(seat);
    }

    void release() noexcept {
        if (!seat) {
            return;
        }
        for (auto code = BTN_MOUSE; code <= BTN_TASK; ++code) {
            if (buttons.test(code - BTN_MOUSE)) {
                button(code, false);
            }
        }
        while (keyboard.num_keycodes) {
            key(keyboard.keycodes[0], false);
        }
        if (wlr_seat_pointer_has_grab(seat)) {
            wlr_seat_pointer_end_grab(seat);
        }
        if (wlr_seat_keyboard_has_grab(seat)) {
            wlr_seat_keyboard_end_grab(seat);
        }
        wlr_seat_pointer_notify_clear_focus(seat);
        wlr_seat_keyboard_notify_clear_focus(seat);
        position.reset();
        pointer_window.reset();
        keyboard_window.reset();
    }

    void retire() noexcept {
        if (seat) {
            release();
            wlr_seat_destroy(seat);
            wlr_keyboard_finish(&keyboard);
            seat = nullptr;
        }
        visibility.reset();
    }

    IpcResult send_key(WindowId window, wlr_surface *root, std::uint32_t code, bool pressed) {
        if (!xkb_keymap_key_get_name(keyboard.keymap, code + 8)) {
            return error("invalid_args", "The automation keyboard has no such key");
        }
        const auto keys = std::span(keyboard.keycodes, keyboard.num_keycodes);
        const bool held = std::ranges::find(keys, code) != keys.end();
        if (held == pressed || (pressed && keys.size() == WLR_KEYBOARD_KEYS_CAP)) {
            return error("invalid_state", "Keyboard press and release must alternate");
        }
        if (!same_tree(root, seat->keyboard_state.focused_surface)) {
            if (keyboard.num_keycodes || wlr_seat_keyboard_has_grab(seat)) {
                return error("input_held", "Release held keys before changing the keyboard target");
            }
            wlr_seat_keyboard_notify_enter(seat, root, keyboard.keycodes, keyboard.num_keycodes,
                                           &keyboard.modifiers);
        }
        keyboard_window = window;
        key(code, pressed);
        return IpcJson{{"sent", true}};
    }

    IpcResult send_pointer(std::string_view method, WindowId window, wlr_surface *root,
                           const IpcJson &params) {
        auto *toplevel = wlr_xdg_toplevel_try_from_wlr_surface(root);
        double x = params.at("x").get<double>(), y = params.at("y").get<double>();
        double dx = 0, dy = 0;
        if (params.value("relative", false)) {
            // The motion is not limited, but the pointer stays inside the window.
            const double width = root->current.width, height = root->current.height;
            const auto last =
                position && pointer_window == window ? *position : std::pair{width / 2, height / 2};
            dx = std::exchange(x, std::clamp(last.first + x, 0.0, std::max(width - 1, 0.0)));
            dy = std::exchange(y, std::clamp(last.second + y, 0.0, std::max(height - 1, 0.0)));
        } else if (method == "automation.move" && position && pointer_window == window) {
            dx = x - position->first;
            dy = y - position->second;
        }
        double sx = 0, sy = 0;
        auto *surface = wlr_xdg_surface_surface_at(toplevel->base, x, y, &sx, &sy);
        if (!surface || !same_tree(root, surface)) {
            return error("outside_target",
                         "The point does not hit an input surface of this window");
        }
        if (buttons.any() && seat->pointer_state.focused_surface != surface) {
            return error("input_held", "Release held buttons before changing the pointer target");
        }
        const auto code = params.value("button", std::uint32_t{0});
        const bool pressed = params.value("pressed", true);
        if ((method == "automation.click" && buttons.any()) ||
            (method == "automation.button" && buttons.test(code - BTN_MOUSE) == pressed)) {
            return error("invalid_state", "Pointer presses and releases must alternate");
        }
        // Focus the private keyboard before clicking so a client can take an
        // XDG popup grab without needing any physical keyboard focus. X11
        // games also ignore motion and scrolling until they are focused.
        if ((code || x11) && !keyboard.num_keycodes && !wlr_seat_keyboard_has_grab(seat)) {
            wlr_seat_keyboard_notify_enter(seat, root, keyboard.keycodes, keyboard.num_keycodes,
                                           &keyboard.modifiers);
            keyboard_window = window;
        }
        wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
        send_motion(surface, sx, sy, dx, dy);
        // Xwayland moves its pointer at the end of a frame, but presses at once.
        wlr_seat_pointer_notify_frame(seat);
        position = std::pair{x, y};
        pointer_window = window;
        if (method == "automation.scroll") {
            const auto axis = params.at("axis") == "vertical" ? WL_POINTER_AXIS_VERTICAL_SCROLL
                                                              : WL_POINTER_AXIS_HORIZONTAL_SCROLL;
            const int steps = params.at("steps").get<int>();
            wlr_seat_pointer_notify_axis(seat, timestamp(), axis, steps * 15.0, steps * 120,
                                         WL_POINTER_AXIS_SOURCE_WHEEL,
                                         WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
        }
        if (code) {
            button(code, pressed);
            if (method == "automation.click") {
                button(code, false);
            }
        } else {
            wlr_seat_pointer_notify_frame(seat);
        }
        return IpcJson{{"sent", true}};
    }

    void send_motion(wlr_surface *surface, double sx, double sy, double dx, double dy) noexcept {
        auto *constraints = input ? input->pointer_constraints() : nullptr;
        const auto *constraint =
            constraints
                ? wlr_pointer_constraints_v1_constraint_for_surface(constraints, surface, seat)
                : nullptr;
        const bool locked = constraint && constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED;
        auto *manager = input ? input->relative_pointers() : nullptr;
        // Xwayland takes absolute coordinates for raw motion unless the same
        // frame has relative motion as well, even if that is zero.
        if (manager && (dx != 0 || dy != 0 || (x11 && !locked))) {
            wlr_relative_pointer_manager_v1_send_relative_motion(
                manager, seat, std::uint64_t{timestamp()} * 1000, dx, dy, dx, dy);
        }
        if (locked) {
            wlr_seat_pointer_warp(seat, sx, sy);
            return;
        }
        if (x11) {
            // The client may have moved its pointer, so repeat a known position.
            constexpr double elsewhere = std::numeric_limits<std::int16_t>::min();
            wlr_seat_pointer_warp(seat, elsewhere, elsewhere);
        }
        wlr_seat_pointer_notify_motion(seat, timestamp(), sx, sy);
    }

    std::optional<AutomationSeatVisibility> visibility;
    wl_client *client;
    WindowId id;
    WindowId family;
    const TtyInput *input;
    bool x11;
    Clock::time_point deadline = Clock::now() + device_timeout;
    Availability state = Availability::awaiting_devices;
    bool was_ready = false;
    wlr_seat *seat = nullptr;
    wlr_keyboard keyboard{};
    std::bitset<BTN_TASK - BTN_MOUSE + 1> buttons;
    std::optional<WindowId> keyboard_window;
    std::optional<WindowId> pointer_window;
    // Where the pointer is in the root surface of its window.
    std::optional<std::pair<double, double>> position;
};

Automation::Automation(wl_display *display, Desktop &desktop, Scene &scene, IsXwayland is_xwayland,
                       const TtyInput *input)
    : display_(display), desktop_(desktop), scene_(scene), input_(input),
      physical_seat_(input ? input->seat() : nullptr), is_xwayland_(std::move(is_xwayland)),
      physical_pointer_{{{}, on_physical_focus}, this},
      physical_keyboard_{{{}, on_physical_focus}, this},
      physical_destroy_{{{}, on_physical_seat_destroy}, this} {
    if (physical_seat_) {
        wl_signal_add(&physical_seat_->pointer_state.events.focus_change,
                      &physical_pointer_.listener);
        wl_signal_add(&physical_seat_->keyboard_state.events.focus_change,
                      &physical_keyboard_.listener);
        wl_signal_add(&physical_seat_->events.destroy, &physical_destroy_.listener);
    }
}

Automation::~Automation() noexcept {
    unwatch_physical_seat();
}

void Automation::unwatch_physical_seat() noexcept {
    if (physical_seat_) {
        wl_list_remove(&physical_pointer_.listener.link);
        wl_list_remove(&physical_keyboard_.listener.link);
        wl_list_remove(&physical_destroy_.listener.link);
        physical_seat_ = nullptr;
    }
}

void Automation::on_physical_focus(wl_listener *listener, void *) noexcept {
    SeatListener *watch = wl_container_of(listener, watch, listener);
    watch->owner->projection_changed();
}

void Automation::on_physical_seat_destroy(wl_listener *listener, void *) noexcept {
    SeatListener *watch = wl_container_of(listener, watch, listener);
    watch->owner->unwatch_physical_seat();
}

bool Automation::in_use(WindowId family, const wl_client *client, bool x11) const {
    // A toolkit can share input focus across seats on a single connection. The
    // bridge keeps X11 clients apart, except for raw pointer motion: X11 sends
    // it to every client that asks, so two games cannot both capture a pointer.
    if (physical_seat_ && (!x11 || (input_ && input_->pointer_constrained()))) {
        const auto *keyboard = physical_seat_->keyboard_state.focused_client;
        const auto *pointer = physical_seat_->pointer_state.focused_client;
        if ((keyboard && keyboard->client == client) || (pointer && pointer->client == client)) {
            return true;
        }
    }
    const auto &windows = desktop_.windows();
    const auto &state = windows.state();
    const auto workspace = state.window(family)->home_workspace;
    if (windows.workspace_visible(workspace)) {
        return true;
    }
    for (auto member : state.workspace(workspace)->windows) {
        if ((member == family || windows.is_descendant(member, family)) &&
            (windows.view(member).visible || desktop_.keyboard_window() == member ||
             windows.focused_window() == member)) {
            return true;
        }
    }
    return false;
}

wlr_surface *Automation::target(const Connection &connection, WindowId id) const noexcept {
    const auto &windows = desktop_.windows();
    const auto *state = windows.state().window(id);
    if (!state || !state->mapped || windows.transient_root(id) != connection.family) {
        return nullptr;
    }
    auto *surface = scene_.window_surface(id);
    return surface && wl_resource_get_client(surface->resource) == connection.client ? surface
                                                                                     : nullptr;
}

void Automation::recheck(Connection &connection) const noexcept {
    if (!connection.seat) {
        return;
    }
    if (!target(connection, connection.id)) {
        connection.state = Availability::target_lost;
        connection.retire();
        return;
    }
    if (in_use(connection.family, connection.client, connection.x11)) {
        connection.state = Availability::paused;
        connection.release();
        return;
    }
    if (!connection.devices_bound()) {
        if (connection.x11 && connection.was_ready) {
            // The bridge took the keyboard back because the user is in
            // another window of the same X11 client.
            connection.state = Availability::paused;
            connection.release();
        } else if (connection.was_ready || Clock::now() >= connection.deadline) {
            connection.state = Availability::unsupported_client;
            connection.retire();
        } else {
            connection.state = Availability::awaiting_devices;
        }
        return;
    }
    if ((connection.pointer_window && (!target(connection, *connection.pointer_window) ||
                                       !connection.seat->pointer_state.focused_surface)) ||
        (connection.keyboard_window && (!target(connection, *connection.keyboard_window) ||
                                        !connection.seat->keyboard_state.focused_surface))) {
        connection.release();
    }
    connection.was_ready = true;
    connection.state = Availability::ready;
}

IpcResult Automation::open(int owner, WindowId id) {
    if (connections_.contains(owner)) {
        return error("already_open", "Cancel the existing automation connection first");
    }
    const auto *entry = desktop_.windows().state().window(id);
    auto *surface = scene_.window_surface(id);
    if (!entry || !entry->mapped || !surface) {
        return error("not_found", "No mapped window has that ID");
    }
    auto *client = wl_resource_get_client(surface->resource);
    pid_t pid = 0;
    wl_client_get_credentials(client, &pid, nullptr, nullptr);
    if (!wlr_xdg_toplevel_try_from_wlr_surface(surface)) {
        return error("unsupported_client", "Automation requires a toplevel window");
    }
    const bool x11 = is_xwayland_ && is_xwayland_(pid);
    const auto family = desktop_.windows().transient_root(id);
    if (in_use(family, client, x11)) {
        return error("paused",
                     "Automation requires a hidden family and an unfocused Wayland client");
    }
    for (const auto &[peer, connection] : connections_) {
        if (connection->seat && connection->client == client) {
            return error("already_open",
                         x11 ? "Another X11 window already has an automation seat"
                             : "This Wayland connection already has an automation seat");
        }
    }
    if (backlogged(client)) {
        return busy();
    }
    auto connection = std::make_unique<Connection>(client, id, family, input_, x11);
    // The bridge finds the X11 devices and the window of the seat by its name.
    const auto name = x11 ? "seaside-automation-" + std::to_string(++x11_seats_) + "-" +
                                std::to_string(wl_resource_get_id(surface->resource))
                          : std::string("seaside-automation");
    if (!connection->initialize(display_, name.c_str())) {
        return error("internal_error", "Could not create the private automation seat");
    }
    connections_.emplace(owner, std::move(connection));
    return IpcJson{{"state", "awaiting_devices"}, {"window_id", id}};
}

IpcResult Automation::request(int owner, std::string_view method, const IpcJson &params) {
    if (method == "automation.open") {
        return open(owner, params.at("window_id").get<WindowId>());
    }
    const auto found = connections_.find(owner);
    if (found == connections_.end()) {
        return error("not_found", "Open an automation connection first");
    }
    if (method == "automation.cancel") {
        connections_.erase(found);
        return IpcJson{{"cancelled", true}};
    }
    auto &connection = *found->second;
    recheck(connection);
    if (method == "automation.status") {
        return IpcJson{{"state", state_name(connection.state)}, {"window_id", connection.id}};
    }
    if (connection.state != Availability::ready) {
        return error(state_name(connection.state), "The automation seat is not ready for input");
    }
    const auto id = params.value("window_id", connection.id);
    auto *surface = target(connection, id);
    if (!surface) {
        return error("invalid_target", "The window must be mapped in the selected dialog family");
    }
    const auto frame = scene_.window_capture_frame_id(id);
    if (!frame || *frame != params.at("frame_id").get<std::uint64_t>()) {
        return error("stale_frame",
                     "Capture a fresh frame of the target window before sending input");
    }
    if (backlogged(connection.client)) {
        return busy();
    }
    if (method == "automation.key") {
        return connection.send_key(id, surface, params.at("keycode").get<std::uint32_t>(),
                                   params.at("pressed").get<bool>());
    }
    return connection.send_pointer(method, id, surface, params);
}

void Automation::disconnect(int owner) noexcept {
    connections_.erase(owner);
}

void Automation::release_all() noexcept {
    for (const auto &[owner, connection] : connections_) {
        connection->release();
    }
}

void Automation::projection_changed() noexcept {
    for (const auto &[owner, connection] : connections_) {
        recheck(*connection);
    }
}

} // namespace seaside
