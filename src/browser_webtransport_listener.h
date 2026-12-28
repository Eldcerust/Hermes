#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "network.h"

struct hestia_webtransport_browser_handle;

namespace webtransport {
  inline constexpr std::string_view browser_control_path = "/hestia/browser/control";

  struct browser_endpoint_t {
    std::uint16_t port;
    std::string certificate_sha256;
    std::string websocket_url;
  };

  struct browser_websocket_config_t {
    std::string url;
    std::string certificate;
    std::string private_key;
  };

  class browser_listener_t {
  public:
    browser_listener_t(std::string_view bind_ip, std::uint16_t port, std::string_view origin,
                       std::span<const std::string> approved_keys, net::net_e max_route,
                       browser_websocket_config_t websocket = {});
    ~browser_listener_t();

    browser_listener_t(const browser_listener_t &) = delete;
    browser_listener_t &operator=(const browser_listener_t &) = delete;

    // Called from the host lifecycle on the same thread as start and stop.
    void refresh(std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    void stop() noexcept;

    std::uint16_t port() const noexcept { return port_; }
    std::uint32_t status() const noexcept { return status_; }
    std::uint32_t websocket_status() const noexcept { return websocket_status_; }

  private:
    std::string bind_ip_;
    std::string origin_;
    browser_websocket_config_t websocket_;
    std::uint16_t requested_port_ {};
    std::uint16_t port_ {};
    std::uint32_t status_ {};
    std::uint32_t websocket_status_ {};
    bool owns_policy_ {};
    std::chrono::system_clock::time_point renew_at_ {};
    std::chrono::system_clock::time_point expires_at_ {};
    hestia_webtransport_browser_handle *handle_ {};
  };

  class media_offer_t;
  // Prepare a source for an enrolled browser after the host authorizes this launch.
  std::shared_ptr<media_offer_t> prepare_browser_media(std::string_view public_key_hex);

  // Only expose this snapshot through the authenticated Hermes web API.
  std::optional<browser_endpoint_t> advertised_browser_endpoint();
}
