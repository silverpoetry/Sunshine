/**
 * @file tests/unit/test_rtsp.cpp
 * @brief Verify RTSP response handlers through their common dispatcher signature.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
extern "C" {
#include <moonlight-common-c/src/Rtsp.h>
}

// local includes
#include <src/audio.h>
#include <src/rtsp.h>

namespace rtsp_stream {
  class rtsp_server_t;

  /**
   * @brief Drive the listener after a simulated accept failure.
   * @param ec Completion error to inject.
   * @param probe Client check run on a private loopback listener.
   */
  void test_accept_error(const boost::system::error_code &ec, void (*probe)(boost::asio::io_context &, boost::asio::ip::tcp::endpoint));

  /**
   * @brief Check shutdown with a pending retry.
   * @return True if the listener closes without another accept.
   */
  bool test_shutdown_during_retry();

  /**
   * @brief Release a parsed RTSP message and its allocation.
   * @param message Message to release.
   */
  void free_msg(PRTSP_MESSAGE message);

  /**
   * @brief Owning RTSP message type used by the dispatcher.
   */
  using msg_t = util::safe_ptr<RTSP_MESSAGE, &free_msg>;

  /**
   * @brief Respond to OPTIONS through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_option(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to DESCRIBE through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_describe(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to PLAY through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_play(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Exercise a final PLAY response through the actual socket dispatcher.
   * @param io Test event loop.
   * @param peer Accepted socket.
   * @param persistent Whether the client requested encrypted connection reuse.
   * @param frames Number of dispatched requests.
   */
  void test_play_close(boost::asio::io_context &io, boost::asio::ip::tcp::socket peer, bool persistent, int &frames);
}  // namespace rtsp_stream

/**
 * @brief Require a complete encrypted response, legacy EOF, and bounded, one-shot peer closure.
 */
TEST(RtspResponseTest, FinalEncryptedPlayWaitsOnlyForNegotiatedPeers) {
  using namespace std::chrono_literals;
  using boost::asio::ip::tcp;
  enum class close_mode_e { legacy, peer, timeout, extra_command };
  for (const auto mode : {close_mode_e::legacy, close_mode_e::peer, close_mode_e::timeout, close_mode_e::extra_command}) {
    boost::asio::io_context io;
    tcp::acceptor listener {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(listener.local_endpoint());
    int dispatched = 0;
    rtsp_stream::test_play_close(io, listener.accept(), mode != close_mode_e::legacy, dispatched);

    std::array<unsigned char, 24> header {};
    ASSERT_EQ(boost::asio::read(client, boost::asio::buffer(header)), header.size());
    ASSERT_EQ(header[0], 0x80);
    ASSERT_EQ(header[1], 0);
    ASSERT_EQ(header[2], 0);
    ASSERT_GT(header[3], 0);
    std::vector<unsigned char> payload(header[3]);
    ASSERT_EQ(boost::asio::read(client, boost::asio::buffer(payload)), payload.size());
    client.non_blocking(true);
    boost::system::error_code error;
    client.read_some(boost::asio::buffer(header), error);
    if (mode == close_mode_e::legacy) {
      EXPECT_EQ(error, boost::asio::error::eof);
    } else {
      EXPECT_EQ(error, boost::asio::error::would_block);
      if (mode == close_mode_e::peer) {
        client.shutdown(tcp::socket::shutdown_send);
      } else if (mode == close_mode_e::extra_command) {
        boost::asio::write(client, boost::asio::buffer("PLAY", 4));
      }
      io.run_for(mode == close_mode_e::timeout ? 3s : 1s);
      EXPECT_TRUE(io.stopped());
      client.read_some(boost::asio::buffer(header), error);
      EXPECT_TRUE(error == boost::asio::error::eof || error == boost::asio::error::connection_reset);
    }
    EXPECT_EQ(dispatched, 1);
  }
}


/**
 * @brief After an accept failure the idle server must accept and close successive clients.
 */
TEST(RtspAcceptTest, ResumesAcceptingAfterInvalidArgument) {
  using namespace std::chrono_literals;
  using boost::asio::ip::tcp;
  rtsp_stream::test_accept_error(boost::asio::error::invalid_argument, [](boost::asio::io_context &io, tcp::endpoint endpoint) {
    ASSERT_FALSE(io.stopped());
    for (int i = 0; i < 2; ++i) {
      tcp::socket client {io};
      client.connect(endpoint);
      char byte {};
      std::optional<boost::system::error_code> result;
      client.async_read_some(boost::asio::buffer(&byte, 1), [&result](auto ec, auto) {
        result = ec;
      });
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!result) {
        ASSERT_EQ(io.run_one_until(deadline), 1u);
      }
      EXPECT_EQ(*result, boost::asio::error::eof);
    }
  });
}

