/**
 * @file src/stream.cpp
 * @brief Definitions for the streaming protocols.
 */

// standard includes
#include <algorithm>
#include <cstring>
#include <fstream>
#include <future>
#include <limits>
#include <new>
#include <optional>
#include <queue>
#include <unordered_map>
#include <utility>

// lib includes
#include <boost/endian/arithmetic.hpp>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <rs.h>

extern "C" {
  // clang-format off
#include <moonlight-common-c/src/Limelight-internal.h>
  // clang-format on
}

// local includes
#include "clipboard_blob_store.h"
#include "clipboard_file_store.h"
#include "clipboard_monitor.h"
#include "config.h"
#include "display_device.h"
#include "globals.h"
#include "input.h"
#include "logging.h"
#include "microphone.h"
#include "network.h"
#include "platform/common.h"
#include "process.h"
#include "stream.h"
#include "sync.h"
#include "system_tray.h"
#include "thread_safe.h"
#include "utility.h"

constexpr int IDX_START_A = 0;  ///< Control-stream message index for the first stream-start packet.
constexpr int IDX_START_B = 1;  ///< Control-stream message index for the second stream-start packet.
constexpr int IDX_INVALIDATE_REF_FRAMES = 2;  ///< Control-stream message index for invalidate ref frames.
constexpr int IDX_LOSS_STATS = 3;  ///< Control-stream message index for loss stats.
constexpr int IDX_INPUT_DATA = 5;  ///< Control-stream message index for input data.
constexpr int IDX_RUMBLE_DATA = 6;  ///< Control-stream message index for rumble data.
constexpr int IDX_TERMINATION = 7;  ///< Control-stream message index for termination.
constexpr int IDX_PERIODIC_PING = 8;  ///< Control-stream message index for periodic ping.
constexpr int IDX_REQUEST_IDR_FRAME = 9;  ///< Control-stream message index for request idr frame.
constexpr int IDX_ENCRYPTED = 10;  ///< Control-stream message index for encrypted.
constexpr int IDX_HDR_MODE = 11;  ///< Control-stream message index for hdr mode.
constexpr int IDX_RUMBLE_TRIGGER_DATA = 12;  ///< Control-stream message index for rumble trigger data.
constexpr int IDX_SET_MOTION_EVENT = 13;  ///< Control-stream message index for set motion event.
constexpr int IDX_SET_RGB_LED = 14;  ///< Control-stream message index for set rgb led.
constexpr int IDX_SET_ADAPTIVE_TRIGGERS = 15;  ///< Control-stream message index for set adaptive triggers.
constexpr int IDX_NATIVE_CURSOR = 16;  ///< Control-stream message index for native cursor updates.
constexpr int IDX_CLIPBOARD = 17;  ///< Control-stream message index for clipboard synchronization.
constexpr int IDX_SET_PLAYER_LEDS = 18;  ///< Control-stream message index for set player indicator LEDs.

static const short packetTypes[] = {
  0x0305,  // Start A
  0x0307,  // Start B
  0x0301,  // Invalidate reference frames
  0x0201,  // Loss Stats
  0x0204,  // Frame Stats (unused)
  0x0206,  // Input data
  0x010b,  // Rumble data
  0x0109,  // Termination
  0x0200,  // Periodic Ping
  0x0302,  // IDR frame
  0x0001,  // fully encrypted
  0x010e,  // HDR mode
  0x5500,  // Rumble triggers (Sunshine protocol extension)
  0x5501,  // Set motion event (Sunshine protocol extension)
  0x5502,  // Set RGB LED (Sunshine protocol extension)
  0x5503,  // Set Adaptive triggers (Sunshine protocol extension)
  0x5504,  // Native cursor update (Sunshine protocol extension)
  0x3001,  // Clipboard sync (Sunshine protocol extension)
  0x5504,  // Player LEDs; mutually exclusive with negotiated native cursor updates.
};

namespace asio = boost::asio;
namespace sys = boost::system;

using asio::ip::tcp;
using asio::ip::udp;

using namespace std::literals;

namespace stream {

  namespace {
    std::mutex clipboard_origins_mutex;

    struct clipboard_origin_state_t {
      std::size_t blob_sessions {};
      std::size_t file_sessions {};
    };

    std::unordered_map<std::uint64_t, clipboard_origin_state_t> clipboard_active_origins;
    std::atomic_uint64_t clipboard_host_item_id {1};

    std::uint64_t clipboard_host_origin_id() {
      static const std::uint64_t origin_id = []() {
        std::uint64_t value {};
        if (RAND_bytes(reinterpret_cast<unsigned char *>(&value), sizeof(value)) != 1 || value == 0) {
          value = 1;
        }
        return value;
      }();
      return origin_id;
    }

    void register_clipboard_origin(std::uint64_t origin_id, std::uint8_t capabilities) {
      const bool supports_blobs =
        (capabilities & LI_CLIPBOARD_CAP_BLOB) != 0;
      const bool supports_files =
        (capabilities &
         (LI_CLIPBOARD_CAP_FILES | LI_CLIPBOARD_CAP_FILE_STREAMS)) ==
        (LI_CLIPBOARD_CAP_FILES | LI_CLIPBOARD_CAP_FILE_STREAMS);
      if (origin_id == 0 || (!supports_blobs && !supports_files)) {
        return;
      }
      std::lock_guard lock(clipboard_origins_mutex);
      auto &state = clipboard_active_origins[origin_id];
      if (supports_blobs) {
        ++state.blob_sessions;
      }
      if (supports_files) {
        ++state.file_sessions;
      }
    }

    void unregister_clipboard_origin(std::uint64_t origin_id, std::uint8_t capabilities) {
      const bool supports_blobs =
        (capabilities & LI_CLIPBOARD_CAP_BLOB) != 0;
      const bool supports_files =
        (capabilities &
         (LI_CLIPBOARD_CAP_FILES | LI_CLIPBOARD_CAP_FILE_STREAMS)) ==
        (LI_CLIPBOARD_CAP_FILES | LI_CLIPBOARD_CAP_FILE_STREAMS);
      if (origin_id == 0 || (!supports_blobs && !supports_files)) {
        return;
      }
      bool release_files = false;
      {
        std::lock_guard lock(clipboard_origins_mutex);
        auto position = clipboard_active_origins.find(origin_id);
        if (position != clipboard_active_origins.end()) {
          auto &state = position->second;
          if (supports_files && state.file_sessions != 0 && --state.file_sessions == 0) {
            release_files = true;
          }
          if (supports_blobs && state.blob_sessions != 0) {
            --state.blob_sessions;
          }
          if (state.blob_sessions == 0 && state.file_sessions == 0) {
            clipboard_active_origins.erase(position);
          }
        }
      }
      if (release_files) {
        clipboard_file_store::release_origin(origin_id);
      }
    }
  }  // namespace

  bool is_clipboard_origin_active(std::uint64_t origin_id) {
    std::lock_guard lock(clipboard_origins_mutex);
    auto position = clipboard_active_origins.find(origin_id);
    return position != clipboard_active_origins.end() &&
           position->second.blob_sessions != 0;
  }

  bool is_clipboard_file_origin_active(std::uint64_t origin_id) {
    std::lock_guard lock(clipboard_origins_mutex);
    auto position = clipboard_active_origins.find(origin_id);
    return position != clipboard_active_origins.end() &&
           position->second.file_sessions != 0;
  }

  void write_le32(std::uint8_t *dst, std::uint32_t value) {
    dst[0] = static_cast<std::uint8_t>(value & 0xFF);
    dst[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    dst[2] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
    dst[3] = static_cast<std::uint8_t>((value >> 24) & 0xFF);
  }

  /**
   * @brief Enumerates supported socket options.
   */
  enum class socket_e : int {
    video,  ///< Video
    audio  ///< Audio
  };

#pragma pack(push, 1)

  /**
   * @brief Packed short video frame header sent before video payload bytes.
   */
  struct video_short_frame_header_t {
    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    std::uint8_t headerType;  ///< Always 0x01 for short headers.

    // Sunshine extension
    // Frame processing latency, in 1/10 ms units
    //     zero when the frame is repeated or there is no backend implementation
    boost::endian::little_uint16_at frame_processing_latency;  ///< Frame processing latency.

    // Currently known values:
    // 1 = Normal P-frame
    // 2 = IDR-frame
    // 4 = P-frame with intra-refresh blocks
    // 5 = P-frame after reference frame invalidation
    std::uint8_t frameType;  ///< Frame type.

    // Length of the final packet payload for codecs that cannot handle
    // zero padding, such as AV1 (Sunshine extension).
    boost::endian::little_uint16_at lastPayloadLen;  ///< Last payload len.

    std::uint8_t unknown[2];  ///< Reserved bytes with no known client-visible meaning.
  };

  static_assert(
    sizeof(video_short_frame_header_t) == 8,
    "Short frame header must be 8 bytes"
  );

  /**
   * @brief Packed RTP and video headers for an unencrypted video packet.
   */
  struct video_packet_raw_t {
    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    RTP_PACKET rtp;  ///< RTP header that prefixes this payload.
    char reserved[4];  ///< Reserved protocol padding bytes.

    NV_VIDEO_PACKET packet;  ///< GameStream video packet header.
  };

  /**
   * @brief AES-GCM prefix written before encrypted video packet payloads.
   */
  struct video_packet_enc_prefix_t {
    /**
     * @brief IV.
     */
    std::uint8_t iv[12];  // 12-byte IV is ideal for AES-GCM
    std::uint32_t frameNumber;  ///< Frame number.
    std::uint8_t tag[16];  ///< Authentication tag appended to the encrypted payload.
  };

  /**
   * @brief Packed RTP header for an audio packet.
   */
  struct audio_packet_t {
    RTP_PACKET rtp;  ///< RTP header that prefixes this payload.
  };

  /**
   * @brief Packed control-channel header used before control payloads.
   */
  struct control_header_v2 {
    std::uint16_t type;  ///< Control message type.
    std::uint16_t payloadLength;  ///< Payload length.

    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }
  };

  /**
   * @brief Control-channel termination message payload.
   */
  struct control_terminate_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint32_t ec;  ///< Error code reported by the termination message.
  };

  /**
   * @brief Control payload that sets controller rumble motors.
   */
  struct control_rumble_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint32_t useless;  ///< Reserved field kept for protocol compatibility.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint16_t lowfreq;  ///< Low-frequency rumble motor intensity.
    std::uint16_t highfreq;  ///< High-frequency rumble motor intensity.
  };

  /**
   * @brief Control payload that sets trigger rumble motors.
   */
  struct control_rumble_triggers_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint16_t left;  ///< Left trigger or motor intensity.
    std::uint16_t right;  ///< Right trigger or motor intensity.
  };

  /**
   * @brief Control payload that enables or disables motion reports.
   */
  struct control_set_motion_event_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint16_t reportrate;  ///< Requested motion report rate.
    std::uint8_t type;  ///< Protocol or controller type discriminator.
  };

  /**
   * @brief Control payload that sets controller RGB LED color.
   */
  struct control_set_rgb_led_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint8_t r;  ///< Red LED channel.
    std::uint8_t g;  ///< Green LED channel.
    std::uint8_t b;  ///< Blue LED channel.
  };

  /**
   * @brief Control payload that sets controller player indicator LEDs.
   */
  struct control_set_player_leds_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint8_t solid;  ///< Four-bit mask of solid player indicators.
    std::uint8_t flashing;  ///< Four-bit mask of flashing player indicators.
  };

  /**
   * @brief Control payload that configures DualSense adaptive triggers.
   */
  struct control_adaptive_triggers_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    /**
     * 0x04 - Right trigger
     * 0x08 - Left trigger
     */
    std::uint8_t event_flags;
    std::uint8_t type_left;  ///< Adaptive-trigger mode for the left trigger.
    std::uint8_t type_right;  ///< Adaptive-trigger mode for the right trigger.
    std::uint8_t left[DS_EFFECT_PAYLOAD_SIZE];  ///< Left adaptive-trigger effect payload.
    std::uint8_t right[DS_EFFECT_PAYLOAD_SIZE];  ///< Right adaptive-trigger effect payload.
  };

  /**
   * @brief Control payload that toggles HDR mode and carries metadata.
   */
  struct control_hdr_mode_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint8_t enabled;  ///< Nonzero when HDR should be enabled.

    // Sunshine protocol extension
    SS_HDR_METADATA metadata;  ///< HDR10 metadata sent with the control message.
  };

  /**
   * @brief Native-cursor control payload used by the Sunshine protocol extension.
   */
  struct control_native_cursor_t {
    control_header_v2 header;

    std::uint8_t flags;
    std::uint8_t format;
    std::uint16_t reserved;
    boost::endian::little_uint32_at x;
    boost::endian::little_uint32_at y;
    boost::endian::little_uint16_at width;
    boost::endian::little_uint16_at height;
    boost::endian::little_uint16_at hotspotX;
    boost::endian::little_uint16_at hotspotY;
    boost::endian::little_uint32_at shapeId;
    boost::endian::little_uint32_at imageSize;
  };

  /**
   * @brief Packed encrypted control-channel envelope.
   */
  typedef struct control_encrypted_t {
    std::uint16_t encryptedHeaderType;  ///< Always LE 0x0001.
    std::uint16_t length;  ///< Size of seq, tag, secondary header, and data.

    // seq is accepted as an arbitrary value in Moonlight
    std::uint32_t seq;  ///< Monotonically increasing sequence number used as the AES-GCM IV.

    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    // encrypted control_header_v2 and payload data follow
  } *control_encrypted_p;  ///< Alias for control encrypted p.

  /**
   * @brief Packed RTP and FEC headers for an audio recovery packet.
   */
  struct audio_fec_packet_t {
    RTP_PACKET rtp;  ///< RTP header that prefixes this payload.
    AUDIO_FEC_HEADER fecHeader;  ///< Audio forward-error-correction header.
  };

