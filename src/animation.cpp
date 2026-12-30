#include "animation.hpp"

#include <cmath>

namespace seaside::animation {

double ease(Curve curve, double t) noexcept {
    if (!(t > 0)) {
        return 0;
    }
    if (t >= 1) {
        return 1;
    }
    const double rest = 1 - t;
    switch (curve) {
    case Curve::linear:
        return t;
    case Curve::ease_out_cubic:
        return 1 - rest * rest * rest;
    case Curve::ease_out_quint:
        return 1 - rest * rest * rest * rest * rest;
    case Curve::ease_out_expo:
        // Normalised so the curve still ends exactly at 1.
        return (1 - std::exp2(-10 * t)) / (1 - std::exp2(-10.0));
    }
    return t;
}

static double lerp(double from, double to, double progress) noexcept {
    return from + (to - from) * progress;
}

Visual mix(const Visual &from, const Visual &to, double progress) noexcept {
    return {{lerp(from.box.x, to.box.x, progress), lerp(from.box.y, to.box.y, progress),
             lerp(from.box.width, to.box.width, progress),
             lerp(from.box.height, to.box.height, progress)},
            lerp(from.alpha, to.alpha, progress)};
}

Box scaled(const Box &box, double factor) noexcept {
    const double width = box.width * factor, height = box.height * factor;
    return {box.x + (box.width - width) / 2, box.y + (box.height - height) / 2, width, height};
}

void Track::start(const Visual &from, const Visual &to, std::uint64_t now, std::uint64_t duration,
                  Curve curve) noexcept {
    from_ = from;
    to_ = to;
    start_ = now;
    duration_ = duration;
    curve_ = curve;
    active_ = duration > 0 && from != to;
}

void Track::retarget(const Visual &to, std::uint64_t now, std::uint64_t duration,
                     Curve curve) noexcept {
    start(sample(now), to, now, duration, curve);
}

Visual Track::sample(std::uint64_t now) const noexcept {
    if (!active_ || now >= start_ + duration_) {
        return to_;
    }
    const double t = now <= start_ ? 0 : (double)(now - start_) / (double)duration_;
    return mix(from_, to_, ease(curve_, t));
}

bool Track::running(std::uint64_t now) const noexcept {
    return active_ && now < start_ + duration_;
}

std::uint64_t scaled_duration(std::uint32_t milliseconds, double speed) noexcept {
    if (!milliseconds || !(speed > 0)) {
        return 0;
    }
    return (std::uint64_t)std::llround((double)milliseconds * 1e6 / speed);
}

} // namespace seaside::animation
