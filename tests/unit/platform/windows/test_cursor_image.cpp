#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "src/platform/windows/cursor_image.h"

#ifdef _WIN32

namespace cursor_image = platf::windows::cursor_image;

TEST(CursorImageTest, ReconstructsOpaqueAndTransparentPixels) {
  const std::vector<std::uint8_t> black {
    12, 34, 56, 0,
    0, 0, 0, 0,
  };
  const std::vector<std::uint8_t> white {
    12, 34, 56, 0,
    255, 255, 255, 0,
  };
  const std::vector<std::uint8_t> expected {
    12, 34, 56, 255,
    0, 0, 0, 0,
  };

  EXPECT_EQ(cursor_image::reconstruct_bgra(black, white), expected);
}

TEST(CursorImageTest, ReconstructsStraightColorAndAlpha) {
  const std::vector<std::uint8_t> black {25, 50, 100, 0};
  const std::vector<std::uint8_t> white {152, 177, 227, 0};

  const auto result = cursor_image::reconstruct_bgra(black, white);
  ASSERT_EQ(result.size(), 4);
  EXPECT_NEAR(result[0], 50, 1);
  EXPECT_NEAR(result[1], 100, 1);
  EXPECT_NEAR(result[2], 200, 1);
  EXPECT_EQ(result[3], 128);
}

TEST(CursorImageTest, ConvertsLegacyInversePixelToStableWhite) {
  const std::vector<std::uint8_t> black {255, 255, 255, 0};
  const std::vector<std::uint8_t> white {0, 0, 0, 0};
  const std::vector<std::uint8_t> expected {255, 255, 255, 255};

  EXPECT_EQ(cursor_image::reconstruct_bgra(black, white), expected);
}

TEST(CursorImageTest, RejectsMismatchedOrIncompleteBuffers) {
  const std::vector<std::uint8_t> incomplete {1, 2, 3};
  const std::vector<std::uint8_t> one_pixel {1, 2, 3, 4};
  const std::vector<std::uint8_t> two_pixels {1, 2, 3, 4, 5, 6, 7, 8};

  EXPECT_TRUE(cursor_image::reconstruct_bgra(incomplete, incomplete).empty());
  EXPECT_TRUE(cursor_image::reconstruct_bgra(one_pixel, two_pixels).empty());
}

TEST(CursorImageTest, PreservesAllMonochromeCursorOperations) {
  // Pixel order: transparent, black, white, inverted, then transparent padding.
  const std::vector<std::uint8_t> black {
    0, 0, 0, 255,
    0, 0, 0, 255,
    255, 255, 255, 255,
    255, 255, 255, 255,
    0, 0, 0, 255,
    0, 0, 0, 255,
    0, 0, 0, 255,
    0, 0, 0, 255,
  };
  const std::vector<std::uint8_t> white {
    255, 255, 255, 255,
    0, 0, 0, 255,
    255, 255, 255, 255,
    0, 0, 0, 255,
    255, 255, 255, 255,
    255, 255, 255, 255,
    255, 255, 255, 255,
    255, 255, 255, 255,
  };

  // Data bits are set for black and inverted; mask bits for black and white.
  const std::vector<std::uint8_t> expected {0x50, 0x60};
  EXPECT_EQ(cursor_image::reconstruct_monochrome(black, white, 8, 1), expected);
}

#endif
