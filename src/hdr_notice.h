/**
 * @file src/hdr_notice.h
 * @brief What a client that asked for HDR is told when it will get SDR.
 */
#pragma once

#include <string_view>

namespace hdr_notice {
  /// What Hermes knows when a client prepares an HDR session.
  struct request_t {
    bool app_is_sdr {false};  ///< The app's own setting turns HDR off.
    bool sdr_desktop {false};  ///< The app gets a private desktop that has no HDR.
    bool evdi_display {false};  ///< The stream is an EVDI virtual display.
    bool hyprland_display {false};  ///< The stream is one of Hyprland's headless outputs.
    bool started_in_sdr {false};  ///< The app is already running, started with HDR off.
    bool own_session {false};  ///< It runs in a session of its own, whose display keeps the HDR it started with.
  };

  /// Whether the stream itself is SDR, and not only the app in it.
  constexpr bool stream_is_sdr(const request_t &request) {
    return request.app_is_sdr || request.sdr_desktop || request.evdi_display || request.hyprland_display ||
           (request.started_in_sdr && request.own_session);
  }

  /// The first reason that applies, in one short sentence; empty for none.
  constexpr std::string_view reason(const request_t &request) {
    if (request.app_is_sdr) {
      return "This app is set to SDR on the host, so the stream is SDR.";
    }
    if (request.sdr_desktop) {
      return "The stream is SDR: this app runs on a private desktop, which has no HDR.";
    }
    if (request.evdi_display) {
      return "The stream is SDR: HDR on a virtual display needs the Hermes-KMS backend (beta), and this host uses EVDI.";
    }
    if (request.hyprland_display) {
      return "The stream is SDR: virtual displays on Hyprland have no HDR.";
    }
    if (request.started_in_sdr) {
      return "This app was started in SDR. Quit it and start it again for HDR.";
    }
    return {};
  }
}  // namespace hdr_notice
