/**
 * @file tests/unit/platform/windows/test_desktop_sync.cpp
 * @brief Verify desktop lifetime during repeated Windows capture startup.
 */
#ifdef _WIN32
  #include <thread>

  #include <gtest/gtest.h>
  #include <src/platform/windows/misc.h>

/**
 * @brief Repeated synchronization must not bind a fresh desktop handle on every call.
 */
TEST(DesktopSyncTest, ReusesTheInputDesktopOnACaptureWorker) {
  const auto available = OpenInputDesktop(DF_ALLOWOTHERACCOUNTHOOK, FALSE, GENERIC_ALL);
  if (!available) {
    GTEST_SKIP() << "No interactive input desktop";
  }
  CloseDesktop(available);
  std::thread worker([]() {
    const auto first = platf::syncThreadDesktop();
    ASSERT_NE(first, nullptr);
    for (int i = 0; i < 32; ++i) {
      EXPECT_EQ(platf::syncThreadDesktop(), first);
      EXPECT_EQ(GetThreadDesktop(GetCurrentThreadId()), first);
    }
  });
  worker.join();
}
#endif
