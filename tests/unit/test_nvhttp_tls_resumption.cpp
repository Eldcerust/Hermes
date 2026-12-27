/**
 * @file tests/unit/test_nvhttp_tls_resumption.cpp
 * @brief Test the paired-client check of the GameStream HTTPS server on resumed TLS sessions.
 */
#include "../tests_common.h"

#include <arpa/inet.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <src/config.h>
#include <src/nvhttp.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace std::literals;
namespace fs = std::filesystem;

namespace {
  using ssl_ctx_t = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
  using ssl_t = std::unique_ptr<SSL, decltype(&SSL_free)>;
  using session_t = std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>;

  class socket_t {
  public:
    socket_t():
        fd {::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)} {
      const timeval timeout {10, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }

    ~socket_t() {
      ::close(fd);
    }

    socket_t(const socket_t &) = delete;
    socket_t &operator=(const socket_t &) = delete;

    bool bind(std::uint16_t port) {
      const auto address = loopback(port);
      return ::bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0;
    }

    bool connect(std::uint16_t port) {
      const auto address = loopback(port);
      return ::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0;
    }

    std::uint16_t port() const {
      sockaddr_in address {};
      socklen_t size = sizeof(address);
      ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size);
      return ntohs(address.sin_port);
    }

    const int fd;

  private:
    static sockaddr_in loopback(std::uint16_t port) {
      sockaddr_in address {};
      address.sin_family = AF_INET;
      address.sin_port = htons(port);
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      return address;
    }
  };

  /** A base port whose HTTP and HTTPS ports are both free, or 0. */
  std::uint16_t free_base_port() {
    for (int attempt = 0; attempt < 50; ++attempt) {
      socket_t https;
      socket_t http;
      if (!https.bind(0)) {
        continue;
      }
      const int base = https.port() - nvhttp::PORT_HTTPS;
      if (base <= 65535 && http.bind(static_cast<std::uint16_t>(base + nvhttp::PORT_HTTP))) {
        return static_cast<std::uint16_t>(base);
      }
    }
    return 0;
  }

  struct reply_t {
    bool connected {};  ///< The TLS handshake completed.
    bool resumed {};
    std::string text;
    session_t session {nullptr, SSL_SESSION_free};

    bool authorized() const {
      return text.contains("status_code=\"200\"");
    }

    bool refused() const {
      return text.contains("status_code=\"401\"");
    }
  };

  /** Runs the real GameStream servers on free ports, with the TLS version as parameter. */
  class NvhttpTlsResumptionTest: public testing::TestWithParam<int> {
  protected:
    static void SetUpTestSuite() {
      host = crypto::gen_creds("Hermes Test Host", 2048);
      device = crypto::gen_creds("Hermes Test Device", 2048);
      other_device = crypto::gen_creds("Hermes Test Other Device", 2048);
      stranger = crypto::gen_creds("Hermes Test Stranger", 2048);
    }

    void SetUp() override {
      saved_nvhttp = config::nvhttp;
      saved_port = config::sunshine.port;
      saved_address_family = config::sunshine.address_family;
      saved_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];

      dir = fs::temp_directory_path() / ("hermes-tls-" + std::to_string(::getpid()));
      fs::remove_all(dir);
      fs::create_directories(dir);
      config::nvhttp.file_state = (dir / "state.json").string();
      config::nvhttp.cert = (dir / "cert.pem").string();
      config::nvhttp.pkey = (dir / "key.pem").string();
      std::ofstream(config::nvhttp.cert) << host.x509;
      std::ofstream(config::nvhttp.pkey) << host.pkey;
      config::sunshine.flags[config::flag::FRESH_STATE] = false;
      config::sunshine.address_family = "ipv4";

      nvhttp::load_state();
      nvhttp::erase_all_clients();
      // The second device keeps the registry from emptying when the first is unpaired.
      ASSERT_TRUE(pair("other-device", other_device));
      ASSERT_TRUE(pair("device", device));

      const auto port = free_base_port();
      ASSERT_NE(port, 0);
      config::sunshine.port = port;
      https_port = static_cast<std::uint16_t>(port + nvhttp::PORT_HTTPS);

      shutdown = mail::man->event<bool>(mail::shutdown);
      server = std::thread {nvhttp::start};
      for (int attempt = 0; attempt < 500; ++attempt) {
        if (socket_t {}.connect(https_port)) {
          return;
        }
        std::this_thread::sleep_for(20ms);
      }
      FAIL() << "The HTTPS server did not start";
    }

    void TearDown() override {
      if (server.joinable()) {
        shutdown->raise(true);
        server.join();
      }
      shutdown.reset();

      std::error_code ec;
      nvhttp::erase_all_clients();
      fs::remove_all(dir, ec);
      config::nvhttp = saved_nvhttp;
      config::sunshine.port = saved_port;
      config::sunshine.address_family = saved_address_family;
      config::sunshine.flags[config::flag::FRESH_STATE] = saved_fresh_state;
    }

    static bool pair(const std::string &uuid, const crypto::creds_t &creds) {
      auto record = std::make_shared<crypto::named_cert_t>();
      record->name = uuid;
      record->uuid = uuid;
      record->cert = creds.x509;
      record->perm = crypto::PERM::_all;
      return nvhttp::add_authorized_client(record);
    }

    /**
     * Ask for the app list over a new connection.
     * @param creds The client certificate to present, or nullptr for none.
     * @param session A session from an earlier connection to offer, or nullptr.
     * @param tickets Whether the client supports session tickets.
     */
    reply_t request_apps(const crypto::creds_t *creds, SSL_SESSION *session = nullptr, bool tickets = true) const {
      reply_t reply;
      ssl_ctx_t ctx {SSL_CTX_new(TLS_client_method()), SSL_CTX_free};
      SSL_CTX_set_min_proto_version(ctx.get(), GetParam());
      SSL_CTX_set_max_proto_version(ctx.get(), GetParam());
      if (!tickets) {
        SSL_CTX_set_options(ctx.get(), SSL_OP_NO_TICKET);
      }
      if (creds) {
        auto certificate = crypto::x509(creds->x509);
        auto key = crypto::pkey(creds->pkey);
        EXPECT_EQ(SSL_CTX_use_certificate(ctx.get(), certificate.get()), 1);
        EXPECT_EQ(SSL_CTX_use_PrivateKey(ctx.get(), key.get()), 1);
      }

      socket_t socket;
      if (!socket.connect(https_port)) {
        return reply;
      }
      ssl_t ssl {SSL_new(ctx.get()), SSL_free};
      SSL_set_fd(ssl.get(), socket.fd);
      if (session) {
        EXPECT_EQ(SSL_set_session(ssl.get(), session), 1);
      }
      if (SSL_connect(ssl.get()) != 1) {
        return reply;
      }
      reply.connected = true;
      reply.resumed = SSL_session_reused(ssl.get()) == 1;

      constexpr auto request = "GET /applist HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"sv;
      SSL_write(ssl.get(), request.data(), static_cast<int>(request.size()));
      char buffer[1024];
      for (int size; (size = SSL_read(ssl.get(), buffer, sizeof(buffer))) > 0;) {
        reply.text.append(buffer, size);
      }

      // TLS 1.3 sends its tickets after the handshake, so take the session last.
      reply.session.reset(SSL_get1_session(ssl.get()));
      // Without a shutdown OpenSSL marks the session as not resumable.
      SSL_set_quiet_shutdown(ssl.get(), 1);
      SSL_shutdown(ssl.get());
      return reply;
    }

    inline static crypto::creds_t host;
    inline static crypto::creds_t device;
    inline static crypto::creds_t other_device;
    inline static crypto::creds_t stranger;

    fs::path dir;
    std::uint16_t https_port {};
    safe::mail_raw_t::event_t<bool> shutdown;
    std::thread server;

    config::nvhttp_t saved_nvhttp;
    decltype(config::sunshine.port) saved_port {};
    std::string saved_address_family;
    bool saved_fresh_state {};
  };
}  // namespace

