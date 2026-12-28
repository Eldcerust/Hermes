/**
 * @file tests/unit/platform/test_wayland_layout.cpp
 * @brief Test the logical layout arithmetic in src/platform/linux/wayland.cpp.
 *
 * No compositor is needed: these check the numbers the capture path derives
 * from what wlr-output-management and xdg_output report, which is where a
 * scaled or rotated output used to be counted in mode pixels.
 */
#include "../../tests_common.h"

#ifdef HERMES_BUILD_WAYLAND

  #include <src/platform/linux/wayland.h>

TEST(WaylandLogicalSize, DividesTheModeByARoundedScale) {
  int width = 0;
  int height = 0;
  // 1.6 arrives as 410/256 = 1.6015625; unrounded, 3840 / that is 2398.
  wl::logical_size(3840, 2160, WL_OUTPUT_TRANSFORM_NORMAL, 410, width, height);
  EXPECT_EQ(width, 2400);
  EXPECT_EQ(height, 1350);
}

TEST(WaylandLogicalSize, SwapsTheAxesOfARotatedHead) {
  int width = 0;
  int height = 0;
  wl::logical_size(3840, 2160, WL_OUTPUT_TRANSFORM_90, wl_fixed_from_int(1), width, height);
  EXPECT_EQ(width, 2160);
  EXPECT_EQ(height, 3840);

  wl::logical_size(3840, 2160, WL_OUTPUT_TRANSFORM_FLIPPED_90, wl_fixed_from_int(1), width, height);
  EXPECT_EQ(width, 2160);
  EXPECT_EQ(height, 3840);
}

TEST(WaylandDesktopEnvelope, IncludesANegativeOrigin) {
  const auto envelope = wl::desktop_envelope({{-2400, 0, 2400, 1350}, {0, 0, 1920, 1080}});
  EXPECT_EQ(envelope.x, -2400);
  EXPECT_EQ(envelope.y, 0);
  EXPECT_EQ(envelope.width, 4320);
  EXPECT_EQ(envelope.height, 1350);
}

TEST(WaylandDesktopEnvelope, UsesTheLogicalSizeNotTheMode) {
  // A 3840x2160 monitor at scale 1.6 is 2400x1350 logical, so a 1920x1080
  // output beside it sits at 2400 and the envelope is 4320 wide, not 5760.
  int width = 0;
  int height = 0;
  wl::logical_size(3840, 2160, WL_OUTPUT_TRANSFORM_NORMAL, 410, width, height);
  const auto envelope = wl::desktop_envelope({{0, 0, width, height}, {2400, 0, 1920, 1080}});
  EXPECT_EQ(envelope.x, 0);
  EXPECT_EQ(envelope.y, 0);
  EXPECT_EQ(envelope.width, 4320);
  EXPECT_EQ(envelope.height, 1350);
}

TEST(WaylandInputGeometry, ScalesTheEnvelopeIntoTheStreamedOutputsPixels) {
  // A 1920x1080 monitor at scale 1 on the left, and the streamed 3840x2160
  // monitor at scale 1.6 (2400x1350 logical) at 1920,0: the envelope is
  // 4320x1350 logical, which is 6912x2160 in the streamed output's pixels,
  // and the offset 1920 becomes 3072.
  const auto envelope = wl::desktop_envelope({{0, 0, 1920, 1080}, {1920, 0, 2400, 1350}});
  const auto geometry = wl::input_geometry(envelope, {1920, 0, 2400, 1350}, 3840, 2160);
  EXPECT_EQ(geometry.offset_x, 3072);
  EXPECT_EQ(geometry.offset_y, 0);
  EXPECT_EQ(geometry.env_width, 6912);
  EXPECT_EQ(geometry.env_height, 2160);
}

TEST(WaylandInputGeometry, TakesAnUnknownLogicalSizeAsScaleOne) {
  const auto geometry = wl::input_geometry({0, 0, 3840, 1080}, {1920, 0, 0, 0}, 1920, 1080);
  EXPECT_EQ(geometry.offset_x, 1920);
  EXPECT_EQ(geometry.offset_y, 0);
  EXPECT_EQ(geometry.env_width, 3840);
  EXPECT_EQ(geometry.env_height, 1080);
}

namespace {
  using monitor_list_t = std::vector<std::unique_ptr<wl::monitor_t>>;

  // A monitor with no Wayland proxy behind it: the layout helpers only read
  // the numbers the compositor reported, which are set directly here.
  std::unique_ptr<wl::monitor_t> make_monitor(int x, int y, int logical_width, int logical_height, int mode_width, int mode_height) {
    auto monitor = std::make_unique<wl::monitor_t>(nullptr);
    monitor->viewport.offset_x = x;
    monitor->viewport.offset_y = y;
    monitor->viewport.width = mode_width;
    monitor->viewport.height = mode_height;
    monitor->logical_width = logical_width;
    monitor->logical_height = logical_height;
    return monitor;
  }
}  // namespace

TEST(WaylandOutputRects, SkipsRemovedOutputs) {
  monitor_list_t monitors;
  monitors.push_back(make_monitor(0, 0, 1920, 1080, 1920, 1080));
  monitors.push_back(make_monitor(1920, 0, 1920, 1080, 1920, 1080));
  monitors.back()->removed = true;

  const auto rects = wl::output_rects(monitors);
  ASSERT_EQ(rects.size(), 1u);
  EXPECT_EQ(rects[0].x, 0);
  EXPECT_EQ(rects[0].width, 1920);
}

