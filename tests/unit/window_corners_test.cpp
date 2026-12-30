#include "window_corners.hpp"

#include <gtest/gtest.h>

extern "C" {
#include <wlr/interfaces/wlr_buffer.h>
}

namespace {

using seaside::CornerShape;
using seaside::WindowCorner;

std::uint8_t at(const std::vector<std::uint8_t> &coverage, int pixels, int x, int y) {
    return coverage[static_cast<size_t>(y) * pixels + x];
}

TEST(WindowCorners, RingFollowsTheCurve) {
    const CornerShape shape{12, 2, 1, WindowCorner::top_left};
    ASSERT_EQ(seaside::corner_piece_pixels(shape), 12);
    const auto coverage = seaside::corner_coverage(shape);
    // Outside the curve, at the window's outer corner.
    EXPECT_EQ(at(coverage, 12, 0, 0), 0);
    // The straight part of the ring where the piece meets the top border.
    EXPECT_EQ(at(coverage, 12, 11, 0), 255);
    EXPECT_EQ(at(coverage, 12, 11, 1), 255);
    EXPECT_EQ(at(coverage, 12, 11, 3), 0);
    EXPECT_EQ(at(coverage, 12, 0, 11), 255);
    // Inside the inner curve the content shows through.
    EXPECT_EQ(at(coverage, 12, 11, 11), 0);
    // The curve itself is soft.
    bool partial = false;
    for (const auto value : coverage) {
        partial |= value > 0 && value < 255;
    }
    EXPECT_TRUE(partial);
}

TEST(WindowCorners, CornersMirrorEachOther) {
    const int pixels = 9;
    const auto left = seaside::corner_coverage({9, 3, 1, WindowCorner::top_left});
    const auto right = seaside::corner_coverage({9, 3, 1, WindowCorner::top_right});
    const auto below = seaside::corner_coverage({9, 3, 1, WindowCorner::bottom_right});
    for (int y = 0; y < pixels; ++y) {
        for (int x = 0; x < pixels; ++x) {
            EXPECT_EQ(at(left, pixels, x, y), at(right, pixels, pixels - 1 - x, y));
            EXPECT_EQ(at(left, pixels, x, y), at(below, pixels, pixels - 1 - x, pixels - 1 - y));
        }
    }
}

TEST(WindowCorners, ScaledPiecesHaveMorePixels) {
    EXPECT_EQ(seaside::corner_piece_pixels({10, 2, 1.5f, WindowCorner::top_left}), 15);
    EXPECT_EQ(seaside::corner_piece_pixels({10, 2, 1.25f, WindowCorner::top_left}), 13);
    EXPECT_EQ(seaside::corner_piece_pixels({0, 2, 1, WindowCorner::top_left}), 0);
}

TEST(WindowCorners, ThickBorderFillsTheCorner) {
    const auto coverage = seaside::corner_coverage({4, 6, 1, WindowCorner::top_left});
    EXPECT_EQ(at(coverage, 4, 3, 3), 255);
    EXPECT_EQ(at(coverage, 4, 0, 0), 0);
}

TEST(WindowCorners, BufferIsPremultiplied) {
    wlr_buffer *buffer = seaside::create_corner_buffer({6, 2, 1, WindowCorner::top_left}, 0xff8000);
    ASSERT_NE(buffer, nullptr);
    void *data = nullptr;
    std::uint32_t format = 0;
    size_t stride = 0;
    ASSERT_TRUE(wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data,
                                                 &format, &stride));
    const auto *pixels = static_cast<const std::uint32_t *>(data);
    EXPECT_EQ(stride, 6u * 4);
    EXPECT_EQ(pixels[5], 0xffff8000u);
    EXPECT_EQ(pixels[0], 0u);
    for (int i = 0; i < 36; ++i) {
        const std::uint32_t a = pixels[i] >> 24, r = (pixels[i] >> 16) & 0xff;
        EXPECT_LE(r, a);
    }
    wlr_buffer_end_data_ptr_access(buffer);
    wlr_buffer_drop(buffer);
}

TEST(WindowCorners, ContentCorner) {
    using seaside::ContentCorner;
    EXPECT_EQ(seaside::content_corner(0, 2), (ContentCorner{0, 0}));
    EXPECT_EQ(seaside::content_corner(10, 0), (ContentCorner{10, 0}));
    EXPECT_EQ(seaside::content_corner(10, 2), (ContentCorner{8, 0.71f}));
    EXPECT_EQ(seaside::content_corner(4, 6), (ContentCorner{0, 0}));
}

} // namespace
