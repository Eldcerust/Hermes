// SPDX-License-Identifier: GPL-3.0-only
// Adaptive packet pacing and consecutive-loss guard for Hermes.
// Design and policy semantics adapted from RamazanKara/Rubylight (v8.1.0, GPL-3.0-only).

//! Adaptive UDP packet pacing and loss-driven burst throttling.
//!
//! Computes a per-frame pacing ceiling (bits/sec) and batch size from the
//! stream bitrate, FEC wire demand, link speeds, Wi-Fi hint, and observed
//! unrecoverable frame loss reports.

/// Maximum UDP GSO batch count supported by Linux generic segmentation offload.
pub const MAX_BATCH_PACKETS: u32 = 64;
/// Maximum UDP payload bytes per single send batch (under 64 KiB).
pub const MAX_BATCH_BYTES: u32 = 65_507;
/// Default host link speed assumed when not explicitly known (1 Gbps).
pub const DEFAULT_HOST_LINK_BPS: u64 = 1_000_000_000;
/// Consecutive unrecoverable frames required to engage the loss guard.
pub const LOSS_GUARD_TRIGGER_STREAK: u32 = 3;
/// Clean frames required before releasing the loss guard.
pub const LOSS_GUARD_RECOVERY_FRAMES: u32 = 120;

/// Compute the pacing rate in bits per second for a stream path.
///
/// - `configured_kbps`: explicit user override in kbps (`0` = automatic).
/// - `stream_bitrate_kbps`: negotiated video bitrate in kbps.
/// - `host_link_bps`: host NIC speed in bps (`0` defaults to 1 Gbps).
/// - `wifi`: true when the client path is known or hinted to be wireless.
/// - `wire_demand_bps`: estimated wire demand including FEC/header overhead.
/// - `client_link_bps`: client link speed in bps (`0` = unknown).
#[must_use]
pub fn rate_bps_for_client(
    configured_kbps: u32,
    stream_bitrate_kbps: u32,
    host_link_bps: u64,
    wifi: bool,
    wire_demand_bps: u64,
    client_link_bps: u64,
) -> u64 {
    let stream_bps = u64::from(stream_bitrate_kbps).saturating_mul(1_000);
    // Floor at 110% of negotiated stream bitrate (at least 1 Mbps).
    let floor_bps = stream_bps.saturating_mul(110) / 100;
    let floor_bps = floor_bps.max(1_000_000);

    let effective_host = if host_link_bps == 0 {
        DEFAULT_HOST_LINK_BPS
    } else {
        host_link_bps
    };
    let effective_link = if client_link_bps > 0 {
        effective_host.min(client_link_bps)
    } else {
        effective_host
    };
    // Never pace above 80% of the bottleneck link speed.
    let link_ceiling_bps = (effective_link.saturating_mul(80) / 100).max(floor_bps);

    if configured_kbps > 0 {
        let configured_bps = u64::from(configured_kbps).saturating_mul(1_000);
        return configured_bps.clamp(floor_bps, link_ceiling_bps);
    }

    if wifi {
        // On Wi-Fi, pace bursts near 2.5x wire demand (e.g. 24 Mbps -> 60 Mbps)
        // so keyframes do not overflow AP/NIC queues while still clearing well
        // inside one frame interval.
        let demand = wire_demand_bps.max(floor_bps);
        let wifi_bps = demand.saturating_mul(25) / 10;
        return wifi_bps.clamp(floor_bps, link_ceiling_bps);
    }

    link_ceiling_bps
}

/// Estimate wire demand in bits per second from stream bitrate and FEC percentage.
#[must_use]
pub fn estimate_wire_demand_bps(stream_bitrate_kbps: u32, fec_percentage: u32) -> u64 {
    let stream_bps = u64::from(stream_bitrate_kbps).saturating_mul(1_000);
    // Include FEC parity plus ~5% RTP/NV/UDP framing overhead.
    let fec_factor = 100_u64.saturating_add(u64::from(fec_percentage.min(255)));
    let with_fec = stream_bps.saturating_mul(fec_factor) / 100;
    with_fec.saturating_mul(105) / 100
}

