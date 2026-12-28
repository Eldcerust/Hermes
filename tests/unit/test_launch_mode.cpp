/**
 * @file tests/unit/test_launch_mode.cpp
 * @brief Test how a launch reads the width, height and frame rate from a display mode.
 */
#include "../tests_common.h"

#include <memory>
#include <string>

#include <src/config.h>
#include <src/nvhttp.h>
#include <src/rtsp.h>

namespace {
  std::shared_ptr<rtsp_stream::launch_session_t> launch(const std::string &display_mode, const nvhttp::args_t &mode_args = {}) {
    crypto::named_cert_t device {};
    device.name = "launch-mode-test";
    device.uuid = "launch-mode-test";
    device.display_mode = display_mode;

    nvhttp::args_t args {{"rikey", "00112233445566778899aabbccddeeff"}, {"rikeyid", "1"}};
    args.insert(mode_args.begin(), mode_args.end());
    return nvhttp::make_launch_session(false, false, args, &device);
  }

  void expect_mode(const rtsp_stream::launch_session_t &session, int width, int height, int fps) {
    EXPECT_EQ(session.width, width);
    EXPECT_EQ(session.height, height);
    EXPECT_EQ(session.fps, fps);
  }
}  // namespace

TEST(LaunchModeTest, AModeWithoutAFrameRateGetsSixtyFps) {
  for (const auto *mode : {"2560x1440", "2560x1440x", "2560x1440x0", "2560x1440x-30", "2560x1440xabc"}) {
    SCOPED_TRACE(mode);
    expect_mode(*launch(mode), 2560, 1440, 60000);
  }
}

TEST(LaunchModeTest, AnOverrideWithoutAFrameRateKeepsTheClientsOwn) {
  expect_mode(*launch("2560x1440", {{"mode", "1280x720x120"}}), 2560, 1440, 120000);
  expect_mode(*launch("2560x1440", {{"mode", "1280x720x59.94"}}), 2560, 1440, 59940);
  expect_mode(*launch("2560x1440", {{"mode", "1280x720"}}), 2560, 1440, 60000);
  expect_mode(*launch("2560x1440", {{"mode", "1280x720x0"}}), 2560, 1440, 60000);
}

TEST(LaunchModeTest, AFallbackModeWithoutAFrameRateGetsSixtyFps) {
  const auto original = config::video.fallback_mode;
  config::video.fallback_mode = "2560x1440";
  const auto session = launch("");
  config::video.fallback_mode = original;

  expect_mode(*session, 2560, 1440, 60000);
}

TEST(LaunchModeTest, ACompleteModeIsKept) {
  expect_mode(*launch("2560x1440x59.94"), 2560, 1440, 59940);
  expect_mode(*launch("2560x1440x119880"), 2560, 1440, 119880);
  expect_mode(*launch("", {{"mode", "1280x720x120"}}), 1280, 720, 120000);
}

TEST(LaunchModeTest, AModeWithoutAHeightFallsBackCompletely) {
  expect_mode(*launch("2560"), 1920, 1080, 60000);
}
