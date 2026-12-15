/**
 * @file tests/unit/platform/test_hermes_color.cpp
 * @brief Validation and metadata lifetime tests for Hermes-KMS HDR capture.
 */
#include "../../tests_common.h"

#include <array>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/intreadwrite.h>
}

#include <src/platform/common.h>
#include <src/platform/linux/hermes_kms_color.h>
#include <src/video.h>

namespace {
  using namespace VDISPLAY::hermes_kms;

  color_t hdr() {
    color_t color {};
    color.flags = color_valid | color_hdr_valid | color_rgb_full_range;
    color.colorspace = colorspace_bt2020_rgb;
    color.eotf = 2;
    return color;
  }
}  // namespace

TEST(HermesColor, UnknownStateAndSdrAreNotHdr) {
  color_t color {};
  EXPECT_FALSE(color.known());
  EXPECT_FALSE(color.supported());
  EXPECT_FALSE(color.pq());
  color.flags = color_valid | color_rgb_full_range;
  EXPECT_TRUE(color.supported());
  EXPECT_FALSE(color.pq());
  color.flags |= color_hdr_valid;
  EXPECT_TRUE(color.supported());
  EXPECT_FALSE(color.pq());
}

TEST(HermesColor, UnspecifiedLuminanceDoesNotDisablePq) {
  const auto color = hdr();
  EXPECT_TRUE(color.supported());
  EXPECT_TRUE(color.pq());
  SS_HDR_METADATA out {};
  ASSERT_TRUE(color.copy_hdr_metadata(out));
  EXPECT_EQ(out.maxContentLightLevel, 0);
  EXPECT_EQ(out.maxFrameAverageLightLevel, 0);
  EXPECT_EQ(out.maxDisplayLuminance, 0);
}

TEST(HermesColor, CopiesDrmUnitsAndClearsOldMetadataOnSdr) {
  auto color = hdr();
  color.primaries[0] = {34000, 16000};
  color.primaries[1] = {13250, 34500};
  color.primaries[2] = {7500, 3000};
  color.white_point = {15635, 16450};
  color.max_luminance = 1000;
  color.min_luminance = 50;
  color.max_cll = 1200;
  color.max_fall = 400;
  SS_HDR_METADATA out {};
  ASSERT_TRUE(color.copy_hdr_metadata(out));
  EXPECT_EQ(out.displayPrimaries[0].x, 34000);
  EXPECT_EQ(out.displayPrimaries[1].y, 34500);
  EXPECT_EQ(out.displayPrimaries[2].x, 7500);
  EXPECT_EQ(out.whitePoint.y, 16450);
  EXPECT_EQ(out.maxDisplayLuminance, 1000);
  EXPECT_EQ(out.minDisplayLuminance, 50);
  EXPECT_EQ(out.maxContentLightLevel, 1200);
  EXPECT_EQ(out.maxFrameAverageLightLevel, 400);
  color = {};
  color.flags = color_valid | color_rgb_full_range;
  EXPECT_FALSE(color.copy_hdr_metadata(out));
  EXPECT_EQ(out.maxDisplayLuminance, 0);
  EXPECT_EQ(out.displayPrimaries[0].x, 0);
}

TEST(HermesColor, RejectsMalformedOrUnsupportedInterpretation) {
  auto valid = hdr();
  for (int field = 0; field < 9; ++field) {
    auto color = valid;
    switch (field) {
      case 0:
        color.flags |= 1U << 31;
        break;
      case 1:
        color.flags &= ~color_rgb_full_range;
        break;
      case 2:
        color.metadata_type = 1;
        break;
      case 3:
        color.descriptor_type = 1;
        break;
      case 4:
        color.eotf = 3;
        break;
      case 5:
        color.colorspace = colorspace_default;
        break;
      case 6:
        color.padding = 1;
        break;
      case 7:
        color.reserved[1] = 1;
        break;
      case 8:
        color.flags &= ~color_hdr_valid;
        break;
    }
    EXPECT_FALSE(color.supported()) << field;
    EXPECT_FALSE(color == valid);
  }
}

TEST(HermesColor, PackedPqUsesExactP010RangeAndAveragesChroma) {
  constexpr int input_stride = 12;
  constexpr int output_stride = 8;
  for (const bool bgr : {false, true}) {
    std::array<std::uint8_t, input_stride * 2> rgb {};
    AV_WL32(rgb.data(), bgr ? 0xc00003ffu : 0xfff00000u);
    AV_WL32(rgb.data() + input_stride + 4, 0x3fffffffu);

    std::array<std::uint8_t, output_stride * 2> y;
    std::array<std::uint8_t, output_stride> uv;
    y.fill(0xff);
    uv.fill(0xff);
    AVFrame frame {};
    frame.format = AV_PIX_FMT_P010;
    frame.width = frame.height = 2;
    frame.data[0] = y.data();
    frame.data[1] = uv.data();
    frame.linesize[0] = frame.linesize[1] = output_stride;

    video::rgb10_to_p010(rgb.data(), input_stride, bgr, frame, {video::colorspace_e::bt2020, false, 10});

    EXPECT_EQ(AV_RL16(y.data()), 294 << 6);
    EXPECT_EQ(AV_RL16(y.data() + 2), 64 << 6);
    EXPECT_EQ(AV_RL16(y.data() + output_stride), 64 << 6);
    EXPECT_EQ(AV_RL16(y.data() + output_stride + 2), 940 << 6);
    EXPECT_EQ(AV_RL16(uv.data()), 481 << 6);
    EXPECT_EQ(AV_RL16(uv.data() + 2), 624 << 6);
    EXPECT_EQ(y[4], 0xff);
    EXPECT_EQ(uv[4], 0xff);
  }
}

TEST(HermesColor, SharesTheReferenceMasteringPeakWhenPrimariesAreKnown) {
  SS_HDR_METADATA metadata {};
  EXPECT_FALSE(video::apply_mastering_peak_fallback(metadata));
  EXPECT_EQ(metadata.maxDisplayLuminance, 0);

  metadata.displayPrimaries[0].x = 35400;
  metadata.maxContentLightLevel = 400;
  EXPECT_TRUE(video::apply_mastering_peak_fallback(metadata));
  EXPECT_EQ(metadata.maxDisplayLuminance, 1000);
  EXPECT_EQ(metadata.maxContentLightLevel, 400);

  metadata.maxDisplayLuminance = 600;
  EXPECT_FALSE(video::apply_mastering_peak_fallback(metadata));
  EXPECT_EQ(metadata.maxDisplayLuminance, 600);
}
