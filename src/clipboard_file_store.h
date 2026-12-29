#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace clipboard_file_store {
  constexpr std::size_t max_chunk_bytes = 4ULL * 1024ULL * 1024ULL;
  constexpr std::size_t max_sources = 128;
  constexpr std::size_t max_sources_per_origin = 8;
  constexpr std::size_t max_pending_requests_per_source = 32;
  constexpr int source_ttl_seconds = 24 * 60 * 60;
  constexpr int request_timeout_seconds = 60;
  constexpr int poll_timeout_seconds = 25;

  using digest_t = std::array<std::uint8_t, 32>;

  enum class request_kind_e {
    manifest,
    chunk,
  };

  struct reference_result_t {
    bool ok {};
    std::string id;
    std::string error;
  };

  struct manifest_result_t {
    bool ok {};
    std::vector<std::uint8_t> bytes;
    digest_t sha256 {};
    std::string error;
  };

  struct chunk_result_t {
    bool ok {};
    std::vector<std::uint8_t> bytes;
    digest_t sha256 {};
    std::string error;
  };

  struct operation_result_t {
    bool ok {};
    std::string error;
  };

  struct request_result_t {
    bool found {};
    std::string request_id;
    request_kind_e kind {request_kind_e::chunk};
    std::uint32_t file_index {};
    std::uint64_t offset {};
    std::size_t length {};
    std::string error;
  };

  reference_result_t register_local_offer(const std::vector<std::filesystem::path> &paths, std::uint64_t authorized_origin_id, std::string idempotency_key);

  reference_result_t register_remote_offer(std::uint64_t authorized_origin_id, std::string idempotency_key);

  operation_result_t resolve_remote_offer(const std::string &id, std::uint64_t authorized_origin_id);

  request_result_t poll_remote_request(const std::string &id, std::uint64_t authorized_origin_id, int timeout_seconds = poll_timeout_seconds);

  operation_result_t fulfill_remote_request(const std::string &id, std::uint64_t authorized_origin_id, const std::string &request_id, const std::vector<std::uint8_t> &bytes, const digest_t &expected_sha256);

  operation_result_t fail_remote_request(const std::string &id, std::uint64_t authorized_origin_id, const std::string &request_id, std::string error);

  operation_result_t release_source(const std::string &id, std::uint64_t authorized_origin_id);

  operation_result_t release_remote_source(const std::string &id, std::uint64_t authorized_origin_id);

  operation_result_t release_local_source(const std::string &id, std::uint64_t authorized_origin_id);

  manifest_result_t get_manifest(const std::string &id, std::uint64_t authorized_origin_id);

  chunk_result_t read_chunk(const std::string &id, std::uint64_t authorized_origin_id, std::uint32_t file_index, std::uint64_t offset, std::size_t length);

  /** @brief Opened, bounded-memory source for a continuous authenticated download. */
  class file_reader {
  public:
    /** @brief Release the source handle. */
    virtual ~file_reader() = default;
    /** @brief Return the immutable manifest size. */
    virtual std::uint64_t size() const = 0;
    /** @brief Seek within the immutable manifest size for a single HTTP range. */
    virtual void seek(std::uint64_t offset) = 0;
    /** @brief Read at most capacity bytes; throw if revoked, changed or truncated. */
    virtual std::size_t read(char *destination, std::size_t capacity) = 0;
  };

  /**
   * @brief Open one manifest file at offset, retaining its handle until the reader is destroyed.
   * @param id Transfer identity.
   * @param authorized_origin_id Active clipboard session identity.
   * @param file_index Manifest entry index.
   * @param offset First byte to read, including EOF for empty files.
   * @return Reader or an exception if the source is unavailable or changed.
   */
  std::unique_ptr<file_reader> open_file(const std::string &id, std::uint64_t authorized_origin_id, std::uint32_t file_index, std::uint64_t offset);

  void sweep_expired();
  void release_origin(std::uint64_t authorized_origin_id);
  void release_all_remote_sources();

#ifdef SUNSHINE_TESTS
  void clear_for_tests();
#endif
}  // namespace clipboard_file_store
