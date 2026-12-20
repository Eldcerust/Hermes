#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "crypto.h"
#include "network.h"
#include "platform/common.h"

struct hestia_webtransport_handle;
struct hestia_webtransport_media_source;
struct hestia_webtransport_gamepad_input;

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

  class media_offer_t {
  public:
    ~media_offer_t();
    media_offer_t(const media_offer_t &) = delete;
    media_offer_t &operator=(const media_offer_t &) = delete;

    std::string ticket() const;
    const std::string &browser_certificate_sha256() const noexcept { return browser_certificate_sha256_; }
    const std::string &browser_websocket_url() const noexcept { return browser_websocket_url_; }
    std::uint16_t port() const noexcept { return port_; }
    bool active() const noexcept { return active_.load(std::memory_order_relaxed); }
    bool take_keyframe_request() const noexcept;
    void log_sender_stats(std::uint32_t launch_id) const;

    enum class gamepad_event { idle, state, disconnected, ended };
    void enable_gamepad() noexcept;
    bool has_gamepad() const noexcept { return gamepad_ != nullptr; }
    gamepad_event poll_gamepad(platf::gamepad_state_t &state) noexcept;
    void close_gamepad() noexcept;

    enum class track_e { video, opus };
    void submit(track_e track, std::uint32_t sequence, std::uint64_t timestamp_us,
                std::span<const std::uint8_t> payload, std::shared_ptr<void> owner) const noexcept;

  private:
    friend std::shared_ptr<media_offer_t> prepare_media(const crypto::p_named_cert_t &, const boost::asio::ip::address &);
    friend std::shared_ptr<media_offer_t> prepare_browser_media(std::string_view);
    media_offer_t() = default;
    using cancel_t = void (*)(std::uint64_t, const std::array<std::uint8_t, 16> &) noexcept;

    std::array<std::uint8_t, 16> ticket_ {};
    std::uint16_t port_ {};
    std::uint64_t listener_generation_ {};
    cancel_t cancel_ {};
    std::string browser_certificate_sha256_;
    std::string browser_websocket_url_;
    hestia_webtransport_media_source *source_ {};
    hestia_webtransport_gamepad_input *gamepad_ {};
    mutable std::atomic<bool> active_ {true};
  };

  /// Prepare an offer after the caller has authorized this launch.
  std::shared_ptr<media_offer_t> prepare_media(const crypto::p_named_cert_t &verified, const boost::asio::ip::address &peer);

  /// Return the bound port only for a currently paired client allowed on this route.
  std::uint16_t advertised_port(const crypto::p_named_cert_t &verified, const boost::asio::ip::address &peer);
}
