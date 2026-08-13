/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <cctype>
#include <filesystem>
#include <format>
#include <string>
#include <utility>

// lib includes
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "clipboard_blob_store.h"
#include "clipboard_file_store.h"
#include "config.h"
#include "desktop_file_store.h"
#include "display_device.h"
#include "file_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#include "rtsp.h"
#include "stream.h"
#include "system_tray.h"
#include "thread_pool.h"
#include "utility.h"
#include "uuid.h"
#include "video.h"

using namespace std::literals;

namespace nvhttp {

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Sunshine. Moonlight-qt will report Malformed XML (missing root element)."sv;

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  crypto::cert_chain_t cert_chain;  ///< Certificate chain presented by Sunshine's GameStream HTTPS server.

  /**
   * @brief HTTPS server backend that adds Sunshine's client-certificate verification.
   */
  class SunshineHTTPSServer: public SimpleWeb::ServerBase<SunshineHTTPS> {
  public:
    /**
     * @brief Initialize the HTTPS server with Sunshine's certificate and key files.
     *
     * @param certification_file Path to the server certificate file.
     * @param private_key_file Path to the matching private key file.
     */
    SunshineHTTPSServer(const std::string &certification_file, const std::string &private_key_file):
        ServerBase<SunshineHTTPS>::ServerBase(443),
        context(boost::asio::ssl::context::tls_server) {
      // Disabling TLS 1.0 and 1.1 (see RFC 8996)
      context.set_options(boost::asio::ssl::context::no_tlsv1);
      context.set_options(boost::asio::ssl::context::no_tlsv1_1);
      context.use_certificate_chain_file(certification_file);
      context.use_private_key_file(private_key_file, boost::asio::ssl::context::pem);
    }

    std::function<int(SSL *)> verify;  ///< Callback that validates a client's TLS certificate after handshake.
    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> on_verify_failed;  ///< Handler used to return the pairing challenge when client verification fails.

  protected:
    boost::asio::ssl::context context;  ///< TLS server context configured with Sunshine's certificate and protocol policy.

    /**
     * @brief Enable client-certificate verification after the listening socket is bound.
     */
    void after_bind() override {
      if (verify) {
        context.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert | boost::asio::ssl::verify_client_once);
        context.set_verify_callback([](int verified, boost::asio::ssl::verify_context &ctx) {
          // To respond with an error message, a connection must be established
          return 1;
        });
      }
    }

