/**
 * @file src/assets_dir.h
 * @brief Where Hermes' read-only assets are: the web UI, shaders and defaults.
 */
#pragma once

// standard includes
#include <filesystem>
#include <string>
#include <system_error>

namespace hermes {
  /**
   * @brief The assets that ship with this executable.
   *
   * `share/hermes` beside the executable's `bin` directory when it exists, so
   * an install outside /usr (SteamOS, whose /usr is read-only, installs to
   * /opt/hermes) reads its own assets and not another install's. Otherwise
   * HERMES_ASSETS_DIR, where the build put them. A package in /usr resolves
   * to HERMES_ASSETS_DIR either way. `hermes --assets-dir` prints it;
   * scripts/install.sh asks that before it installs a build on SteamOS.
   */
  inline const std::string &assets_dir() {
    static const std::string dir = [] {
      std::error_code ec;
      const auto self = std::filesystem::canonical("/proc/self/exe", ec);
      if (!ec) {
        auto beside = (self.parent_path() / "../share/hermes").lexically_normal();
        if (std::filesystem::is_directory(beside, ec)) {
          return beside.string();
        }
      }
      return std::string {HERMES_ASSETS_DIR};
    }();
    return dir;
  }

  /// The web UI's directory, with a trailing slash.
  inline const std::string &web_dir() {
    static const std::string dir = assets_dir() + "/web/";
    return dir;
  }
}  // namespace hermes