#pragma pack(pop)

  /**
   * @brief Round a byte count up to the next PKCS#7 padding boundary.
   *
   * @param size Number of bytes or elements requested.
   * @return `size` rounded up to the next PKCS#7 block boundary.
   */
  constexpr std::size_t round_to_pkcs7_padded(std::size_t size) {
    return ((size + 15) / 16) * 16;
  }

  constexpr std::size_t MAX_AUDIO_PACKET_SIZE = 1400;  ///< Protocol or platform constant for max audio packet size.

  /**
   * @brief AES key storage used for audio packet encryption.
   */
  using audio_aes_t = std::array<char, round_to_pkcs7_padded(MAX_AUDIO_PACKET_SIZE)>;

  /**
   * @brief Audio/video session identifier carried by GameStream packets.
   */
  using av_session_id_t = std::variant<asio::ip::address, std::string>;  // IP address or SS-Ping-Payload from RTSP handshake
  /**
   * @brief Mail queue carrying encoded stream packets to sender threads.
   */
  using message_queue_t = std::shared_ptr<safe::queue_t<std::pair<udp::endpoint, std::string>>>;
  /**
   * @brief Shared queue set used to distribute packet queues to broadcast workers.
   */
  using message_queue_queue_t = std::shared_ptr<safe::queue_t<std::tuple<socket_e, av_session_id_t, message_queue_t>>>;

  // return bytes written on success
  // return -1 on error
  static inline int encode_audio(bool encrypted, const audio::buffer_t &plaintext, uint8_t *destination, crypto::aes_t &iv, crypto::cipher::cbc_t &cbc) {
    // If encryption isn't enabled
    if (!encrypted) {
      std::copy(std::begin(plaintext), std::end(plaintext), destination);
      return (int) plaintext.size();
    }

    return cbc.encrypt(std::string_view {(char *) std::begin(plaintext), plaintext.size()}, destination, &iv);
  }

  static inline void while_starting_do_nothing(std::atomic<session::state_e> &state) {
    while (state.load(std::memory_order_acquire) == session::state_e::STARTING) {
      std::this_thread::sleep_for(1ms);
    }
  }

  /**
   * @brief ENet control server that routes incoming control packets to stream sessions.
   */
  class control_server_t {
  public:
    /**
     * @brief Bind the underlying socket or graphics resource to its target.
     *
     * @param address_family Address family.
     * @param port TCP or UDP port number.
     * @return Network operation status.
     */
    int bind(net::af_e address_family, std::uint16_t port) {
      _host = net::host_create(address_family, _addr, port);

      return !(bool) _host;
    }

    // Get session associated with address.
    // If none are found, try to find a session not yet claimed. (It will be marked by a port of value 0
    // If none of those are found, return nullptr
    /**
     * @brief Return the session value from the backend.
     *
     * @param peer Remote endpoint associated with the socket.
     * @param connect_data Connect data.
     * @return Existing session for the peer/connect-data pair, or nullptr when none matches.
     */
    session_t *get_session(const net::peer_t peer, uint32_t connect_data);

    // Circular dependency:
    //   iterate refers to session
    //   session refers to broadcast_ctx_t
    //   broadcast_ctx_t refers to control_server_t
    // Therefore, iterate is implemented further down the source file
    /**
     * @brief Service the control socket once and dispatch the resulting ENet event to its session.
     *
     * Every event refreshes the session's inbound inactivity deadline (`pingTimeout`). A connect event also
     * configures the peer's ENet retry timeout, which is separate from that deadline. ENet's defaults are floors:
     * the minimum is the larger of ENet's default minimum (5 s) and `ping_timeout`, so a short outage does not drop
     * the client, and the maximum is the larger of ENet's default maximum (30 s) and `ping_timeout`. A
     * `ping_timeout` below the defaults therefore never ends an active session earlier than ENet would.
     *
     * @param timeout Maximum time to wait for the operation.
     */
    void iterate(std::chrono::milliseconds timeout);

    /**
     * @brief Call the handler for a given control stream message.
     * @param type The message type.
     * @param session The session the message was received on.
     * @param payload The payload of the message.
     * @param reinjected `true` if this message is being reprocessed after decryption.
     */
    void call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected);

    /**
     * @brief Register or visit handlers stored in the map.
     *
     * @param type Protocol, message, or resource type selector.
     * @param cb Callback invoked for each matching message or session.
     */
    void map(uint16_t type, std::function<void(session_t *, const std::string_view &)> cb) {
      _map_type_cb.emplace(type, std::move(cb));
    }

    /**
     * @brief Send the serialized response over the active socket.
     *
     * @param payload Optional payload body to include in the response.
     * @param peer Remote endpoint associated with the socket.
     * @return Network operation status.
     */
    int send(const std::string_view &payload, net::peer_t peer) {
      auto packet = enet_packet_create(payload.data(), payload.size(), ENET_PACKET_FLAG_RELIABLE);
      if (enet_peer_send(peer, 0, packet)) {
        enet_packet_destroy(packet);

        return -1;
      }

      return 0;
    }

    /**
     * @brief Flush pending packets to the stream socket.
     */
    void flush() {
      enet_host_flush(_host.get());
    }

    // Callbacks
    std::unordered_map<std::uint16_t, std::function<void(session_t *, const std::string_view &)>> _map_type_cb;  ///< Control-message handlers keyed by packet type.

    // All active sessions (including those still waiting for a peer to connect)
    sync_util::sync_t<std::vector<session_t *>> _sessions;  ///< Active sessions registered with the control server.
    bool stopping = false;  ///< Whether control cleanup has begun; protected by the _sessions lock.

    // ENet peer to session mapping for sessions with a peer connected
    sync_util::sync_t<std::map<net::peer_t, session_t *>> _peer_to_session;  ///< Peer to session.

    ENetAddress _addr;  ///< Local ENet address used by the control channel.
    net::host_t _host;  ///< ENet host object that owns the control socket.
  };

  /**
   * @brief UDP broadcast socket and target address state.
   */
  struct broadcast_ctx_t {
    message_queue_queue_t message_queue_queue;  ///< Queues carrying encoded video and audio packets to sender threads.

    std::jthread recv_thread;  ///< Thread that receives incoming control-channel messages.
    std::jthread video_thread;  ///< Thread that sends encoded video packets.
    std::jthread audio_thread;  ///< Thread that sends encoded audio packets.
    std::jthread control_thread;  ///< Thread that runs the ENet control server.

    asio::io_context io_context;  ///< Asio context used by the UDP broadcast sockets.

    udp::socket video_sock {io_context};  ///< UDP socket bound for video packet transmission.
    udp::socket audio_sock {io_context};  ///< UDP socket bound for audio packet transmission.

    control_server_t control_server;  ///< ENet server for GameStream control packets.

    // Held for receive() so session teardown cannot destroy a microphone
    // receiver while the UDP thread is authenticating one of its packets.
    std::mutex microphone_sessions_mutex;
    std::map<std::string, session_t *> microphone_sessions;
  };

  /**
   * @brief Runtime state for one audio/video streaming session.
   */
  struct session_t {
    config_t config;  ///< Stream or encoder configuration captured for the worker.

    safe::mail_t mail;  ///< Mailbox used to distribute packets and lifecycle events.

    std::shared_ptr<input::input_t> input;  ///< Platform input device state for this stream.

    std::jthread audioThread;  ///< Audio thread.
    std::jthread videoThread;  ///< Video thread.

    std::chrono::steady_clock::time_point pingTimeout;  ///< Deadline for receiving the next client ping.
    std::array<message_queue_t, 2> initial_ping_messages {
      std::make_shared<message_queue_t::element_type>(30),
      std::make_shared<message_queue_t::element_type>(30),
    };  ///< Per-channel handshake queues, stopped immediately when the session is canceled.

    safe::shared_t<broadcast_ctx_t>::ptr_t broadcast_ref;  ///< Shared broadcast context retained while the session is active.

    boost::asio::ip::address localAddress;  ///< Local address.

    struct {
      std::string ping_payload;  ///< Payload expected from video-channel ping packets.

      int lowseq;  ///< Next base sequence number for video RTP packets.
      udp::endpoint peer;  ///< Client UDP endpoint for the video channel.

      std::optional<crypto::cipher::gcm_t> cipher;  ///< Optional AES-GCM cipher for encrypted video packets.
      std::uint64_t gcm_iv_counter;  ///< Counter incorporated into video AES-GCM initialization vectors.

      safe::mail_raw_t::event_t<bool> idr_events;  ///< Event requesting an instantaneous decoder refresh frame.
      safe::mail_raw_t::event_t<std::pair<int64_t, int64_t>> invalidate_ref_frames_events;  ///< Event carrying the reference-frame range to invalidate.

      std::unique_ptr<platf::deinit_t> qos;  ///< Lifetime guard for video-socket QoS configuration.
    } video;  ///< Video worker thread state for the active stream.

    struct {
      crypto::cipher::cbc_t cipher;  ///< AES-CBC cipher used for audio-packet encryption.
      std::string ping_payload;  ///< Payload expected from audio-channel ping packets.

      std::uint16_t sequenceNumber;  ///< Next RTP sequence number for an audio packet.
      // avRiKeyId == util::endian::big(First (sizeof(avRiKeyId)) bytes of launch_session->iv)
      std::uint32_t avRiKeyId;  ///< Base audio encryption key identifier derived from the launch-session IV.
      std::uint32_t timestamp;  ///< RTP timestamp for the next audio packet.
      udp::endpoint peer;  ///< Client UDP endpoint for the audio channel.
      std::mutex peer_mutex;  ///< Synchronizes microphone worker access to the client endpoint.
      std::unique_ptr<microphone::receiver_t> microphone;  ///< Optional microphone uplink receiver.

      util::buffer_t<char> shards;  ///< Backing storage for audio data and parity shards.
      util::buffer_t<uint8_t *> shards_p;  ///< Pointer table passed to the audio Reed-Solomon encoder.

      audio_fec_packet_t fec_packet;  ///< Reusable packet header for audio forward-error-correction shards.
      std::unique_ptr<platf::deinit_t> qos;  ///< Lifetime guard for audio-socket QoS configuration.
    } audio;  ///< Audio capture configuration for the stream..

    struct {
      crypto::cipher::gcm_t cipher;  ///< AES-GCM cipher for the encrypted control channel.
      crypto::aes_t legacy_input_enc_iv;  ///< Input IV used when full control-stream encryption is unavailable.
      crypto::aes_t incoming_iv;  ///< Initialization vector for incoming control messages.
      crypto::aes_t outgoing_iv;  ///< Initialization vector for outgoing control messages.

      std::uint32_t connect_data;  ///< Session identifier used by clients supporting `ML_FF_SESSION_ID_V1`.
      std::string expected_peer_address;  ///< Expected address for legacy clients without `ML_FF_SESSION_ID_V1`.

      net::peer_t peer;  ///< Connected ENet peer for the control channel.
      std::uint32_t seq;  ///< Sequence number for the next encrypted control message.

      platf::feedback_queue_t feedback_queue;  ///< Queue of controller feedback awaiting control-channel delivery.
      safe::mail_raw_t::event_t<video::hdr_info_t> hdr_queue;  ///< Queue of HDR metadata awaiting control-channel delivery.
      bool native_cursor_visible {};
      bool native_cursor_sent {};
      std::uint32_t native_cursor_shape_id {};
      std::uintptr_t native_cursor_handle_id {};
      std::uint16_t native_cursor_width {};
      std::uint16_t native_cursor_height {};
      std::uint16_t native_cursor_hotspot_x {};
      std::uint16_t native_cursor_hotspot_y {};
      std::uint32_t native_cursor_scale_x {1u << 16};
      std::uint32_t native_cursor_scale_y {1u << 16};
      std::uint32_t native_cursor_sent_scale_x {};
      std::uint32_t native_cursor_sent_scale_y {};

      bool clipboard_negotiated {};
      bool clipboard_client_can_send {};
      bool clipboard_client_can_receive {};
      std::uint8_t clipboard_client_capabilities {};
      std::uint32_t clipboard_next_sequence {1};
      std::uint32_t clipboard_last_local_hash {};
      std::uint32_t clipboard_last_remote_hash {};
      std::uint64_t clipboard_client_origin_id {};
      std::uint64_t clipboard_local_origin_id {};
      std::uint64_t clipboard_local_item_id {};
      std::uint8_t clipboard_local_mime_type {};
      std::vector<std::uint8_t> clipboard_local_data;
      std::uint64_t clipboard_requested_origin_id {};
      std::uint64_t clipboard_requested_item_id {};
      std::uint8_t clipboard_requested_mime_type {};
      std::uint32_t clipboard_recv_sequence {};
      std::uint64_t clipboard_recv_origin_id {};
      std::uint64_t clipboard_recv_item_id {};
      std::uint8_t clipboard_recv_mime_type {};
      std::uint32_t clipboard_recv_total_length {};
      std::uint32_t clipboard_recv_offset {};
      std::vector<std::uint8_t> clipboard_recv_buffer;
      std::uint64_t clipboard_last_sequence {};
    } control;  ///< Runtime state for the encrypted GameStream control channel.

    std::uint32_t launch_session_id;  ///< RTSP launch-session ID associated with this stream.
    std::string client_cert;  ///< PEM certificate for the paired client owning the stream.
    std::string input_session_id;  ///< Stable client identity used to retain input devices across resume.

    safe::mail_raw_t::event_t<bool> shutdown_event;  ///< Event raised when the stream should shut down.
    safe::signal_t controlEnd;  ///< Signal raised when the control channel exits.

    std::atomic<session::state_e> state;  ///< Current lifecycle state observed by stream workers.
  };

  /**
   * First part of cipher must be struct of type control_encrypted_t
   *
   * returns empty string_view on failure
   * returns string_view pointing to payload data
   */
  template<std::size_t max_payload_size>
  static inline std::string_view encode_control(session_t *session, const std::string_view &plaintext, std::array<std::uint8_t, max_payload_size> &tagged_cipher) {
    static_assert(
      max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size),
      "max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size)"
    );

    if (session->config.controlProtocolType != 13) {
      return plaintext;
    }

    auto seq = session->control.seq++;

    auto &iv = session->control.outgoing_iv;
    if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'CH' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 control stream messages
      // to be sent to each client before the IV repeats.
      iv.resize(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'H';  // Host originated
      iv[11] = 'C';  // Control stream
    } else {
      // Nvidia's old style encryption uses a 16-byte IV
      iv.resize(16);

      iv[0] = (std::uint8_t) seq;
    }

    auto packet = (control_encrypted_p) tagged_cipher.data();

    auto bytes = session->control.cipher.encrypt(plaintext, packet->payload(), &iv);
    if (bytes <= 0) {
      BOOST_LOG(error) << "Couldn't encrypt control data"sv;
      return {};
    }

    std::uint16_t packet_length = bytes + crypto::cipher::tag_size + sizeof(control_encrypted_t::seq);

    packet->encryptedHeaderType = util::endian::little(0x0001);
    packet->length = util::endian::little(packet_length);
    packet->seq = util::endian::little(seq);

    return std::string_view {(char *) tagged_cipher.data(), packet_length + sizeof(control_encrypted_t) - sizeof(control_encrypted_t::seq)};
  }

  static inline std::string_view encode_control(session_t *session, const std::string_view &plaintext, std::vector<std::uint8_t> &tagged_cipher) {
    if (session->config.controlProtocolType != 13) {
      return plaintext;
    }

    tagged_cipher.resize(sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(plaintext.size()) + crypto::cipher::tag_size);

    auto seq = session->control.seq++;

    auto &iv = session->control.outgoing_iv;
    if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
      iv.resize(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'H';
      iv[11] = 'C';
    } else {
      iv.resize(16);
      iv[0] = (std::uint8_t) seq;
    }

    auto packet = (control_encrypted_p) tagged_cipher.data();

    auto bytes = session->control.cipher.encrypt(plaintext, packet->payload(), &iv);
    if (bytes <= 0) {
      BOOST_LOG(error) << "Couldn't encrypt control data"sv;
      return {};
    }

    std::uint16_t packet_length = bytes + crypto::cipher::tag_size + sizeof(control_encrypted_t::seq);

    packet->encryptedHeaderType = util::endian::little(0x0001);
    packet->length = util::endian::little(packet_length);
    packet->seq = util::endian::little(seq);

    return std::string_view {(char *) tagged_cipher.data(), packet_length + sizeof(control_encrypted_t) - sizeof(control_encrypted_t::seq)};
  }

  /**
   * @brief Start periodic mDNS and service-discovery broadcasts.
   *
   * @param ctx Native context object used by the operation or callback.
   * @return 0 on success; nonzero when broadcast setup fails.
   */
  int start_broadcast(broadcast_ctx_t &ctx);
  /**
   * @brief Stop broadcast processing.
   *
   * @param ctx Native context object used by the operation or callback.
   */
  void end_broadcast(broadcast_ctx_t &ctx);

  static auto broadcast = safe::make_shared<broadcast_ctx_t>(start_broadcast, end_broadcast);

  /**
   * @brief Parse a control message from an ENet packet.
   *
   * @param packet ENet packet containing the control message type and payload.
   * @return The message type and payload view, or `std::nullopt` when the packet lacks a complete type.
   */
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet) {
    if (packet.data == nullptr || packet.dataLength < sizeof(std::uint16_t)) {
      return std::nullopt;
    }

    std::uint16_t type;
    std::memcpy(&type, packet.data, sizeof(type));

    return std::pair {
      type,
      std::string_view {
        reinterpret_cast<const char *>(packet.data) + sizeof(type),
        packet.dataLength - sizeof(type),
      },
    };
  }

  session_t *control_server_t::get_session(const net::peer_t peer, uint32_t connect_data) {
    {
      // Fast path - look up existing session by peer
      auto lg = _peer_to_session.lock();
      auto it = _peer_to_session->find(peer);
      if (it != _peer_to_session->end()) {
        return it->second;
      }
    }

    // Slow path - process new session
    TUPLE_2D(peer_port, peer_addr, platf::from_sockaddr_ex((sockaddr *) &peer->address.address));
    auto lg = _sessions.lock();
    for (auto pos = std::begin(*_sessions); pos != std::end(*_sessions); ++pos) {
      auto session_p = *pos;

      // Skip sessions that are already established
      if (session_p->control.peer) {
        continue;
      }

      // Identify the connection by the unique connect data if the client supports it.
      // Only fall back to IP address matching for clients without session ID support.
      if (session_p->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) {
        if (session_p->control.connect_data != connect_data) {
          continue;
        } else {
          BOOST_LOG(debug) << "Initialized new control stream session by connect data match [v2]"sv;
        }
      } else {
        if (session_p->control.expected_peer_address != peer_addr) {
          continue;
        } else {
          BOOST_LOG(debug) << "Initialized new control stream session by IP address match [v1]"sv;
        }
      }

      // Once the control stream connection is established, RTSP session state can be torn down
      rtsp_stream::launch_session_clear(session_p->launch_session_id);

      session_p->control.peer = peer;

      // Use the local address from the control connection as the source address
      // for other communications to the client. This is necessary to ensure
      // proper routing on multi-homed hosts.
      auto local_address = platf::from_sockaddr((sockaddr *) &peer->localAddress.address);
      try {
        session_p->localAddress = boost::asio::ip::make_address(local_address);
      } catch (const boost::system::system_error &e) {
        BOOST_LOG(error) << "boost::system::system_error in address parsing: " << e.what() << " (code: " << e.code() << ")"sv;
        throw;
      }

      BOOST_LOG(debug) << "Control local address ["sv << local_address << ']';
      BOOST_LOG(debug) << "Control peer address ["sv << peer_addr << ':' << peer_port << ']';

      // Insert this into the map for O(1) lookups in the future
      auto ptslg = _peer_to_session.lock();
      _peer_to_session->emplace(peer, session_p);
      return session_p;
    }

    return nullptr;
  }

  /**
   * @brief Call the handler for a given control stream message.
   * @param type The message type.
   * @param session The session the message was received on.
   * @param payload The payload of the message.
   * @param reinjected `true` if this message is being reprocessed after decryption.
   */
  void control_server_t::call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected) {
    // If we are using the encrypted control stream protocol, drop any messages that come off the wire unencrypted
    if (session->config.controlProtocolType == 13 && !reinjected && type != packetTypes[IDX_ENCRYPTED]) {
      BOOST_LOG(error) << "Dropping unencrypted message on encrypted control stream: "sv << util::hex(type).to_string_view();
      return;
    }

    auto cb = _map_type_cb.find(type);
    if (cb == std::end(_map_type_cb)) {
      BOOST_LOG(debug)
        << "type [Unknown] { "sv << util::hex(type).to_string_view() << " }"sv << std::endl
        << "---data---"sv << std::endl
        << util::hex_vec(payload) << std::endl
        << "---end data---"sv;
    } else {
      cb->second(session, payload);
    }
  }

  void control_server_t::iterate(std::chrono::milliseconds timeout) {
    ENetEvent event;
    auto res = enet_host_service(_host.get(), &event, (enet_uint32) timeout.count());

    if (res > 0) {
      auto session = get_session(event.peer, event.data);
      if (!session) {
        BOOST_LOG(warning) << "Rejected connection from ["sv << platf::from_sockaddr((sockaddr *) &event.peer->address.address) << "]: it's not properly set up"sv;
        enet_peer_disconnect_now(event.peer, 0);

        return;
      }

      session->pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      switch (event.type) {
        case ENET_EVENT_TYPE_RECEIVE:
          {
            net::packet_t packet {event.packet};
            auto message = parse_control_packet(*packet);
            if (message) {
              call(message->first, session, message->second, false);
            }
          }
          break;
        case ENET_EVENT_TYPE_CONNECT:
          {
            BOOST_LOG(info) << "CLIENT CONNECTED"sv;
            // Without this the peer keeps ENet's default timeout (5 s minimum), so a short network outage
            // drops the client even though the session itself tolerates ping_timeout. Extend ENet's retry
            // window when the session's inactivity timeout needs more time; never shorten ENet's defaults.
            const auto ping_timeout = static_cast<enet_uint32>(config::stream.ping_timeout.count());
            enet_peer_timeout(
              event.peer,
              0,
              std::max<enet_uint32>(ENET_PEER_TIMEOUT_MINIMUM, ping_timeout),
              std::max<enet_uint32>(ENET_PEER_TIMEOUT_MAXIMUM, ping_timeout)
            );
          }
          break;
        case ENET_EVENT_TYPE_DISCONNECT:
          BOOST_LOG(info) << "CLIENT DISCONNECTED"sv;
          // No more clients to send video data to ^_^
          if (session->state == session::state_e::RUNNING) {
            session::stop(*session);
          }
          break;
        case ENET_EVENT_TYPE_NONE:
          break;
      }
    }
  }