    // This is Server<HTTPS>::accept() with SSL validation support added
    /**
     * @brief Accept a pending connection and arm the server for the next client.
     */
    void accept() override {
      auto connection = create_connection(*io_service, context);

      acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const SimpleWeb::error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if (!lock) {
          return;
        }

        if (ec != SimpleWeb::error::operation_aborted) {
          this->accept();
        }

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if (!ec) {
          boost::asio::ip::tcp::no_delay option(true);
          SimpleWeb::error_code ec;
          session->connection->socket->lowest_layer().set_option(option, ec);

          session->connection->set_timeout(config.timeout_request);
          session->connection->socket->async_handshake(boost::asio::ssl::stream_base::server, [this, session](const SimpleWeb::error_code &ec) {
            session->connection->cancel_timeout();
            auto lock = session->connection->handler_runner->continue_lock();
            if (!lock) {
              return;
            }
            if (!ec) {
              if (verify && !verify(session->connection->socket->native_handle())) {
                this->write(session, on_verify_failed);
              } else {
                this->read(session);
              }
            } else if (this->on_error) {
              this->on_error(session->request, ec);
            }
          });
        } else if (this->on_error) {
          this->on_error(session->request, ec);
        }
      });
    }
  };

  /**
   * @brief HTTPS server type used for GameStream endpoints requiring TLS.
   */
  using https_server_t = SunshineHTTPSServer;
  /**
   * @brief Plain HTTP server type used for GameStream endpoints without TLS.
   */
  using http_server_t = SimpleWeb::Server<SimpleWeb::HTTP>;

  /**
   * @brief Internal HTTPS credential paths for the configuration server.
   */
  struct conf_intern_t {
    std::string servercert;  ///< Server certificate PEM string.
    std::string pkey;  ///< Private key PEM string or path.
  } conf_intern;  ///< TLS credential paths loaded from Sunshine's runtime configuration.

  /**
   * @brief Certificate entry associated with a client name and UUID.
   */
  struct named_cert_t {
    std::string name;  ///< Human-readable name for this item.
    std::string uuid;  ///< Persistent Moonlight client UUID associated with the certificate.
    std::string cert;  ///< Certificate PEM string or path.
    bool enabled = true;  ///< Whether this persisted client entry may connect.
  };

  /**
   * @brief Persisted pairing data for one Moonlight client.
   */
  struct client_t {
    std::vector<named_cert_t> named_devices;  ///< Persisted Moonlight clients allowed to pair or reconnect.
  };

  // uniqueID, session
  std::unordered_map<std::string, pair_session_t> map_id_sess;  ///< Pairing sessions keyed by temporary unique ID.
  client_t client_root;  ///< In-memory representation of the paired-client database.
  std::atomic<uint32_t> session_id_counter;  ///< Monotonic counter used to allocate GameStream session IDs.

  // Set by TLS verify callback, read by launch/resume handler (single-threaded HTTPS server)
  std::string last_verified_client_cert;  ///< Last client certificate accepted by the TLS verify callback.  // NOSONAR(cpp:S5421): intentionally mutable global

  /**
   * @brief Case-insensitive map used for HTTP headers and query parameters.
   */
  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  /**
   * @brief Shared HTTPS response object passed to GameStream handlers.
   */
  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
  /**
   * @brief Shared HTTPS request object received by GameStream handlers.
   */
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
  /**
   * @brief Shared HTTP response object passed to redirect and discovery handlers.
   */
  using resp_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
  /**
   * @brief Shared HTTP request object received by redirect and discovery handlers.
   */
  using req_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

  /**
   * @brief Certificate operations supported by the pairing API.
   */
  enum class op_e {
    ADD,  ///< Add certificate
    REMOVE  ///< Remove certificate
  };

  /**
   * @brief Read a named query argument from the HTTP request map.
   *
   * @param args Parsed query-string argument map.
   * @param name Query parameter name to read.
   * @param default_value Value returned when the parameter is absent.
   * @return Query parameter value, default value, or an empty string.
   */
  std::string get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != nullptr) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  /**
   * @brief Persist the current state to its backing store.
   */
  void save_state() {
    pt::ptree root;

    if (fs::exists(config::nvhttp.file_state)) {
      try {
        pt::read_json(config::nvhttp.file_state, root);
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
        return;
      }
    }

    root.erase("root"s);

    root.put("root.uniqueid", http::unique_id);
    client_t &client = client_root;
    pt::ptree node;

    pt::ptree named_cert_nodes;
    for (auto &named_cert : client.named_devices) {
      pt::ptree named_cert_node;
      named_cert_node.put("name"s, named_cert.name);
      named_cert_node.put("cert"s, named_cert.cert);
      named_cert_node.put("uuid"s, named_cert.uuid);
      named_cert_node.put("enabled"s, named_cert.enabled);
      named_cert_nodes.push_back(std::make_pair(""s, named_cert_node));
    }
    root.add_child("root.named_devices"s, named_cert_nodes);

    try {
      pt::write_json(config::nvhttp.file_state, root);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't write "sv << config::nvhttp.file_state << ": "sv << e.what();
      return;
    }
  }

  /**
   * @brief Load state from its backing store.
   */
  void load_state() {
    if (!fs::exists(config::nvhttp.file_state)) {
      BOOST_LOG(info) << "File "sv << config::nvhttp.file_state << " doesn't exist"sv;
      http::unique_id = uuid_util::uuid_t::generate().string();
      return;
    }

    pt::ptree tree;
    try {
      pt::read_json(config::nvhttp.file_state, tree);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();

      return;
    }

    auto unique_id_p = tree.get_optional<std::string>("root.uniqueid");
    if (!unique_id_p) {
      // This file doesn't contain moonlight credentials
      http::unique_id = uuid_util::uuid_t::generate().string();
      return;
    }
    http::unique_id = std::move(*unique_id_p);

    auto root = tree.get_child("root");
    client_t client;

    // Import from old format
    if (root.get_child_optional("devices")) {
      auto device_nodes = root.get_child("devices");
      for (auto &[_, device_node] : device_nodes) {
        auto uniqID = device_node.get<std::string>("uniqueid");

        if (device_node.count("certs")) {
          for (auto &[_, el] : device_node.get_child("certs")) {
            named_cert_t named_cert;
            named_cert.name = ""s;
            named_cert.cert = el.get_value<std::string>();
            named_cert.uuid = uuid_util::uuid_t::generate().string();
            client.named_devices.emplace_back(named_cert);
          }
        }
      }
    }

    if (root.count("named_devices")) {
      for (auto &[_, el] : root.get_child("named_devices")) {
        named_cert_t named_cert;
        named_cert.name = el.get_child("name").get_value<std::string>();
        named_cert.cert = el.get_child("cert").get_value<std::string>();
        named_cert.uuid = el.get_child("uuid").get_value<std::string>();
        named_cert.enabled = el.get<bool>("enabled", true);
        client.named_devices.emplace_back(named_cert);
      }
    }

    // Empty certificate chain and import certs from file
    cert_chain.clear();
    for (auto &named_cert : client.named_devices) {
      cert_chain.add(crypto::x509(named_cert.cert));
    }

    client_root = client;
  }

  /**
   * @brief Add authorized client data.
   *
   * @param name Human-readable name to assign.
   * @param cert Certificate data or object used by the operation.
   */
  void add_authorized_client(const std::string &name, std::string &&cert) {
    client_t &client = client_root;
    named_cert_t named_cert;
    named_cert.name = name;
    named_cert.cert = std::move(cert);
    named_cert.uuid = uuid_util::uuid_t::generate().string();
    client.named_devices.emplace_back(named_cert);

    if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
      save_state();
    }
  }

  /**
   * @brief Create launch session.
   *
   * @param host_audio Host audio.
   * @param args Arguments forwarded to the callable or parser.
   * @return Constructed launch session object.
   */
  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(bool host_audio, const args_t &args) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
    std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

    launch_session->host_audio = host_audio;
    std::stringstream mode = std::stringstream(get_arg(args, "mode", "0x0x0"));
    // Split mode by the char "x", to populate width/height/fps
    int x = 0;
    std::string segment;
    while (std::getline(mode, segment, 'x')) {
      if (x == 0) {
        launch_session->width = atoi(segment.c_str());
      }
      if (x == 1) {
        launch_session->height = atoi(segment.c_str());
      }
      if (x == 2) {
        launch_session->fps = atoi(segment.c_str());
      }
      x++;
    }
    launch_session->unique_id = (get_arg(args, "uniqueid", "unknown"));
    launch_session->appid = (int) util::from_view(get_arg(args, "appid", "unknown"));
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = (int) util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = (int) util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));

    // Encrypted RTSP is enabled with client reported corever >= 1
    auto corever = util::from_view(get_arg(args, "corever", "0"));
    if (corever >= 1) {
      launch_session->rtsp_cipher = crypto::cipher::gcm_t {
        launch_session->gcm_key,
        false
      };
      launch_session->rtsp_iv_counter = 0;
    }
    launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;
    launch_session->client_cert = last_verified_client_cert;

    // Generate the unique identifiers for this connection that we will send later during RTSP handshake
    unsigned char raw_payload[8];
    RAND_bytes(raw_payload, sizeof(raw_payload));
    launch_session->av_ping_payload = util::hex_vec(raw_payload);
    RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

    launch_session->iv.resize(16);
    uint32_t prepend_iv = util::endian::big<uint32_t>((int) util::from_view(get_arg(args, "rikeyid")));
    auto prepend_iv_p = (uint8_t *) &prepend_iv;
    std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));
    return launch_session;
  }

  void remove_session(const pair_session_t &sess) {
    map_id_sess.erase(sess.client.uniqueID);
  }

  /**
   * @brief Return the GameStream pairing failure response.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param status_msg Status msg.
   */
  void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string status_msg) {
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    remove_session(sess);  // Security measure, delete the session when something went wrong and force a re-pair
  }

  /**
   * @brief Return the server certificate text for pairing responses.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param pin PIN supplied by the client during pairing.
   */
  void getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin) {
    if (sess.last_phase != PAIR_PHASE::NONE) {
      fail_pair(sess, tree, "Out of order call to getservercert");
      return;
    }
    sess.last_phase = PAIR_PHASE::GETSERVERCERT;

    if (sess.async_insert_pin.salt.size() < 32) {
      fail_pair(sess, tree, "Salt too short");
      return;
    }

    std::string_view salt_view {sess.async_insert_pin.salt.data(), 32};

    auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

    auto key = crypto::gen_aes_key(salt, pin);
    sess.cipher_key = std::make_unique<crypto::aes_t>(key);

    tree.put("root.paired", 1);
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the client-challenge phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param challenge Client challenge bytes from the pairing request.
   */
  void clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
    if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
      fail_pair(sess, tree, "Out of order call to clientchallenge");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

    if (!sess.cipher_key) {
      fail_pair(sess, tree, "Cipher key not set");
      return;
    }
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    std::vector<uint8_t> decrypted;
    cipher.decrypt(challenge, decrypted);

    auto x509 = crypto::x509(conf_intern.servercert);
    auto sign = crypto::signature(x509);
    auto serversecret = crypto::rand(16);

    decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
    decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

    auto hash = crypto::hash({(char *) decrypted.data(), decrypted.size()});
    auto serverchallenge = crypto::rand(16);

    std::string plaintext;
    plaintext.reserve(hash.size() + serverchallenge.size());

    plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
    plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

    std::vector<uint8_t> encrypted;
    cipher.encrypt(plaintext, encrypted);

    sess.serversecret = std::move(serversecret);
    sess.serverchallenge = std::move(serverchallenge);

    tree.put("root.paired", 1);
    tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the server-challenge response phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param encrypted_response Encrypted response.
   */
  void serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
    if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
      fail_pair(sess, tree, "Out of order call to serverchallengeresp");
      return;
    }
    sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

    if (!sess.cipher_key || sess.serversecret.empty()) {
      fail_pair(sess, tree, "Cipher key or serversecret not set");
      return;
    }

    std::vector<uint8_t> decrypted;
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    cipher.decrypt(encrypted_response, decrypted);

    sess.clienthash = std::move(decrypted);

    auto serversecret = sess.serversecret;
    auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

    serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

    tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
    tree.put("root.paired", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the client pairing-secret phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param add_cert Add cert.
   * @param tree XML property tree used for the response body.
   * @param client_pairing_secret Client pairing secret.
   */
  void clientpairingsecret(pair_session_t &sess, std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, pt::ptree &tree, const std::string &client_pairing_secret) {
    if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
      fail_pair(sess, tree, "Out of order call to clientpairingsecret");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

    auto &client = sess.client;

    if (client_pairing_secret.size() <= 16) {
      fail_pair(sess, tree, "Client pairing secret too short");
      return;
    }

    std::string_view secret {client_pairing_secret.data(), 16};
    std::string_view sign {client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size()};

    auto x509 = crypto::x509(client.cert);
    if (!x509) {
      fail_pair(sess, tree, "Invalid client certificate");
      return;
    }
    auto x509_sign = crypto::signature(x509);

    std::string data;
    data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

    data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
    data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
    data.insert(std::end(data), std::begin(secret), std::end(secret));

    auto hash = crypto::hash(data);

    // if hash not correct, probably MITM
    bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
    auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
    if (same_hash && verify) {
      tree.put("root.paired", 1);
      add_cert->raise(crypto::x509(client.cert));

      // The client is now successfully paired and will be authorized to connect
      add_authorized_client(client.name, std::move(client.cert));
    } else {
      tree.put("root.paired", 0);
    }

    remove_session(sess);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  template<class T>
  struct tunnel;

  /**
   * @brief HTTPS tunnel session used for encrypted client requests.
   */
  template<>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;  ///< To string.
  };

  /**
   * @brief Plain HTTP server wrapper used for non-TLS endpoints.
   */
  template<>
  struct tunnel<SimpleWeb::HTTP> {
    static auto constexpr to_string = "NONE"sv;  ///< To string.
  };

  /**
   * @brief Write req details to the log.
   *
   * @param request HTTP request data from the client.
   */
  template<class T>
  void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    BOOST_LOG(debug) << "TUNNEL :: "sv << tunnel<T>::to_string;

    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    for (auto &[name, val] : request->header) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  /**
   * @brief Return a GameStream HTTP not-found response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());

    *response
      << "HTTP/1.1 404 NOT FOUND\r\n"
      << data.str();

    response->close_connection_after_response = true;
  }

  /**
   * @brief Dispatch the top-level GameStream pairing request by phase.
   *
   * @param add_cert Add cert.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void pair(std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;

    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto args = request->parse_query_string();
    if (args.find("uniqueid"s) == std::end(args)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

      return;
    }

    auto uniqID {get_arg(args, "uniqueid")};

    args_t::const_iterator it;
    if (it = args.find("phrase"); it != std::end(args)) {
      if (it->second == "getservercert"sv) {
        pair_session_t sess;

        sess.client.uniqueID = std::move(uniqID);
        sess.client.cert = util::from_hex_vec(get_arg(args, "clientcert"), true);

        BOOST_LOG(debug) << sess.client.cert;
        auto ptr = map_id_sess.emplace(sess.client.uniqueID, std::move(sess)).first;

        ptr->second.async_insert_pin.salt = std::move(get_arg(args, "salt"));
        if (config::sunshine.flags[config::flag::PIN_STDIN]) {
          std::string pin;

          std::cout << "Please insert pin: "sv;
          std::getline(std::cin, pin);

          getservercert(ptr->second, tree, pin);
          return;
        } else {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_require_pin();
#endif
          ptr->second.async_insert_pin.response = std::move(response);

          fg.disable();
          return;
        }
      } else if (it->second == "pairchallenge"sv) {
        tree.put("root.paired", 1);
        tree.put("root.<xmlattr>.status_code", 200);
        return;
      }
    }

    auto sess_it = map_id_sess.find(uniqID);
    if (sess_it == std::end(map_id_sess)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");

      return;
    }

    if (it = args.find("clientchallenge"); it != std::end(args)) {
      auto challenge = util::from_hex_vec(it->second, true);
      clientchallenge(sess_it->second, tree, challenge);
    } else if (it = args.find("serverchallengeresp"); it != std::end(args)) {
      auto encrypted_response = util::from_hex_vec(it->second, true);
      serverchallengeresp(sess_it->second, tree, encrypted_response);
    } else if (it = args.find("clientpairingsecret"); it != std::end(args)) {
      auto pairingsecret = util::from_hex_vec(it->second, true);
      clientpairingsecret(sess_it->second, add_cert, tree, pairingsecret);
    } else {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "Invalid pairing request");
    }
  }

  bool pin(std::string pin, std::string name) {
    pt::ptree tree;
    if (map_id_sess.empty()) {
      return false;
    }

    // ensure pin is 4 digits
    if (pin.size() != 4) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put(
        "root.<xmlattr>.status_message",
        std::format("Pin must be 4 digits, {} provided", pin.size())
      );
      return false;
    }

    // ensure all pin characters are numeric
    if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Pin must be numeric");
      return false;
    }

    auto &sess = std::begin(map_id_sess)->second;
    getservercert(sess, tree, pin);
    sess.client.name = name;

    // response to the request for pin
    std::ostringstream data;
    pt::write_xml(data, tree);

    auto &async_response = sess.async_insert_pin.response;
    if (async_response.has_left() && async_response.left()) {
      async_response.left()->write(data.str());
    } else if (async_response.has_right() && async_response.right()) {
      async_response.right()->write(data.str());
    } else {
      return false;
    }

    // reset async_response
    async_response = std::decay_t<decltype(async_response.left())>();
    // response to the current request
    return true;
  }

  /**
   * @brief Get codec mode flags.
   *
   * @return Moonlight codec capability bitmask for the currently probed encoders.
   */
  uint32_t get_codec_mode_flags() {
    uint32_t codec_mode_flags = SCM_H264;
    if (video::last_encoder_probe_supported_yuv444_for_codec[0]) {
      codec_mode_flags |= SCM_H264_HIGH8_444;
    }
    if (video::active_hevc_mode >= 2) {
      codec_mode_flags |= SCM_HEVC;
      if (video::last_encoder_probe_supported_yuv444_for_codec[1]) {
        codec_mode_flags |= SCM_HEVC_REXT8_444;
      }
    }
    if (video::active_hevc_mode == 3 || video::active_hevc_mode == 5) {
      codec_mode_flags |= SCM_HEVC_MAIN10;
    }
    if ((video::active_hevc_mode == 4 || video::active_hevc_mode == 5) && video::last_encoder_probe_supported_yuv444_for_codec[1]) {
      codec_mode_flags |= SCM_HEVC_REXT10_444;
    }

    if (video::active_av1_mode >= 2) {
      codec_mode_flags |= SCM_AV1_MAIN8;
      if (video::last_encoder_probe_supported_yuv444_for_codec[2]) {
        codec_mode_flags |= SCM_AV1_HIGH8_444;
      }
    }
    if (video::active_av1_mode == 3 || video::active_av1_mode == 5) {
      codec_mode_flags |= SCM_AV1_MAIN10;
    }
    if ((video::active_av1_mode == 4 || video::active_av1_mode == 5) && video::last_encoder_probe_supported_yuv444_for_codec[2]) {
      codec_mode_flags |= SCM_AV1_HIGH10_444;
    }
    return codec_mode_flags;
  }

  /**
   * @brief Build the GameStream server-info response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void serverinfo(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    int pair_status = 0;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      auto args = request->parse_query_string();
      auto clientID = args.find("uniqueid"s);

      if (clientID != std::end(args)) {
        pair_status = 1;
      }
    }

    auto local_endpoint = request->local_endpoint();

    pt::ptree tree;

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.hostname", config::nvhttp.sunshine_name);

    tree.put("root.appversion", VERSION);
    tree.put("root.GfeVersion", GFE_VERSION);
    tree.put("root.uniqueid", http::unique_id);
    tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
    tree.put("root.ExternalPort", net::map_port(PORT_HTTP));
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests sent from paired clients over HTTPS.
    // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      tree.put("root.mac", platf::get_mac_address(net::addr_to_normalized_string(local_endpoint.address())));
    } else {
      tree.put("root.mac", "00:00:00:00:00:00");
    }

    // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
    // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
    // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
    // when we get a request over IPv6.
    //
    // HACK: We should return the IPv4 address of local interface here, but we don't currently
    // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
    // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
    // support know to ignore this bogus address.
    if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
      tree.put("root.LocalIP", "127.0.0.1");
    } else {
      tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
    }

    const uint32_t codec_mode_flags = get_codec_mode_flags();
    tree.put("root.ServerCodecModeSupport", codec_mode_flags);

    if (!config::nvhttp.external_ip.empty()) {
      tree.put("root.ExternalIP", config::nvhttp.external_ip);
    }

    auto current_appid = proc::proc.running();
    tree.put("root.PairStatus", pair_status);
    tree.put("root.currentgame", current_appid);
    tree.put("root.state", current_appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  nlohmann::json get_all_clients() {
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert.name;
      named_cert_node["uuid"] = named_cert.uuid;
      named_cert_node["enabled"] = named_cert.enabled;
      named_cert_nodes.push_back(named_cert_node);
    }

    return named_cert_nodes;
  }

  /**
   * @brief Build the GameStream application list response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void applist(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;

    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto &apps = tree.add_child("root", pt::ptree {});

    apps.put("<xmlattr>.status_code", 200);

    for (auto &proc : proc::proc.get_apps()) {
      pt::ptree app;

      app.put("IsHdrSupported"s, video::active_hevc_mode >= 3 ? 1 : 0);
      app.put("AppTitle"s, proc.name);
      app.put("ID", proc.id);

      apps.push_back(std::make_pair("App", std::move(app)));
    }
  }

  /**
   * @brief Launch the requested application for a GameStream session.
   *
   * @param host_audio Host audio.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void launch(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    bool revert_display_configuration {false};
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      if (revert_display_configuration) {
        display_device::revert_configuration();
      }
    });

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args) ||
      args.find("localAudioPlayMode"s) == std::end(args) ||
      args.find("appid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");

      return;
    }

    auto appid = util::from_view(get_arg(args, "appid"));

    auto current_appid = proc::proc.running();
    if (current_appid > 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "An app is already running on this host");

      return;
    }

    host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    auto launch_session = make_launch_session(host_audio, args);

    if (rtsp_stream::session_count() == 0) {
      // The display should be restored in case something fails as there are no other sessions.
      revert_display_configuration = true;

      // We want to prepare display only if there are no active sessions at
      // the moment. This should be done before probing encoders as it could
      // change the active displays.
      display_device::configure_display(config::video, *launch_session);

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      if (video::probe_encoders()) {
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to initialize video capture/encoding. Is a display connected and turned on?");
        tree.put("root.gamesession", 0);

        return;
      }
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    if (appid > 0) {
      auto err = proc::proc.execute((int) appid, launch_session);
      if (err) {
        tree.put("root.<xmlattr>.status_code", err);
        tree.put("root.<xmlattr>.status_message", "Failed to start the specified application");
        tree.put("root.gamesession", 0);

        return;
      }
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put("root.gamesession", 1);

    rtsp_stream::launch_session_raise(launch_session);

    // Stream was started successfully, we will revert the config when the app or session terminates
    revert_display_configuration = false;
  }

  /**
   * @brief Resume an existing GameStream session.
   *
   * @param host_audio Host audio.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void resume(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto current_appid = proc::proc.running();
    if (current_appid == 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "No running app to resume");

      return;
    }

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required resume parameter");

      return;
    }

    // Newer Moonlight clients send localAudioPlayMode on /resume too,
    // so we should use it if it's present in the args and there are
    // no active sessions we could be interfering with.
    const bool no_active_sessions {rtsp_stream::session_count() == 0};
    if (no_active_sessions && args.find("localAudioPlayMode"s) != std::end(args)) {
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    }
    const auto launch_session = make_launch_session(host_audio, args);

    if (no_active_sessions) {
      // We want to prepare display only if there are no active sessions at
      // the moment. This should be done before probing encoders as it could
      // change the active displays.
      display_device::configure_display(config::video, *launch_session);

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      if (video::probe_encoders()) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to initialize video capture/encoding. Is a display connected and turned on?");

        return;
      }
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put("root.resume", 1);

    rtsp_stream::launch_session_raise(launch_session);
  }

  /**
   * @brief Check whether cel.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

    rtsp_stream::terminate_sessions();

    if (proc::proc.running() > 0) {
      proc::proc.terminate();
    }

    // The config needs to be reverted regardless of whether "proc::proc.terminate()" was called or not.
    display_device::revert_configuration();
  }

  /**
   * @brief Return an application asset requested by the client.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void appasset(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto args = request->parse_query_string();
    auto app_image = proc::proc.get_app_image((int) util::from_view(get_arg(args, "appid")));

    std::ifstream in(app_image, std::ios::binary);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    response->close_connection_after_response = true;
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  /**
   * @brief Check whether a paired client certificate is allowed to connect.
   *
   * @param cert_pem PEM-encoded client certificate to look up.
   * @return True when the client certificate belongs to an enabled device.
   */
  bool is_client_enabled(const std::string_view cert_pem);

  namespace {
    bool parse_decimal_u64(std::string_view value, std::uint64_t &result) {
      if (value.empty() ||
          !std::all_of(value.begin(), value.end(), [](unsigned char character) {
            return std::isdigit(character) != 0;
          })) {
        return false;
      }
      try {
        std::size_t consumed = 0;
        result = std::stoull(std::string(value), &consumed);
        return consumed == value.size();
      } catch (...) {
        return false;
      }
    }

    std::string digest_hex(const clipboard_blob_store::digest_t &digest) {
      static constexpr char hex[] = "0123456789abcdef";
      std::string output(digest.size() * 2, '\0');
      for (std::size_t index = 0; index < digest.size(); ++index) {
        output[index * 2] = hex[digest[index] >> 4];
        output[index * 2 + 1] = hex[digest[index] & 0x0F];
      }
      return output;
    }

    bool parse_digest_hex(std::string_view value, clipboard_file_store::digest_t &digest) {
      if (value.size() != digest.size() * 2) {
        return false;
      }
      auto nibble = [](char character) -> int {
        if (character >= '0' && character <= '9') {
          return character - '0';
        }
        if (character >= 'a' && character <= 'f') {
          return character - 'a' + 10;
        }
        if (character >= 'A' && character <= 'F') {
          return character - 'A' + 10;
        }
        return -1;
      };
      for (std::size_t index = 0; index < digest.size(); index++) {
        const int high = nibble(value[index * 2]);
        const int low = nibble(value[index * 2 + 1]);
        if (high < 0 || low < 0) {
          return false;
        }
        digest[index] = static_cast<std::uint8_t>((high << 4) | low);
      }
      return true;
    }

    bool read_bounded_body(const req_https_t &request, std::size_t max_size, std::vector<std::uint8_t> &bytes) {
      auto length_header = request->header.find("Content-Length");
      std::uint64_t content_length {};
      if (length_header == request->header.end() ||
          !parse_decimal_u64(length_header->second, content_length) ||
          content_length == 0 ||
          content_length > max_size) {
        return false;
      }

      bytes.reserve(static_cast<std::size_t>(content_length));
      std::istreambuf_iterator<char> begin(request->content);
      std::istreambuf_iterator<char> end;
      for (auto position = begin; position != end; ++position) {
        if (bytes.size() == content_length) {
          return false;
        }
        bytes.push_back(static_cast<std::uint8_t>(*position));
      }
      return bytes.size() == content_length;
    }

    bool valid_clipboard_idempotency_key(const req_https_t &request, std::string &key) {
      auto header = request->header.find("X-Clipboard-Idempotency-Key");
      if (header == request->header.end() ||
          header->second.empty() ||
          header->second.size() > 128 ||
          !std::all_of(header->second.begin(), header->second.end(), [](unsigned char character) {
            return std::isalnum(character) != 0 ||
                   character == '-' ||
                   character == '_' ||
                   character == '.';
          })) {
        return false;
      }
      key = header->second;
      return true;
    }

    bool valid_transfer_token(const req_https_t &request, std::string &token) {
      const auto header = request->header.find("X-Moonlight-Transfer-Token");
      if (header == request->header.end() || header->second.size() != 64 ||
          !std::all_of(
            header->second.begin(),
            header->second.end(),
            [](unsigned char character) {
              return (character >= '0' && character <= '9') ||
                     (character >= 'a' && character <= 'f');
            }
          )) {
        return false;
      }
      token = header->second;
      return true;
    }

    bool valid_transfer_idempotency_key(const req_https_t &request, std::string &key) {
      const auto header = request->header.find("X-Moonlight-Idempotency-Key");
      if (header == request->header.end() ||
          header->second.empty() ||
          header->second.size() > 128 ||
          !std::all_of(
            header->second.begin(),
            header->second.end(),
            [](unsigned char character) {
              return std::isalnum(character) != 0 ||
                     character == '-' ||
                     character == '_' ||
                     character == '.';
            }
          )) {
        return false;
      }
      key = header->second;
      return true;
    }

    template<typename Response>
    void write_clipboard_json(Response response, SimpleWeb::StatusCode status, std::string body) {
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      headers.emplace("Cache-Control", "no-store");
      response->write(status, std::move(body), headers);
    }

    bool validate_clipboard_origin(const req_https_t &request, std::uint64_t &origin_id, bool require_file_streams = false) {
      auto origin = request->header.find("X-Clipboard-Origin");
      return origin != request->header.end() &&
             parse_decimal_u64(origin->second, origin_id) &&
             (require_file_streams ?
                stream::is_clipboard_file_origin_active(origin_id) :
                stream::is_clipboard_origin_active(origin_id));
    }

    void upload_clipboard_blob(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      if (!validate_clipboard_origin(request, origin_id)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }

      auto length_header = request->header.find("Content-Length");
      std::uint64_t content_length {};
      if (length_header == request->header.end() ||
          !parse_decimal_u64(length_header->second, content_length) ||
          content_length == 0 ||
          content_length > clipboard_blob_store::max_blob_bytes) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_payload_too_large, R"({"error":"bad_content_length"})");
        return;
      }

      auto mime_header = request->header.find("X-Clipboard-Mime");
      if (mime_header == request->header.end() ||
          (mime_header->second != "text/plain" && mime_header->second != "image/png")) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"unsupported_mime"})");
        return;
      }

      auto idempotency_header = request->header.find("X-Clipboard-Idempotency-Key");
      if (idempotency_header == request->header.end() ||
          idempotency_header->second.empty() ||
          idempotency_header->second.size() > 128 ||
          !std::all_of(idempotency_header->second.begin(), idempotency_header->second.end(), [](unsigned char character) {
            return std::isalnum(character) != 0 ||
                   character == '-' ||
                   character == '_' ||
                   character == '.';
          })) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_idempotency_key"})");
        return;
      }

      std::vector<std::uint8_t> bytes;
      bytes.reserve(static_cast<std::size_t>(content_length));
      std::istreambuf_iterator<char> begin(request->content);
      std::istreambuf_iterator<char> end;
      for (auto position = begin; position != end; ++position) {
        if (bytes.size() == content_length) {
          write_clipboard_json(response, SimpleWeb::StatusCode::client_error_payload_too_large, R"({"error":"content_length_mismatch"})");
          return;
        }
        bytes.push_back(static_cast<std::uint8_t>(*position));
      }
      if (bytes.size() != content_length) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"content_length_mismatch"})");
        return;
      }

      auto result = clipboard_blob_store::put(std::move(bytes), mime_header->second, origin_id, idempotency_header->second);
      if (!result.ok) {
        const auto status = result.error == "too_large" ?
                              SimpleWeb::StatusCode::client_error_payload_too_large :
                              SimpleWeb::StatusCode::client_error_conflict;
        write_clipboard_json(response, status, std::format(R"({{"error":"{}"}})", result.error));
        return;
      }

      write_clipboard_json(response, SimpleWeb::StatusCode::success_ok, std::format(R"({{"id":"{}","size":{},"sha256":"{}","expires_in":{}}})", result.id, result.size, digest_hex(result.sha256), clipboard_blob_store::blob_ttl_seconds));
    }

    void download_clipboard_blob(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      if (!validate_clipboard_origin(request, origin_id)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }
      (void) origin_id;

      const std::string id = request->path_match.size() >= 2 ?
                               request->path_match[1].str() :
                               std::string {};
      auto blob = clipboard_blob_store::get(id);
      if (!blob.found) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_not_found, R"({"error":"not_found"})");
        return;
      }

      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", blob.mime);
      headers.emplace("Content-Length", std::to_string(blob.bytes.size()));
      headers.emplace("X-Clipboard-SHA256", digest_hex(blob.sha256));
      headers.emplace("X-Content-Type-Options", "nosniff");
      headers.emplace("Cache-Control", "no-store");
      std::string body(reinterpret_cast<const char *>(blob.bytes.data()), blob.bytes.size());
      response->write(SimpleWeb::StatusCode::success_ok, std::move(body), headers);
    }

    void register_clipboard_file_source(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      std::string idempotency_key;
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }
      if (!valid_clipboard_idempotency_key(request, idempotency_key) ||
          request->content.size() != 0) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"invalid_offer_request"})");
        return;
      }

      auto result = clipboard_file_store::register_remote_offer(
        origin_id,
        std::move(idempotency_key)
      );
      if (!result.ok) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, std::format(R"({{"error":"{}"}})", result.error));
        return;
      }
      BOOST_LOG(debug)
        << "Clipboard file trace transfer="
        << result.id
        << " phase=offer_registered";
      write_clipboard_json(response, SimpleWeb::StatusCode::success_ok, std::format(R"({{"id":"{}","expires_in":{}}})", result.id, clipboard_file_store::source_ttl_seconds));
    }

    void pull_clipboard_file_source(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }

      platf::clipboard_content_t content;
      if (!platf::get_clipboard_content(LI_CLIPBOARD_CAP_FILES, content) ||
          content.mime_type != LI_CLIPBOARD_MIME_FILE_OFFER ||
          content.paths.empty()) {
        BOOST_LOG(info)
          << "Clipboard file pull found no files (sequence "
          << platf::clipboard_sequence()
          << ')';
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_not_found, R"({"error":"clipboard_has_no_files"})");
        return;
      }

      auto result = clipboard_file_store::register_local_offer(
        content.paths,
        origin_id,
        "pull:" + uuid_util::uuid_t::generate().string()
      );
      if (!result.ok) {
        BOOST_LOG(warning)
          << "Clipboard file pull registration failed: "
          << result.error;
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_conflict,
          R"({"error":"file_registration_failed"})"
        );
        return;
      }

      BOOST_LOG(info)
        << "Clipboard file pull prepared "
        << content.paths.size()
        << " top-level item(s)";
      write_clipboard_json(
        response,
        SimpleWeb::StatusCode::success_ok,
        std::format(
          R"({{"id":"{}","expires_in":{}}})",
          result.id,
          clipboard_file_store::source_ttl_seconds
        )
      );
    }

    void poll_clipboard_file_request(
      resp_https_t response,
      req_https_t request,
      thread_pool_util::ThreadPool &poll_workers
    ) {
      std::uint64_t origin_id {};
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }

      std::uint64_t wait_seconds = clipboard_file_store::poll_timeout_seconds;
      const auto query = request->parse_query_string();
      const auto wait_position = query.find("wait");
      if ((wait_position != query.end() &&
           (!parse_decimal_u64(wait_position->second, wait_seconds) ||
            wait_seconds > clipboard_file_store::poll_timeout_seconds)) ||
          request->path_match.size() < 2) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"invalid_poll_request"})");
        return;
      }

      const auto transfer_id = request->path_match[1].str();
      poll_workers.push(
        [
          response = std::move(response),
          transfer_id,
          origin_id,
          wait_seconds
        ]() {
          auto result = clipboard_file_store::poll_remote_request(
            transfer_id,
            origin_id,
            static_cast<int>(wait_seconds)
          );
          if (!result.error.empty()) {
            write_clipboard_json(
              response,
              result.error == "not_found" ?
                SimpleWeb::StatusCode::client_error_not_found :
                SimpleWeb::StatusCode::client_error_bad_request,
              std::format(R"({{"error":"{}"}})", result.error)
            );
            return;
          }
          if (!result.found) {
            write_clipboard_json(
              response,
              SimpleWeb::StatusCode::success_ok,
              R"({"request":null})"
            );
            return;
          }
          write_clipboard_json(
            response,
            SimpleWeb::StatusCode::success_ok,
            std::format(
              R"({{"request":{{"id":"{}","type":"{}","file_index":{},"offset":{},"length":{}}}}})",
              result.request_id,
              result.kind == clipboard_file_store::request_kind_e::manifest ?
                "manifest" :
                "chunk",
              result.file_index,
              result.offset,
              result.length
            )
          );
        }
      );
    }

    void release_clipboard_file_source(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_forbidden,
          R"({"error":"inactive_clipboard_session"})"
        );
        return;
      }
      if (request->path_match.size() < 2) {
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_bad_request,
          R"({"error":"invalid_release_request"})"
        );
        return;
      }
      if (request->content.size() != 0) {
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_bad_request,
          R"({"error":"invalid_release_request"})"
        );
        return;
      }

      const auto transfer_id = request->path_match[1].str();
      auto result = clipboard_file_store::release_source(
        transfer_id,
        origin_id
      );
      if (!result.ok) {
        write_clipboard_json(
          response,
          result.error == "not_found" ?
            SimpleWeb::StatusCode::client_error_not_found :
            SimpleWeb::StatusCode::client_error_bad_request,
          std::format(R"({{"error":"{}"}})", result.error)
        );
        return;
      }
      BOOST_LOG(debug)
        << "Clipboard file trace transfer="
        << transfer_id
        << " phase=released";
      write_clipboard_json(
        response,
        SimpleWeb::StatusCode::success_ok,
        R"({"ok":true})"
      );
    }

    void fulfill_clipboard_file_request(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      std::vector<std::uint8_t> bytes;
      clipboard_file_store::digest_t digest {};
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }
      if (request->path_match.size() < 3) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"invalid_response_request"})");
        return;
      }

      const auto error_header = request->header.find("X-Clipboard-Error");
      if (error_header != request->header.end()) {
        const auto &error = error_header->second;
        const auto length_header = request->header.find("Content-Length");
        std::uint64_t content_length {};
        if (length_header == request->header.end() ||
            !parse_decimal_u64(length_header->second, content_length) ||
            content_length != 0 ||
            (error != "source_changed" &&
             error != "source_unavailable" &&
             error != "read_failed")) {
          write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"invalid_file_error"})");
          return;
        }
        auto result = clipboard_file_store::fail_remote_request(
          request->path_match[1].str(),
          origin_id,
          request->path_match[2].str(),
          error
        );
        if (!result.ok) {
          write_clipboard_json(response, (result.error == "not_found" || result.error == "request_not_found") ? SimpleWeb::StatusCode::client_error_not_found : SimpleWeb::StatusCode::client_error_conflict, std::format(R"({{"error":"{}"}})", result.error));
          return;
        }
        write_clipboard_json(response, SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
        return;
      }

      const auto digest_header = request->header.find("X-Clipboard-SHA256");
      if (digest_header == request->header.end() ||
          !parse_digest_hex(digest_header->second, digest) ||
          !read_bounded_body(request, clipboard_file_store::max_chunk_bytes, bytes)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"invalid_response_request"})");
        return;
      }

      auto result = clipboard_file_store::fulfill_remote_request(
        request->path_match[1].str(),
        origin_id,
        request->path_match[2].str(),
        bytes,
        digest
      );
      if (!result.ok) {
        write_clipboard_json(response, (result.error == "not_found" || result.error == "request_not_found") ? SimpleWeb::StatusCode::client_error_not_found : SimpleWeb::StatusCode::client_error_conflict, std::format(R"({{"error":"{}"}})", result.error));
        return;
      }
      write_clipboard_json(response, SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
    }

    void download_clipboard_file_manifest(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }
      (void) origin_id;

      const auto transfer_id =
        request->path_match.size() >= 2 ?
          request->path_match[1].str() :
          std::string {};
      auto result = clipboard_file_store::get_manifest(
        transfer_id,
        origin_id
      );
      if (!result.ok) {
        BOOST_LOG(warning)
          << "Clipboard file manifest request failed for transfer "
          << transfer_id
          << ": "
          << result.error;
        write_clipboard_json(
          response,
          result.error == "not_found" ?
            SimpleWeb::StatusCode::client_error_not_found :
            SimpleWeb::StatusCode::client_error_conflict,
          std::format(R"({{"error":"{}"}})", result.error)
        );
        return;
      }

      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/vnd.moonlight.file-manifest");
      headers.emplace("Content-Length", std::to_string(result.bytes.size()));
      headers.emplace("X-Clipboard-SHA256", digest_hex(result.sha256));
      headers.emplace("X-Content-Type-Options", "nosniff");
      headers.emplace("Cache-Control", "no-store");
      std::string body(reinterpret_cast<const char *>(result.bytes.data()), result.bytes.size());
      response->write(SimpleWeb::StatusCode::success_ok, std::move(body), headers);
    }

    void download_clipboard_file_chunk(resp_https_t response, req_https_t request) {
      std::uint64_t origin_id {};
      std::uint64_t file_index_u64 {};
      std::uint64_t offset {};
      std::uint64_t length {};
      if (!validate_clipboard_origin(request, origin_id, true)) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"inactive_clipboard_session"})");
        return;
      }
      (void) origin_id;

      const auto query = request->parse_query_string();
      const auto offset_position = query.find("offset");
      const auto length_position = query.find("length");
      if (request->path_match.size() < 3 ||
          !parse_decimal_u64(request->path_match[2].str(), file_index_u64) ||
          file_index_u64 > UINT32_MAX ||
          offset_position == query.end() ||
          !parse_decimal_u64(offset_position->second, offset) ||
          length_position == query.end() ||
          !parse_decimal_u64(length_position->second, length) ||
          length == 0 ||
          length > clipboard_file_store::max_chunk_bytes) {
        write_clipboard_json(response, SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"invalid_range"})");
        return;
      }

      auto result = clipboard_file_store::read_chunk(
        request->path_match[1].str(),
        origin_id,
        static_cast<std::uint32_t>(file_index_u64),
        offset,
        static_cast<std::size_t>(length)
      );
      if (!result.ok) {
        BOOST_LOG(warning)
          << "Clipboard file chunk request failed for transfer "
          << request->path_match[1].str()
          << ": "
          << result.error;
        write_clipboard_json(response, result.error == "not_found" ? SimpleWeb::StatusCode::client_error_not_found : SimpleWeb::StatusCode::client_error_conflict, std::format(R"({{"error":"{}"}})", result.error));
        return;
      }

      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/octet-stream");
      headers.emplace("Content-Length", std::to_string(result.bytes.size()));
      headers.emplace("X-Clipboard-SHA256", digest_hex(result.sha256));
      headers.emplace("X-Clipboard-Offset", std::to_string(offset));
      headers.emplace("X-Content-Type-Options", "nosniff");
      headers.emplace("Cache-Control", "no-store");
      std::string body(reinterpret_cast<const char *>(result.bytes.data()), result.bytes.size());
      response->write(SimpleWeb::StatusCode::success_ok, std::move(body), headers);
    }

    void begin_desktop_file_transfer(resp_https_t response, req_https_t request) {
      std::string token;
      std::string idempotency_key;
      std::vector<std::uint8_t> manifest;
      if (!valid_transfer_token(request, token) ||
          !valid_transfer_idempotency_key(request, idempotency_key) ||
          !read_bounded_body(
            request,
            LI_CLIPBOARD_MAX_FILE_MANIFEST_BYTES,
            manifest
          )) {
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_bad_request,
          R"({"error":"invalid_transfer_request"})"
        );
        return;
      }

      auto result = desktop_file_store::begin(
        std::move(manifest),
        std::move(token),
        std::move(idempotency_key)
      );
      if (!result.ok) {
        const auto status =
          result.error == "idempotency_conflict" ?
            SimpleWeb::StatusCode::client_error_conflict :
          result.error == "staging_quota_exceeded" ?
            SimpleWeb::StatusCode::client_error_payload_too_large :
            SimpleWeb::StatusCode::client_error_bad_request;
        write_clipboard_json(
          response,
          status,
          std::format(R"({{"error":"{}"}})", result.error)
        );
        return;
      }
      write_clipboard_json(
        response,
        SimpleWeb::StatusCode::success_ok,
        std::format(
          R"({{"id":"{}","size":{},"sha256":"{}"}})",
          result.id,
          result.manifest_size,
          digest_hex(result.manifest_sha256)
        )
      );
    }

    void upload_desktop_file_chunk(resp_https_t response, req_https_t request) {
      std::string token;
      std::uint64_t file_index {};
      std::uint64_t offset {};
      desktop_file_store::digest_t digest {};
      std::vector<std::uint8_t> bytes;
      const auto query = request->parse_query_string();
      const auto offset_position = query.find("offset");
      const auto digest_header =
        request->header.find("X-Moonlight-Chunk-SHA256");
      if (!valid_transfer_token(request, token) ||
          request->path_match.size() < 3 ||
          !parse_decimal_u64(request->path_match[2].str(), file_index) ||
          file_index > UINT32_MAX ||
          offset_position == query.end() ||
          !parse_decimal_u64(offset_position->second, offset) ||
          digest_header == request->header.end() ||
          !parse_digest_hex(digest_header->second, digest) ||
          !read_bounded_body(
            request,
            desktop_file_store::max_chunk_bytes,
            bytes
          )) {
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_bad_request,
          R"({"error":"invalid_chunk_request"})"
        );
        return;
      }

      auto result = desktop_file_store::write_chunk(
        request->path_match[1].str(),
        token,
        static_cast<std::uint32_t>(file_index),
        offset,
        bytes,
        digest
      );
      if (!result.ok) {
        const auto status =
          result.error == "not_found" ?
            SimpleWeb::StatusCode::client_error_not_found :
            SimpleWeb::StatusCode::client_error_conflict;
        write_clipboard_json(
          response,
          status,
          std::format(R"({{"error":"{}"}})", result.error)
        );
        return;
      }
      write_clipboard_json(
        response,
        SimpleWeb::StatusCode::success_ok,
        R"({"ok":true})"
      );
    }

    void complete_desktop_file_transfer(resp_https_t response, req_https_t request) {
      std::string token;
      std::uint64_t content_length {};
      const auto length_header = request->header.find("Content-Length");
      if (!valid_transfer_token(request, token) ||
          request->path_match.size() < 2 ||
          length_header == request->header.end() ||
          !parse_decimal_u64(length_header->second, content_length) ||
          content_length != 0) {
        write_clipboard_json(
          response,
          SimpleWeb::StatusCode::client_error_bad_request,
          R"({"error":"invalid_complete_request"})"
        );
        return;
      }

      auto result = desktop_file_store::complete(
        request->path_match[1].str(),
        token
      );
      if (!result.ok) {
        const auto status =
          result.error == "not_found" ?
            SimpleWeb::StatusCode::client_error_not_found :
            SimpleWeb::StatusCode::client_error_conflict;
        write_clipboard_json(
          response,
          status,
          std::format(R"({{"error":"{}"}})", result.error)
        );
        return;
      }
      write_clipboard_json(
        response,
        SimpleWeb::StatusCode::success_ok,
        R"({"ok":true})"
      );
    }
  }  // namespace

  void start() {
    platf::set_thread_name("nvhttp");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_http = net::map_port(PORT_HTTP);
    auto port_https = net::map_port(PORT_HTTPS);
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];

    if (!clean_slate) {
      load_state();
    }

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    auto add_cert = std::make_shared<safe::queue_t<crypto::x509_t>>(30);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};
    http_server_t http_server;
    // Clipboard request polls intentionally wait for a host-side file read.
    // Keep them off the HTTPS I/O context so they cannot block registration,
    // pairing, or other management requests.
    thread_pool_util::ThreadPool clipboard_poll_workers {4};
    // Manifest discovery and remote chunk reads may perform filesystem I/O or
    // wait for the peer. Keep them separate from both HTTPS I/O and long polls
    // so a full set of poll requests cannot deadlock an on-demand file read.
    thread_pool_util::ThreadPool clipboard_file_workers {4};

    // Verify certificates after establishing connection
    https_server.verify = [add_cert](SSL *ssl) {
      crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
        SSL_get_peer_certificate(ssl)
#endif
      };
      if (!x509) {
        BOOST_LOG(info) << "unknown -- denied"sv;
        return 0;
      }

      int verified = 0;

      auto fg = util::fail_guard([&]() {
        char subject_name[256];

        X509_NAME_oneline(X509_get_subject_name(x509.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << subject_name << " -- "sv << (verified ? "verified"sv : "denied"sv);
      });

      while (add_cert->peek()) {
        char subject_name[256];

        auto cert = add_cert->pop();
        X509_NAME_oneline(X509_get_subject_name(cert.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << "Added cert ["sv << subject_name << ']';
        cert_chain.add(std::move(cert));
      }

      auto err_str = cert_chain.verify(x509.get());
      if (err_str) {
        BOOST_LOG(warning) << "SSL Verification error :: "sv << err_str;

        return verified;
      }

      // Check if this client is enabled
      auto pem = crypto::pem(x509);
      if (!is_client_enabled(pem)) {
        BOOST_LOG(info) << "Client is disabled -- denied"sv;
        return verified;
      }

      last_verified_client_cert = pem;
      verified = 1;

      return verified;
    };

    https_server.on_verify_failed = [](resp_https_t resp, req_https_t req) {
      pt::ptree tree;
      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        resp->write(data.str());
        resp->close_connection_after_response = true;
      });

      tree.put("root.<xmlattr>.status_code"s, 401);
      tree.put("root.<xmlattr>.query"s, req->path);
      tree.put("root.<xmlattr>.status_message"s, "The client is not authorized. Certificate verification failed."s);
    };

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    https_server.resource["^/serverinfo$"]["GET"] = serverinfo<SunshineHTTPS>;
    https_server.resource["^/pair$"]["GET"] = [&add_cert](auto resp, auto req) {
      pair<SunshineHTTPS>(add_cert, resp, req);
    };
    https_server.resource["^/applist$"]["GET"] = applist;
    https_server.resource["^/appasset$"]["GET"] = appasset;
    https_server.resource["^/launch$"]["GET"] = [&host_audio](auto resp, auto req) {
      launch(host_audio, resp, req);
    };
    https_server.resource["^/resume$"]["GET"] = [&host_audio](auto resp, auto req) {
      resume(host_audio, resp, req);
    };
    https_server.resource["^/cancel$"]["GET"] = cancel;
    https_server.resource["^/api/v2/clipboard/blobs$"]["POST"] = upload_clipboard_blob;
    https_server.resource["^/api/v2/clipboard/blobs/([0-9a-f\\-]{36})$"]["GET"] = download_clipboard_blob;
    https_server.resource["^/api/v2/clipboard/files$"]["POST"] = register_clipboard_file_source;
    https_server.resource["^/api/v2/clipboard/files/pull$"]["POST"] = pull_clipboard_file_source;
    https_server.resource["^/api/v2/clipboard/files/([0-9a-f\\-]{36})/requests$"]["GET"] =
      [&clipboard_poll_workers](auto response, auto request) {
        poll_clipboard_file_request(
          std::move(response),
          std::move(request),
          clipboard_poll_workers
        );
      };
    https_server.resource["^/api/v2/clipboard/files/([0-9a-f\\-]{36})/requests/([0-9a-f\\-]{36})$"]["POST"] = fulfill_clipboard_file_request;
    https_server.resource["^/api/v2/clipboard/files/([0-9a-f\\-]{36})/release$"]["POST"] = release_clipboard_file_source;
    https_server.resource["^/api/v2/clipboard/files/([0-9a-f\\-]{36})/manifest$"]["GET"] =
      [&clipboard_file_workers](auto response, auto request) {
        clipboard_file_workers.push(
          [
            response = std::move(response),
            request = std::move(request)
          ]() {
            download_clipboard_file_manifest(
              std::move(response),
              std::move(request)
            );
          }
        );
      };
    https_server.resource["^/api/v2/clipboard/files/([0-9a-f\\-]{36})/([0-9]+)$"]["GET"] =
      [&clipboard_file_workers](auto response, auto request) {
        clipboard_file_workers.push(
          [
            response = std::move(response),
            request = std::move(request)
          ]() {
            download_clipboard_file_chunk(
              std::move(response),
              std::move(request)
            );
          }
        );
      };
    https_server.resource["^/api/files/desktop$"]["POST"] = begin_desktop_file_transfer;
    https_server.resource["^/api/files/desktop/([0-9a-f\\-]{36})/([0-9]+)$"]["PUT"] = upload_desktop_file_chunk;
    https_server.resource["^/api/files/desktop/([0-9a-f\\-]{36})/complete$"]["POST"] = complete_desktop_file_transfer;

    https_server.config.reuse_address = true;
    https_server.config.address = net::get_bind_address(address_family);
    https_server.config.port = port_https;

    http_server.default_resource["GET"] = not_found<SimpleWeb::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = serverinfo<SimpleWeb::HTTP>;
    http_server.resource["^/pair$"]["GET"] = [&add_cert](auto resp, auto req) {
      pair<SimpleWeb::HTTP>(add_cert, resp, req);
    };

    http_server.config.reuse_address = true;
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    auto accept_and_run = [&](auto *http_server) {
      try {
        std::string name = "nvhttp::" + std::to_string(http_server->config.port);
        platf::set_thread_name(name);
        http_server->start();
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling http_server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start http server on ports ["sv << port_https << ", "sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    std::jthread ssl {accept_and_run, &https_server};
    std::jthread tcp {accept_and_run, &http_server};

    // Wait for any event
    shutdown_event->view();

    https_server.stop();
    http_server.stop();
    clipboard_file_store::release_all_remote_sources();
    clipboard_poll_workers.stop();
    clipboard_file_workers.stop();

    ssl.join();
    tcp.join();
    clipboard_poll_workers.join();
    clipboard_file_workers.join();
  }

  void erase_all_clients() {
    client_t client;
    client_root = client;
    cert_chain.clear();
    save_state();
  }

  bool unpair_client(const std::string_view uuid) {
    bool removed = false;
    client_t &client = client_root;
    for (auto it = client.named_devices.begin(); it != client.named_devices.end();) {
      if ((*it).uuid == uuid) {
        it = client.named_devices.erase(it);
        removed = true;
      } else {
        ++it;
      }
    }

    save_state();
    load_state();
    return removed;
  }

  bool set_client_enabled(const std::string_view uuid, bool enabled) {
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      if (named_cert.uuid == uuid) {
        named_cert.enabled = enabled;
        save_state();
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Get cert by UUID.
   */
  std::string get_cert_by_uuid(const std::string_view uuid) {
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == uuid) {
        return named_cert.cert;
      }
    }
    return {};
  }

  /**
   * @brief Check whether a paired client certificate is allowed to connect.
   */
  bool is_client_enabled(const std::string_view cert_pem) {
    const client_t &client = client_root;
    for (const auto &named_cert : client.named_devices) {
      if (named_cert.cert == cert_pem) {
        return named_cert.enabled;
      }
    }
    return true;
  }
}  // namespace nvhttp