TEST_P(NvhttpTlsResumptionTest, APairedDeviceCanResumeItsSession) {
  const auto first = request_apps(&device);
  ASSERT_TRUE(first.connected);
  EXPECT_FALSE(first.resumed);
  EXPECT_TRUE(first.authorized()) << first.text;

  const auto second = request_apps(&device, first.session.get());
  ASSERT_TRUE(second.connected);
  EXPECT_TRUE(second.resumed);
  EXPECT_TRUE(second.authorized()) << second.text;

  // This client has no certificate to present, so the server can only have
  // identified it by the certificate kept in the session.
  const auto without_certificate = request_apps(nullptr, first.session.get());
  ASSERT_TRUE(without_certificate.connected);
  EXPECT_TRUE(without_certificate.resumed);
  EXPECT_TRUE(without_certificate.authorized()) << without_certificate.text;
}

TEST_P(NvhttpTlsResumptionTest, ADeviceUnpairedSinceItsFirstConnectionIsRefused) {
  const auto first = request_apps(&device);
  ASSERT_TRUE(first.connected);
  EXPECT_TRUE(first.authorized()) << first.text;

  ASSERT_TRUE(nvhttp::unpair_client("device"));

  const auto second = request_apps(&device, first.session.get());
  ASSERT_TRUE(second.connected);
  EXPECT_TRUE(second.resumed);
  EXPECT_FALSE(second.authorized()) << second.text;
  EXPECT_TRUE(second.refused()) << second.text;
}

TEST_P(NvhttpTlsResumptionTest, ADeviceThatWasNeverPairedIsRefusedOnBothConnections) {
  const auto first = request_apps(&stranger);
  ASSERT_TRUE(first.connected);
  EXPECT_FALSE(first.authorized()) << first.text;
  EXPECT_TRUE(first.refused()) << first.text;

  const auto second = request_apps(&stranger, first.session.get());
  ASSERT_TRUE(second.connected);
  EXPECT_TRUE(second.resumed);
  EXPECT_FALSE(second.authorized()) << second.text;
  EXPECT_TRUE(second.refused()) << second.text;
}

TEST_P(NvhttpTlsResumptionTest, TheServerKeepsNoSessionForAClientWithoutTickets) {
  if (GetParam() != TLS1_2_VERSION) {
    GTEST_SKIP() << "Only TLS 1.2 can resume without a ticket";
  }

  const auto first = request_apps(&stranger, nullptr, false);
  ASSERT_TRUE(first.connected);

  const auto second = request_apps(&stranger, first.session.get(), false);
  ASSERT_TRUE(second.connected);
  EXPECT_FALSE(second.resumed);
  EXPECT_TRUE(second.refused()) << second.text;
}

INSTANTIATE_TEST_SUITE_P(
  TlsVersions,
  NvhttpTlsResumptionTest,
  testing::Values(TLS1_2_VERSION, TLS1_3_VERSION),
  [](const auto &info) {
    return info.param == TLS1_2_VERSION ? "Tls12"s : "Tls13"s;
  }
);
