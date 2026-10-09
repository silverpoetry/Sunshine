/**
 * @file tests/unit/test_rtsp_connection.cpp
 * @brief Verify encrypted startup negotiation, legacy closure and bounded socket reuse.
 */
#include <gtest/gtest.h>
#include <src/rtsp_connection.h>

TEST(RtspConnection, RequiresEncryptedExplicitVersionOneOptions) {
  EXPECT_TRUE(rtsp_stream::requests_persistent_connection(true, "OPTIONS", "1"));
  EXPECT_FALSE(rtsp_stream::requests_persistent_connection(false, "OPTIONS", "1"));
  EXPECT_FALSE(rtsp_stream::requests_persistent_connection(true, "OPTIONS", ""));
  EXPECT_FALSE(rtsp_stream::requests_persistent_connection(true, "OPTIONS", "2"));
  EXPECT_FALSE(rtsp_stream::requests_persistent_connection(true, "DESCRIBE", "1"));
}

TEST(RtspConnection, ReusesOneSocketForStartupAndClosesAfterPlay) {
  rtsp_stream::connection_lifetime_t lifetime;
  ASSERT_TRUE(lifetime.continue_after(true, "OPTIONS", "1"));
  EXPECT_TRUE(lifetime.continue_after(true, "DESCRIBE", ""));
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(lifetime.continue_after(true, "SETUP", ""));
  }
  EXPECT_TRUE(lifetime.continue_after(true, "ANNOUNCE", ""));
  EXPECT_FALSE(lifetime.continue_after(true, "PLAY", ""));
  EXPECT_FALSE(lifetime.continue_after(true, "SETUP", ""));
}

TEST(RtspConnection, LegacySocketCannotOptInAfterItsFirstRequest) {
  rtsp_stream::connection_lifetime_t plaintext;
  EXPECT_FALSE(plaintext.continue_after(false, "OPTIONS", "1"));
  rtsp_stream::connection_lifetime_t lifetime;
  EXPECT_FALSE(lifetime.continue_after(true, "OPTIONS", ""));
  EXPECT_FALSE(lifetime.continue_after(true, "OPTIONS", "1"));
}

TEST(RtspConnection, ClosesOnDowngradeUnexpectedCommandAndRequestLimit) {
  rtsp_stream::connection_lifetime_t downgrade;
  ASSERT_TRUE(downgrade.continue_after(true, "OPTIONS", "1"));
  EXPECT_FALSE(downgrade.continue_after(false, "SETUP", ""));
  rtsp_stream::connection_lifetime_t unexpected;
  ASSERT_TRUE(unexpected.continue_after(true, "OPTIONS", "1"));
  EXPECT_FALSE(unexpected.continue_after(true, "UNKNOWN", ""));
  rtsp_stream::connection_lifetime_t bounded;
  ASSERT_TRUE(bounded.continue_after(true, "OPTIONS", "1"));
  for (int i = 1; i < 31; ++i) {
    ASSERT_TRUE(bounded.continue_after(true, "SETUP", ""));
  }
  EXPECT_FALSE(bounded.continue_after(true, "SETUP", ""));
}
