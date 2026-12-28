/**
 * @file src/pyrowave_ten_bit.h
 * @brief When a PyroWave stream may have 10 bits, and how its frames say which colours they hold.
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

// local includes
#include "video_colorspace.h"

namespace video::pyrowave_ten_bit {
  /// Developer switch: "1" offers 10-bit PyroWave, which has not run on real
  /// hardware yet. Without it no client sees or gets any of it.
  inline constexpr auto SWITCH = "HERMES_PYROWAVE_HDR10_DEV";

  /**
   * @brief Whether to offer 10-bit PyroWave.
   * @param switch_value What the environment holds for SWITCH, or nullptr.
   * @param pyrowave_enabled The host's PyroWave setting.
   * @param hevc_mode The active HEVC mode; 3 has Main10.
   * @param av1_mode The active AV1 mode; 3 has Main10.
   * @param probe Whether the GPU can do it; only called when all else allows it.
   */
  template<class Probe>
  bool offered(const char *switch_value, bool pyrowave_enabled, int hevc_mode, int av1_mode, Probe &&probe) {
    // Launch readiness checks an HDR display with HEVC or AV1 and doesn't know
    // PyroWave: without Main10 it would refuse the launch offered here.
    return switch_value && std::string_view {switch_value} == "1" && pyrowave_enabled &&
           (hevc_mode >= 3 || av1_mode >= 3) && probe();
  }

  /**
   * @brief Whether an ANNOUNCE asks for the 10-bit stream Hermes makes.
   * @param echo The client's x-hermes-video[0].pyrowave10, which only a client
   *        that reads the colours in each frame repeats.
   */
  constexpr bool requested(int dynamic_range, int chroma_sampling, int csc_mode, std::string_view echo) {
    // CSC mode 2: Rec. 709 and limited range while the display is SDR.
    return dynamic_range == 1 && chroma_sampling == 0 && csc_mode == 2 && echo == "1";
  }

  /**
   * @brief The colour bits of PyroWave's start-of-frame header, in its byte 7.
   * @return 0 for 8-bit video, which carries none, and nothing for 10-bit
   *         colours the client doesn't know.
   */
  constexpr std::optional<std::uint8_t> colour_tag(const sunshine_colorspace_t &colorspace) {
    if (colorspace.bit_depth == 8) {
      return 0;
    }
    if (colorspace.bit_depth == 10 && !colorspace.full_range) {
      if (colorspace.colorspace == colorspace_e::bt2020) {
        return 0x78;  // BT.2020 primaries, PQ, BT.2020 matrix, limited range
      }
      if (colorspace.colorspace == colorspace_e::rec709) {
        return 0x40;  // BT.709, limited range
      }
    }
    return std::nullopt;
  }

  /// Write a frame's colour_tag(). The encoder leaves these bits at zero.
  constexpr void tag_frame(std::span<std::uint8_t> frame, std::uint8_t tag) {
    if (frame.size() > 7) {
      frame[7] |= tag;
    }
  }
}  // namespace video::pyrowave_ten_bit
