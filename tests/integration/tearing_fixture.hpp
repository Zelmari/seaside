#ifndef SEASIDE_TEARING_FIXTURE_H
#define SEASIDE_TEARING_FIXTURE_H

#include "part8_frame_fault.hpp"

#include <memory>
#include <stdint.h>

struct seaside_scene_bridge;
struct wl_surface;
struct wlr_output;

// A headless compositor with one output that reports itself as a DRM output
// with asynchronous page flips, and an in-process client showing one
// fullscreen window that asks for asynchronous presentation. part8_async
// models the kernel. Frames are driven explicitly: present() commits a new
// client buffer, delivers one vblank and then lets any retry run.
class TearingFixture {
  public:
    struct Frame {
        unsigned builds; // scene renders or scanout builds for this client buffer
        bool late;       // the first attempt ended without sending frame_done
        bool async;      // the presented commit was asynchronous
    };

    static std::unique_ptr<TearingFixture> create() noexcept;
    ~TearingFixture() noexcept;
    TearingFixture(const TearingFixture &) = delete;
    TearingFixture &operator=(const TearingFixture &) = delete;

    struct wlr_output *output() const noexcept;
    struct seaside_scene_bridge *scene() const noexcept;
    struct wl_surface *surface() const noexcept;
    bool present(Frame *frame) noexcept;
    // Move the hardware cursor by one pixel, or swap its image for a
    // transparent one as a pointer lock does. Marks the kernel model dirty.
    bool move_cursor() noexcept;
    bool hide_cursor(bool hidden) noexcept;
    // Choose the presentation hint of the window's root surface.
    bool set_async_hint(bool async) noexcept;
    // Drop and re-establish the tearing candidate, as a policy change does.
    bool reset_candidate() noexcept;
    // Advance the monotonic clock seen by the compositor. It does not run on
    // its own, so time-based behaviour is deterministic.
    static void advance_clock(uint64_t nanoseconds) noexcept;
    // Exchange pending client and compositor messages until both are idle.
    bool sync() noexcept;

    struct State;

  private:
    explicit TearingFixture(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> state_;
};

#endif
