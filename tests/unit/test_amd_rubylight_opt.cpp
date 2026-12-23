// SPDX-License-Identifier: GPL-3.0-only
#include <gtest/gtest.h>

#include "src/amd_encoder_focus.h"
#include "src/rubylight_pacing.h"

namespace {
  TEST(RubylightPacingTest, RouteCeilingsAndLossGuardThrottleAndRecover) {
    stream::rubylight_pacing_t pacing {0, 20'000, 1'000'000'000ULL, false, 0};
    ASSERT_TRUE(static_cast<bool>(pacing));

    constexpr std::uint64_t period_ns = 16'666'667ULL;

    const auto d1 = pacing.on_frame_send(1, false, period_ns, 10, 1400, false);
    EXPECT_EQ(d1.rate_bps, 800'000'000ULL);
    EXPECT_EQ(d1.batch_packets, 46u);
    EXPECT_FALSE(d1.throttled);

    // Two consecutive drops stay at normal ceiling.
    pacing.on_frame_loss(2, period_ns, period_ns * 2);
    EXPECT_FALSE(pacing.on_frame_send(2, false, period_ns * 2, 10, 1400, false).throttled);
    pacing.on_frame_loss(3, period_ns, period_ns * 3);
    EXPECT_FALSE(pacing.on_frame_send(3, false, period_ns * 3, 10, 1400, false).throttled);

    // Third consecutive drop engages the Wi-Fi loss-guard ceiling.
    pacing.on_frame_loss(4, period_ns, period_ns * 4);
    const auto d4 = pacing.on_frame_send(4, false, period_ns * 4, 10, 1400, false);
    EXPECT_TRUE(d4.throttled);
    EXPECT_LT(d4.rate_bps, 100'000'000ULL);
    EXPECT_LE(d4.batch_packets, 6u);

    // Byte-based offset at 8 Mbps: 1000 bytes = 1 ms.
    EXPECT_EQ(stream::rubylight_pacing_t::offset_ns(1000, 8'000'000ULL), 1'000'000ULL);
  }

  TEST(AmdEncoderFocusTest, CentreRoiIsMacroblockAlignedAndRespectsSettleWindow) {
    const auto rect = video::amd_opt::centre_roi_rect(1920, 1080);
    EXPECT_EQ(rect.left % 16, 0);
    EXPECT_EQ(rect.top % 16, 0);
    EXPECT_EQ(rect.right % 16, 0);
    EXPECT_EQ(rect.bottom % 16, 0);
    EXPECT_LT(rect.left, rect.right);
    EXPECT_LT(rect.top, rect.bottom);
    EXPECT_LT(rect.qoffset_num, 0);

    video::amd_opt::focus_state_t state;
    // Keyframe resets settle counter to 30 frames.
    EXPECT_FALSE(state.allow_roi(true));
    for (std::uint32_t i = 0; i < video::amd_opt::roi_settle_frames; ++i) {
      EXPECT_FALSE(state.allow_roi(false));
    }
    EXPECT_TRUE(state.allow_roi(false));
  }

  TEST(AmdEncoderFocusTest, OversizeSceneCutDetection) {
    // 20 Mbps at 60 fps => ~41,666 bytes nominal; 2.5x threshold => ~104,165 bytes.
    EXPECT_FALSE(video::amd_opt::is_oversize_scene_cut(60'000, false, 20'000'000ULL, 60));
    EXPECT_TRUE(video::amd_opt::is_oversize_scene_cut(120'000, false, 20'000'000ULL, 60));
    // Keyframes are never flagged as oversize P-frame scene cuts.
    EXPECT_FALSE(video::amd_opt::is_oversize_scene_cut(250'000, true, 20'000'000ULL, 60));
  }
}  // namespace
