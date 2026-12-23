// SPDX-License-Identifier: GPL-3.0-only
// RAII C++ wrapper for the Rubylight adaptive packet pacing Rust interop ABI.
#pragma once

#include <cstdint>
#include <utility>

#include "rust/native/abi.h"

namespace stream {
  struct pacing_decision_t {
    std::uint64_t rate_bps {800'000'000};
    std::uint32_t batch_packets {46};
    bool throttled {false};
  };

  class rubylight_pacing_t {
  public:
    rubylight_pacing_t() = default;

    rubylight_pacing_t(
      std::uint32_t configured_kbps,
      std::uint32_t stream_bitrate_kbps,
      std::uint64_t host_link_bps,
      bool wifi_hint,
      std::uint64_t client_link_bps
    ) noexcept:
        handle_(hermes_rust_pacing_create(
          configured_kbps,
          stream_bitrate_kbps,
          host_link_bps,
          wifi_hint ? 1u : 0u,
          client_link_bps
        )) {
    }

    ~rubylight_pacing_t() {
      reset();
    }

    rubylight_pacing_t(const rubylight_pacing_t &) = delete;
    rubylight_pacing_t &operator=(const rubylight_pacing_t &) = delete;

    rubylight_pacing_t(rubylight_pacing_t &&other) noexcept:
        handle_(std::exchange(other.handle_, nullptr)) {
    }

    rubylight_pacing_t &operator=(rubylight_pacing_t &&other) noexcept {
      if (this != &other) {
        reset();
        handle_ = std::exchange(other.handle_, nullptr);
      }
      return *this;
    }

    void reset(
      std::uint32_t configured_kbps,
      std::uint32_t stream_bitrate_kbps,
      std::uint64_t host_link_bps,
      bool wifi_hint,
      std::uint64_t client_link_bps
    ) noexcept {
      reset();
      handle_ = hermes_rust_pacing_create(
        configured_kbps,
        stream_bitrate_kbps,
        host_link_bps,
        wifi_hint ? 1u : 0u,
        client_link_bps
      );
    }

    void reset() noexcept {
      if (handle_) {
        hermes_rust_pacing_destroy(handle_);
        handle_ = nullptr;
      }
    }

    [[nodiscard]] explicit operator bool() const noexcept {
      return handle_ != nullptr;
    }

    void on_frame_loss(std::uint32_t frame_index, std::uint64_t frame_period_ns, std::uint64_t now_ns) noexcept {
      if (handle_) {
        hermes_rust_pacing_on_frame_loss(handle_, frame_index, frame_period_ns, now_ns);
      }
    }

    [[nodiscard]] pacing_decision_t on_frame_send(
      std::uint32_t frame_index,
      bool is_keyframe,
      std::uint64_t now_ns,
      std::uint32_t fec_percentage,
      std::uint32_t packet_payload_bytes,
      bool is_ipv6
    ) noexcept {
      if (!handle_) {
        return {};
      }
      const auto raw = hermes_rust_pacing_on_frame_send(
        handle_,
        frame_index,
        is_keyframe ? 1u : 0u,
        now_ns,
        fec_percentage,
        packet_payload_bytes,
        is_ipv6 ? 1u : 0u
      );
      return {raw.rate_bps, raw.batch_packets, raw.throttled != 0};
    }

    [[nodiscard]] static std::uint64_t offset_ns(std::uint64_t bytes_sent, std::uint64_t rate_bps) noexcept {
      return hermes_rust_pacing_offset_ns(bytes_sent, rate_bps);
    }

  private:
    hermes_rust_pacing_session_t *handle_ {nullptr};
  };
}  // namespace stream