#ifdef SUNSHINE_TESTS

  /**
   * @brief Accept a loopback ENet client on a test control server and read the retry timeout it configured.
   *
   * Registers one session with session-ID matching, binds the control server to an ephemeral loopback port and
   * services a local ENet client with the matching connect data until `control_server_t::iterate()` accepts it.
   *
   * @return Minimum and maximum ENet retry timeout of the accepted server peer in milliseconds, or `std::nullopt`
   *         when no peer was accepted within two seconds.
   */
  std::optional<std::pair<std::uint32_t, std::uint32_t>> test_accepted_peer_timeout() {
    constexpr std::uint32_t connect_data = 0x5E551D01;

    auto session = std::make_unique<session_t>();
    session->config.mlFeatureFlags = ML_FF_SESSION_ID_V1;
    session->control.connect_data = connect_data;

    control_server_t server;
    if (server.bind(net::af_e::IPV4, 0)) {
      return std::nullopt;
    }
    {
      auto lg = server._sessions.lock();
      server._sessions->push_back(session.get());
    }

    net::host_t client {enet_host_create(AF_INET, nullptr, 1, 1, 0, 0)};
    if (!client) {
      return std::nullopt;
    }
    // Keep the bound IPv4 address and port and replace only the wildcard host with loopback.
    ENetAddress address = server._host->address;
    reinterpret_cast<sockaddr_in *>(&address.address)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!enet_host_connect(client.get(), &address, 1, connect_data)) {
      return std::nullopt;
    }

    std::optional<std::pair<std::uint32_t, std::uint32_t>> timeout;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!timeout && std::chrono::steady_clock::now() < deadline) {
      ENetEvent event;
      enet_host_service(client.get(), &event, 10);
      server.iterate(10ms);
      if (session->control.peer) {
        timeout = std::pair {session->control.peer->timeoutMinimum, session->control.peer->timeoutMaximum};
      }
    }

    auto lg = server._peer_to_session.lock();
    server._peer_to_session->clear();
    return timeout;
  }