/// Compute the maximum payload bytes to send in one burst at `rate_bps`.
///
/// Caps each burst to roughly 1 ms of wire time, at most `MAX_BATCH_PACKETS`
/// packets and `max_batch_bytes` bytes (clamped to `MAX_BATCH_BYTES`).
#[must_use]
pub fn batch_payload_limit(
    rate_bps: u64,
    packet_payload_bytes: u32,
    is_ipv6: bool,
    max_batch_bytes: u32,
) -> u32 {
    let payload = packet_payload_bytes.max(1);
    let overhead: u32 = if is_ipv6 { 48 } else { 28 };
    let wire_packet = u64::from(payload.saturating_add(overhead));

    // Bytes allowed in a 1 ms pacing quantum.
    let bytes_per_ms = (rate_bps / 8) / 1_000;
    let packets_by_rate = (bytes_per_ms / wire_packet).clamp(1, u64::from(MAX_BATCH_PACKETS)) as u32;

    let byte_cap = max_batch_bytes.min(MAX_BATCH_BYTES);
    let packets_by_bytes = (byte_cap / payload).clamp(1, MAX_BATCH_PACKETS);

    packets_by_rate.min(packets_by_bytes).saturating_mul(payload)
}

/// Compute the maximum number of packets to send in one batch.
#[must_use]
pub fn batch_packet_limit(
    rate_bps: u64,
    packet_payload_bytes: u32,
    is_ipv6: bool,
    max_batch_bytes: u32,
) -> u32 {
    let payload = packet_payload_bytes.max(1);
    let limit_bytes = batch_payload_limit(rate_bps, payload, is_ipv6, max_batch_bytes);
    (limit_bytes / payload).clamp(1, MAX_BATCH_PACKETS)
}

/// Compute nanosecond pacing offset for `bytes_sent` at `rate_bps`.
///
/// Uses 128-bit arithmetic so low bitrates and large keyframes never overflow
/// or truncate to zero.
#[must_use]
pub fn pacing_offset_ns(bytes_sent: u64, rate_bps: u64) -> u64 {
    if bytes_sent == 0 || rate_bps == 0 {
        return 0;
    }
    let bits = u128::from(bytes_sent) * 8_u128;
    let ns = (bits * 1_000_000_000_u128) / u128::from(rate_bps);
    ns.min(u128::from(u64::MAX)) as u64
}

/// Loss-driven burst throttle state machine.
///
/// Tracks sent frames and unrecoverable client frame losses. Three consecutive
/// unrecoverable frames (or a lost keyframe) lower the effective pacing ceiling
/// to the conservative Wi-Fi ceiling until a clean streak completes.
#[derive(Debug, Clone)]
pub struct KeyframeLoss {
    enabled: bool,
    last_sent_frame: u32,
    last_keyframe: Option<u32>,
    last_lost_frame: Option<u32>,
    consecutive_losses: u32,
    clean_frames_since_loss: u32,
    throttled: bool,
    total_unrecoverable: u64,
}

impl KeyframeLoss {
    #[must_use]
    pub const fn new(enabled: bool) -> Self {
        Self {
            enabled,
            last_sent_frame: 0,
            last_keyframe: None,
            last_lost_frame: None,
            consecutive_losses: 0,
            clean_frames_since_loss: 0,
            throttled: false,
            total_unrecoverable: 0,
        }
    }

    /// Record that `frame_index` is being sent at `now_ns`.
    pub fn sending_at(&mut self, frame_index: u32, is_keyframe: bool, _now_ns: u64) {
        self.last_sent_frame = frame_index;
        if is_keyframe {
            self.last_keyframe = Some(frame_index);
        }
        if self.throttled {
            self.clean_frames_since_loss = self.clean_frames_since_loss.saturating_add(1);
            if self.clean_frames_since_loss >= LOSS_GUARD_RECOVERY_FRAMES {
                self.throttled = false;
                self.consecutive_losses = 0;
                self.clean_frames_since_loss = 0;
            }
        }
    }

