#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include <gtest/gtest.h>

#include "src/clipboard_monitor.h"

namespace {
  using namespace std::chrono_literals;

  std::shared_ptr<const clipboard::monitor_t::snapshot_t> wait_for_snapshot(
    clipboard::monitor_t &monitor,
    std::uint64_t sequence,
    std::uint8_t capabilities
  ) {
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < deadline) {
      if (auto snapshot = monitor.poll(sequence, capabilities)) {
        return snapshot;
      }
      std::this_thread::sleep_for(1ms);
    }
    return nullptr;
  }
}  // namespace

TEST(ClipboardMonitorTest, PollNeverWaitsForClipboardProvider) {
  std::promise<void> reader_started;
  std::promise<void> release_reader;
  auto release = release_reader.get_future().share();
  clipboard::monitor_t monitor {
    [&](std::uint8_t, platf::clipboard_content_t &content) {
      reader_started.set_value();
      release.wait();
      content.mime_type = 1;
      content.data = {1, 2, 3};
      return true;
    },
  };

  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(monitor.poll(1, 1), nullptr);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 50ms);
  ASSERT_EQ(reader_started.get_future().wait_for(1s), std::future_status::ready);

  release_reader.set_value();
  const auto snapshot = wait_for_snapshot(monitor, 1, 1);
  ASSERT_NE(snapshot, nullptr);
  EXPECT_TRUE(snapshot->has_content);
  EXPECT_EQ(snapshot->content.data, (std::vector<std::uint8_t> {1, 2, 3}));
}

TEST(ClipboardMonitorTest, DuplicatePollsShareOneRead) {
  std::atomic_int read_count {};
  std::promise<void> reader_started;
  std::promise<void> release_reader;
  auto release = release_reader.get_future().share();
  clipboard::monitor_t monitor {
    [&](std::uint8_t, platf::clipboard_content_t &) {
      if (++read_count == 1) {
        reader_started.set_value();
      }
      release.wait();
      return false;
    },
  };

  EXPECT_EQ(monitor.poll(2, 3), nullptr);
  ASSERT_EQ(reader_started.get_future().wait_for(1s), std::future_status::ready);
  for (int iteration = 0; iteration < 20; ++iteration) {
    EXPECT_EQ(monitor.poll(2, 3), nullptr);
  }

  release_reader.set_value();
  const auto snapshot = wait_for_snapshot(monitor, 2, 3);
  ASSERT_NE(snapshot, nullptr);
  EXPECT_FALSE(snapshot->has_content);
  EXPECT_EQ(read_count, 1);
}

TEST(ClipboardMonitorTest, DiscardsResultFromSupersededSequence) {
  std::atomic_int read_count {};
  std::promise<void> first_reader_started;
  std::promise<void> release_first_reader;
  auto release = release_first_reader.get_future().share();
  clipboard::monitor_t monitor {
    [&](std::uint8_t, platf::clipboard_content_t &content) {
      const int current_read = ++read_count;
      if (current_read == 1) {
        first_reader_started.set_value();
        release.wait();
      }
      content.item_id = static_cast<std::uint64_t>(current_read);
      return true;
    },
  };

  EXPECT_EQ(monitor.poll(10, 1), nullptr);
  ASSERT_EQ(first_reader_started.get_future().wait_for(1s), std::future_status::ready);
  EXPECT_EQ(monitor.poll(11, 1), nullptr);
  release_first_reader.set_value();

  const auto snapshot = wait_for_snapshot(monitor, 11, 1);
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(snapshot->content.item_id, 2);
  EXPECT_EQ(read_count, 2);
}
