#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

  /// Return the ABI revision of the linked Hermes Rust library.
  uint32_t hermes_rust_abi_version(void);

  /// Return the forward distance in RTP ticks modulo 2^32. The caller orders the timestamps.
  uint32_t hermes_rust_rtp_timestamp_distance(uint32_t earlier, uint32_t later);

  enum {
    HERMES_RUST_OK = 0,
    HERMES_RUST_INVALID_BUFFER = 1,
  };

  /**
   * Write forward RTP tick distances into the caller's output buffer.
   *
   * The counts must match. Equal zero counts succeed and allow null pointers.
   * Nonempty buffers must be valid and aligned for their counts, and their
   * byte ranges must not overlap. The input must be initialized and the output
   * exclusively writable for the call. Neither pointer is retained.
   *
   * Invalid counts, null, misalignment, arithmetic overflow, or overlap
   * return HERMES_RUST_INVALID_BUFFER before writing any output.
   */
  uint32_t hermes_rust_rtp_timestamp_distances(
    uint32_t earlier,
    const uint32_t *later,
    size_t later_count,
    uint32_t *distances,
    size_t distance_count
  );

  /// Opaque thread-safe handle to a per-session Rubylight adaptive pacing controller.
  typedef struct hermes_rust_pacing_session hermes_rust_pacing_session_t;

  /// Pacing decision returned for one video frame.
  typedef struct hermes_rust_pacing_decision {
    uint64_t rate_bps;
    uint32_t batch_packets;
    uint8_t throttled;
  } hermes_rust_pacing_decision_t;

  /// Create a per-session pacing controller. Free with hermes_rust_pacing_destroy().
  hermes_rust_pacing_session_t *hermes_rust_pacing_create(
    uint32_t configured_kbps,
    uint32_t stream_bitrate_kbps,
    uint64_t host_link_bps,
    uint8_t wifi_hint,
    uint64_t client_link_bps
  );

  /// Destroy a pacing controller created by hermes_rust_pacing_create(). Null is a no-op.
  void hermes_rust_pacing_destroy(hermes_rust_pacing_session_t *session);

  /// Notify the controller of an unrecoverable frame loss reported by the client.
  void hermes_rust_pacing_on_frame_loss(
    hermes_rust_pacing_session_t *session,
    uint32_t frame_index,
    uint64_t frame_period_ns,
    uint64_t now_ns
  );

  /// Compute pacing rate and batch size for a frame about to be sent.
  hermes_rust_pacing_decision_t hermes_rust_pacing_on_frame_send(
    hermes_rust_pacing_session_t *session,
    uint32_t frame_index,
    uint8_t is_keyframe,
    uint64_t now_ns,
    uint32_t fec_percentage,
    uint32_t packet_payload_bytes,
    uint8_t is_ipv6
  );

  /// Compute byte-accurate nanosecond pacing offset for `bytes_sent` at `rate_bps`.
  uint64_t hermes_rust_pacing_offset_ns(uint64_t bytes_sent, uint64_t rate_bps);

#ifdef __cplusplus
}
#endif