    /// Record an unrecoverable frame loss reported by the client.
    pub fn unrecoverable(&mut self, frame_index: u32, _frame_period_ns: u64, _now_ns: u64) {
        if !self.enabled {
            return;
        }
        self.total_unrecoverable = self.total_unrecoverable.saturating_add(1);
        self.clean_frames_since_loss = 0;

        let is_consecutive = match self.last_lost_frame {
            Some(prev) => frame_index == prev.wrapping_add(1) || frame_index == prev,
            None => false,
        };
        if is_consecutive {
            if self.last_lost_frame != Some(frame_index) {
                self.consecutive_losses = self.consecutive_losses.saturating_add(1);
            }
        } else {
            self.consecutive_losses = 1;
        }
        self.last_lost_frame = Some(frame_index);

        let keyframe_lost = self.last_keyframe == Some(frame_index);
        if keyframe_lost || self.consecutive_losses >= LOSS_GUARD_TRIGGER_STREAK {
            self.throttled = true;
        }
    }

    /// True while the loss guard is actively throttling packet bursts.
    #[must_use]
    pub const fn is_throttled(&self) -> bool {
        self.enabled && self.throttled
    }

    /// Total unrecoverable frames observed in this session.
    #[must_use]
    pub const fn total_unrecoverable(&self) -> u64 {
        self.total_unrecoverable
    }

    /// Select the effective pacing rate in bps.
    #[must_use]
    pub fn bps(&self, normal_bps: u64, throttled_bps: u64) -> u64 {
        if self.is_throttled() {
            normal_bps.min(throttled_bps)
        } else {
            normal_bps
        }
    }
}

/// Complete per-session pacing controller combining route pacing and loss guard.
#[derive(Debug, Clone)]
pub struct PacingSession {
    configured_kbps: u32,
    stream_bitrate_kbps: u32,
    host_link_bps: u64,
    wifi_hint: bool,
    client_link_bps: u64,
    loss: KeyframeLoss,
    last_rate_bps: u64,
}

/// Decision returned for a frame about to be packetized and sent.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FramePacingDecision {
    pub rate_bps: u64,
    pub batch_packets: u32,
    pub throttled: bool,
}

impl PacingSession {
    #[must_use]
    pub fn new(
        configured_kbps: u32,
        stream_bitrate_kbps: u32,
        host_link_bps: u64,
        wifi_hint: bool,
        client_link_bps: u64,
    ) -> Self {
        let wire_demand = estimate_wire_demand_bps(stream_bitrate_kbps, 20);
        let initial_rate = rate_bps_for_client(
            configured_kbps,
            stream_bitrate_kbps,
            host_link_bps,
            wifi_hint,
            wire_demand,
            client_link_bps,
        );
        Self {
            configured_kbps,
            stream_bitrate_kbps,
            host_link_bps,
            wifi_hint,
            client_link_bps,
            loss: KeyframeLoss::new(true),
            last_rate_bps: initial_rate,
        }
    }

    pub fn on_frame_loss(&mut self, frame_index: u32, frame_period_ns: u64, now_ns: u64) {
        self.loss.unrecoverable(frame_index, frame_period_ns, now_ns);
    }

    pub fn on_frame_send(
        &mut self,
        frame_index: u32,
        is_keyframe: bool,
        now_ns: u64,
        fec_percentage: u32,
        packet_payload_bytes: u32,
        is_ipv6: bool,
    ) -> FramePacingDecision {
        self.loss.sending_at(frame_index, is_keyframe, now_ns);
        let wire_demand = estimate_wire_demand_bps(self.stream_bitrate_kbps, fec_percentage);
        let normal_bps = rate_bps_for_client(
            self.configured_kbps,
            self.stream_bitrate_kbps,
            self.host_link_bps,
            self.wifi_hint,
            wire_demand,
            self.client_link_bps,
        );
        let wifi_bps = rate_bps_for_client(
            0,
            self.stream_bitrate_kbps,
            self.host_link_bps,
            true,
            wire_demand,
            self.client_link_bps,
        );
        let rate_bps = self.loss.bps(normal_bps, wifi_bps);
        self.last_rate_bps = rate_bps;
        let batch_packets =
            batch_packet_limit(rate_bps, packet_payload_bytes, is_ipv6, MAX_BATCH_BYTES);
        FramePacingDecision {
            rate_bps,
            batch_packets,
            throttled: self.loss.is_throttled(),
        }
    }