#endif

  namespace fec {
    /**
     * @brief Owning pointer for a Reed-Solomon encoder instance.
     */
    using rs_t = util::safe_ptr<reed_solomon, [](reed_solomon *rs) {
      reed_solomon_release(rs);
    }>;

    /**
     * @brief Reed-Solomon FEC encoder state for video packets.
     */
    struct fec_t {
      size_t data_shards;  ///< Number of original packet shards in each FEC block.
      size_t nr_shards;  ///< Total data and recovery shards generated for each FEC block.
      size_t percentage;  ///< Recovery-shard percentage requested for the stream.

      size_t blocksize;  ///< Bytes reserved for the payload portion of each shard.
      size_t prefixsize;  ///< Bytes reserved before each shard payload for protocol headers.
      util::buffer_t<char> shards;  ///< Contiguous backing storage for all encoded FEC shards.
      util::buffer_t<char> headers;  ///< Backing storage for the RTP/FEC headers attached to shards.
      util::buffer_t<uint8_t *> shards_p;  ///< Pointer table passed to the Reed-Solomon encoder.

      std::vector<platf::buffer_descriptor_t> payload_buffers;  ///< Platform send descriptors for FEC payload buffers.

      /**
       * @brief Return the FEC shard data pointer for a packet-group element.
       *
       * @param el Packet-group element index.
       * @return Pointer to the shard bytes for the requested element.
       */
      char *data(size_t el) {
        return (char *) shards_p[el];
      }

      /**
       * @brief Return the FEC prefix bytes for the current packet group.
       *
       * @param el Packet-group element index.
       * @return Pointer to the element's prefix bytes, or nullptr when no prefix is used.
       */
      char *prefix(size_t el) {
        return prefixsize ? &headers[el * prefixsize] : nullptr;
      }

      /**
       * @brief Return the serialized size of the current object.
       *
       * @return Number of elements currently stored.
       */
      size_t size() const {
        return nr_shards;
      }
    };

    static fec_t encode(const std::string_view &payload, size_t blocksize, size_t fecpercentage, size_t minparityshards, size_t prefixsize) {
      auto payload_size = payload.size();

      auto pad = payload_size % blocksize != 0;

      auto aligned_data_shards = payload_size / blocksize;
      auto data_shards = aligned_data_shards + (pad ? 1 : 0);
      auto parity_shards = (data_shards * fecpercentage + 99) / 100;

      // increase the FEC percentage for this frame if the parity shard minimum is not met
      if (parity_shards < minparityshards && fecpercentage != 0) {
        parity_shards = minparityshards;
        fecpercentage = (100 * parity_shards) / data_shards;

        BOOST_LOG(verbose) << "Increasing FEC percentage to "sv << fecpercentage << " to meet parity shard minimum"sv << std::endl;
      }

      auto nr_shards = data_shards + parity_shards;

      // If we need to store a zero-padded data shard, allocate that first to
      // to keep the shards in order and reduce buffer fragmentation
      auto parity_shard_offset = pad ? 1 : 0;
      util::buffer_t<char> shards {(parity_shard_offset + parity_shards) * blocksize};
      util::buffer_t<uint8_t *> shards_p {nr_shards};
      std::vector<platf::buffer_descriptor_t> payload_buffers;
      payload_buffers.reserve(2);

      // Point into the payload buffer for all except the final padded data shard
      auto next = std::begin(payload);
      for (auto x = 0; x < aligned_data_shards; ++x) {
        shards_p[x] = (uint8_t *) next;
        next += blocksize;
      }
      payload_buffers.emplace_back(std::begin(payload), aligned_data_shards * blocksize);

      // If the last data shard needs to be zero-padded, we must use the shards buffer
      if (pad) {
        shards_p[aligned_data_shards] = (uint8_t *) &shards[0];

        // GCC doesn't figure out that std::copy_n() can be replaced with memcpy() here
        // and ends up compiling a horribly slow element-by-element copy loop, so we
        // help it by using memcpy()/memset() directly.
        auto copy_len = std::min<size_t>(blocksize, std::end(payload) - next);
        std::memcpy(shards_p[aligned_data_shards], next, copy_len);
        if (copy_len < blocksize) {
          // Zero any additional space after the end of the payload
          std::memset(shards_p[aligned_data_shards] + copy_len, 0, blocksize - copy_len);
        }
      }

      // Add a payload buffer describing the shard buffer
      payload_buffers.emplace_back(std::begin(shards), shards.size());

      if (fecpercentage != 0) {
        // Point into our allocated buffer for the parity shards
        for (auto x = 0; x < parity_shards; ++x) {
          shards_p[data_shards + x] = (uint8_t *) &shards[(parity_shard_offset + x) * blocksize];
        }

        // packets = parity_shards + data_shards
        rs_t rs {reed_solomon_new((int) data_shards, (int) parity_shards)};

        reed_solomon_encode(rs.get(), shards_p.begin(), (int) nr_shards, (int) blocksize);
      }

      return {
        data_shards,
        nr_shards,
        fecpercentage,
        blocksize,
        prefixsize,
        std::move(shards),
        util::buffer_t<char> {nr_shards * prefixsize},
        std::move(shards_p),
        std::move(payload_buffers),
      };
    }
  }  // namespace fec

  /**
   * @brief Combines two buffers and inserts new buffers at each slice boundary of the result.
   * @param insert_size The number of bytes to insert.
   * @param slice_size The number of bytes between insertions.
   * @param data1 The first data buffer.
   * @param data2 The second data buffer.
   *
   * @return Combined buffer with insert padding written at each slice boundary.
   */
  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2) {
    auto data_size = data1.size() + data2.size();
    auto pad = data_size % slice_size != 0;
    auto elements = data_size / slice_size + (pad ? 1 : 0);

    std::vector<uint8_t> result;
    result.resize(elements * insert_size + data_size);

    auto next = std::begin(data1);
    auto end = std::end(data1);
    for (auto x = 0; x < elements; ++x) {
      void *p = &result[x * (insert_size + slice_size)];

      // For the last iteration, only copy to the end of the data
      if (x == elements - 1) {
        slice_size = data_size - (x * slice_size);
      }

      // Test if this slice will extend into the next buffer
      if (next + slice_size > end) {
        // Copy the first portion from the first buffer
        auto copy_len = end - next;
        std::copy(next, end, (char *) p + insert_size);

        // Copy the remaining portion from the second buffer
        next = std::begin(data2);
        end = std::end(data2);
        std::copy(next, next + (slice_size - copy_len), (char *) p + copy_len + insert_size);
        next += slice_size - copy_len;
      } else {
        std::copy(next, next + slice_size, (char *) p + insert_size);
        next += slice_size;
      }
    }

    return result;
  }

  /**
   * @brief Replace a byte sequence in an encoded packet.
   *
   * @param original Original text value used when reporting a parsing failure.
   * @param old Byte sequence to replace in encoded packets.
   * @param _new Replacement byte sequence inserted into encoded packets.
   * @return Copy of the original buffer with each matching byte sequence replaced.
   */
  std::vector<uint8_t> replace(const std::string_view &original, const std::string_view &old, const std::string_view &_new) {
    std::vector<uint8_t> replaced;
    replaced.reserve(original.size() + _new.size() - old.size());

    auto begin = std::begin(original);
    auto end = std::end(original);
    auto next = std::search(begin, end, std::begin(old), std::end(old));

    std::copy(begin, next, std::back_inserter(replaced));
    if (next != end) {
      std::copy(std::begin(_new), std::end(_new), std::back_inserter(replaced));
      std::copy(next + old.size(), end, std::back_inserter(replaced));
    }

    return replaced;
  }

  std::uint32_t clipboard_hash(std::string_view content) {
    std::uint32_t hash = 2166136261u;
    for (unsigned char byte : content) {
      hash ^= byte;
      hash *= 16777619u;
    }
    return hash ? hash : 1;
  }

  std::uint8_t clipboard_host_capabilities() {
    const auto capabilities = static_cast<std::uint8_t>(
      (platf::clipboard_capabilities() &
       (LI_CLIPBOARD_CAP_TEXT |
        LI_CLIPBOARD_CAP_PNG |
        LI_CLIPBOARD_CAP_BLOB |
        LI_CLIPBOARD_CAP_FILES |
        LI_CLIPBOARD_CAP_FILE_STREAMS)) |
      LI_CLIPBOARD_CAP_CAN_SEND |
      LI_CLIPBOARD_CAP_CAN_RECEIVE
    );
    return LiIsValidClipboardCapabilities(capabilities) ? capabilities : 0;
  }

  std::uint32_t next_clipboard_sequence(session_t *session) {
    auto sequence = session->control.clipboard_next_sequence++;
    if (session->control.clipboard_next_sequence == 0) {
      session->control.clipboard_next_sequence = 1;
    }
    return sequence;
  }

  int send_clipboard_message(session_t *session, std::uint8_t op, std::uint8_t mime_type, std::uint8_t flags, std::uint32_t sequence, std::uint64_t origin_id, std::uint64_t item_id, std::uint32_t total_length, std::uint32_t chunk_offset, const std::uint8_t *data, std::uint32_t data_length) {
    if (!session->control.peer || data_length > LI_CLIPBOARD_MAX_CHUNK_BYTES || (data_length != 0 && data == nullptr)) {
      return -1;
    }

    std::vector<std::uint8_t> plaintext(sizeof(control_header_v2) + LI_CLIPBOARD_HEADER_SIZE + data_length);
    auto control_header = reinterpret_cast<control_header_v2 *>(plaintext.data());
    control_header->type = packetTypes[IDX_CLIPBOARD];
    control_header->payloadLength = static_cast<std::uint16_t>(LI_CLIPBOARD_HEADER_SIZE + data_length);

    LI_CLIPBOARD_HEADER header {
      LI_CLIPBOARD_VERSION,
      op,
      mime_type,
      flags,
      sequence,
      origin_id,
      item_id,
      total_length,
      chunk_offset,
      data_length,
    };
    if (!LiIsValidClipboardMessage(
          &header,
          LI_CLIPBOARD_HEADER_SIZE + data_length
        )) {
      return -1;
    }
    auto payload = plaintext.data() + sizeof(control_header_v2);
    if (!LiEncodeClipboardHeader(payload, LI_CLIPBOARD_HEADER_SIZE, &header)) {
      return -1;
    }
    if (data_length != 0) {
      std::copy_n(data, data_length, payload + LI_CLIPBOARD_HEADER_SIZE);
    }

    std::vector<std::uint8_t> encrypted_payload;
    auto encoded = encode_control(session, {reinterpret_cast<const char *>(plaintext.data()), plaintext.size()}, encrypted_payload);
    if (encoded.empty()) {
      return -1;
    }
    if (session->broadcast_ref->control_server.send(encoded, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send clipboard message to ["sv << addr << ':' << port << ']';
      return -1;
    }
    return 0;
  }

  int send_clipboard_control(session_t *session, std::uint8_t op, std::uint8_t mime_type, std::uint8_t flags, std::uint32_t sequence, std::uint64_t origin_id, std::uint64_t item_id, std::uint32_t total_length) {
    return send_clipboard_message(session, op, mime_type, flags, sequence, origin_id, item_id, total_length, 0, nullptr, 0);
  }

  int send_clipboard_data(session_t *session, std::uint32_t sequence, std::uint8_t mime_type, std::uint64_t origin_id, std::uint64_t item_id, const std::vector<std::uint8_t> &data) {
    const auto total_length = static_cast<std::uint32_t>(data.size());
    for (std::uint32_t offset = 0; offset <= total_length; offset += LI_CLIPBOARD_MAX_CHUNK_BYTES) {
      const auto remaining = total_length - offset;
      const auto chunk_length = total_length == 0 ? 0 : std::min(remaining, LI_CLIPBOARD_MAX_CHUNK_BYTES);
      if (send_clipboard_message(session, LI_CLIPBOARD_OP_DATA, mime_type, 0, sequence, origin_id, item_id, total_length, offset, data.empty() ? nullptr : data.data() + offset, chunk_length)) {
        return -1;
      }
      if (total_length == 0 || chunk_length == remaining) {
        break;
      }
    }
    return 0;
  }

  int send_clipboard_hello(session_t *session) {
    return send_clipboard_control(session, LI_CLIPBOARD_OP_HELLO, LI_CLIPBOARD_MIME_NONE, clipboard_host_capabilities(), next_clipboard_sequence(session), clipboard_host_origin_id(), 0, 0);
  }

  void send_clipboard_nack(
    session_t *session,
    const LI_CLIPBOARD_HEADER &header,
    std::uint8_t reason
  ) {
    send_clipboard_control(session, LI_CLIPBOARD_OP_NACK, header.mimeType, reason, header.sequence, header.originId, header.itemId, 0);
  }

  void reset_clipboard_reassembly(session_t *session) {
    session->control.clipboard_recv_sequence = 0;
    session->control.clipboard_recv_origin_id = 0;
    session->control.clipboard_recv_item_id = 0;
    session->control.clipboard_recv_mime_type = LI_CLIPBOARD_MIME_NONE;
    session->control.clipboard_recv_total_length = 0;
    session->control.clipboard_recv_offset = 0;
    session->control.clipboard_recv_buffer.clear();
  }

  enum class clipboard_apply_result_e {
    applied,
    invalid_data,
    unsupported,
    source_unavailable,
    temporary,
  };

  std::uint8_t clipboard_apply_nack_reason(
    clipboard_apply_result_e result
  ) {
    switch (result) {
      case clipboard_apply_result_e::invalid_data:
        return LI_CLIPBOARD_NACK_INVALID_DATA;
      case clipboard_apply_result_e::unsupported:
        return LI_CLIPBOARD_NACK_UNSUPPORTED;
      case clipboard_apply_result_e::source_unavailable:
        return LI_CLIPBOARD_NACK_SOURCE_UNAVAILABLE;
      case clipboard_apply_result_e::temporary:
        return LI_CLIPBOARD_NACK_TEMPORARY;
      case clipboard_apply_result_e::applied:
      default:
        return LI_CLIPBOARD_NACK_INVALID_DATA;
    }
  }

  clipboard_apply_result_e apply_clipboard_content(std::uint8_t mime_type, std::uint64_t origin_id, std::uint64_t item_id, const std::vector<std::uint8_t> &data, std::uint8_t client_capabilities) {
    platf::clipboard_content_t content {
      .mime_type = mime_type,
      .origin_id = origin_id,
      .item_id = item_id,
      .data = data,
    };

    if (mime_type == LI_CLIPBOARD_MIME_TEXT_UTF8) {
      if (!LiIsValidUtf8ClipboardText(data.data(), data.size())) {
        return clipboard_apply_result_e::invalid_data;
      }
    } else if (mime_type == LI_CLIPBOARD_MIME_PNG) {
      if (!LiIsValidClipboardPngHeader(data.data(), data.size())) {
        return clipboard_apply_result_e::invalid_data;
      }
    } else if (mime_type == LI_CLIPBOARD_MIME_FILE_OFFER) {
      LI_CLIPBOARD_FILE_OFFER offer;
      if (!LiDecodeClipboardFileOffer(data.data(), data.size(), &offer)) {
        return clipboard_apply_result_e::invalid_data;
      }
      content.file_transfer_id.assign(offer.id, offer.idLength);
      if (!clipboard_file_store::resolve_remote_offer(
             content.file_transfer_id,
             origin_id
          )
             .ok) {
        return clipboard_apply_result_e::source_unavailable;
      }
      return platf::set_clipboard_content(content) ?
               clipboard_apply_result_e::applied :
               clipboard_apply_result_e::temporary;
    } else if (mime_type == LI_CLIPBOARD_MIME_BLOB_REFERENCE) {
      LI_CLIPBOARD_BLOB_REFERENCE reference;
      if (!LiDecodeClipboardBlobReference(data.data(), data.size(), &reference)) {
        return clipboard_apply_result_e::invalid_data;
      }

      if (!LiIsClipboardMimeSupported(reference.targetMimeType, client_capabilities)) {
        return clipboard_apply_result_e::unsupported;
      }
      auto blob = clipboard_blob_store::get(reference.id);
      if (!blob.found || blob.origin_id != origin_id || blob.bytes.size() != reference.size || !std::equal(blob.sha256.begin(), blob.sha256.end(), reference.sha256) || ((reference.targetMimeType == LI_CLIPBOARD_MIME_TEXT_UTF8 && blob.mime != "text/plain") || (reference.targetMimeType == LI_CLIPBOARD_MIME_PNG && blob.mime != "image/png"))) {
        return blob.found ?
                 clipboard_apply_result_e::invalid_data :
                 clipboard_apply_result_e::source_unavailable;
      }
      content.mime_type = reference.targetMimeType;
      content.data = std::move(blob.bytes);
      if (content.mime_type == LI_CLIPBOARD_MIME_TEXT_UTF8 && !LiIsValidUtf8ClipboardText(content.data.data(), content.data.size())) {
        return clipboard_apply_result_e::invalid_data;
      }
      if (content.mime_type == LI_CLIPBOARD_MIME_PNG && !LiIsValidClipboardPngHeader(content.data.data(), content.data.size())) {
        return clipboard_apply_result_e::invalid_data;
      }
    } else {
      return clipboard_apply_result_e::unsupported;
    }

    return platf::set_clipboard_content(content) ?
             clipboard_apply_result_e::applied :
             clipboard_apply_result_e::temporary;
  }

  void release_local_clipboard_file_offer(
    const std::vector<std::uint8_t> &wire_data,
    std::uint8_t wire_mime,
    std::uint64_t authorized_origin_id
  ) {
    if (wire_mime != LI_CLIPBOARD_MIME_FILE_OFFER || authorized_origin_id == 0) {
      return;
    }

    LI_CLIPBOARD_FILE_OFFER offer {};
    if (LiDecodeClipboardFileOffer(wire_data.data(), wire_data.size(), &offer)) {
      clipboard_file_store::release_local_source(
        std::string {offer.id, offer.idLength},
        authorized_origin_id
      );
    }
  }

  int announce_clipboard_content(session_t *session, platf::clipboard_content_t content) {
    if (content.origin_id == 0 || content.item_id == 0 || (content.data.empty() && content.paths.empty() && content.mime_type != LI_CLIPBOARD_MIME_TEXT_UTF8)) {
      return -1;
    }

    std::uint8_t wire_mime = content.mime_type;
    std::vector<std::uint8_t> wire_data = std::move(content.data);
    if (content.mime_type == LI_CLIPBOARD_MIME_FILE_OFFER) {
      if (content.paths.empty() || (session->control.clipboard_client_capabilities & (LI_CLIPBOARD_CAP_FILES | LI_CLIPBOARD_CAP_FILE_STREAMS)) != (LI_CLIPBOARD_CAP_FILES | LI_CLIPBOARD_CAP_FILE_STREAMS)) {
        return -1;
      }

      auto stored = clipboard_file_store::register_local_offer(
        content.paths,
        session->control.clipboard_client_origin_id,
        std::to_string(content.origin_id) + ':' + std::to_string(content.item_id)
      );
      if (!stored.ok || stored.id.empty() || stored.id.size() > LI_CLIPBOARD_FILE_OFFER_ID_MAX_BYTES) {
        BOOST_LOG(warning)
          << "Failed to register clipboard file offer for client: "
          << (stored.error.empty() ? "invalid_offer_id" : stored.error);
        return -1;
      }

      LI_CLIPBOARD_FILE_OFFER offer {};
      offer.idLength = static_cast<std::uint8_t>(stored.id.size());
      std::copy(stored.id.begin(), stored.id.end(), offer.id);

      wire_data.resize(LI_CLIPBOARD_MAX_FILE_OFFER_BYTES);
      std::size_t encoded_length = 0;
      if (!LiEncodeClipboardFileOffer(
            wire_data.data(),
            wire_data.size(),
            &offer,
            &encoded_length
          )) {
        return -1;
      }
      wire_data.resize(encoded_length);
      wire_mime = LI_CLIPBOARD_MIME_FILE_OFFER;
    }

    const auto inline_limit = LiGetClipboardMimeSizeLimit(wire_mime);
    if (inline_limit == 0) {
      return -1;
    }

    if (wire_data.size() > inline_limit) {
      if ((session->control.clipboard_client_capabilities & LI_CLIPBOARD_CAP_BLOB) == 0 || wire_data.size() > clipboard_blob_store::max_blob_bytes) {
        return -1;
      }

      const char *mime = wire_mime == LI_CLIPBOARD_MIME_TEXT_UTF8 ? "text/plain" : "image/png";
      auto stored = clipboard_blob_store::put(std::move(wire_data), mime, content.origin_id, std::to_string(content.origin_id) + ':' + std::to_string(content.item_id));
      if (!stored.ok) {
        return -1;
      }

      LI_CLIPBOARD_BLOB_REFERENCE reference {};
      reference.targetMimeType = wire_mime;
      reference.size = static_cast<std::uint32_t>(stored.size);
      reference.idLength = static_cast<std::uint8_t>(stored.id.size());
      std::copy(stored.id.begin(), stored.id.end(), reference.id);
      std::copy(stored.sha256.begin(), stored.sha256.end(), reference.sha256);

      wire_data.resize(LI_CLIPBOARD_MAX_BLOB_REFERENCE_BYTES);
      std::size_t encoded_length = 0;
      if (!LiEncodeClipboardBlobReference(wire_data.data(), wire_data.size(), &reference, &encoded_length)) {
        return -1;
      }
      wire_data.resize(encoded_length);
      wire_mime = LI_CLIPBOARD_MIME_BLOB_REFERENCE;
    }

    const auto previous_origin_id =
      session->control.clipboard_local_origin_id;
    const auto previous_item_id =
      session->control.clipboard_local_item_id;
    const auto previous_mime =
      session->control.clipboard_local_mime_type;
    auto previous_data =
      std::move(session->control.clipboard_local_data);

    session->control.clipboard_local_origin_id = content.origin_id;
    session->control.clipboard_local_item_id = content.item_id;
    session->control.clipboard_local_mime_type = wire_mime;
    session->control.clipboard_local_data = std::move(wire_data);
    const auto result = send_clipboard_control(
      session,
      LI_CLIPBOARD_OP_ANNOUNCE,
      wire_mime,
      0,
      next_clipboard_sequence(session),
      content.origin_id,
      content.item_id,
      static_cast<std::uint32_t>(
        session->control.clipboard_local_data.size()
      )
    );
    if (result != 0) {
      release_local_clipboard_file_offer(
        session->control.clipboard_local_data,
        session->control.clipboard_local_mime_type,
        session->control.clipboard_client_origin_id
      );
      session->control.clipboard_local_origin_id = previous_origin_id;
      session->control.clipboard_local_item_id = previous_item_id;
      session->control.clipboard_local_mime_type = previous_mime;
      session->control.clipboard_local_data = std::move(previous_data);
      return result;
    }

    release_local_clipboard_file_offer(
      previous_data,
      previous_mime,
      session->control.clipboard_client_origin_id
    );
    return 0;
  }

  void handle_clipboard_message(session_t *session, const std::string_view &payload) {
    LI_CLIPBOARD_HEADER header;
    if (!LiDecodeClipboardHeader(reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size(), &header) || !LiIsValidClipboardMessage(&header, payload.size())) {
      return;
    }

    const auto *chunk_data = reinterpret_cast<const std::uint8_t *>(payload.data()) + LI_CLIPBOARD_HEADER_SIZE;
    const auto size_limit = LiGetClipboardMimeSizeLimit(header.mimeType);

    switch (header.op) {
      case LI_CLIPBOARD_OP_HELLO:
        unregister_clipboard_origin(session->control.clipboard_client_origin_id, session->control.clipboard_client_capabilities);
        session->control.clipboard_client_origin_id = header.originId;
        session->control.clipboard_client_capabilities = header.flags;
        register_clipboard_origin(header.originId, header.flags);
        session->control.clipboard_client_can_send = (header.flags & LI_CLIPBOARD_CAP_CAN_SEND) != 0;
        session->control.clipboard_client_can_receive = (header.flags & LI_CLIPBOARD_CAP_CAN_RECEIVE) != 0;
        session->control.clipboard_negotiated = true;
        session->control.clipboard_last_sequence = platf::clipboard_sequence();
        send_clipboard_hello(session);
        break;

      case LI_CLIPBOARD_OP_ANNOUNCE:
        if (!session->control.clipboard_negotiated || !session->control.clipboard_client_can_send || (clipboard_host_capabilities() & LI_CLIPBOARD_CAP_CAN_RECEIVE) == 0 || header.originId != session->control.clipboard_client_origin_id || header.itemId == 0 || size_limit == 0 || header.totalLength > size_limit || header.chunkOffset != 0 || header.chunkLength != 0 || !LiIsClipboardMimeSupported(header.mimeType, session->control.clipboard_client_capabilities) || !LiIsClipboardMimeSupported(header.mimeType, clipboard_host_capabilities())) {
          send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_UNSUPPORTED);
          return;
        }

        reset_clipboard_reassembly(session);
        session->control.clipboard_requested_origin_id = header.originId;
        session->control.clipboard_requested_item_id = header.itemId;
        session->control.clipboard_requested_mime_type = header.mimeType;
        send_clipboard_control(session, LI_CLIPBOARD_OP_REQUEST, header.mimeType, 0, header.sequence, header.originId, header.itemId, header.totalLength);
        break;

      case LI_CLIPBOARD_OP_REQUEST:
        if (header.originId == 0 || header.itemId == 0 || header.originId != session->control.clipboard_local_origin_id || header.itemId != session->control.clipboard_local_item_id || header.mimeType != session->control.clipboard_local_mime_type || header.totalLength != session->control.clipboard_local_data.size()) {
          send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_SOURCE_UNAVAILABLE);
        } else if (send_clipboard_data(session, header.sequence, header.mimeType, header.originId, header.itemId, session->control.clipboard_local_data)) {
          send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_TEMPORARY);
        }
        break;

      case LI_CLIPBOARD_OP_DATA:
        if (!session->control.clipboard_negotiated || header.originId != session->control.clipboard_requested_origin_id || header.itemId != session->control.clipboard_requested_item_id || header.mimeType != session->control.clipboard_requested_mime_type || size_limit == 0 || header.totalLength > size_limit) {
          reset_clipboard_reassembly(session);
          send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_INVALID_DATA);
          return;
        }

        if (header.chunkOffset == 0) {
          reset_clipboard_reassembly(session);
          session->control.clipboard_recv_sequence = header.sequence;
          session->control.clipboard_recv_origin_id = header.originId;
          session->control.clipboard_recv_item_id = header.itemId;
          session->control.clipboard_recv_mime_type = header.mimeType;
          session->control.clipboard_recv_total_length = header.totalLength;
          try {
            session->control.clipboard_recv_buffer.resize(header.totalLength);
          } catch (const std::bad_alloc &) {
            reset_clipboard_reassembly(session);
            send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_BUSY);
            return;
          }
        }

        if (session->control.clipboard_recv_sequence != header.sequence || session->control.clipboard_recv_origin_id != header.originId || session->control.clipboard_recv_item_id != header.itemId || session->control.clipboard_recv_mime_type != header.mimeType || session->control.clipboard_recv_total_length != header.totalLength || session->control.clipboard_recv_offset != header.chunkOffset) {
          reset_clipboard_reassembly(session);
          send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_INVALID_DATA);
          return;
        }

        if (header.chunkLength != 0) {
          std::copy_n(chunk_data, header.chunkLength, session->control.clipboard_recv_buffer.data() + header.chunkOffset);
        }
        session->control.clipboard_recv_offset = header.chunkOffset + header.chunkLength;
        if (session->control.clipboard_recv_offset == session->control.clipboard_recv_total_length) {
          auto content = std::move(session->control.clipboard_recv_buffer);
          reset_clipboard_reassembly(session);
          const auto apply_result = apply_clipboard_content(header.mimeType, header.originId, header.itemId, content, session->control.clipboard_client_capabilities);
          const bool applied = apply_result == clipboard_apply_result_e::applied;
          session->control.clipboard_requested_origin_id = 0;
          session->control.clipboard_requested_item_id = 0;
          session->control.clipboard_requested_mime_type = LI_CLIPBOARD_MIME_NONE;
          if (applied) {
            session->control.clipboard_last_sequence = platf::clipboard_sequence();
          }
          send_clipboard_control(
            session,
            applied ? LI_CLIPBOARD_OP_ACK : LI_CLIPBOARD_OP_NACK,
            header.mimeType,
            applied ? 0 : clipboard_apply_nack_reason(apply_result),
            header.sequence,
            header.originId,
            header.itemId,
            0
          );
        }
        break;

      case LI_CLIPBOARD_OP_RELEASE:
        if (header.originId == session->control.clipboard_requested_origin_id && header.itemId == session->control.clipboard_requested_item_id) {
          reset_clipboard_reassembly(session);
          session->control.clipboard_requested_origin_id = 0;
          session->control.clipboard_requested_item_id = 0;
          session->control.clipboard_requested_mime_type = LI_CLIPBOARD_MIME_NONE;
        }
        break;

      case LI_CLIPBOARD_OP_ACK:
      case LI_CLIPBOARD_OP_NACK:
        break;

      default:
        send_clipboard_nack(session, header, LI_CLIPBOARD_NACK_UNSUPPORTED);
        break;
    }
  }

  void poll_clipboard(session_t *session) {
    if (!session->control.clipboard_negotiated || !session->control.clipboard_client_can_receive) {
      return;
    }

    const auto sequence = platf::clipboard_sequence();
    if (sequence == 0 || sequence == session->control.clipboard_last_sequence) {
      return;
    }

    const auto allowed_capabilities = session->control.clipboard_client_capabilities &
                                      clipboard_host_capabilities();
    if (allowed_capabilities == 0) {
      session->control.clipboard_last_sequence = sequence;
      return;
    }

    static clipboard::monitor_t monitor {
      [](std::uint8_t capabilities, platf::clipboard_content_t &content) {
        return platf::get_clipboard_content(capabilities, content);
      },
    };
    auto snapshot = monitor.poll(sequence, allowed_capabilities);
    if (!snapshot) {
      return;
    }

    // A failed read is final for this native sequence. Retrying an external
    // clipboard provider on every control-loop iteration can create an
    // unbounded queue without producing a different result.
    session->control.clipboard_last_sequence = sequence;
    if (!snapshot->has_content) {
      return;
    }

    auto content = snapshot->content;
    if (content.origin_id == 0 || content.item_id == 0) {
      content.origin_id = clipboard_host_origin_id();
      content.item_id = clipboard_host_item_id.fetch_add(1);
      if (content.item_id == 0) {
        content.item_id = clipboard_host_item_id.fetch_add(1);
      }
    }
    announce_clipboard_content(session, std::move(content));
  }

  /**
   * @brief Check whether negotiated extensions permit this feedback wire format.
   * @param config Negotiated configuration for the receiving session.
   * @param type Controller feedback message type.
   * @return True when the message cannot be mistaken for another negotiated extension.
   */
  bool supports_feedback_message(const config_t &config, platf::gamepad_feedback_e type) {
    // Native cursor clients already use 0x5504, which upstream subsequently
    // assigned to player LEDs. Preserve the existing cursor wire contract.
    return type != platf::gamepad_feedback_e::set_player_leds || !config.nativeCursor;
  }

  /**
   * @brief Pass gamepad feedback data back to the client.
   * @param session The session object.
   * @param msg The message to pass.
   * @return 0 on success.
   */
  int send_feedback_msg(session_t *session, platf::gamepad_feedback_msg_t &msg) {
    if (!supports_feedback_message(session->config, msg.type)) {
      return 0;
    }

    if (!session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send gamepad feedback data, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    std::string payload;
    if (msg.type == platf::gamepad_feedback_e::rumble) {
      control_rumble_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble;

      plaintext.useless = 0xC0FFEE;
      plaintext.id = util::endian::little(msg.id);
      plaintext.lowfreq = util::endian::little(data.lowfreq);
      plaintext.highfreq = util::endian::little(data.highfreq);

      BOOST_LOG(verbose) << "Rumble: "sv << msg.id << " :: "sv << util::hex(data.lowfreq).to_string_view() << " :: "sv << util::hex(data.highfreq).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::rumble_triggers) {
      control_rumble_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_TRIGGER_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble_triggers;

      plaintext.id = util::endian::little(msg.id);
      plaintext.left = util::endian::little(data.left_trigger);
      plaintext.right = util::endian::little(data.right_trigger);

      BOOST_LOG(verbose) << "Rumble triggers: "sv << msg.id << " :: "sv << util::hex(data.left_trigger).to_string_view() << " :: "sv << util::hex(data.right_trigger).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_motion_event_state) {
      control_set_motion_event_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_MOTION_EVENT];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.motion_event_state;

      plaintext.id = util::endian::little(msg.id);
      plaintext.reportrate = util::endian::little(data.report_rate);
      plaintext.type = data.motion_type;

      BOOST_LOG(verbose) << "Motion event state: "sv << msg.id << " :: "sv << util::hex(data.report_rate).to_string_view() << " :: "sv << util::hex(data.motion_type).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_rgb_led) {
      control_set_rgb_led_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_RGB_LED];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rgb_led;

      plaintext.id = util::endian::little(msg.id);
      plaintext.r = data.r;
      plaintext.g = data.g;
      plaintext.b = data.b;

      BOOST_LOG(verbose) << "RGB: "sv << msg.id << " :: "sv << util::hex(data.r).to_string_view() << util::hex(data.g).to_string_view() << util::hex(data.b).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_player_leds) {
      control_set_player_leds_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_PLAYER_LEDS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.player_leds;

      plaintext.id = util::endian::little(msg.id);
      plaintext.solid = data.solid;
      plaintext.flashing = data.flashing;

      BOOST_LOG(verbose) << "Player LEDs: "sv << msg.id << " :: solid "sv << util::hex(data.solid).to_string_view() << " :: flashing "sv << util::hex(data.flashing).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_adaptive_triggers) {
      control_adaptive_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_ADAPTIVE_TRIGGERS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      plaintext.id = util::endian::little(msg.id);
      plaintext.event_flags = msg.data.adaptive_triggers.event_flags;
      plaintext.type_left = msg.data.adaptive_triggers.type_left;
      std::ranges::copy(msg.data.adaptive_triggers.left, plaintext.left);
      plaintext.type_right = msg.data.adaptive_triggers.type_right;
      std::ranges::copy(msg.data.adaptive_triggers.right, plaintext.right);

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else {
      BOOST_LOG(error) << "Unknown gamepad feedback message type"sv;
      return -1;
    }

    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send gamepad feedback to ["sv << addr << ':' << port << ']';

      return -1;
    }

    return 0;
  }

  /**
   * @brief Send the selected HDR mode to the connected client over the control channel.
   *
   * @param session Active streaming or pairing session for the request.
   * @param hdr_info HDR info.
   * @return 0 when the control message is queued; nonzero when no control peer is ready.
   */
  int send_hdr_mode(session_t *session, video::hdr_info_t hdr_info) {
    if (!session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send HDR mode, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    control_hdr_mode_t plaintext {};
    plaintext.header.type = packetTypes[IDX_HDR_MODE];
    plaintext.header.payloadLength = sizeof(control_hdr_mode_t) - sizeof(control_header_v2);

    plaintext.enabled = hdr_info->enabled;
    plaintext.metadata = hdr_info->metadata;

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send HDR mode to ["sv << addr << ':' << port << ']';

      return -1;
    }

    BOOST_LOG(debug) << "Sent HDR mode: " << hdr_info->enabled;
    return 0;
  }

  int send_native_cursor(session_t *session, const platf::cursor_info_t &cursor_probe) {
    if (!session->control.peer || !session->config.nativeCursor) {
      return 0;
    }

    const bool shape_changed = cursor_probe.visible &&
                               (!session->control.native_cursor_sent ||
                                session->control.native_cursor_shape_id != cursor_probe.shape_id ||
                                session->control.native_cursor_handle_id != cursor_probe.handle_id ||
                                session->control.native_cursor_width != cursor_probe.width ||
                                session->control.native_cursor_height != cursor_probe.height ||
                                session->control.native_cursor_hotspot_x != cursor_probe.hotspot_x ||
                                session->control.native_cursor_hotspot_y != cursor_probe.hotspot_y);
    const bool state_changed = !session->control.native_cursor_sent ||
                               session->control.native_cursor_visible != cursor_probe.visible ||
                               session->control.native_cursor_sent_scale_x != session->control.native_cursor_scale_x ||
                               session->control.native_cursor_sent_scale_y != session->control.native_cursor_scale_y ||
                               shape_changed;

    if (!state_changed) {
      return 0;
    }

    platf::cursor_info_t cursor = cursor_probe;
    if (session->config.nativeCursorVersion < LI_NATIVE_CURSOR_VERSION_MONOCHROME) {
      cursor.format = platf::cursor_format_e::bgra;
    }

    if (shape_changed) {
      auto cursor_shape = platf::capture_native_cursor_shape(cursor);
      if (!cursor_shape) {
        return -1;
      }

      cursor = std::move(*cursor_shape);
    }

    constexpr std::uint32_t cursor_scale_payload_size = sizeof(std::uint32_t) * 2;
    const std::uint32_t image_size = shape_changed ? static_cast<std::uint32_t>(cursor.image_data.size()) : 0;
    if (image_size > std::numeric_limits<std::uint16_t>::max() - sizeof(control_native_cursor_t) - cursor_scale_payload_size) {
      BOOST_LOG(debug) << "Skipping oversized native cursor image ["sv << image_size << " bytes]"sv;
      return -1;
    }

    std::vector<std::uint8_t> plaintext(sizeof(control_native_cursor_t) + image_size + cursor_scale_payload_size);
    auto packet = (control_native_cursor_t *) plaintext.data();
    packet->header.type = packetTypes[IDX_NATIVE_CURSOR];
    packet->header.payloadLength = static_cast<std::uint16_t>(plaintext.size() - sizeof(control_header_v2));
    packet->flags = (cursor.visible ? LI_NATIVE_CURSOR_FLAG_VISIBLE : 0) |
                    (shape_changed ? LI_NATIVE_CURSOR_FLAG_SHAPE : 0);
    packet->format = static_cast<std::uint8_t>(cursor.format);
    packet->reserved = 0;
    packet->x = static_cast<std::uint32_t>(cursor.x);
    packet->y = static_cast<std::uint32_t>(cursor.y);
    packet->width = shape_changed ? cursor.width : 0;
    packet->height = shape_changed ? cursor.height : 0;
    packet->hotspotX = shape_changed ? cursor.hotspot_x : 0;
    packet->hotspotY = shape_changed ? cursor.hotspot_y : 0;
    packet->shapeId = cursor.visible ? cursor.shape_id : 0;
    packet->imageSize = image_size;

    if (image_size) {
      std::copy(cursor.image_data.begin(), cursor.image_data.end(), (std::uint8_t *) (packet + 1));
    }
    auto cursor_scale = (std::uint8_t *) (packet + 1) + image_size;
    write_le32(cursor_scale, session->control.native_cursor_scale_x);
    write_le32(cursor_scale + sizeof(std::uint32_t), session->control.native_cursor_scale_y);

    std::vector<std::uint8_t> encrypted_payload;
    auto payload = encode_control(session, {(char *) plaintext.data(), plaintext.size()}, encrypted_payload);
    if (payload.empty()) {
      return -1;
    }

    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send native cursor to ["sv << addr << ':' << port << ']';

      return -1;
    }

    session->control.native_cursor_sent = true;
    session->control.native_cursor_visible = cursor.visible;
    session->control.native_cursor_shape_id = cursor.visible ? cursor.shape_id : 0;
    session->control.native_cursor_handle_id = cursor.visible ? cursor.handle_id : 0;
    session->control.native_cursor_width = cursor.visible ? cursor.width : 0;
    session->control.native_cursor_height = cursor.visible ? cursor.height : 0;
    session->control.native_cursor_hotspot_x = cursor.visible ? cursor.hotspot_x : 0;
    session->control.native_cursor_hotspot_y = cursor.visible ? cursor.hotspot_y : 0;
    session->control.native_cursor_sent_scale_x = session->control.native_cursor_scale_x;
    session->control.native_cursor_sent_scale_y = session->control.native_cursor_scale_y;
    return 0;
  }

  /**
   * @brief Run the broadcast control-channel worker thread.
   *
   * @param server RTSP server instance handling the request.
   */
  void controlBroadcastThread(control_server_t *server) {
    server->map(packetTypes[IDX_PERIODIC_PING], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_PERIODIC_PING]"sv;
    });

    server->map(packetTypes[IDX_START_A], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_A]"sv;
    });

    server->map(packetTypes[IDX_START_B], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_B]"sv;
    });

    server->map(packetTypes[IDX_LOSS_STATS], [&](session_t *session, const std::string_view &payload) {
      int32_t *stats = (int32_t *) payload.data();
      auto count = stats[0];
      std::chrono::milliseconds t {stats[1]};

      auto lastGoodFrame = stats[3];

      BOOST_LOG(verbose)
        << "type [IDX_LOSS_STATS]"sv << std::endl
        << "---begin stats---" << std::endl
        << "loss count since last report [" << count << ']' << std::endl
        << "time in milli since last report [" << t.count() << ']' << std::endl
        << "last good frame [" << lastGoodFrame << ']' << std::endl
        << "---end stats---";
    });

    server->map(packetTypes[IDX_REQUEST_IDR_FRAME], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_REQUEST_IDR_FRAME]"sv;

      session->video.idr_events->raise(true);
    });

    server->map(packetTypes[IDX_INVALIDATE_REF_FRAMES], [&](session_t *session, const std::string_view &payload) {
      auto frames = (std::int64_t *) payload.data();
      auto firstFrame = frames[0];
      auto lastFrame = frames[1];

      BOOST_LOG(debug)
        << "type [IDX_INVALIDATE_REF_FRAMES]"sv << std::endl
        << "firstFrame [" << firstFrame << ']' << std::endl
        << "lastFrame [" << lastFrame << ']';

      session->video.invalidate_ref_frames_events->raise(std::make_pair(firstFrame, lastFrame));
    });

    server->map(packetTypes[IDX_CLIPBOARD], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_CLIPBOARD]"sv;
      handle_clipboard_message(session, payload);
    });

    server->map(packetTypes[IDX_INPUT_DATA], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_INPUT_DATA]"sv;

      auto tagged_cipher_length = util::endian::big(*(int32_t *) payload.data());
      std::string_view tagged_cipher {payload.data() + sizeof(tagged_cipher_length), (size_t) tagged_cipher_length};

      std::vector<uint8_t> plaintext;

      auto &cipher = session->control.cipher;
      auto &iv = session->control.legacy_input_enc_iv;
      if (cipher.decrypt(tagged_cipher, plaintext, &iv)) {
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }

      if (tagged_cipher_length >= 16 + iv.size()) {
        std::copy(payload.end() - 16, payload.end(), std::begin(iv));
      }

      input::passthrough(session->input, std::move(plaintext));
    });

    server->map(packetTypes[IDX_ENCRYPTED], [server](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_ENCRYPTED]"sv;

      auto header = (control_encrypted_p) (payload.data() - 2);

      auto length = util::endian::little(header->length);
      auto seq = util::endian::little(header->seq);

      if (length < (16 + 4 + 4)) {
        BOOST_LOG(warning) << "Control: Runt packet"sv;
        return;
      }

      auto tagged_cipher_length = length - 4;
      std::string_view tagged_cipher {(char *) header->payload(), (size_t) tagged_cipher_length};

      auto &cipher = session->control.cipher;
      auto &iv = session->control.incoming_iv;
      if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
        // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
        // Section 8.2.1. The sequence number is our "invocation" field and the 'CC' in the
        // high bytes is the "fixed" field. Because each client provides their own unique
        // key, our values in the fixed field need only uniquely identify each independent
        // use of the client's key with AES-GCM in our code.
        //
        // The sequence number is 32 bits long which allows for 2^32 control stream messages
        // to be received from each client before the IV repeats.
        iv.resize(12);
        std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
        iv[10] = 'C';  // Client originated
        iv[11] = 'C';  // Control stream
      } else {
        // Nvidia's old style encryption uses a 16-byte IV
        iv.resize(16);

        iv[0] = (std::uint8_t) seq;
      }

      std::vector<uint8_t> plaintext;
      if (cipher.decrypt(tagged_cipher, plaintext, &iv)) {
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }

      auto type = *(std::uint16_t *) plaintext.data();
      std::string_view next_payload {(char *) plaintext.data() + 4, plaintext.size() - 4};

      if (type == packetTypes[IDX_ENCRYPTED]) {
        BOOST_LOG(error) << "Bad packet type [IDX_ENCRYPTED] found"sv;
        session::stop(*session);
        return;
      }

      // IDX_INPUT_DATA callback will attempt to decrypt unencrypted data, therefore we need pass it directly
      if (type == packetTypes[IDX_INPUT_DATA]) {
        plaintext.erase(std::begin(plaintext), std::begin(plaintext) + 4);
        input::passthrough(session->input, std::move(plaintext));
      } else {
        server->call(type, session, next_payload, true);
      }
    });

    // This thread handles latency-sensitive control messages
    platf::set_thread_name("stream::controlBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    // Check for both the full shutdown event and the shutdown event for this
    // broadcast to ensure we can inform connected clients of our graceful
    // termination when we shut down.
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    while (!shutdown_event->peek() && !broadcast_shutdown_event->peek()) {
      bool has_session_awaiting_peer = false;
      bool has_native_cursor_session = false;
      std::optional<platf::cursor_info_t> native_cursor;

      {
        auto lg = server->_sessions.lock();

        auto now = std::chrono::steady_clock::now();

        KITTY_WHILE_LOOP(auto pos = std::begin(*server->_sessions), pos != std::end(*server->_sessions), {
          // Don't perform additional session processing if we're shutting down
          if (shutdown_event->peek() || broadcast_shutdown_event->peek()) {
            break;
          }

          auto session = *pos;

          if (now > session->pingTimeout) {
            auto address = session->control.peer ? platf::from_sockaddr((sockaddr *) &session->control.peer->address.address) : session->control.expected_peer_address;
            BOOST_LOG(info) << address << ": Ping Timeout"sv;
            session::stop(*session);
          }

          if (session->state.load(std::memory_order_acquire) == session::state_e::STOPPING) {
            pos = server->_sessions->erase(pos);

            if (session->control.peer) {
              {
                auto ptslg = server->_peer_to_session.lock();
                server->_peer_to_session->erase(session->control.peer);
              }

              enet_peer_disconnect_now(session->control.peer, 0);
            }

            session->controlEnd.raise(true);
            continue;
          }

          // Remember if we have a session that's waiting for a peer to connect to the
          // control stream. This ensures the clients are properly notified even when
          // the app terminates before they finish connecting.
          if (!session->control.peer) {
            has_session_awaiting_peer = true;
          } else {
            auto &feedback_queue = session->control.feedback_queue;
            while (feedback_queue->peek()) {
              auto feedback_msg = feedback_queue->pop();

              send_feedback_msg(session, *feedback_msg);
            }

            auto &hdr_queue = session->control.hdr_queue;
            while (session->control.peer && hdr_queue->peek()) {
              auto hdr_info = hdr_queue->pop();

              send_hdr_mode(session, std::move(hdr_info));
            }

            poll_clipboard(session);

            if (session->config.nativeCursor) {
              auto touch_port_event = session->mail->event<input::touch_port_t>(mail::touch_port);
              if (touch_port_event->peek()) {
                auto touch_port = touch_port_event->view();
                if (touch_port && touch_port->scalar_inv > 0.0f) {
                  auto fixed_scale = static_cast<std::uint32_t>((1.0f / touch_port->scalar_inv) * 65536.0f + 0.5f);
                  session->control.native_cursor_scale_x = fixed_scale ? fixed_scale : 1;
                  session->control.native_cursor_scale_y = fixed_scale ? fixed_scale : 1;
                }
              }

              has_native_cursor_session = true;
              if (!native_cursor) {
                native_cursor = platf::probe_native_cursor();
              }
              if (native_cursor) {
                send_native_cursor(session, *native_cursor);
              }
            }
          }

          ++pos;
        })
      }

      // Don't break until any pending sessions either expire or connect
      if (proc::proc.running() == 0 && !has_session_awaiting_peer) {
        BOOST_LOG(info) << "Process terminated"sv;
        break;
      }

      server->iterate(has_native_cursor_session ? 16ms : 150ms);
    }

    // Let all remaining connections know the server is shutting down
    // reason: graceful termination
    std::uint32_t reason = 0x80030023;

    control_terminate_t plaintext;
    plaintext.header.type = packetTypes[IDX_TERMINATION];
    plaintext.header.payloadLength = sizeof(plaintext.ec);
    plaintext.ec = util::endian::big<uint32_t>(reason);

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto lg = server->_sessions.lock();
    server->stopping = true;
    for (auto pos = std::begin(*server->_sessions); pos != std::end(*server->_sessions); ++pos) {
      auto session = *pos;

      // We may not have gotten far enough to have an ENet connection yet
      if (session->control.peer) {
        auto payload = encode_control(session, util::view(plaintext), encrypted_payload);

        if (server->send(payload, session->control.peer)) {
          TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
          BOOST_LOG(warning) << "Couldn't send termination code to ["sv << addr << ':' << port << ']';
        }
      }

      session::stop(*session);
      session->controlEnd.raise(true);
    }

    server->flush();
  }

  /**
   * @brief Receive thread data.
   *
   * @param ctx Native context object used by the operation or callback.
   */
  void recvThread(broadcast_ctx_t &ctx) {
    std::map<av_session_id_t, message_queue_t> peer_to_video_session;
    std::map<av_session_id_t, message_queue_t> peer_to_audio_session;

    auto &video_sock = ctx.video_sock;
    auto &audio_sock = ctx.audio_sock;

    auto &message_queue_queue = ctx.message_queue_queue;
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    auto &io = ctx.io_context;

    udp::endpoint peer[2];

    std::array<char, 2048> buf[2];
    std::function<void(const boost::system::error_code, size_t)> recv_func[2];

    platf::set_thread_name("stream::recv");

    auto populate_peer_to_session = [&]() {
      while (message_queue_queue->peek()) {
        auto message_queue_opt = message_queue_queue->pop();
        TUPLE_3D_REF(socket_type, session_id, message_queue, *message_queue_opt);

        switch (socket_type) {
          case socket_e::video:
            if (message_queue) {
              peer_to_video_session.emplace(session_id, message_queue);
            } else {
              peer_to_video_session.erase(session_id);
            }
            break;
          case socket_e::audio:
            if (message_queue) {
              peer_to_audio_session.emplace(session_id, message_queue);
            } else {
              peer_to_audio_session.erase(session_id);
            }
            break;
        }
      }
    };

    auto recv_func_init = [&](udp::socket &sock, int buf_elem, std::map<av_session_id_t, message_queue_t> &peer_to_session) {
      recv_func[buf_elem] = [&, buf_elem](const boost::system::error_code &ec, size_t bytes) {
        auto fg = util::fail_guard([&]() {
          sock.async_receive_from(asio::buffer(buf[buf_elem]), peer[buf_elem], 0, recv_func[buf_elem]);
        });

        auto &recv_peer = peer[buf_elem];
        auto type_str = buf_elem ? "AUDIO"sv : "VIDEO"sv;
        BOOST_LOG(verbose) << "Recv: "sv << recv_peer.address().to_string() << ':' << recv_peer.port() << " :: " << type_str;

        populate_peer_to_session();

        // No data, yet no error
        if (ec == boost::system::errc::connection_refused || ec == boost::system::errc::connection_reset) {
          return;
        }

        if (ec || !bytes) {
          BOOST_LOG(error) << "Couldn't receive data from udp socket: "sv << ec.message();
          return;
        }

        if (bytes == 4 && std::string_view {buf[buf_elem].data(), bytes} == "PING"sv) {
          // For legacy PING packets, find the matching session by address.
          auto it = peer_to_session.find(recv_peer.address());
          if (it != std::end(peer_to_session)) {
            BOOST_LOG(debug) << "RAISE: "sv << recv_peer.address().to_string() << ':' << recv_peer.port() << " :: " << type_str;
            it->second->raise(recv_peer, std::string {buf[buf_elem].data(), bytes});
          }
        } else if (bytes == sizeof(SS_PING)) {
          auto ping = (PSS_PING) buf[buf_elem].data();

          // For new PING packets that include a client identifier, search by payload.
          auto it = peer_to_session.find(std::string {ping->payload, sizeof(ping->payload)});
          if (it != std::end(peer_to_session)) {
            BOOST_LOG(debug) << "RAISE: "sv << recv_peer.address().to_string() << ':' << recv_peer.port() << " :: " << type_str;
            it->second->raise(recv_peer, std::string {buf[buf_elem].data(), bytes});
          }
        } else if (buf_elem == 1) {
          microphone::receive_result_t result;
          session_t *matched_session = nullptr;
          udp::endpoint previous_peer;

          {
            std::lock_guard lock {ctx.microphone_sessions_mutex};

            // Try the bound endpoint first. A same-address endpoint is only a
            // candidate until its SRTP packet authenticates successfully.
            for (const auto &[_, session] : ctx.microphone_sessions) {
              udp::endpoint session_peer;
              {
                std::lock_guard peer_lock {session->audio.peer_mutex};
                session_peer = session->audio.peer;
              }
              if (session_peer == recv_peer) {
                result = session->audio.microphone->receive(
                  {buf[buf_elem].data(), bytes}
                );
                if (result.authenticated) {
                  matched_session = session;
                  previous_peer = session_peer;
                }
                break;
              }
            }

            if (!matched_session) {
              for (const auto &[_, session] : ctx.microphone_sessions) {
                udp::endpoint session_peer;
                {
                  std::lock_guard peer_lock {session->audio.peer_mutex};
                  session_peer = session->audio.peer;
                }
                if (session_peer.address() != recv_peer.address()) {
                  continue;
                }

                result = session->audio.microphone->receive(
                  {buf[buf_elem].data(), bytes}
                );
                if (result.authenticated) {
                  matched_session = session;
                  previous_peer = session_peer;
                  break;
                }
              }
            }

            if (matched_session && previous_peer != recv_peer) {
              std::lock_guard peer_lock {matched_session->audio.peer_mutex};
              matched_session->audio.peer = recv_peer;
              BOOST_LOG(info) << "Promoted authenticated microphone endpoint from "sv
                              << previous_peer << " to "sv << recv_peer;
            }
          }

          if (matched_session && !result.reply.empty()) {
            auto reply = std::make_shared<std::vector<std::uint8_t>>(std::move(result.reply));
            audio_sock.async_send_to(
              asio::buffer(*reply),
              recv_peer,
              [reply](const boost::system::error_code &send_ec, std::size_t) {
                if (send_ec) {
                  BOOST_LOG(warning) << "Unable to send microphone receiver report: "sv
                                     << send_ec.message();
                }
              }
            );
          }
        }
      };
    };

    recv_func_init(video_sock, 0, peer_to_video_session);
    recv_func_init(audio_sock, 1, peer_to_audio_session);

    video_sock.async_receive_from(asio::buffer(buf[0]), peer[0], 0, recv_func[0]);
    audio_sock.async_receive_from(asio::buffer(buf[1]), peer[1], 0, recv_func[1]);

    while (!broadcast_shutdown_event->peek()) {
      io.run();
    }
  }

  /**
   * @brief Run the broadcast video sender thread.
   *
   * @param sock Socket used to read or write the protocol message.
   */
  void videoBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    auto video_epoch = std::chrono::steady_clock::now();

    // Video traffic is sent on this thread
    platf::set_thread_name("stream::videoBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    logging::min_max_avg_periodic_logger<double> frame_processing_latency_logger(debug, "Frame processing latency", "ms");

    logging::time_delta_periodic_logger frame_send_batch_latency_logger(debug, "Network: each send_batch() latency");
    logging::time_delta_periodic_logger frame_fec_latency_logger(debug, "Network: each FEC block latency");
    logging::time_delta_periodic_logger frame_network_latency_logger(debug, "Network: frame's overall network latency");

    crypto::aes_t iv(12);

    auto timer = platf::create_high_precision_timer();
    if (!timer || !*timer) {
      BOOST_LOG(error) << "Failed to create timer, aborting video broadcast thread";
      return;
    }

    auto ratecontrol_next_frame_start = std::chrono::steady_clock::now();

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      frame_network_latency_logger.first_point_now();

      auto session = (session_t *) packet->channel_data;
      auto lowseq = session->video.lowseq;

      std::string_view payload {(char *) packet->data(), packet->data_size()};
      std::vector<uint8_t> payload_with_replacements;

      // Apply replacements on the packet payload before performing any other operations.
      // We need to know the final frame size to calculate the last packet size, and we
      // must avoid matching replacements against the frame header or any other non-video
      // part of the payload.
      if (packet->is_idr() && packet->replacements) {
        for (auto &replacement : *packet->replacements) {
          auto frame_old = replacement.old;
          auto frame_new = replacement._new;

          payload_with_replacements = replace(payload, frame_old, frame_new);
          payload = {(char *) payload_with_replacements.data(), payload_with_replacements.size()};
        }
      }

      video_short_frame_header_t frame_header = {};
      frame_header.headerType = 0x01;  // Short header type
      frame_header.frameType = packet->is_idr()                     ? 2 :
                               packet->after_ref_frame_invalidation ? 5 :
                                                                      1;
      frame_header.lastPayloadLen = (payload.size() + sizeof(frame_header)) % (session->config.packetsize - sizeof(NV_VIDEO_PACKET));
      if (frame_header.lastPayloadLen == 0) {
        frame_header.lastPayloadLen = session->config.packetsize - sizeof(NV_VIDEO_PACKET);
      }

      if (packet->frame_timestamp) {
        auto duration_to_latency = [](const std::chrono::steady_clock::duration &duration) {
          const auto duration_us = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
          return (uint16_t) std::clamp<decltype(duration_us)>((duration_us + 50) / 100, 0, std::numeric_limits<uint16_t>::max());
        };

        uint16_t latency = duration_to_latency(std::chrono::steady_clock::now() - *packet->frame_timestamp);
        frame_header.frame_processing_latency = latency;
        frame_processing_latency_logger.collect_and_log(latency / 10.);
      } else {
        frame_header.frame_processing_latency = 0;
      }

      auto fecPercentage = config::stream.fec_percentage;

      // Insert space for packet headers
      auto blocksize = session->config.packetsize + MAX_RTP_HEADER_SIZE;
      auto payload_blocksize = blocksize - sizeof(video_packet_raw_t);
      auto payload_new = concat_and_insert(sizeof(video_packet_raw_t), payload_blocksize, std::string_view {(char *) &frame_header, sizeof(frame_header)}, payload);

      payload = std::string_view {(char *) payload_new.data(), payload_new.size()};

      // There are 2 bits for FEC block count for a maximum of 4 FEC blocks
      constexpr auto MAX_FEC_BLOCKS = 4;

      // The max number of data shards per block is found by solving this system of equations for D:
      // D = 255 - P
      // P = D * F
      // which results in the solution:
      // D = 255 / (1 + F)
      // multiplied by 100 since F is the percentage as an integer:
      // D = (255 * 100) / (100 + F)
      auto max_data_shards_per_fec_block = (DATA_SHARDS_MAX * 100) / (100 + fecPercentage);

      // Compute the number of FEC blocks needed for this frame using the block size and max shards
      auto max_data_per_fec_block = max_data_shards_per_fec_block * blocksize;
      auto fec_blocks_needed = (payload.size() + (max_data_per_fec_block - 1)) / max_data_per_fec_block;

      // If the number of FEC blocks needed exceeds the protocol limit, turn off FEC for this frame.
      // For normal FEC percentages, this should only happen for enormous frames (over 800 packets at 20%).
      if (fec_blocks_needed > MAX_FEC_BLOCKS) {
        BOOST_LOG(warning) << "Skipping FEC for abnormally large encoded frame (needed "sv << fec_blocks_needed << " FEC blocks)"sv;
        fecPercentage = 0;
        fec_blocks_needed = MAX_FEC_BLOCKS;
      }

      std::array<std::string_view, MAX_FEC_BLOCKS> fec_blocks;
      auto fec_blocks_begin = std::begin(fec_blocks);
      auto fec_blocks_end = std::begin(fec_blocks) + fec_blocks_needed;

      BOOST_LOG(verbose) << "Generating "sv << fec_blocks_needed << " FEC blocks"sv;

      // Align individual FEC blocks to blocksize
      auto unaligned_size = payload.size() / fec_blocks_needed;
      auto aligned_size = ((unaligned_size + (blocksize - 1)) / blocksize) * blocksize;

      // If we exceed the 10-bit FEC packet index (which means our frame exceeded 4096 packets),
      // the frame will be unrecoverable. Log an error for this case.
      if (aligned_size / blocksize >= 1024) {
        BOOST_LOG(error) << "Encoder produced a frame too large to send! Is the encoder broken? (needed "sv << (aligned_size / blocksize) << " packets)"sv;
      }

      // Split the data into aligned FEC blocks
      for (int x = 0; x < fec_blocks_needed; ++x) {
        if (x == fec_blocks_needed - 1) {
          // The last block must extend to the end of the payload
          fec_blocks[x] = payload.substr(x * aligned_size);
        } else {
          // Earlier blocks just extend to the next block offset
          fec_blocks[x] = payload.substr(x * aligned_size, aligned_size);
        }
      }

      try {
        // Use around 80% of 1Gbps          1Gbps            percent    ms     packet      byte
        size_t ratecontrol_packets_in_1ms = std::giga::num * 80 / 100 / 1000 / blocksize / 8;

        // Send less than 64K in a single batch.
        // On Windows, batches above 64K seem to bypass SO_SNDBUF regardless of its size,
        // appear in "Other I/O" and begin waiting for interrupts.
        // This gives inconsistent performance so we'd rather avoid it.
        size_t send_batch_size = 64 * 1024 / blocksize;
        // Also don't exceed 64 packets, which can happen when Moonlight requests
        // unusually small packet size.
        // Generic Segmentation Offload on Linux can't do more than 64.
        send_batch_size = std::min<size_t>(64, send_batch_size);

        // Don't ignore the last ratecontrol group of the previous frame
        auto ratecontrol_frame_start = std::max(ratecontrol_next_frame_start, std::chrono::steady_clock::now());

        size_t ratecontrol_frame_packets_sent = 0;
        size_t ratecontrol_group_packets_sent = 0;

        auto blockIndex = 0;
        std::for_each(fec_blocks_begin, fec_blocks_end, [&](std::string_view &current_payload) {
          auto packets = (current_payload.size() + (blocksize - 1)) / blocksize;

          for (int x = 0; x < packets; ++x) {
            auto *inspect = (video_packet_raw_t *) &current_payload[x * blocksize];

            inspect->packet.frameIndex = (uint32_t) packet->frame_index();
            inspect->packet.streamPacketIndex = ((uint32_t) lowseq + x) << 8;

            // Match multiFecFlags with Moonlight
            inspect->packet.multiFecFlags = 0x10;
            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);

            inspect->packet.flags = FLAG_CONTAINS_PIC_DATA;
            if (x == 0) {
              inspect->packet.flags |= FLAG_SOF;
            }
            if (x == packets - 1) {
              inspect->packet.flags |= FLAG_EOF;
            }
          }

          frame_fec_latency_logger.first_point_now();
          // If video encryption is enabled, we allocate space for the encryption header before each shard
          auto shards = fec::encode(current_payload, blocksize, fecPercentage, session->config.minRequiredFecPackets, session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          frame_fec_latency_logger.second_point_now_and_log();

          auto peer_address = session->video.peer.address();
          auto batch_info = platf::batched_send_info_t {
            shards.headers.begin(),
            shards.prefixsize,
            shards.payload_buffers,
            shards.blocksize,
            0,
            0,
            (uintptr_t) sock.native_handle(),
            peer_address,
            session->video.peer.port(),
            session->localAddress,
          };

          size_t next_shard_to_send = 0;

          // RTP video timestamps use a 90 KHz clock and the frame_timestamp from when the frame was captured
          // When a timestamp isn't available (duplicate frames), the timestamp from rate control is used instead.
          bool frame_is_dupe = false;
          if (!packet->frame_timestamp) {
            packet->frame_timestamp = ratecontrol_next_frame_start;
            frame_is_dupe = true;
          }
          using rtp_tick = std::chrono::duration<uint32_t, std::ratio<1, 90000>>;
          uint32_t timestamp = std::chrono::round<rtp_tick>(*packet->frame_timestamp - video_epoch).count();

          // set FEC info now that we know for sure what our percentage will be for this frame
          for (auto x = 0; x < shards.size(); ++x) {
            auto *inspect = (video_packet_raw_t *) shards.data(x);

            inspect->packet.fecInfo =
              (uint32_t) (x << 12 |
                          shards.data_shards << 22 |
                          shards.percentage << 4);

            inspect->rtp.header = 0x80 | FLAG_EXTENSION;
            inspect->rtp.sequenceNumber = util::endian::big<uint16_t>(lowseq + x);
            inspect->rtp.timestamp = util::endian::big<uint32_t>(timestamp);

            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);
            inspect->packet.frameIndex = (uint32_t) packet->frame_index();

            // Encrypt this shard if video encryption is enabled
            if (session->video.cipher) {
              // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
              // Section 8.2.1. The sequence number is our "invocation" field and the 'V' in the
              // high bytes is the "fixed" field. Because each client provides their own unique
              // key, our values in the fixed field need only uniquely identify each independent
              // use of the client's key with AES-GCM in our code.
              //
              // The IV counter is 64 bits long which allows for 2^64 encrypted video packets
              // to be sent to each client before the IV repeats.
              std::copy_n((uint8_t *) &session->video.gcm_iv_counter, sizeof(session->video.gcm_iv_counter), std::begin(iv));
              iv[11] = 'V';  // Video stream
              session->video.gcm_iv_counter++;

              // Encrypt the target buffer in place
              auto *prefix = (video_packet_enc_prefix_t *) shards.prefix(x);
              prefix->frameNumber = (std::uint32_t) packet->frame_index();
              std::copy(std::begin(iv), std::end(iv), prefix->iv);
              session->video.cipher->encrypt(std::string_view {(char *) inspect, (size_t) blocksize}, prefix->tag, (uint8_t *) inspect, &iv);
            }

            if (x - next_shard_to_send + 1 >= send_batch_size || x + 1 == shards.size()) {
              // Do pacing within the frame.
              // Also trigger pacing before the first send_batch() of the frame
              // to account for the last send_batch() of the previous frame.
              if (ratecontrol_group_packets_sent >= ratecontrol_packets_in_1ms || ratecontrol_frame_packets_sent == 0) {
                auto due = ratecontrol_frame_start +
                           std::chrono::duration_cast<std::chrono::nanoseconds>(1ms) *
                             ratecontrol_frame_packets_sent / ratecontrol_packets_in_1ms;

                auto now = std::chrono::steady_clock::now();
                if (now < due) {
                  timer->sleep_for(due - now);
                }

                ratecontrol_group_packets_sent = 0;
              }

              size_t current_batch_size = x - next_shard_to_send + 1;
              batch_info.block_offset = next_shard_to_send;
              batch_info.block_count = current_batch_size;

              frame_send_batch_latency_logger.first_point_now();
              // Use a batched send if it's supported on this platform
              if (!platf::send_batch(batch_info)) {
                // Batched send is not available, so send each packet individually
                BOOST_LOG(verbose) << "Falling back to unbatched send"sv;
                for (auto y = 0; y < current_batch_size; y++) {
                  auto send_info = platf::send_info_t {
                    shards.prefix(next_shard_to_send + y),
                    shards.prefixsize,
                    shards.data(next_shard_to_send + y),
                    shards.blocksize,
                    (uintptr_t) sock.native_handle(),
                    peer_address,
                    session->video.peer.port(),
                    session->localAddress,
                  };

                  platf::send(send_info);
                }
              }
              frame_send_batch_latency_logger.second_point_now_and_log();

              ratecontrol_group_packets_sent += current_batch_size;
              ratecontrol_frame_packets_sent += current_batch_size;
              next_shard_to_send = x + 1;
            }
          }

          // remember this in case the next frame comes immediately
          ratecontrol_next_frame_start = ratecontrol_frame_start +
                                         std::chrono::duration_cast<std::chrono::nanoseconds>(1ms) *
                                           ratecontrol_frame_packets_sent / ratecontrol_packets_in_1ms;

          frame_network_latency_logger.second_point_now_and_log();

          BOOST_LOG(verbose) << "Sent Frame seq ["sv << packet->frame_index() << "] pts ["sv << timestamp
                             << "] shards ["sv << shards.size() << "/"sv << shards.percentage << "%]"sv
                             << (frame_is_dupe ? " Dupe" : "")
                             << (packet->is_idr() ? " Key" : "")
                             << (packet->after_ref_frame_invalidation ? " RFI" : "");

          ++blockIndex;
          lowseq += shards.size();
        });

        session->video.lowseq = lowseq;
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Broadcast video failed "sv << e.what();
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  /**
   * @brief Run the broadcast audio sender thread.
   *
   * @param sock Socket used to read or write the protocol message.
   */
  void audioBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);

    audio_packet_t audio_packet;
    fec::rs_t rs {reed_solomon_new(RTPA_DATA_SHARDS, RTPA_FEC_SHARDS)};
    crypto::aes_t iv(16);

    // For unknown reasons, the RS parity matrix computed by our RS implementation
    // doesn't match the one Nvidia uses for audio data. I'm not exactly sure why,
    // but we can simply replace it with the matrix generated by OpenFEC which
    // works correctly. This is possible because the data and FEC shard count is
    // constant and known in advance.
    constexpr std::array<unsigned char, 8> parity {0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c};
    memcpy(rs.get()->p, parity.data(), parity.size());

    audio_packet.rtp.header = 0x80;
    audio_packet.rtp.packetType = 97;
    audio_packet.rtp.ssrc = 0;

    // Audio traffic is sent on this thread
    platf::set_thread_name("stream::audioBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      TUPLE_2D_REF(channel_data, packet_data, *packet);
      auto session = (session_t *) channel_data;

      auto sequenceNumber = session->audio.sequenceNumber;
      auto timestamp = session->audio.timestamp;

      *(std::uint32_t *) iv.data() = util::endian::big<std::uint32_t>(session->audio.avRiKeyId + sequenceNumber);

      auto &shards_p = session->audio.shards_p;

      auto bytes = encode_audio(session->config.encryptionFlagsEnabled & SS_ENC_AUDIO, packet_data, shards_p[sequenceNumber % RTPA_DATA_SHARDS], iv, session->audio.cipher);
      if (bytes < 0) {
        BOOST_LOG(error) << "Couldn't encode audio packet"sv;
        break;
      }

      BOOST_LOG(verbose) << "Audio [seq "sv << sequenceNumber << ", pts "sv << timestamp << "] ::  send..."sv;

      audio_packet.rtp.sequenceNumber = util::endian::big(sequenceNumber);
      audio_packet.rtp.timestamp = util::endian::big(timestamp);

      session->audio.sequenceNumber++;
      session->audio.timestamp += session->config.audio.packetDuration;

      udp::endpoint audio_peer;
      {
        std::lock_guard lock {session->audio.peer_mutex};
        audio_peer = session->audio.peer;
      }
      auto peer_address = audio_peer.address();
      try {
        auto send_info = platf::send_info_t {
          (const char *) &audio_packet,
          sizeof(audio_packet),
          (const char *) shards_p[sequenceNumber % RTPA_DATA_SHARDS],
          (size_t) bytes,
          (uintptr_t) sock.native_handle(),
          peer_address,
          audio_peer.port(),
          session->localAddress,
        };
        platf::send(send_info);

        auto &fec_packet = session->audio.fec_packet;
        // initialize the FEC header at the beginning of the FEC block
        if (sequenceNumber % RTPA_DATA_SHARDS == 0) {
          fec_packet.fecHeader.baseSequenceNumber = util::endian::big(sequenceNumber);
          fec_packet.fecHeader.baseTimestamp = util::endian::big(timestamp);
        }

        // generate parity shards at the end of the FEC block
        if ((sequenceNumber + 1) % RTPA_DATA_SHARDS == 0) {
          reed_solomon_encode(rs.get(), shards_p.begin(), RTPA_TOTAL_SHARDS, bytes);

          for (auto x = 0; x < RTPA_FEC_SHARDS; ++x) {
            fec_packet.rtp.sequenceNumber = util::endian::big<std::uint16_t>(sequenceNumber + x + 1);
            fec_packet.fecHeader.fecShardIndex = x;

            auto send_info = platf::send_info_t {
              (const char *) &fec_packet,
              sizeof(fec_packet),
              (const char *) shards_p[RTPA_DATA_SHARDS + x],
              (size_t) bytes,
              (uintptr_t) sock.native_handle(),
              peer_address,
              audio_peer.port(),
              session->localAddress,
            };
            platf::send(send_info);
            BOOST_LOG(verbose) << "Audio FEC ["sv << (sequenceNumber & ~(RTPA_DATA_SHARDS - 1)) << ' ' << x << "] ::  send..."sv;
          }
        }
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Broadcast audio failed "sv << e.what();
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  /**
   * @brief Bind the GameStream UDP and control sockets used for a streaming session.
   */
  int start_broadcast(broadcast_ctx_t &ctx) {
    auto address_family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
    auto protocol = address_family == net::IPV4 ? udp::v4() : udp::v6();
    auto control_port = net::map_port(CONTROL_PORT);
    auto video_port = net::map_port(VIDEO_STREAM_PORT);
    auto audio_port = net::map_port(AUDIO_STREAM_PORT);

    if (ctx.control_server.bind(address_family, control_port)) {
      BOOST_LOG(error) << "Couldn't bind Control server to port ["sv << control_port << "], likely another process already bound to the port"sv;

      return -1;
    }

    boost::system::error_code ec;
    ctx.video_sock.open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Video server: "sv << ec.message();

      return -1;
    }

    // Set video socket send buffer size (SO_SENDBUF) to 1MB
    try {
      ctx.video_sock.set_option(boost::asio::socket_base::send_buffer_size(1024 * 1024));
    } catch (...) {
      BOOST_LOG(error) << "Failed to set video socket send buffer size (SO_SENDBUF)";
    }

    auto bind_addr_str = net::get_bind_address(address_family);
    const auto bind_addr = boost::asio::ip::make_address(bind_addr_str, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Invalid bind address: "sv << bind_addr_str << " - " << ec.message();
      return -1;
    }

    ctx.video_sock.bind(udp::endpoint(bind_addr, video_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Video server to port ["sv << video_port << "]: "sv << ec.message();

      return -1;
    }

    ctx.audio_sock.open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Audio server: "sv << ec.message();

      return -1;
    }

    ctx.audio_sock.bind(udp::endpoint(bind_addr, audio_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Audio server to port ["sv << audio_port << "]: "sv << ec.message();

      return -1;
    }

    ctx.message_queue_queue = std::make_shared<message_queue_queue_t::element_type>(30);
    ctx.control_server.stopping = false;

    ctx.video_thread = std::jthread {videoBroadcastThread, std::ref(ctx.video_sock)};
    ctx.audio_thread = std::jthread {audioBroadcastThread, std::ref(ctx.audio_sock)};
    ctx.control_thread = std::jthread {controlBroadcastThread, &ctx.control_server};

    ctx.recv_thread = std::jthread {recvThread, std::ref(ctx)};

    return 0;
  }

  /**
   * @brief Stop broadcast processing.
   */
  void end_broadcast(broadcast_ctx_t &ctx) {
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    broadcast_shutdown_event->raise(true);

    auto video_packets = mail::man->queue<video::packet_t>(mail::video_packets);
    auto audio_packets = mail::man->queue<audio::packet_t>(mail::audio_packets);

    // Minimize delay stopping video/audio threads
    video_packets->stop();
    audio_packets->stop();

    ctx.message_queue_queue->stop();
    ctx.io_context.stop();

    ctx.video_sock.close();
    ctx.audio_sock.close();

    video_packets.reset();
    audio_packets.reset();

    BOOST_LOG(debug) << "Waiting for main listening thread to end..."sv;
    ctx.recv_thread.join();
    BOOST_LOG(debug) << "Waiting for main video thread to end..."sv;
    ctx.video_thread.join();
    BOOST_LOG(debug) << "Waiting for main audio thread to end..."sv;
    ctx.audio_thread.join();
    BOOST_LOG(debug) << "Waiting for main control thread to end..."sv;
    ctx.control_thread.join();
    BOOST_LOG(debug) << "All broadcasting threads ended"sv;

    broadcast_shutdown_event->reset();
  }

  /**
   * @brief Receive ping data.
   *
   * @param session Active streaming or pairing session for the request.
   * @param ref Reference frame metadata used by the encoder.
   * @param type Protocol, message, or resource type selector.
   * @param expected_payload Expected payload.
   * @param peer Remote endpoint associated with the socket.
   * @param timeout Maximum time to wait for the operation.
   * @return Network operation status.
   */
  int recv_ping(session_t *session, decltype(broadcast)::ptr_t ref, socket_e type, std::string_view expected_payload, udp::endpoint &peer, std::chrono::milliseconds timeout) {
    auto messages = session->initial_ping_messages[type == socket_e::video ? 0 : 1];
    av_session_id_t session_id = std::string {expected_payload};

    // Only allow matches on the peer address for legacy clients
    if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
      ref->message_queue_queue->raise(type, peer.address(), messages);
    }
    ref->message_queue_queue->raise(type, session_id, messages);

    auto fg = util::fail_guard([&]() {
      messages->stop();

      // remove message queue from session
      if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
        ref->message_queue_queue->raise(type, peer.address(), nullptr);
      }
      ref->message_queue_queue->raise(type, session_id, nullptr);
    });

    auto start_time = std::chrono::steady_clock::now();
    auto current_time = start_time;

    while (current_time - start_time < timeout) {
      auto delta_time = current_time - start_time;

      auto msg_opt = messages->pop(timeout - delta_time);
      if (!msg_opt || session->shutdown_event->peek()) {
        break;
      }

      TUPLE_2D_REF(recv_peer, msg, *msg_opt);
      if (msg.find(expected_payload) != std::string::npos) {
        // Match the new PING payload format
        BOOST_LOG(debug) << "Received ping [v2] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) && msg == "PING"sv) {
        // Match the legacy fixed PING payload only if the new type is not supported
        BOOST_LOG(debug) << "Received ping [v1] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else {
        BOOST_LOG(debug) << "Received non-ping from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
        current_time = std::chrono::steady_clock::now();
        continue;
      }

      // Update connection details.
      peer = recv_peer;
      return 0;
    }

    if (!session->shutdown_event->peek()) {
      BOOST_LOG(error) << "Initial Ping Timeout"sv;
    }
    return -1;
  }

  /**
   * @brief Run the session video capture and encode thread.
   *
   * @param session Active streaming or pairing session for the request.
   */
  void videoThread(session_t *session) {
    platf::set_thread_name("session::video");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    auto error = recv_ping(session, ref, socket_e::video, session->video.ping_payload, session->video.peer, config::stream.ping_timeout);
    if (error < 0) {
      return;
    }

    // Enable local prioritization and QoS tagging on video traffic if requested by the client
    auto address = session->video.peer.address();
    session->video.qos = platf::enable_socket_qos(ref->video_sock.native_handle(), address, session->video.peer.port(), platf::qos_data_type_e::video, session->config.videoQosType != 0);

    BOOST_LOG(debug) << "Start capturing Video"sv;
    video::capture(session->mail, session->config.monitor, session);
  }

  /**
   * @brief Run the session audio capture and encode thread.
   *
   * @param session Active streaming or pairing session for the request.
   */
  void audioThread(session_t *session) {
    platf::set_thread_name("session::audio");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    auto error = recv_ping(session, ref, socket_e::audio, session->audio.ping_payload, session->audio.peer, config::stream.ping_timeout);
    if (error < 0) {
      return;
    }

    // Enable local prioritization and QoS tagging on audio traffic if requested by the client
    auto address = session->audio.peer.address();
    session->audio.qos = platf::enable_socket_qos(ref->audio_sock.native_handle(), address, session->audio.peer.port(), platf::qos_data_type_e::audio, session->config.audioQosType != 0);

    if (session->audio.microphone) {
      if (!session->audio.microphone->start()) {
        session->audio.microphone.reset();
      } else {
        std::lock_guard lock {ref->microphone_sessions_mutex};
        ref->microphone_sessions.emplace(session->audio.ping_payload, session);
      }
    }

    auto microphone_guard = util::fail_guard([&]() {
      if (!session->audio.microphone) {
        return;
      }
      {
        std::lock_guard lock {ref->microphone_sessions_mutex};
        ref->microphone_sessions.erase(session->audio.ping_payload);
      }
      session->audio.microphone->stop();
    });

    BOOST_LOG(debug) << "Start capturing Audio"sv;
    audio::capture(session->mail, session->config.audio, session);
  }

  namespace session {
    std::atomic_uint running_sessions;  ///< Running sessions.

    /**
     * @brief Platform handle returned from stream setup.
     */
    state_e state(session_t &session) {
      return session.state.load(std::memory_order_relaxed);
    }

    /**
     * @brief Return the paired client certificate for this session.
     */
    const std::string &client_cert(session_t &session) {
      return session.client_cert;
    }

    /**
     * @brief Stop the active streaming session and prevent new packets from being queued.
     */
    void stop(session_t &session) {
      while_starting_do_nothing(session.state);
      auto expected = state_e::RUNNING;
      auto already_stopping = !session.state.compare_exchange_strong(expected, state_e::STOPPING);
      if (already_stopping) {
        return;
      }

      unregister_clipboard_origin(session.control.clipboard_client_origin_id, session.control.clipboard_client_capabilities);
      session.shutdown_event->raise(true);
      for (const auto &messages : session.initial_ping_messages) {
        messages->stop();
      }
    }

    /**
     * @brief Wait for worker threads owned by the session to exit.
     */
    void join(session_t &session) {
      // Current Nvidia drivers have a bug where NVENC can deadlock the encoder thread with hardware-accelerated
      // GPU scheduling enabled. If this happens, we will terminate ourselves and the service can restart.
      // The alternative is that Sunshine can never start another session until it's manually restarted.
      auto task = []() {
        BOOST_LOG(fatal) << "Hang detected! Session failed to terminate in 10 seconds."sv;
        logging::log_flush();
        lifetime::debug_trap();
      };
      auto force_kill = task_pool.pushDelayed(task, 10s).task_id;
      auto fg = util::fail_guard([&force_kill]() {
        // Cancel the kill task if we manage to return from this function
        task_pool.cancel(force_kill);
      });

      BOOST_LOG(debug) << "Waiting for video to end..."sv;
      session.videoThread.join();
      BOOST_LOG(debug) << "Waiting for audio to end..."sv;
      session.audioThread.join();
      BOOST_LOG(debug) << "Waiting for control to end..."sv;
      session.controlEnd.view();
      // Reset input on session stop to avoid stuck repeated keys
      BOOST_LOG(debug) << "Resetting Input..."sv;
      input::reset(session.input);

      // If this is the last session, invoke the platform callbacks
      if (--running_sessions == 0) {
        bool revert_display_config {config::video.dd.config_revert_on_disconnect};
        if (proc::proc.running()) {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_pausing(proc::proc.get_last_run_app_name());
#endif
        } else {
          // We have no app running and also no clients anymore.
          revert_display_config = true;
          input::terminate_gamepads();
        }

        if (revert_display_config) {
          display_device::revert_configuration();
        }

        platf::streaming_will_stop();
      }

      BOOST_LOG(debug) << "Session ended"sv;
    }

    /**
     * @brief Start the audio, video, and control workers for a streaming session.
     */
    int start(session_t &session, const std::string &addr_string) {
      session.state.store(state_e::STARTING, std::memory_order_release);
      auto start_guard = util::fail_guard([&session]() {
        session.state.store(state_e::STOPPED, std::memory_order_release);
      });
      session.broadcast_ref = broadcast.ref();
      if (!session.broadcast_ref) {
        return -1;
      }

      session.control.expected_peer_address = addr_string;
      BOOST_LOG(debug) << "Expecting incoming session connections from "sv << addr_string;

      auto addr = boost::asio::ip::make_address(addr_string);
      session.video.peer.address(addr);
      session.video.peer.port(0);

      session.audio.peer.address(addr);
      session.audio.peer.port(0);

      session.input = input::alloc(session.mail, session.input_session_id);
      session.pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      session.audioThread = std::jthread {audioThread, &session};
      session.videoThread = std::jthread {videoThread, &session};

      // If this is the first session, invoke the platform callbacks
      if (++running_sessions == 1) {
        platf::streaming_will_start();
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
        system_tray::update_tray_playing(proc::proc.get_last_run_app_name());
#endif
      }

      // Publish only fully initialized sessions. The control thread may stop a
      // timed-out session while holding this list's lock, so RUNNING must be
      // visible before releasing that lock (never wait for STARTING under it).
      {
        auto lg = session.broadcast_ref->control_server._sessions.lock();
        session.state.store(state_e::RUNNING, std::memory_order_release);
        if (session.broadcast_ref->control_server.stopping) {
          // The control worker already finished its shutdown sweep. Complete
          // this late session locally so join() cannot wait for a dead worker.
          stop(session);
          session.controlEnd.raise(true);
        } else {
          session.broadcast_ref->control_server._sessions->push_back(&session);
        }
      }
      start_guard.disable();
      return 0;
    }

    /**
     * @brief Allocate and initialize platform input state for a stream.
     */
    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session) {
      auto session = std::make_shared<session_t>();

      auto mail = std::make_shared<safe::mail_raw_t>();

      session->shutdown_event = mail->event<bool>(mail::shutdown);
      session->launch_session_id = launch_session.id;
      session->client_cert = launch_session.client_cert;
      session->input_session_id = launch_session.client_cert.empty() ? launch_session.unique_id : launch_session.client_cert;

      session->config = config;

      session->control.connect_data = launch_session.control_connect_data;
      session->control.feedback_queue = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
      session->control.hdr_queue = mail->event<video::hdr_info_t>(mail::hdr);
      session->control.legacy_input_enc_iv = launch_session.iv;
      session->control.cipher = crypto::cipher::gcm_t {
        launch_session.gcm_key,
        false
      };

      session->video.idr_events = mail->event<bool>(mail::idr);
      session->video.invalidate_ref_frames_events = mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);
      session->video.lowseq = 0;
      session->video.ping_payload = launch_session.av_ping_payload;
      if (config.encryptionFlagsEnabled & SS_ENC_VIDEO) {
        BOOST_LOG(info) << "Video encryption enabled"sv;
        session->video.cipher = crypto::cipher::gcm_t {
          launch_session.gcm_key,
          false
        };
        session->video.gcm_iv_counter = 0;
      }

      constexpr auto max_block_size = crypto::cipher::round_to_pkcs7_padded(2048);

      util::buffer_t<char> shards {RTPA_TOTAL_SHARDS * max_block_size};
      util::buffer_t<uint8_t *> shards_p {RTPA_TOTAL_SHARDS};

      for (auto x = 0; x < RTPA_TOTAL_SHARDS; ++x) {
        shards_p[x] = (uint8_t *) &shards[x * max_block_size];
      }

      // Audio FEC spans multiple audio packets,
      // therefore its session specific
      session->audio.shards = std::move(shards);
      session->audio.shards_p = std::move(shards_p);

      session->audio.fec_packet.rtp.header = 0x80;
      session->audio.fec_packet.rtp.packetType = 127;
      session->audio.fec_packet.rtp.timestamp = 0;
      session->audio.fec_packet.rtp.ssrc = 0;

      session->audio.fec_packet.fecHeader.payloadType = 97;
      session->audio.fec_packet.fecHeader.ssrc = 0;

      session->audio.cipher = crypto::cipher::cbc_t {
        launch_session.gcm_key,
        true
      };

      session->audio.ping_payload = launch_session.av_ping_payload;
      session->audio.avRiKeyId = util::endian::big(*(std::uint32_t *) launch_session.iv.data());
      session->audio.sequenceNumber = 0;
      session->audio.timestamp = 0;

      if ((config.mlFeatureFlags & ML_FF_MICROPHONE_UPLINK) != 0 && config::audio.microphone_uplink && platf::microphone_sink_supported(config::audio.microphone_sink)) {
        session->audio.microphone = std::make_unique<microphone::receiver_t>(
          launch_session.gcm_key,
          launch_session.iv,
          launch_session.av_ping_payload
        );
        if (!session->audio.microphone->valid()) {
          session->audio.microphone.reset();
        }
      }

      session->control.peer = nullptr;
      session->state.store(state_e::STOPPED, std::memory_order_relaxed);

      session->mail = std::move(mail);

      return session;
    }
  }  // namespace session
}  // namespace stream
