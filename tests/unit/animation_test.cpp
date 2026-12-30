#include "animation.hpp"

#include <gtest/gtest.h>

namespace {

using namespace seaside::animation;

constexpr std::uint64_t ms = 1000000;

TEST(Animation, CurvesStartAtZeroAndEndAtOne) {
    for (const auto curve :
         {Curve::linear, Curve::ease_out_cubic, Curve::ease_out_quint, Curve::ease_out_expo}) {
        EXPECT_DOUBLE_EQ(ease(curve, 0), 0);
        EXPECT_DOUBLE_EQ(ease(curve, 1), 1);
        EXPECT_DOUBLE_EQ(ease(curve, -1), 0);
        EXPECT_DOUBLE_EQ(ease(curve, 2), 1);
        double last = 0;
        for (int step = 1; step <= 100; ++step) {
            const double value = ease(curve, step / 100.0);
            EXPECT_GE(value, last);
            last = value;
        }
    }
}

TEST(Animation, EaseOutCurvesLeadLinearProgress) {
    EXPECT_DOUBLE_EQ(ease(Curve::linear, 0.5), 0.5);
    EXPECT_DOUBLE_EQ(ease(Curve::ease_out_cubic, 0.5), 0.875);
    EXPECT_GT(ease(Curve::ease_out_quint, 0.5), ease(Curve::ease_out_cubic, 0.5));
    EXPECT_GT(ease(Curve::ease_out_expo, 0.5), ease(Curve::ease_out_cubic, 0.5));
}

TEST(Animation, MixesBoxesAndAlpha) {
    const Visual from{{0, 0, 100, 50}, 0};
    const Visual to{{100, 200, 300, 150}, 1};
    EXPECT_EQ(mix(from, to, 0), from);
    EXPECT_EQ(mix(from, to, 1), to);
    EXPECT_EQ(mix(from, to, 0.5), (Visual{{50, 100, 200, 100}, 0.5}));
}

TEST(Animation, ScalesAboutTheCentre) {
    EXPECT_EQ(scaled({100, 100, 200, 100}, 0.5), (Box{150, 125, 100, 50}));
    EXPECT_EQ(scaled({10, 20, 30, 40}, 1), (Box{10, 20, 30, 40}));
}

TEST(Animation, TrackRunsForItsDuration) {
    Track track;
    EXPECT_FALSE(track.active());
    track.start({{0, 0, 10, 10}, 1}, {{100, 0, 10, 10}, 1}, 1000 * ms, 100 * ms, Curve::linear);
    EXPECT_TRUE(track.running(1000 * ms));
    EXPECT_EQ(track.sample(1000 * ms).box.x, 0);
    EXPECT_DOUBLE_EQ(track.sample(1050 * ms).box.x, 50);
    EXPECT_TRUE(track.running(1099 * ms));
    EXPECT_FALSE(track.running(1100 * ms));
    EXPECT_EQ(track.sample(1100 * ms).box.x, 100);
    EXPECT_EQ(track.sample(5000 * ms).box.x, 100);
}

TEST(Animation, NothingToAnimateStaysInactive) {
    Track track;
    const Visual same{{0, 0, 10, 10}, 1};
    track.start(same, same, 0, 100 * ms, Curve::linear);
    EXPECT_FALSE(track.active());
    track.start(same, {{5, 0, 10, 10}, 1}, 0, 0, Curve::linear);
    EXPECT_FALSE(track.active());
    EXPECT_EQ(track.sample(0).box.x, 5);
}

TEST(Animation, RetargetContinuesFromTheCurrentFrame) {
    Track track;
    track.start({{0, 0, 100, 100}, 0}, {{100, 0, 100, 100}, 1}, 0, 100 * ms, Curve::linear);
    const Visual halfway = track.sample(50 * ms);
    EXPECT_DOUBLE_EQ(halfway.box.x, 50);
    EXPECT_DOUBLE_EQ(halfway.alpha, 0.5);
    // A new target mid-way starts exactly where the old animation was.
    track.retarget({{-100, 0, 200, 100}, 1}, 50 * ms, 100 * ms, Curve::ease_out_cubic);
    EXPECT_EQ(track.sample(50 * ms), halfway);
    EXPECT_TRUE(track.running(149 * ms));
    EXPECT_EQ(track.sample(150 * ms), (Visual{{-100, 0, 200, 100}, 1}));
    // Small steps stay small: no jump right after the retarget.
    const Visual next = track.sample(51 * ms);
    EXPECT_LT(std::abs(next.box.x - halfway.box.x), 10);
    EXPECT_EQ(track.target(), (Visual{{-100, 0, 200, 100}, 1}));
}

TEST(Animation, RetargetAfterTheEndStartsFromTheTarget) {
    Track track;
    track.start({{0, 0, 10, 10}, 1}, {{10, 0, 10, 10}, 1}, 0, 10 * ms, Curve::linear);
    track.retarget({{20, 0, 10, 10}, 1}, 100 * ms, 10 * ms, Curve::linear);
    EXPECT_EQ(track.sample(100 * ms).box.x, 10);
    EXPECT_DOUBLE_EQ(track.sample(105 * ms).box.x, 15);
}

TEST(Animation, SpeedDividesTheDuration) {
    EXPECT_EQ(scaled_duration(200, 1), 200 * ms);
    EXPECT_EQ(scaled_duration(200, 2), 100 * ms);
    EXPECT_EQ(scaled_duration(200, 0.5), 400 * ms);
    EXPECT_EQ(scaled_duration(0, 1), 0u);
    EXPECT_EQ(scaled_duration(200, 0), 0u);
}

} // namespace
