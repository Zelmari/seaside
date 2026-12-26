#ifndef SEASIDE_LOCK_SCENE_HPP
#define SEASIDE_LOCK_SCENE_HPP

#include <cstdint>
#include <memory>

struct wlr_output;
struct wlr_output_event_present;
struct wlr_scene_output;
struct wlr_session_lock_surface_v1;
struct wlr_surface;

namespace seaside {

struct LockSceneState;

// The picture of a locked session: a plain colour with the lock screen's
// surfaces on top. It is a scene of its own, so a desktop node cannot end up in
// it, and it is made anew for every lock, so no frame starts from old pixels.
class LockScene final {
  public:
    static std::unique_ptr<LockScene> create() noexcept;
    ~LockScene() noexcept;
    LockScene(const LockScene &) = delete;
    LockScene &operator=(const LockScene &) = delete;

    // Without a lock screen the plain colour is a visible one, so the monitor
    // doesn't look switched off.
    void set_abandoned(bool abandoned) noexcept;

    bool add_output(wlr_output *output, int x, int y) noexcept;
    // Follows the output's position, size and power.
    void update_output(wlr_output *output, int x, int y) noexcept;
    void remove_output(wlr_output *output) noexcept;
    // Null for an output that was never added.
    wlr_scene_output *viewport(const wlr_output *output) const noexcept;

    bool add_surface(wlr_session_lock_surface_v1 *surface) noexcept;
    // Finds the surface below the point, or places *surface if it is set.
    bool surface_at(double x, double y, wlr_surface *&surface, double &sx,
                    double &sy) const noexcept;
    // Null for a surface that isn't part of the lock screen on a known output.
    wlr_output *surface_output(wlr_surface *surface) const noexcept;
    // The lock surface that should have the keyboard, preferring one output.
    wlr_surface *keyboard_surface(const wlr_output *preferred) const noexcept;

    // Whether each output has shown a frame of this scene, or is dark.
    void frame_committed(const wlr_output *output, std::uint32_t sequence) noexcept;
    void frame_presented(const wlr_output *output, const wlr_output_event_present &event) noexcept;
    bool covers_every_output() const noexcept;
    // Tries to blank the outputs that keep showing something older. It returns
    // true if the output went dark, even if it is on again.
    void blank_uncovered(bool (*blank)(wlr_output *output, void *data), void *data) noexcept;

  private:
    explicit LockScene(std::unique_ptr<LockSceneState> state) noexcept;
    std::unique_ptr<LockSceneState> state_;
};

} // namespace seaside
#endif
