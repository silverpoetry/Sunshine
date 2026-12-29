/**
 * @file src/rtsp_connection.h
 * @brief Explicit, bounded connection reuse for encrypted RTSP startup.
 */
#pragma once

#include <string_view>

namespace rtsp_stream {
  inline constexpr auto persistent_connection_header = "X-SS-Persistent-RTSP";  ///< Versioned opt-in request and response header.

  /**
   * @brief Permit reuse only after an encrypted OPTIONS request opts into version 1.
   * @param encrypted Whether the launch session requires authenticated RTSP frames.
   * @param command Parsed request command.
   * @param version Requested extension version, or an empty view when absent.
   * @return Whether this request can negotiate connection reuse.
   */
  inline bool requests_persistent_connection(bool encrypted, std::string_view command, std::string_view version) {
    return encrypted && command == "OPTIONS" && version == "1";
  }

  /**
   * @brief Bound a reused socket to one startup handshake, ending at PLAY or an unexpected command.
   */
  class connection_lifetime_t {
  public:
    /**
     * @brief Check the previously negotiated startup mode before consuming a command.
     * @return True only while encrypted connection reuse is active.
     */
    [[nodiscard]] bool reusing() const {
      return persistent;
    }

    /**
     * @brief Decide whether another request may follow the current authenticated request.
     * @param encrypted Whether authenticated frame boundaries are available.
     * @param command Parsed RTSP command.
     * @param version Requested extension version, or an empty view when absent.
     * @return True to await another request; false to close after the response.
     */
    bool continue_after(bool encrypted, std::string_view command, std::string_view version) {
      if (requests++ == 0) {
        persistent = requests_persistent_connection(encrypted, command, version);
        return persistent;
      }
      persistent = persistent && encrypted && requests < 32 && (command == "DESCRIBE" || command == "SETUP" || command == "ANNOUNCE");
      return persistent;
    }

  private:
    unsigned requests = 0;  ///< Number of dispatched messages, bounded to 32 per startup connection.
    bool persistent = false;  ///< Whether both framing and the explicit opt-in permit reuse.
  };
}  // namespace rtsp_stream
