#ifndef SEASIDE_WAYLAND_LISTENER_HPP
#define SEASIDE_WAYLAND_LISTENER_HPP

#include <type_traits>
#include <wayland-server-core.h>

namespace seaside {

// Finds the object a signal was connected for. The owner removes the link.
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

} // namespace seaside
#endif
