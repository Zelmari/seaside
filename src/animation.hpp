#ifndef SEASIDE_ANIMATION_HPP
#define SEASIDE_ANIMATION_HPP

#include <cstdint>

namespace seaside::animation {

enum class Curve { linear, ease_out_cubic, ease_out_quint, ease_out_expo };

// Progress through the curve for a time fraction, both from 0 to 1.
double ease(Curve curve, double t) noexcept;

struct Box {
    double x = 0, y = 0, width = 0, height = 0;
    bool operator==(const Box &) const = default;
};

// What the compositor draws for a window: where it is and how opaque.
struct Visual {
    Box box;
    double alpha = 1;
    bool operator==(const Visual &) const = default;
};

Visual mix(const Visual &from, const Visual &to, double progress) noexcept;
// The box scaled by factor about its centre.
Box scaled(const Box &box, double factor) noexcept;

// One interpolation from a visual to a target over a duration. Times are
// monotonic nanoseconds. A track never jumps: retargeting starts from what
// the track shows at that moment.
class Track {
  public:
    void start(const Visual &from, const Visual &to, std::uint64_t now, std::uint64_t duration,
               Curve curve) noexcept;
    // Continue from the current visual towards a new target.
    void retarget(const Visual &to, std::uint64_t now, std::uint64_t duration,
                  Curve curve) noexcept;
    Visual sample(std::uint64_t now) const noexcept;
    bool running(std::uint64_t now) const noexcept;
    bool active() const noexcept { return active_; }
    void stop() noexcept { active_ = false; }
    const Visual &target() const noexcept { return to_; }

  private:
    Visual from_, to_;
    std::uint64_t start_ = 0, duration_ = 0;
    Curve curve_ = Curve::ease_out_cubic;
    bool active_ = false;
};

// Milliseconds after the speed multiplier, in nanoseconds. Zero disables.
std::uint64_t scaled_duration(std::uint32_t milliseconds, double speed) noexcept;

} // namespace seaside::animation

#endif
