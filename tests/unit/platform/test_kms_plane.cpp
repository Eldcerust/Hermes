/**
 * @file tests/unit/platform/test_kms_plane.cpp
 * @brief Tests for tracking the DRM plane captured by KMS capture.
 */
#include "../../tests_common.h"

#include <chrono>
#include <cmath>
#include <functional>
#include <src/platform/linux/kms_plane.h>
#include <vector>

using namespace std::literals;

namespace {
  const auto start = std::chrono::steady_clock::time_point {} + 1h;
}  // namespace

TEST(KmsEmptyPlaneTimerTest, NeverDueWhilePlaneHasFramebuffer) {
  platf::kms::empty_plane_timer_t timer {250ms};
  EXPECT_FALSE(timer.update(true, start));
  EXPECT_FALSE(timer.update(true, start + 10s));
  EXPECT_EQ(timer.empty_for(start + 10s), 0ms);
}

TEST(KmsEmptyPlaneTimerTest, DueOnceEmptyForTheDelay) {
  platf::kms::empty_plane_timer_t timer {250ms};
  EXPECT_FALSE(timer.update(false, start));
  EXPECT_FALSE(timer.update(false, start + 249ms));
  EXPECT_TRUE(timer.update(false, start + 250ms));
  EXPECT_EQ(timer.empty_for(start + 300ms), 300ms);
}

TEST(KmsEmptyPlaneTimerTest, FramebufferReturningResetsTheDelay) {
  platf::kms::empty_plane_timer_t timer {250ms};
  EXPECT_FALSE(timer.update(false, start));
  EXPECT_FALSE(timer.update(true, start + 200ms));
  EXPECT_FALSE(timer.update(false, start + 300ms));
  EXPECT_FALSE(timer.update(false, start + 500ms));
  EXPECT_TRUE(timer.update(false, start + 550ms));
}

namespace {
  std::vector<drm_color_lut> make_lut(std::size_t size, const std::function<double(double)> &curve) {
    std::vector<drm_color_lut> lut(size);
    for (std::size_t i = 0; i < size; ++i) {
      const auto value = static_cast<std::uint16_t>(std::lround(curve(i / (size - 1.0)) * 65535));
      lut[i] = {value, value, value, 0};
    }
    return lut;
  }

  // What KWin programs: gamma 2.2 scaled to the monitor's peak, as PQ.
  std::vector<drm_color_lut> kwin_lut(std::size_t size, double peak_nits) {
    return make_lut(size, [peak_nits](double x) {
      const double y = std::pow(peak_nits * std::pow(x, 2.2) / 10000, 0.1593017578125);
      return std::pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
    });
  }
}  // namespace

TEST(KmsGammaLutTest, KWinsPqConversionIsRecognised) {
  EXPECT_TRUE(platf::kms::is_gamma_to_pq(kwin_lut(4096, 1000)));
  EXPECT_TRUE(platf::kms::is_gamma_to_pq(kwin_lut(1024, 400)));
  EXPECT_TRUE(platf::kms::is_gamma_to_pq(kwin_lut(256, 4000)));
}

TEST(KmsGammaLutTest, CorrectionsOfAPqPictureAreNot) {
  const auto scaled = [](double scale, double gamma) {
    return make_lut(4096, [=](double x) {
      return scale * std::pow(x, gamma);
    });
  };
  EXPECT_FALSE(platf::kms::is_gamma_to_pq(scaled(1, 1)));  // GNOME without a profile
  EXPECT_FALSE(platf::kms::is_gamma_to_pq(scaled(0.7, 1)));  // night light
  EXPECT_FALSE(platf::kms::is_gamma_to_pq(scaled(1, 1 / 1.2)));  // calibration
  EXPECT_FALSE(platf::kms::is_gamma_to_pq(scaled(0, 1)));
}
