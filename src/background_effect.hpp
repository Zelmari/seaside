#ifndef SEASIDE_BACKGROUND_EFFECT_HPP
#define SEASIDE_BACKGROUND_EFFECT_HPP

#include <memory>
#include <pixman.h>

struct wl_display;
struct wlr_surface;

namespace seaside {

struct BackgroundEffectState;

// Lets bars and other clients ask for blur behind parts of a surface through
// ext_background_effect_v1. It only keeps what they asked for, in step with
// their commits; the scene draws it. Belongs to the display thread.
class BackgroundEffect final {
  public:
    static std::unique_ptr<BackgroundEffect> create(wl_display *display) noexcept;
    ~BackgroundEffect() noexcept;
    BackgroundEffect(const BackgroundEffect &) = delete;
    BackgroundEffect &operator=(const BackgroundEffect &) = delete;

    // Tells clients whether blur works at the moment. It starts out as false.
    void set_blur(bool available) noexcept;

  private:
    explicit BackgroundEffect(std::unique_ptr<BackgroundEffectState> state) noexcept;
    std::unique_ptr<BackgroundEffectState> state_;
};

// Where the surface wants blur, in its own coordinates and not yet cut to its
// size. Null if it never said, which differs from an empty region.
const pixman_region32_t *background_blur_region(const wlr_surface *surface) noexcept;

} // namespace seaside
#endif
