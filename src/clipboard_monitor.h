#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "platform/common.h"

namespace clipboard {
  /**
   * Asynchronously reads clipboard contents and caches the result by native
   * clipboard sequence and negotiated protocol capabilities.
   *
   * Clipboard providers are external code and may perform delayed rendering.
   * The streaming control thread must therefore never call platform clipboard
   * APIs directly.
   */
  class monitor_t {
  public:
    struct snapshot_t {
      bool has_content {};
      platf::clipboard_content_t content;
    };

    using reader_t = std::function<bool(
      std::uint8_t capabilities,
      platf::clipboard_content_t &content
    )>;

    explicit monitor_t(reader_t reader);
    ~monitor_t();

    monitor_t(const monitor_t &) = delete;
    monitor_t &operator=(const monitor_t &) = delete;

    /**
     * Return a completed snapshot, or queue a read and return null immediately.
     */
    std::shared_ptr<const snapshot_t> poll(
      std::uint64_t sequence,
      std::uint8_t capabilities
    );

  private:
    struct request_t {
      std::uint64_t sequence {};
      std::uint8_t capabilities {};

      bool operator==(const request_t &) const = default;
    };

    void run();
    bool is_pending(const request_t &request) const;

    reader_t reader_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<request_t> pending_;
    std::optional<request_t> active_;
    std::unordered_map<std::uint8_t, std::shared_ptr<const snapshot_t>> completed_;
    std::thread worker_;
    std::uint64_t current_sequence_ {};
    bool stopping_ {};
  };
}  // namespace clipboard
