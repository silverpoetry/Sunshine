/**
 * @file tests/unit/platform/windows/test_capture_policy.cpp
 * @brief Regression tests for WGC desktop fallback and recovery.
 */
#ifdef _WIN32

  #include "src/platform/windows/capture_policy.h"

  #include <gtest/gtest.h>

namespace {
  using namespace std::chrono_literals;
  using platf::dxgi::capture_backend_e;
  using platf::dxgi::capture_backend_for_desktop;
  using platf::dxgi::capture_switch_t;
  using platf::dxgi::input_desktop_e;
  using platf::dxgi::uses_wgc_desktop_fallback;
}  // namespace

TEST(CapturePolicyTest, OnlyExplicitWgcEnablesDesktopFallback) {
  EXPECT_TRUE(uses_wgc_desktop_fallback("wgc", true));
  EXPECT_FALSE(uses_wgc_desktop_fallback("wgc", false));
  for (const auto capture : {"", "ddx", "kms", "invalid"}) {
    EXPECT_FALSE(uses_wgc_desktop_fallback(capture, true));
    EXPECT_FALSE(uses_wgc_desktop_fallback(capture, false));
  }
}

TEST(CapturePolicyTest, EncodingAdapterNeedNotOwnAnOutput) {
  using platf::dxgi::hybrid_adapter_rank;
  EXPECT_GT(hybrid_adapter_rank("", 0x10de, 8ull << 30, false), hybrid_adapter_rank("", 0x8086, 0, false));
  EXPECT_GT(hybrid_adapter_rank("", 0x1002, 8ull << 30, false), hybrid_adapter_rank("", 0x8086, 0, false));
  EXPECT_LT(hybrid_adapter_rank("nvenc", 0x8086, 0, false), 0);
  EXPECT_GT(hybrid_adapter_rank("nvenc", 0x10de, 8ull << 30, false), 0);
  EXPECT_LT(hybrid_adapter_rank("quicksync", 0x10de, 8ull << 30, false), 0);
  EXPECT_GT(hybrid_adapter_rank("quicksync", 0x8086, 0, false), 0);
  EXPECT_LT(hybrid_adapter_rank("amdvce", 0x10de, 8ull << 30, false), 0);
  EXPECT_GT(hybrid_adapter_rank("amdvce", 0x1002, 8ull << 30, false), 0);
  EXPECT_LT(hybrid_adapter_rank("", 0x1414, 0, true), 0);
}

TEST(CapturePolicyTest, InitialCaptureUsesWgcOnlyOnTheDefaultDesktop) {
  EXPECT_EQ(capture_backend_for_desktop(input_desktop_e::default_desktop), capture_backend_e::wgc);
  EXPECT_EQ(capture_backend_for_desktop(input_desktop_e::other_desktop), capture_backend_e::duplication);
  EXPECT_EQ(capture_backend_for_desktop(input_desktop_e::unavailable), capture_backend_e::duplication);
}

TEST(CapturePolicyTest, NormalDesktopDoesNotReinitializeWgc) {
  capture_switch_t monitor {capture_backend_e::wgc, []() {
                              return input_desktop_e::default_desktop;
                            }};
  const auto start = capture_switch_t::clock_t::time_point {};
  EXPECT_FALSE(monitor.poll(start));
  EXPECT_FALSE(monitor.poll(start + 100ms));
  EXPECT_FALSE(monitor.poll(start + 1s));
}

TEST(CapturePolicyTest, DesktopSwitchAndReturnReinitializeBothBackends) {
  auto desktop = input_desktop_e::default_desktop;
  const auto query = [&]() {
    return desktop;
  };
  const auto start = capture_switch_t::clock_t::time_point {};
  capture_switch_t wgc {capture_backend_e::wgc, query};
  EXPECT_FALSE(wgc.poll(start));

  desktop = input_desktop_e::other_desktop;
  EXPECT_EQ(wgc.poll(start + 100ms), capture_backend_e::duplication);

  capture_switch_t duplication {capture_backend_e::duplication, query};
  EXPECT_FALSE(duplication.poll(start + 100ms));
  EXPECT_FALSE(duplication.poll(start + 200ms));

  desktop = input_desktop_e::default_desktop;
  EXPECT_EQ(duplication.poll(start + 300ms), capture_backend_e::wgc);

  capture_switch_t restored {capture_backend_e::wgc, query};
  EXPECT_FALSE(restored.poll(start + 300ms));
  desktop = input_desktop_e::other_desktop;
  EXPECT_EQ(restored.poll(start + 400ms), capture_backend_e::duplication);
}

TEST(CapturePolicyTest, UnavailableDesktopFallsBackWithoutOscillating) {
  auto desktop = input_desktop_e::unavailable;
  const auto query = [&]() {
    return desktop;
  };
  const auto start = capture_switch_t::clock_t::time_point {};
  capture_switch_t wgc {capture_backend_e::wgc, query};
  EXPECT_EQ(wgc.poll(start), capture_backend_e::duplication);

  capture_switch_t duplication {capture_backend_e::duplication, query};
  EXPECT_FALSE(duplication.poll(start));
  EXPECT_FALSE(duplication.poll(start + 100ms));
  desktop = input_desktop_e::other_desktop;
  EXPECT_FALSE(duplication.poll(start + 200ms));
  desktop = input_desktop_e::default_desktop;
  EXPECT_EQ(duplication.poll(start + 300ms), capture_backend_e::wgc);
}

TEST(CapturePolicyTest, HighFrameRatesDoNotPollTheDesktopOnEveryFrame) {
  int queries = 0;
  capture_switch_t monitor {capture_backend_e::wgc, [&]() {
                              ++queries;
                              return input_desktop_e::default_desktop;
                            }};
  const auto start = capture_switch_t::clock_t::time_point {};
  for (int elapsed = 0; elapsed < 100; ++elapsed) {
    EXPECT_FALSE(monitor.poll(start + std::chrono::milliseconds(elapsed)));
  }
  EXPECT_EQ(queries, 1);
  EXPECT_FALSE(monitor.poll(start + 100ms));
  EXPECT_EQ(queries, 2);
}

TEST(CapturePolicyTest, CaptureFailureChecksDesktopBeforeTheNextScheduledPoll) {
  auto desktop = input_desktop_e::default_desktop;
  capture_switch_t monitor {capture_backend_e::wgc, [&]() {
                              return desktop;
                            }};
  const auto start = capture_switch_t::clock_t::time_point {};
  EXPECT_FALSE(monitor.poll(start));
  desktop = input_desktop_e::other_desktop;
  EXPECT_FALSE(monitor.poll(start + 1ms));
  EXPECT_EQ(monitor.poll(start + 1ms, true), capture_backend_e::duplication);
}

TEST(CapturePolicyTest, UnrelatedCaptureFailureDoesNotSwitchBackends) {
  capture_switch_t monitor {capture_backend_e::wgc, []() {
                              return input_desktop_e::default_desktop;
                            }};
  EXPECT_FALSE(monitor.poll(capture_switch_t::clock_t::time_point {}, true));
}

#endif
