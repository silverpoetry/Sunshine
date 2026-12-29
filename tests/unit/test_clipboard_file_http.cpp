/** @file tests/unit/test_clipboard_file_http.cpp
 * @brief Exercise range semantics and real HTTP streaming/backpressure.
 */
#include "src/clipboard_file_http.h"
#include "src/crypto.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <Simple-Web-Server/client_http.hpp>
#include <Simple-Web-Server/client_https.hpp>
#include <Simple-Web-Server/server_http.hpp>
#include <Simple-Web-Server/server_https.hpp>
#include <thread>

TEST(ClipboardFileHttpTest, ParsesFullOpenClosedAndSuffixRanges) {
  using clipboard_file_http::parse_range;
  EXPECT_EQ(parse_range("", 0).length, 0);
  EXPECT_FALSE(parse_range("", 7).partial);
  EXPECT_EQ(parse_range("bytes=2-", 7).length, 5);
  EXPECT_EQ(parse_range("bytes=2-4", 7).length, 3);
  EXPECT_EQ(parse_range("bytes=2-99", 7).length, 5);
  EXPECT_EQ(parse_range("bytes=-3", 7).offset, 4);
  EXPECT_EQ(parse_range("bytes=-99", 7).offset, 0);
  for (auto value : {"bytes=7-", "bytes=3-1", "bytes=-0", "bytes=0-1,3-4", "bytes=0-1x", "bytes=18446744073709551616-", "bad"}) {
    EXPECT_THROW(parse_range(value, 7), std::invalid_argument) << value;
  }
  EXPECT_THROW(parse_range("bytes=0-", 0), std::invalid_argument);
}

namespace {
  /** @brief Deterministic virtual source for transport tests without disk caching effects. */
  class generated_reader: public clipboard_file_store::file_reader {
  public:
    std::uint64_t position {};  ///< Current offset.
    bool fail {};  ///< Inject a failure after one buffer.

    /** @brief Return a multi-buffer body length. */
    std::uint64_t size() const override {
      return 8 * 1024 * 1024 + 19;
    }

    /** @brief Set the next offset. */
    void seek(std::uint64_t offset) override {
      position = offset;
    }

    /** @brief Fill one buffer and optionally inject truncation. */
    std::size_t read(char *buffer, std::size_t capacity) override {
      if (fail && position != 0) {
        throw std::runtime_error("read_failed");
      }
      const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(capacity, size() - position));
      for (std::size_t i = 0; i < count; ++i) {
        buffer[i] = static_cast<char>((position + i) % 251);
      }
      position += count;
      return count;
    }
  };
}  // namespace

TEST(ClipboardFileHttpTest, StreamsRealHttpAndClosesTruncatedResponse) {
  SimpleWeb::Server<SimpleWeb::HTTP> server;
  server.config.address = "127.0.0.1";
  server.config.port = 0;
  server.resource["^/(good|bad)$"]["GET"] = [&server](auto response, auto request) {
    auto reader = std::make_unique<generated_reader>();
    reader->fail = request->path == "/bad";
    const auto size = reader->size();
    response->write(SimpleWeb::StatusCode::success_ok, {{"Content-Length", std::to_string(size)}});
    clipboard_file_http::send_file(response, std::move(reader), size, [&server](std::function<void()> task) {
      SimpleWeb::asio::post(*server.io_service, std::move(task));
    });
  };
  std::promise<unsigned short> ready;
  auto port = ready.get_future();
  std::jthread thread([&] {
    server.start([&](unsigned short value) {
      ready.set_value(value);
    });
  });

  struct stop_guard {
    SimpleWeb::Server<SimpleWeb::HTTP> &server;

    ~stop_guard() {
      server.stop();
    }
  } guard {server};

  ASSERT_EQ(port.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  SimpleWeb::Client<SimpleWeb::HTTP> client("127.0.0.1:" + std::to_string(port.get()));
  client.config.timeout = 5;
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto response = client.request("GET", "/good");
    const auto body = response->content.string();
    ASSERT_EQ(body.size(), 8 * 1024 * 1024 + 19);
    for (std::size_t i = 0; i < body.size(); ++i) {
      ASSERT_EQ(static_cast<unsigned char>(body[i]), i % 251) << i;
    }
  }
  EXPECT_THROW(client.request("GET", "/bad"), std::exception);
}

TEST(ClipboardFileHttpTest, StreamsAndRejectsTruncationOverMutualTls) {
  const auto credentials = crypto::gen_creds("localhost", 2048);
  const auto directory = std::filesystem::temp_directory_path() /
                         ("sunshine_tls_stream_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directory(directory);
  const auto certificate = directory / "certificate.pem";
  const auto key = directory / "key.pem";
  std::ofstream(certificate) << credentials.x509;
  std::ofstream(key) << credentials.pkey;

  struct remove_credentials {
    std::filesystem::path certificate;  ///< Test-only certificate path.
    std::filesystem::path key;  ///< Test-only private key path.
    std::filesystem::path directory;  ///< Private scratch directory.

    /** @brief Remove only the files created by this fixture. */
    ~remove_credentials() {
      std::error_code error;
      std::filesystem::remove(certificate, error);
      std::filesystem::remove(key, error);
      std::filesystem::remove(directory, error);
    }
  } cleanup {certificate, key, directory};

  SimpleWeb::Server<SimpleWeb::HTTPS> server(certificate.string(), key.string(), certificate.string());
  server.config.address = "127.0.0.1";
  server.config.port = 0;
  std::atomic<int> requests {};
  server.resource["^/(good|bad)$"]["GET"] = [&server, &requests](auto response, auto request) {
    ++requests;
    auto reader = std::make_unique<generated_reader>();
    reader->fail = request->path == "/bad";
    const auto length = reader->size();
    response->write(SimpleWeb::StatusCode::success_ok, {{"Content-Length", std::to_string(length)}});
    clipboard_file_http::send_file(response, std::move(reader), length, [&server](std::function<void()> task) {
      SimpleWeb::asio::post(*server.io_service, std::move(task));
    });
  };
  std::promise<unsigned short> ready;
  auto port = ready.get_future();
  std::jthread thread([&] {
    server.start([&](unsigned short value) {
      ready.set_value(value);
    });
  });

  struct stop_server {
    SimpleWeb::Server<SimpleWeb::HTTPS> &server;  ///< Server owned by the enclosing test.

    /** @brief Release the listener before joining its thread. */
    ~stop_server() {
      server.stop();
    }
  } stop {server};

  ASSERT_EQ(port.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  const auto address = "localhost:" + std::to_string(port.get());
  SimpleWeb::Client<SimpleWeb::HTTPS> client(address, true, certificate.string(), key.string(), certificate.string());
  client.config.timeout = 5;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const auto response = client.request("GET", "/good");
    const auto body = response->content.string();
    ASSERT_EQ(body.size(), 8 * 1024 * 1024 + 19);
    for (std::size_t offset = 0; offset < body.size(); ++offset) {
      ASSERT_EQ(static_cast<unsigned char>(body[offset]), offset % 251);
    }
  }
  EXPECT_THROW(client.request("GET", "/bad"), std::exception);
  EXPECT_EQ(requests.load(), 3);
  SimpleWeb::Client<SimpleWeb::HTTPS> unauthenticated(address, true, "", "", certificate.string());
  unauthenticated.config.timeout = 2;
  EXPECT_THROW(unauthenticated.request("GET", "/good"), std::exception);
  EXPECT_EQ(requests.load(), 3);
}