/**
 * @brief Cancelling an accept during shutdown must not schedule a retry.
 */
TEST(RtspAcceptTest, DoesNotRetryCancelledAccept) {
  rtsp_stream::test_accept_error(boost::asio::error::operation_aborted, [](boost::asio::io_context &io, boost::asio::ip::tcp::endpoint) {
    EXPECT_EQ(io.run_one_for(std::chrono::seconds(1)), 0u);
    EXPECT_TRUE(io.stopped());
  });
}

/**
 * @brief Shutdown must cancel a pending retry and close the acceptor on the handler side.
 */
TEST(RtspAcceptTest, ShutdownCancelsPendingRetry) {
  EXPECT_TRUE(rtsp_stream::test_shutdown_during_retry());
}

/**
 * @brief All three handlers respond with the request's sequence even without a server instance.
 */
TEST(RtspResponseTest, CommonDispatcherPreservesResponsesWithoutServerContext) {
  using boost::asio::ip::tcp;
  const std::array handlers {
    &rtsp_stream::cmd_option,
    &rtsp_stream::cmd_describe,
    &rtsp_stream::cmd_play,
  };

  for (const auto handler : handlers) {
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    rtsp_stream::launch_session_t session {};
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    // The local OPTIONS handler checks the command when negotiating persistent RTSP.
    request->message.request.command = const_cast<char *>(handler == &rtsp_stream::cmd_option ?
        "OPTIONS" : handler == &rtsp_stream::cmd_describe ? "DESCRIBE" : "PLAY");
    request->sequenceNumber = 42;
    handler(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(response.find("CSeq: 42\r\n"), std::string::npos);

    if (handler == &rtsp_stream::cmd_describe) {
      EXPECT_NE(response.find("a=x-ss-general.featureFlags:"), std::string::npos);
      EXPECT_NE(response.find("a=x-ss-general.encryptionSupported:"), std::string::npos);
      EXPECT_NE(response.find("a=fmtp:97 surround-params="), std::string::npos);
    } else {
      EXPECT_TRUE(response.ends_with("\r\n\r\n"));
    }
  }
}

/**
 * @brief Surround mappings compensate for the client swap over the channels of each layout, so every
 * speaker lands on its own position once the client applies its rotation.
 */
TEST(RtspDescribeTest, SurroundParamsCompensateClientRotationForEveryStreamConfig) {
  using boost::asio::ip::tcp;

  boost::asio::io_context io;
  tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
  tcp::socket client {io};
  client.connect(acceptor.local_endpoint());
  auto server_socket = acceptor.accept();

  rtsp_stream::launch_session_t session {};
  rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
  request->message.request.command = const_cast<char *>("DESCRIBE");
  rtsp_stream::cmd_describe(nullptr, server_socket, session, std::move(request));
  server_socket.shutdown(tcp::socket::shutdown_send);

  std::string response;
  boost::system::error_code read_error;
  boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
  ASSERT_EQ(read_error, boost::asio::error::eof);

  const std::string params_prefix = "a=fmtp:97 surround-params=";
  std::vector<std::string> advertised;
  for (auto start = response.find(params_prefix); start != std::string::npos;
       start = response.find(params_prefix, start + params_prefix.size())) {
    const auto end = response.find('\n', start);
    advertised.push_back(response.substr(start + params_prefix.size(), end - start - params_prefix.size()));
  }

  // moonlight-common-c moves the last speaker of a surround layout to index 3 and shifts the rest up,
  // so the compensation must cover the channels of the layout being advertised rather than a fixed range.
  const std::vector<std::pair<int, std::string>> expected {
    {audio::STEREO, "21101"},
    {audio::HIGH_STEREO, "21101"},
    {audio::SURROUND51, "642012453"},
    {audio::HIGH_SURROUND51, "660012345"},
    {audio::SURROUND71, "85301245673"},
    {audio::HIGH_SURROUND71, "88001234567"},
  };

  ASSERT_EQ(advertised.size(), expected.size());
  for (std::size_t x = 0; x < expected.size(); ++x) {
    EXPECT_EQ(advertised[x], expected[x].second) << "stream config " << expected[x].first;
  }
}
