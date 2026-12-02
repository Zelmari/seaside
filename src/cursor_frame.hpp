#pragma once

#include <vector>
#include <wayland-server-core.h>

struct wlr_output;
struct wlr_output_cursor;
struct wlr_surface;

namespace seaside {

// Per-output snapshot. wlroots retains ownership of the callbacks, so a
// discarded flip leaves them eligible for the next submission on any output.
class CursorFrame {
  public:
    CursorFrame() = default;
    ~CursorFrame() { discard(); }
    CursorFrame(const CursorFrame &) = delete;
    CursorFrame &operator=(const CursorFrame &) = delete;

    static void record_callback_batch(wlr_surface *surface) noexcept;
    void submit(const wlr_output_cursor &cursor, bool showing, wlr_surface *surface) noexcept;
    bool visible_motion() const noexcept;
    void present(wlr_output *output, wlr_surface *current_surface, const timespec &when) noexcept;
    void discard() noexcept;

  private:
    struct Callback {
        wl_listener destroy;
        wl_resource *resource;
    };
    static void callback_destroy(wl_listener *, void *) noexcept;
    static void surface_destroy(wl_listener *, void *) noexcept;

    wl_listener destroy_{};
    wlr_surface *surface_ = nullptr;
    std::vector<Callback> callbacks_;
    struct Position {
        int x, y;
        bool visible;
    } submitted_{}, presented_{};
};

} // namespace seaside
