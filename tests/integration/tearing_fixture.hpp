#ifndef SEASIDE_TEARING_FIXTURE_H
#define SEASIDE_TEARING_FIXTURE_H

#include "part8_frame_fault.hpp"
#include "tearing_mode.hpp"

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
    // Change the scene's tearing mode, as a settings update does. The first
    // frame after it presents in the new mode. The default is client.
    void set_tearing_mode(enum seaside_tearing_mode mode) noexcept;
    // Set the window's root surface content type (wp_content_type_v1_type).
    // It applies with the next present().
    bool set_content_type(uint32_t type) noexcept;
    // Advance the monotonic clock seen by the compositor. It does not run on
    // its own, so time-based behaviour is deterministic.
    static void advance_clock(uint64_t nanoseconds) noexcept;
    // Exchange pending client and compositor messages until both are idle.
    bool sync() noexcept;
    // Capabilities the fake device reports. Set before create(): they are
    // read when the output is added to the scene.
    static void set_drm_caps(bool atomic_interface, bool atomic_async, bool legacy_async) noexcept;
    // Add WLR_OUTPUT_STATE_* fields to the next scene builds, as a VRR,
    // gamma or mode change riding on a frame would. The model strips them.
    static void inject_state(uint32_t fields) noexcept;
    // Show the window's content on a subsurface whose own hint is async,
    // with the root surface's hint set to vsync.
    bool add_async_subsurface() noexcept;
    // Show a subsurface with this content type and no tearing hint over the
    // lower right of the window, leaving the root's content type unset.
    bool add_content_subsurface(uint32_t type) noexcept;
    // Add a second, ordinary headless output to the right of the first.
    struct wlr_output *add_output() noexcept;
    // Show a drag icon at layout position x, y, or remove it.
    bool show_drag_icon(int x, int y) noexcept;
    bool hide_drag_icon() noexcept;

    // Tell the scene that the first output shows a fullscreen window, as the
    // desktop does, and whether overlays stay visible above it.
    void set_fullscreen(bool overlays_shown) noexcept;
    // Open an 8 by 8 layer surface on an output and map it, with every pixel
    // transparent if asked. Without a buffer it stays unmapped.
    enum class LayerContent { none, transparent, opaque };
    bool open_layer(struct wlr_output *output, uint32_t layer, LayerContent content) noexcept;
    // Blur whatever is behind the open layer surface, as its client asks.
    bool blur_layer() noexcept;
    // Unmap the layer surface by detaching its buffer, or destroy it.
    bool unmap_layer() noexcept;
    bool close_layer() noexcept;

    struct State;

  private:
    explicit TearingFixture(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> state_;
};

#endif