    #[must_use]
    pub const fn effective_rate_bps(&self) -> u64 {
        self.last_rate_bps
    }

    #[must_use]
    pub const fn is_throttled(&self) -> bool {
        self.loss.is_throttled()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn route_ceilings_match_rubylight_probe() {
        let unknown = rate_bps_for_client(0, 20_000, 1_000_000_000, false, 24_000_000, 0);
        let client_100m =
            rate_bps_for_client(0, 20_000, 1_000_000_000, false, 24_000_000, 100_000_000);
        let wifi = rate_bps_for_client(0, 20_000, 1_000_000_000, true, 24_000_000, 0);

        assert_eq!(unknown, 800_000_000);
        assert_eq!(client_100m, 80_000_000);
        assert_eq!(wifi, 60_000_000);

        assert_eq!(batch_packet_limit(unknown, 1400, false, 65_536), 46);
        assert_eq!(batch_packet_limit(client_100m, 1400, false, 65_536), 7);
        assert_eq!(batch_packet_limit(wifi, 1400, false, 65_536), 5);
    }

    #[test]
    fn loss_guard_throttles_after_three_consecutive_drops_and_recovers() {
        let mut session = PacingSession::new(0, 20_000, 1_000_000_000, false, 0);
        let period = 16_666_667_u64;

        // Frame 1: repaired (no loss call)
        let d1 = session.on_frame_send(1, false, period, 10, 1400, false);
        assert_eq!(d1.rate_bps, 800_000_000);
        assert!(!d1.throttled);

        // Frames 2 and 3: dropped, not yet 3 consecutive
        for f in 2..=3 {
            session.on_frame_loss(f, period, period * u64::from(f));
            let d = session.on_frame_send(f, false, period * u64::from(f), 10, 1400, false);
            assert_eq!(d.rate_bps, 800_000_000);
            assert!(!d.throttled);
        }

        // Frame 4: 3rd consecutive drop engages throttle
        session.on_frame_loss(4, period, period * 4);
        let d4 = session.on_frame_send(4, false, period * 4, 10, 1400, false);
        assert!(d4.throttled);
        assert!(d4.rate_bps < 100_000_000);
        assert!(d4.batch_packets <= 6);

        // After 120 clean frames, throttle releases back to 800 Mbps
        let mut last = d4;
        for f in 5..=(5 + LOSS_GUARD_RECOVERY_FRAMES) {
            last = session.on_frame_send(f, false, period * u64::from(f), 10, 1400, false);
        }
        assert!(!last.throttled);
        assert_eq!(last.rate_bps, 800_000_000);
    }

    #[test]
    fn keyframe_loss_throttles_immediately() {
        let mut loss = KeyframeLoss::new(true);
        loss.sending_at(10, true, 1000);
        loss.unrecoverable(10, 16_666_667, 2000);
        assert!(loss.is_throttled());
        assert_eq!(loss.bps(800_000_000, 60_000_000), 60_000_000);
    }

    #[test]
    fn byte_pacing_offset_is_accurate_at_low_and_high_rates() {
        // 1000 bytes = 8000 bits at 8 Mbps = 1_000_000 ns (1 ms)
        assert_eq!(pacing_offset_ns(1000, 8_000_000), 1_000_000);
        // 1400 bytes = 11200 bits at 60 Mbps = 186_666 ns
        assert_eq!(pacing_offset_ns(1400, 60_000_000), 186_666);
    }
}
