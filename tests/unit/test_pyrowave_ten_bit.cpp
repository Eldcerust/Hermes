/**
 * @file tests/unit/test_pyrowave_ten_bit.cpp
 * @brief When 10-bit PyroWave is offered, and how its frames name their colours.
 */
#include "../tests_common.h"

#include <src/pyrowave_ten_bit.h>
#include <vector>

namespace {
  using namespace video::pyrowave_ten_bit;
  using video::colorspace_e;
}  // namespace

TEST(PyroWaveTenBit, IsNotEvenProbedWithoutTheDeveloperSwitch) {
  int probes = 0;
  const auto probe = [&probes]() {
    ++probes;
    return true;
  };
  for (const char *value : {static_cast<const char *>(nullptr), "", "0", "true", "11"}) {
    EXPECT_FALSE(offered(value, true, 3, 3, probe));
  }
  EXPECT_EQ(probes, 0);
  EXPECT_TRUE(offered("1", true, 3, 3, probe));
  EXPECT_EQ(probes, 1);
}

TEST(PyroWaveTenBit, NeedsTheSettingAMain10EncoderAndTheGpu) {
  const auto works = []() {
    return true;
  };
  EXPECT_TRUE(offered("1", true, 3, 1, works));
  EXPECT_TRUE(offered("1", true, 1, 3, works));
  EXPECT_FALSE(offered("1", false, 3, 3, works));
  EXPECT_FALSE(offered("1", true, 2, 2, works));
  EXPECT_FALSE(offered("1", true, 0, 0, works));
  EXPECT_FALSE(offered("1", true, 3, 3, []() {
    return false;
  }));
}

TEST(PyroWaveTenBit, AcceptsOnlyWhatHestiaAnnounces) {
  EXPECT_TRUE(requested(1, 0, 2, "1"));
  EXPECT_FALSE(requested(1, 0, 2, "0")) << "a client that doesn't know the colour bits";
  EXPECT_FALSE(requested(0, 0, 2, "1"));
  EXPECT_FALSE(requested(2, 0, 2, "1"));
  EXPECT_FALSE(requested(1, 1, 2, "1")) << "4:4:4";
  EXPECT_FALSE(requested(1, 0, 0, "1")) << "Rec. 601";
  EXPECT_FALSE(requested(1, 0, 3, "1")) << "full range";
  EXPECT_FALSE(requested(1, 0, 4, "1")) << "Rec. 2020 SDR";
}

TEST(PyroWaveTenBit, TagsTheColoursAFrameReallyHas) {
  EXPECT_EQ(colour_tag({colorspace_e::bt2020, false, 10}), 0x78);
  EXPECT_EQ(colour_tag({colorspace_e::rec709, false, 10}), 0x40);
  for (const bool full_range : {false, true}) {
    EXPECT_EQ(colour_tag({colorspace_e::rec709, full_range, 8}), 0);
    EXPECT_EQ(colour_tag({colorspace_e::rec601, full_range, 8}), 0);
    EXPECT_FALSE(colour_tag({colorspace_e::rec601, full_range, 10}));
    EXPECT_FALSE(colour_tag({colorspace_e::bt2020sdr, full_range, 10}));
  }
  EXPECT_FALSE(colour_tag({colorspace_e::bt2020, true, 10}));
  EXPECT_FALSE(colour_tag({colorspace_e::rec709, true, 10}));
}

TEST(PyroWaveTenBit, WritesOnlyTheColourBits) {
  // Byte 7 also holds the frame's code (0x03) and its chroma format (0x04).
  std::vector<std::uint8_t> frame {1, 2, 3, 0x80, 4, 5, 6, 0x00, 9};
  const auto untouched = frame;
  tag_frame(frame, 0);
  EXPECT_EQ(frame, untouched) << "an 8-bit stream changed";
  tag_frame(frame, 0x78);
  EXPECT_EQ(frame, (std::vector<std::uint8_t> {1, 2, 3, 0x80, 4, 5, 6, 0x78, 9}));

  std::vector<std::uint8_t> other {0, 0, 0, 0, 0, 0, 0, 0x04};
  tag_frame(other, 0x40);
  EXPECT_EQ(other.back(), 0x44);

  std::vector<std::uint8_t> truncated(7);
  tag_frame(truncated, 0x78);
  EXPECT_EQ(truncated, std::vector<std::uint8_t>(7));
}
