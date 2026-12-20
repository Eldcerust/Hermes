#include "webtransport_listener.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include <hestia_webtransport.h>

#include "logging.h"
#include "nvhttp.h"
#include "utility.h"

namespace webtransport {
  namespace {
    std::atomic<std::uint16_t> active_port {};
    std::mutex listener_mutex;
    hestia_webtransport_handle *active_handle {};
    std::uint64_t listener_generation {};

    void cancel_native_offer(std::uint64_t generation, const std::array<std::uint8_t, 16> &bytes) noexcept {
      const std::lock_guard lock {listener_mutex};
      if (active_handle && generation == listener_generation) {
        hestia_webtransport_media_ticket ticket {};
        std::copy(bytes.begin(), bytes.end(), ticket.bytes);
        hestia_webtransport_cancel_media(active_handle, &ticket);
      }
    }

    void release_payload(void *context) noexcept {
      delete static_cast<std::shared_ptr<void> *>(context);
    }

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
      const std::lock_guard lock {listener_mutex};
      active_handle = handle_;
      ++listener_generation;
      active_port.store(port_);
    }
  }

  listener_t::~listener_t() {
    stop();
  }

  void listener_t::stop() noexcept {
    if (!handle_) {
      return;
    }
    {
      const std::lock_guard lock {listener_mutex};
      if (active_handle == handle_) {
        active_handle = nullptr;
        active_port.store(0);
      }
    }
    hestia_webtransport_stop(std::exchange(handle_, nullptr));
    port_ = 0;
  }

  media_offer_t::~media_offer_t() {
    close_gamepad();
    if (!source_) {
      return;
    }
    cancel_(listener_generation_, ticket_);
    hestia_webtransport_release_source(source_);
  }

  std::string media_offer_t::ticket() const {
    return util::hex_vec(ticket_, true);
  }

  bool media_offer_t::take_keyframe_request() const noexcept {
    return hestia_webtransport_take_keyframe_request(source_) != 0;
  }

  void media_offer_t::enable_gamepad() noexcept {
    if (!gamepad_) {
      gamepad_ = hestia_webtransport_enable_gamepad(source_);
    }
  }

  media_offer_t::gamepad_event media_offer_t::poll_gamepad(platf::gamepad_state_t &state) noexcept {
    hestia_webtransport_gamepad_snapshot snapshot {};
    switch (hestia_webtransport_poll_gamepad(gamepad_, &snapshot)) {
      case HESTIA_WEBTRANSPORT_GAMEPAD_STATE:
        state = {snapshot.buttons, snapshot.triggers[0], snapshot.triggers[1],
                 snapshot.sticks[0], snapshot.sticks[1], snapshot.sticks[2], snapshot.sticks[3]};
        return gamepad_event::state;
      case HESTIA_WEBTRANSPORT_GAMEPAD_DISCONNECTED:
        return gamepad_event::disconnected;
      case HESTIA_WEBTRANSPORT_GAMEPAD_ENDED:
        return gamepad_event::ended;
      default:
        return gamepad_event::idle;
    }
  }

  void media_offer_t::close_gamepad() noexcept {
    hestia_webtransport_release_gamepad(std::exchange(gamepad_, nullptr));
  }

  void media_offer_t::log_sender_stats(std::uint32_t launch_id) const {
    hestia_webtransport_media_sender_stats stats {};
    if (hestia_webtransport_get_sender_stats(source_, &stats) != HESTIA_WEBTRANSPORT_OK) {
      return;
    }
    const auto log_track = [launch_id](std::string_view track, const hestia_webtransport_track_sender_stats &value) {
      const auto queue_avg_us = value.submitted ? value.queue_total_us / value.submitted : 0;
      const auto submission_avg_us = value.submitted ? value.submission_total_us / value.submitted : 0;
      BOOST_LOG(info) << "WebTransport sender session=" << launch_id << " track=" << track
                      << " queued=" << value.queued << " full=" << value.rejected_full
                      << " submitted=" << value.submitted << " waited_datagrams=" << value.waited_datagrams
                      << " queue_avg_us=" << queue_avg_us << " queue_max_us=" << value.queue_max_us
                      << " submission_avg_us=" << submission_avg_us << " submission_max_us=" << value.submission_max_us;
    };
    log_track("video", stats.video);
    log_track("opus", stats.opus);
  }

  void media_offer_t::submit(track_e track, std::uint32_t sequence, std::uint64_t timestamp_us,
                             std::span<const std::uint8_t> payload, std::shared_ptr<void> owner) const noexcept {
    auto *context = new (std::nothrow) std::shared_ptr<void>(std::move(owner));
    if (!context) {
      return;
    }
    const hestia_webtransport_media_buffer buffer {payload.data(), payload.size(), context, release_payload};
    const auto kind = track == track_e::video ? HESTIA_WEBTRANSPORT_VIDEO : HESTIA_WEBTRANSPORT_OPUS;
    const auto status = hestia_webtransport_submit_media(source_, kind, sequence, timestamp_us, &buffer);
    if (status != HESTIA_WEBTRANSPORT_OK) {
      release_payload(context);
      if (status == HESTIA_WEBTRANSPORT_MEDIA_SOURCE_CLOSED) {
        active_.store(false, std::memory_order_relaxed);
      }
    }
  }

  std::shared_ptr<media_offer_t> prepare_media(const crypto::p_named_cert_t &verified, const boost::asio::ip::address &peer) {
    if (!advertised_port(verified, peer)) {
      return {};
    }
    const auto certificate = crypto::x509(verified->cert);
    const auto size = certificate ? i2d_X509(certificate.get(), nullptr) : 0;
    if (size <= 0) {
      return {};
    }
    std::vector<std::uint8_t> der(size);
    auto *out = der.data();
    if (i2d_X509(certificate.get(), &out) != size) {
      return {};
    }
    auto offer = std::shared_ptr<media_offer_t>(new media_offer_t);
    hestia_webtransport_media_ticket ticket {};
    static_assert(HESTIA_WEBTRANSPORT_MEDIA_TICKET_BYTES == std::tuple_size_v<decltype(offer->ticket_)>);
    {
      const std::lock_guard lock {listener_mutex};
      if (!active_handle || hestia_webtransport_prepare_media(active_handle, der.data(), der.size(), &ticket, &offer->source_) != HESTIA_WEBTRANSPORT_OK) {
        return {};
      }
      offer->port_ = active_port.load();
      offer->listener_generation_ = listener_generation;
      offer->cancel_ = cancel_native_offer;
    }
    std::copy_n(ticket.bytes, offer->ticket_.size(), offer->ticket_.begin());
    return offer;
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
