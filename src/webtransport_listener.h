#pragma once

#include <cstdint>
#include <string_view>

#include "crypto.h"
#include "network.h"

struct hestia_webtransport_handle;

namespace webtransport {
  inline constexpr std::string_view control_path = "/hestia/control";

  class listener_t {
  public:
    listener_t(const char *bind_ip, std::uint16_t port, std::string_view cert, std::string_view key);
    ~listener_t();

    listener_t(const listener_t &) = delete;
    listener_t &operator=(const listener_t &) = delete;

    void stop() noexcept;

    std::uint16_t port() const noexcept { return port_; }
    std::uint32_t status() const noexcept { return status_; }

  private:
    hestia_webtransport_handle *handle_ {};
    std::uint16_t port_ {};
    std::uint32_t status_ {};
  };

  /// Return the bound port only for a currently paired client allowed on this route.
  std::uint16_t advertised_port(const crypto::p_named_cert_t &verified, const boost::asio::ip::address &peer);
}
