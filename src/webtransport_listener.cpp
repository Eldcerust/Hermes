#include "webtransport_listener.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <vector>

#include <hestia_webtransport.h>

#include "nvhttp.h"

namespace webtransport {
  namespace {
    std::atomic<std::uint16_t> active_port {};

    // Rustls verifies key possession. Look up the exact certificate in the
    // current Hermes registry for TLS admission and each authenticated request.
    std::uint8_t authorize(const std::uint8_t *der, std::size_t len, const char *peer, std::size_t peer_len) noexcept {
      try {
        if (!der || len == 0 || len > static_cast<std::size_t>(std::numeric_limits<long>::max())) {
          return 0;
        }
        auto cursor = der;
        crypto::x509_t presented {d2i_X509(nullptr, &cursor, static_cast<long>(len))};
        crypto::p_named_cert_t verified;
        if (!presented || cursor != der + len || !nvhttp::verify_paired_client_certificate(presented.get(), verified)) {
          return 0;
        }
        auto client = nvhttp::current_paired_client(verified.get());
        if (!client) {
          return 0;
        }
        auto registered = crypto::x509(client->cert);
        const auto size = registered ? i2d_X509(registered.get(), nullptr) : 0;
        if (size <= 0 || static_cast<std::size_t>(size) != len) {
          return 0;
        }
        std::vector<std::uint8_t> exact(len);
        auto output = exact.data();
        if (i2d_X509(registered.get(), &output) != size || !std::equal(exact.begin(), exact.end(), der)) {
          return 0;
        }
        if (!peer) {
          return peer_len == 0;
        }

        const std::string_view remote {peer, peer_len};
        const auto split = remote.rfind(':');
        if (split == std::string_view::npos) {
          return 0;
        }
        auto host = remote.substr(0, split);
        if (host.starts_with('[') && host.ends_with(']')) {
          host = host.substr(1, host.size() - 2);
        }
        boost::system::error_code ec;
        const auto address = boost::asio::ip::make_address(host, ec);
        return !ec && net::paired_client_origin_allowed(client->allow_direct_internet, address);
      } catch (...) {
        return 0;
      }
    }
  }

  listener_t::listener_t(const char *bind_ip, std::uint16_t port, std::string_view cert, std::string_view key) {
    if (port == 0) {
      return;
    }
    const hestia_webtransport_options options {
      bind_ip, port,
      reinterpret_cast<const std::uint8_t *>(cert.data()), cert.size(),
      reinterpret_cast<const std::uint8_t *>(key.data()), key.size(),
      authorize,
    };
    status_ = hestia_webtransport_start(&options, &handle_, &port_);
    if (status_ == HESTIA_WEBTRANSPORT_OK) {
      active_port.store(port_);
    }
  }

  listener_t::~listener_t() {
    stop();
  }

  void listener_t::stop() noexcept {
    if (handle_) {
      active_port.store(0);
      hestia_webtransport_stop(handle_);
      handle_ = nullptr;
      port_ = 0;
    }
  }

  std::uint16_t advertised_port(const crypto::p_named_cert_t &verified, const boost::asio::ip::address &peer) {
    const auto port = active_port.load();
    if (port == 0) {
      return 0;
    }
    const auto client = nvhttp::current_paired_client(verified.get());
    return client && net::paired_client_origin_allowed(client->allow_direct_internet, peer) ? port : 0;
  }
}
