/** @file src/clipboard_file_http.h
 * @brief Single-range HTTP downloads with bounded memory and asynchronous backpressure.
 */
#pragma once

#include "clipboard_file_store.h"

#include <charconv>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace clipboard_file_http {
  /** @brief A validated inclusive HTTP byte range, represented by offset and length. */
  struct byte_range {
    std::uint64_t offset {};  ///< First byte.
    std::uint64_t length {};  ///< Byte count, zero for an empty full response.
    bool partial {};  ///< Whether to send 206.
  };

  /** @brief Parse a single RFC 9110 byte range; reject malformed/multiple/unsatisfiable ranges. */
  inline byte_range parse_range(std::string_view value, std::uint64_t size) {
    if (value.empty()) {
      return {0, size, false};
    }
    if (!value.starts_with("bytes=") || size == 0) {
      throw std::invalid_argument("invalid_range");
    }
    value.remove_prefix(6);
    auto dash = value.find('-');
    if (dash == std::string_view::npos) {
      throw std::invalid_argument("invalid_range");
    }
    const auto number = [](std::string_view text) {
      std::uint64_t result {};
      auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
      if (text.empty() || parsed.ec != std::errc() || parsed.ptr != text.data() + text.size()) {
        throw std::invalid_argument("invalid_range");
      }
      return result;
    };
    if (dash == 0) {
      auto length = number(value.substr(1));
      if (length == 0) {
        throw std::invalid_argument("invalid_range");
      }
      length = std::min(length, size);
      return {size - length, length, true};
    }
    const auto start = number(value.substr(0, dash));
    const auto end = dash + 1 == value.size() ? size - 1 : std::min(number(value.substr(dash + 1)), size - 1);
    if (start >= size || end < start) {
      throw std::invalid_argument("invalid_range");
    }
    return {start, end - start + 1, true};
  }

  /** @brief Send a reader without buffering a complete file or occupying a worker while sending.
   * @param response HTTP response with headers already written.
   * @param reader Opened and positioned file reader.
   * @param length Exact response body length.
   * @param schedule Schedule disk work outside the network event loop. Must outlive the response.
   */
  template<class Response>
  void send_file(std::shared_ptr<Response> response, std::unique_ptr<clipboard_file_store::file_reader> reader, std::uint64_t length, std::function<void(std::function<void()>)> schedule) {
    struct sender: std::enable_shared_from_this<sender> {
      std::weak_ptr<Response> response;  ///< Avoid a response/send-callback ownership cycle at shutdown.
      std::unique_ptr<clipboard_file_store::file_reader> reader;  ///< Open source handle.
      std::uint64_t remaining;  ///< Unsent body bytes.
      std::function<void(std::function<void()>)> schedule;  ///< Disk executor.
      std::vector<char> buffer = std::vector<char>(256 * 1024);  ///< Bounded per-transfer buffer.

      /** @brief Read one buffer and schedule the next only after the socket accepted this one. */
      void next() {
        auto output = response.lock();
        if (!output) {
          return;
        }
        try {
          const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
          if (reader->read(buffer.data(), wanted) != wanted) {
            throw std::runtime_error("truncated_source");
          }
          output->write(buffer.data(), wanted);
          remaining -= wanted;
          output->set_timeout(60);
          auto self = this->shared_from_this();
          output->send([self](const auto &error) {
            auto output = self->response.lock();
            if (!output) {
              return;
            }
            if (error) {
              output->close();
              return;
            }
            if (self->remaining != 0) {
              self->schedule([self, output] {
                self->next();
              });
            }
          });
        } catch (...) {
          output->close();
        }
      }
    };

    auto state = std::make_shared<sender>();
    state->response = response;
    state->reader = std::move(reader);
    state->remaining = length;
    state->schedule = std::move(schedule);
    state->next();
  }
}  // namespace clipboard_file_http
