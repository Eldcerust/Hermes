// SPDX-License-Identifier: GPL-3.0-only
// AMD VA-API / RDNA 4 encoder focus (ROI) and oversize scene-cut guard.
// Settle-frame rules adapted from RamazanKara/Rubylight (docs/encoder-focus-design.md, GPL-3.0-only).
#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace video::amd_opt {
  /// Number of frames after an IDR/recovery frame where ROI maps are suppressed
  /// so rate control settles without inflating recovery bursts (Rubylight SETTLE_FRAMES).
  inline constexpr std::uint32_t roi_settle_frames = 30;

  /// Default center-crop ROI QP delta (-4 / 51 ≈ -0.078), biasing bits toward
  /// the middle 50% of the frame while keeping CBR/VBV budgets intact.
  inline constexpr int roi_centre_qoffset_num = -4;
  inline constexpr int roi_centre_qoffset_den = 51;

  /// Oversize P-frame threshold multiplier relative to nominal per-frame bytes.
  /// A P-frame larger than 2.5x the nominal frame budget indicates a heavy scene
  /// cut that can overflow multi-block FEC under loss.
  inline constexpr std::uint64_t scene_cut_multiplier_num = 5;
  inline constexpr std::uint64_t scene_cut_multiplier_den = 2;

  enum class focus_mode_e : std::uint8_t {
    off,
    centre,
  };

  [[nodiscard]] inline focus_mode_e parse_focus_mode(std::string_view value) noexcept {
    if (value == "centre" || value == "center") {
      return focus_mode_e::centre;
    }
    return focus_mode_e::off;
  }

  struct roi_rect_t {
    int top;
    int bottom;
    int left;
    int right;
    int qoffset_num;
    int qoffset_den;
  };

  /// Compute a 16-pixel-aligned center 50% ROI rectangle for `width` x `height`.
  [[nodiscard]] inline roi_rect_t centre_roi_rect(int width, int height) noexcept {
    const int left = (width / 4) & ~15;
    const int top = (height / 4) & ~15;
    const int right = std::clamp(((width * 3) / 4) & ~15, left + 16, width);
    const int bottom = std::clamp(((height * 3) / 4) & ~15, top + 16, height);
    return {top, bottom, left, right, roi_centre_qoffset_num, roi_centre_qoffset_den};
  }

  /// Tracks post-keyframe settle frames for ROI attachment.
  class focus_state_t {
  public:
    void on_keyframe() noexcept {
      settle_remaining_ = roi_settle_frames;
    }

    /// Returns true if an ROI map may be attached to the current non-keyframe.
    [[nodiscard]] bool allow_roi(bool is_keyframe) noexcept {
      if (is_keyframe) {
        on_keyframe();
        return false;
      }
      if (settle_remaining_ > 0) {
        --settle_remaining_;
        return false;
      }
      return true;
    }

    [[nodiscard]] std::uint32_t settle_remaining() const noexcept {
      return settle_remaining_;
    }

  private:
    std::uint32_t settle_remaining_ {roi_settle_frames};
  };

  /// Compute nominal encoded bytes per frame for a given bitrate (bps) and fps.
  [[nodiscard]] inline std::uint64_t nominal_frame_bytes(std::uint64_t bitrate_bps, int fps) noexcept {
    if (bitrate_bps == 0 || fps <= 0) {
      return 0;
    }
    return (bitrate_bps / 8) / static_cast<std::uint64_t>(fps);
  }

  /// Returns true when a non-keyframe encoded packet exceeds the oversize scene-cut threshold.
  [[nodiscard]] inline bool is_oversize_scene_cut(
    std::size_t packet_bytes,
    bool is_keyframe,
    std::uint64_t bitrate_bps,
    int fps
  ) noexcept {
    if (is_keyframe || packet_bytes == 0) {
      return false;
    }
    const auto nominal = nominal_frame_bytes(bitrate_bps, fps);
    if (nominal == 0) {
      return false;
    }
    const auto threshold = (nominal * scene_cut_multiplier_num) / scene_cut_multiplier_den;
    // Ignore tiny frames at very low bitrates (< 32 KiB).
    return packet_bytes > std::max<std::uint64_t>(threshold, 32'768);
  }
}  // namespace video::amd_opt
