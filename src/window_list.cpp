#include "window_list.hpp"

#include "automation_seat_visibility.hpp"
#include "desktop.hpp"
#include "window_capture.hpp"
#include "wlr_compat.hpp"

#include <cstring>
#include <new>
#include <type_traits>

extern "C" {
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_seat.h>
}

namespace seaside {
namespace {

template <typename Owner> struct Listener {
    wl_listener listener{};
    Owner *owner = nullptr;

    void connect(wl_signal &signal, Owner &target, wl_notify_func_t notify) noexcept {
        owner = &target;
        listener.notify = notify;
        wl_signal_add(&signal, &listener);
    }
    static Owner &from(wl_listener *listener) noexcept {
        static_assert(std::is_standard_layout_v<Listener>);
        Listener *source = wl_container_of(listener, source, listener);
        return *source->owner;
    }
};

struct ListedWindow {
    ListedWindow(Desktop &desktop, const std::function<bool()> &accepts_requests, WindowId id,
                 wlr_foreign_toplevel_manager_v1 *manager)
        : desktop(desktop), accepts_requests(accepts_requests), id(id),
          handle(wlr_foreign_toplevel_handle_v1_create(manager)) {
        if (!handle) {
            throw std::bad_alloc();
        }
        // Seaside has no minimized state and draws no minimize animation, so
        // request_minimize and set_rectangle have no listener.
        activate.connect(handle->events.request_activate, *this, on_activate);
        close.connect(handle->events.request_close, *this, on_close);
        maximize.connect(handle->events.request_maximize, *this, on_maximize);
        fullscreen.connect(handle->events.request_fullscreen, *this, on_fullscreen);
    }
    ~ListedWindow() {
        for (auto *request : {&activate, &close, &maximize, &fullscreen}) {
            wl_list_remove(&request->listener.link);
        }
        wlr_foreign_toplevel_handle_v1_destroy(handle);
    }
    ListedWindow(const ListedWindow &) = delete;
    ListedWindow &operator=(const ListedWindow &) = delete;

    static void on_activate(wl_listener *listener, void *data) noexcept {
        const auto &window = Listener<ListedWindow>::from(listener);
        const auto *event = static_cast<wlr_foreign_toplevel_handle_v1_activated_event *>(data);
        // An automation seat must not move the user's focus.
        if (window.accepts_requests() &&
            !AutomationSeatVisibility::private_global(event->seat->global)) {
            (void)window.desktop.focus_window(window.id);
        }
    }
    static void on_close(wl_listener *listener, void *) noexcept {
        const auto &window = Listener<ListedWindow>::from(listener);
        if (window.accepts_requests()) {
            Action action{};
            action.kind = ActionKind::close_window;
            (void)window.desktop.dispatch(action, 0, window.id);
        }
    }
    static void on_maximize(wl_listener *listener, void *data) noexcept {
        const auto &window = Listener<ListedWindow>::from(listener);
        const auto *event = static_cast<wlr_foreign_toplevel_handle_v1_maximized_event *>(data);
        if (window.accepts_requests()) {
            (void)window.desktop.set_window_maximized(window.id, event->maximized);
        }
    }
    static void on_fullscreen(wl_listener *listener, void *data) noexcept {
        // Like an app's own request, this keeps the window on its monitor.
        const auto &window = Listener<ListedWindow>::from(listener);
        const auto *event = static_cast<wlr_foreign_toplevel_handle_v1_fullscreen_event *>(data);
        if (window.accepts_requests()) {
            (void)window.desktop.set_window_fullscreen(window.id, event->fullscreen);
        }
    }

    void send_metadata() const noexcept {
        // Unlike the other setters, these send the same value again.
        const auto metadata = desktop.scene().window_metadata(id);
        char text[SEASIDE_WINDOW_TEXT_SIZE];
        seaside_window_sanitize_text(text, metadata.title);
        if (!handle->title || std::strcmp(handle->title, text) != 0) {
            wlr_foreign_toplevel_handle_v1_set_title(handle, text);
        }
        seaside_window_sanitize_text(text, metadata.app_id);
        if (!handle->app_id || std::strcmp(handle->app_id, text) != 0) {
            wlr_foreign_toplevel_handle_v1_set_app_id(handle, text);
        }
    }

