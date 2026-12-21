#pragma once

#include <wayland-server-core.h>

extern "C" {
#include <wlr/types/wlr_seat.h>
}

namespace seaside {

// Write events already queued for the clients that receive input, without
// waiting for wl_display_run to flush every client at the top of its next
// iteration. wl_client_flush leaves a full or broken socket to that flush,
// which alone may disconnect a client; a disconnect here could unmap a view
// in the middle of frame handling.
inline void flush_focused_clients(const wlr_seat *seat) noexcept {
    if (!seat) {
        return;
    }
    const wlr_seat_client *pointer = seat->pointer_state.focused_client;
    const wlr_seat_client *keyboard = seat->keyboard_state.focused_client;
    if (pointer) {
        wl_client_flush(pointer->client);
    }
    if (keyboard && keyboard != pointer) {
        wl_client_flush(keyboard->client);
    }
}

} // namespace seaside
