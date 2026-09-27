#include "clipboard_monitor.h"

#include <algorithm>
#include <utility>

namespace clipboard {
  monitor_t::monitor_t(reader_t reader):
      reader_(std::move(reader)),
      worker_([this]() {
        run();
      }) {
  }

  monitor_t::~monitor_t() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      pending_.clear();
    }
    wake_.notify_all();
    worker_.join();
  }

  std::shared_ptr<const monitor_t::snapshot_t> monitor_t::poll(
    std::uint64_t sequence,
    std::uint8_t capabilities
  ) {
    if (sequence == 0 || capabilities == 0) {
      return nullptr;
    }

    std::lock_guard lock(mutex_);
    if (stopping_) {
      return nullptr;
    }

    if (sequence != current_sequence_) {
      current_sequence_ = sequence;
      completed_.clear();
      pending_.clear();
    }

    if (auto completed = completed_.find(capabilities);
        completed != completed_.end()) {
      return completed->second;
    }

    const request_t request {
      .sequence = sequence,
      .capabilities = capabilities,
    };
    if ((!active_ || *active_ != request) && !is_pending(request)) {
      pending_.push_back(request);
      wake_.notify_one();
    }
    return nullptr;
  }

  bool monitor_t::is_pending(const request_t &request) const {
    return std::find(pending_.begin(), pending_.end(), request) != pending_.end();
  }

  void monitor_t::run() {
    platf::set_thread_name("clipboard::monitor");

    for (;;) {
      request_t request;
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [this]() {
          return stopping_ || !pending_.empty();
        });
        if (stopping_) {
          return;
        }

        request = pending_.front();
        pending_.pop_front();
        active_ = request;
      }

      auto snapshot = std::make_shared<snapshot_t>();
      snapshot->has_content = reader_(
        request.capabilities,
        snapshot->content
      );

      {
        std::lock_guard lock(mutex_);
        active_.reset();
        if (!stopping_ && request.sequence == current_sequence_) {
          completed_[request.capabilities] = std::move(snapshot);
        }
      }
    }
  }
}  // namespace clipboard