    void send_output() const noexcept {
        auto *output = desktop.window_output_handle(id);
        wlr_foreign_toplevel_handle_v1_output *entered, *next;
        wl_list_for_each_safe(entered, next, &handle->outputs, link) {
            if (entered->output != output) {
                wlr_foreign_toplevel_handle_v1_output_leave(handle, entered->output);
            }
        }
        if (output) {
            wlr_foreign_toplevel_handle_v1_output_enter(handle, output);
        }
    }

    Desktop &desktop;
    const std::function<bool()> &accepts_requests;
    WindowId id;
    wlr_foreign_toplevel_handle_v1 *handle;
    Listener<ListedWindow> activate, close, maximize, fullscreen;
};

} // namespace

struct WindowListState {
    WindowListState(Desktop &desktop, wlr_foreign_toplevel_manager_v1 *manager,
                    std::function<bool()> accepts_requests) noexcept
        : desktop(desktop), accepts_requests(std::move(accepts_requests)), manager(manager) {
        manager_destroy.connect(manager->events.destroy, *this, on_manager_destroy);
    }
    ~WindowListState() { detach(); }
    WindowListState(const WindowListState &) = delete;
    WindowListState &operator=(const WindowListState &) = delete;

    static void on_manager_destroy(wl_listener *listener, void *) noexcept {
        Listener<WindowListState>::from(listener).detach();
    }

    // The display owns the manager and can go first.
    void detach() noexcept {
        if (manager) {
            windows.clear();
            wl_list_remove(&manager_destroy.listener.link);
            manager = nullptr;
        }
    }

    Desktop &desktop;
    std::function<bool()> accepts_requests;
    wlr_foreign_toplevel_manager_v1 *manager;
    std::map<WindowId, ListedWindow> windows;
    Listener<WindowListState> manager_destroy;
};

WindowList::WindowList(std::unique_ptr<WindowListState> state) noexcept
    : state_(std::move(state)) {}

WindowList::~WindowList() noexcept = default;

std::unique_ptr<WindowList> WindowList::create(wl_display *display, Desktop &desktop,
                                               std::function<bool()> accepts_requests) noexcept
    try {
    auto *manager = wlr_foreign_toplevel_manager_v1_create(display);
    if (!manager) {
        return nullptr;
    }
    auto list = std::unique_ptr<WindowList>(new WindowList(
        std::make_unique<WindowListState>(desktop, manager, std::move(accepts_requests))));
    list->sync();
    return list;
} catch (...) {
    return nullptr;
}

void WindowList::sync() noexcept try {
    auto &listed = state_->windows;
    if (!state_->manager) {
        return;
    }
    const auto &desktop = state_->desktop;
    const auto &windows = desktop.windows();
    std::erase_if(listed, [&](const auto &entry) {
        const auto *window = windows.state().window(entry.first);
        return !window || !window->mapped;
    });
    for (const auto &[id, window] : windows.state().windows()) {
        if (window.mapped && !listed.contains(id)) {
            listed.try_emplace(id, state_->desktop, state_->accepts_requests, id, state_->manager)
                .first->second.send_metadata();
        }
    }
    // Every handle exists by now, so a dialog can name its parent.
    for (const auto &[id, window] : listed) {
        const auto flags = windows.window_flags(id);
        const auto parent = listed.find(windows.parent(id).value_or(0));
        wlr_foreign_toplevel_handle_v1_set_parent(
            window.handle, parent == listed.end() ? nullptr : parent->second.handle);
        window.send_output();
        wlr_foreign_toplevel_handle_v1_set_maximized(window.handle, flags.maximized);
        wlr_foreign_toplevel_handle_v1_set_fullscreen(window.handle, flags.fullscreen);
        wlr_foreign_toplevel_handle_v1_set_activated(window.handle,
                                                     desktop.keyboard_window() == id);
    }
} catch (...) {
    // Out of memory. The next projection tries again.
}

void WindowList::update_metadata(WindowId id) noexcept {
    if (const auto window = state_->windows.find(id); window != state_->windows.end()) {
        window->second.send_metadata();
    }
}

} // namespace seaside