TEST(WaylandOutputRects, FallsBackToTheModeSizeWhenTheLogicalSizeNeverArrived) {
  monitor_list_t monitors;
  monitors.push_back(make_monitor(1920, 0, 0, 0, 2560, 1440));

  const auto rects = wl::output_rects(monitors);
  ASSERT_EQ(rects.size(), 1u);
  EXPECT_EQ(rects[0].x, 1920);
  EXPECT_EQ(rects[0].width, 2560);
  EXPECT_EQ(rects[0].height, 1440);
}

TEST(WaylandLayoutSignature, IsStableWhileTheLayoutIs) {
  monitor_list_t monitors;
  monitors.push_back(make_monitor(0, 0, 1920, 1080, 3840, 2160));
  monitors.push_back(make_monitor(1920, 0, 1920, 1080, 1920, 1080));

  EXPECT_EQ(wl::layout_signature(monitors), wl::layout_signature(monitors));
}

TEST(WaylandLayoutSignature, ChangesWhenAnOutputMovesOrResizes) {
  monitor_list_t monitors;
  monitors.push_back(make_monitor(0, 0, 1920, 1080, 1920, 1080));
  monitors.push_back(make_monitor(1920, 0, 1920, 1080, 1920, 1080));
  const auto before = wl::layout_signature(monitors);

  monitors.back()->viewport.offset_x = 3840;
  EXPECT_NE(wl::layout_signature(monitors), before) << "moving an output must change the signature";

  const auto moved = wl::layout_signature(monitors);
  monitors.back()->logical_width = 2560;
  monitors.back()->viewport.width = 2560;
  EXPECT_NE(wl::layout_signature(monitors), moved) << "resizing an output must change the signature";
}

TEST(WaylandLayoutSignature, ChangesWhenAnOutputAppearsOrIsRemoved) {
  monitor_list_t monitors;
  monitors.push_back(make_monitor(0, 0, 1920, 1080, 1920, 1080));
  const auto alone = wl::layout_signature(monitors);

  monitors.push_back(make_monitor(1920, 0, 1920, 1080, 1920, 1080));
  const auto both = wl::layout_signature(monitors);
  EXPECT_NE(both, alone) << "a new output must change the signature";
  ASSERT_EQ(both.size(), 2u);

  monitors.back()->removed = true;
  const auto removed = wl::layout_signature(monitors);
  EXPECT_NE(removed, both) << "removing an output must change the signature";
  EXPECT_EQ(removed, alone) << "with the second output gone, the layout is the first output again";
}

TEST(WaylandLayoutSignature, NoticesAnOutputReplacedInTheSameRectangle) {
  // Both monitors are alive at once so their identities cannot coincide.
  auto original = make_monitor(1920, 0, 1920, 1080, 1920, 1080);
  auto replacement = make_monitor(1920, 0, 1920, 1080, 1920, 1080);
  ASSERT_NE(original.get(), replacement.get());

  monitor_list_t before, after;
  before.push_back(std::move(original));
  after.push_back(std::move(replacement));

  EXPECT_NE(wl::layout_signature(after), wl::layout_signature(before))
    << "a replacement output must change the signature even in the same rectangle";

  const auto rects_before = wl::output_rects(before);
  const auto rects_after = wl::output_rects(after);
  ASSERT_EQ(rects_before.size(), 1u);
  ASSERT_EQ(rects_after.size(), 1u);
  EXPECT_EQ(rects_after[0].x, rects_before[0].x);
  EXPECT_EQ(rects_after[0].width, rects_before[0].width);
}

using numbers_t = std::vector<int>;

TEST(WaylandMonitorNumbers, TheFirstListingCountsInTheOrderOfTheCompositor) {
  std::map<std::string, int> known;
  EXPECT_EQ(wl::number_outputs(known, {"DP-2", "DP-1", "HDMI-A-1"}), (numbers_t {0, 1, 2}));
}

TEST(WaylandMonitorNumbers, TheOthersKeepTheirNumberWhenOneIsUnplugged) {
  std::map<std::string, int> known;
  wl::number_outputs(known, {"DP-2", "DP-1", "HDMI-A-1"});
  EXPECT_EQ(wl::number_outputs(known, {"DP-1", "HDMI-A-1"}), (numbers_t {1, 2}));
  // The compositor lists a returning output last.
  EXPECT_EQ(wl::number_outputs(known, {"DP-1", "HDMI-A-1", "DP-2"}), (numbers_t {1, 2, 0}));
}

TEST(WaylandMonitorNumbers, OutputsThatLeftTogetherComeBackInAnyOrder) {
  std::map<std::string, int> known;
  wl::number_outputs(known, {"DP-2", "DP-1"});
  wl::number_outputs(known, {});
  EXPECT_EQ(wl::number_outputs(known, {"DP-1"}), (numbers_t {1}));
  EXPECT_EQ(wl::number_outputs(known, {"DP-1", "DP-2"}), (numbers_t {1, 0}));
}

TEST(WaylandMonitorNumbers, AReplacementTakesTheFreeNumber) {
  std::map<std::string, int> known;
  wl::number_outputs(known, {"DP-1"});
  EXPECT_EQ(wl::number_outputs(known, {"HDMI-A-1"}), (numbers_t {0}));
  // DP-1 is back, but its number is in use now.
  EXPECT_EQ(wl::number_outputs(known, {"DP-1", "HDMI-A-1"}), (numbers_t {1, 0}));
}

TEST(WaylandMonitorNumbers, OutputsWithoutTheirOwnNameStillGetDifferentNumbers) {
  std::map<std::string, int> known;
  EXPECT_EQ(wl::number_outputs(known, {"", "DP-1", "", "DP-1"}), (numbers_t {0, 1, 2, 3}));
  EXPECT_EQ(known.size(), 1u);
}

#endif  // HERMES_BUILD_WAYLAND
