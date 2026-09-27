/**
 * @file tests/unit/test_config.cpp
 * @brief Regression tests for default configuration field assignments.
 */

#include "../tests_common.h"
#include "src/config.h"

TEST(VideoConfigDefaultsTest, WgcSecureDesktopFallbackIsEnabled) {
  EXPECT_TRUE(config::video.wgc_secure_desktop_fallback);
}
