/**
 * @file tests/unit/test_video.cpp
 * @brief Test src/video.*.
 */
#include "../tests_common.h"

#include <atomic>
#include <future>
#include <src/config.h>
#include <src/video.h>
#include <thread>

struct EncoderTest: PlatformTestSuite, testing::WithParamInterface<video::encoder_t *> {
  void SetUp() override {
    auto &encoder = *GetParam();
    if (!video::validate_encoder(encoder, false)) {
      // Encoder failed validation,
      // if it's software - fail, otherwise skip
      if (encoder.name == "software") {
        FAIL() << "Software encoder not available";
      } else {
        GTEST_SKIP() << "Encoder not available";
      }
    }
  }
};

INSTANTIATE_TEST_SUITE_P(
  EncoderVariants,
  EncoderTest,
  testing::Values(
    &video::nvenc,
    &video::vaapi,
    &video::software
  ),
  [](const auto &info) {
    return std::string(info.param->name);
  }
);

TEST_P(EncoderTest, ValidateEncoder) {
  // todo:: test something besides fixture setup
}

// Verify that probing records a coherent, diagnostics-ready encoder status,
// including the per-encoder attempt list used to explain a software fallback.
struct EncoderStatusTest: PlatformTestSuite {};

TEST_F(EncoderStatusTest, ProbeRecordsAttempts) {
  if (video::probe_encoders() != 0) {
    GTEST_SKIP() << "No encoder/display available to probe";
  }

  const auto status = video::get_encoder_status();
  ASSERT_TRUE(status.probed);
  ASSERT_FALSE(status.encoder.empty());

  // The selected encoder must be the single attempt flagged `selected`, must
  // appear last, and its name must match the chosen encoder.
  ASSERT_FALSE(status.attempts.empty());
  int selected_count = 0;
  for (const auto &attempt : status.attempts) {
    ASSERT_FALSE(attempt.name.empty());
    ASSERT_FALSE(attempt.outcome.empty());
    if (attempt.selected) {
      ++selected_count;
    }
  }
  ASSERT_EQ(selected_count, 1);
  ASSERT_TRUE(status.attempts.back().selected);
  ASSERT_EQ(status.attempts.back().name, status.encoder);
  ASSERT_EQ(status.attempts.back().outcome, "selected");

  // hardware <-> "software" name, and the fallback flag is only set when a
  // hardware encoder was actually rejected before landing on software.
  ASSERT_EQ(status.hardware, status.encoder != "software");
  if (status.fell_back_to_software) {
    ASSERT_FALSE(status.hardware);
    ASSERT_GT(status.attempts.size(), 1u);
  }
}

// A Hermes started at boot, before the login greeter lights any output, probes
// without a screen. /serverinfo builds its codec list from what that probe
// leaves behind, so it must leave the codec modes decided: modes still at 0
// (never probed) advertise H.264 only, and a client then turns HDR off. Like
// that boot, the probe has no platform display backend to lean on.
TEST(EncoderProbeWithoutDisplay, DecidesTheAdvertisedCodecs) {
  ASSERT_EQ(config::video.hevc_mode, 0);
  ASSERT_EQ(config::video.av1_mode, 0);
  ASSERT_EQ(video::probe_encoders_without_display(), 0);

  const auto status = video::get_encoder_status();
  ASSERT_TRUE(status.probed);
  ASSERT_FALSE(status.encoder.empty());
  EXPECT_TRUE(status.h264);

  EXPECT_NE(video::active_hevc_mode, 0);
  EXPECT_NE(video::active_av1_mode, 0);
  EXPECT_EQ(video::active_hevc_mode >= 2, status.hevc);
  EXPECT_EQ(video::active_av1_mode >= 2, status.av1);
}

namespace {
  video::config_t pyrowave_config(int width, int height, int framerate, int bitrate_kbps) {
    video::config_t config {};
    config.width = width;
    config.height = height;
    config.framerate = framerate;
    config.bitrate = bitrate_kbps;
    config.videoFormat = video::PYROWAVE_VIDEO_FORMAT;
    return config;
  }
}  // namespace

// A capture restart frees the image that the encoder has not taken yet, while the encoder may be
// taking it. The capture thread must not wait for another image: it is the one that makes them.
TEST(CaptureRestart, DoesNotWaitForAnImageThatTheEncoderTookFirst) {
  video::img_event_t::element_type images;
  std::atomic_bool done {false};

  std::thread encoder([&] {
    while (!done) {
      images.pop(std::chrono::milliseconds(0));
    }
  });
  auto capture = std::async(std::launch::async, [&] {
    for (int restart = 0; restart < 200000; ++restart) {
      images.raise(std::make_shared<platf::img_t>());
      video::discard_waiting_image(images);
    }
  });

  // Reached only when the capture thread waits: the encoder takes images, but there are none.
  EXPECT_EQ(capture.wait_for(std::chrono::seconds(60)), std::future_status::ready);
  images.stop();
  capture.wait();
  done = true;
  encoder.join();
}

TEST(PyroWaveFrameBudget, SpreadsTheBitrateOverTheFrameRate) {
  // 300 Mbps at 60 fps: 5 Mbit, or 625000 bytes, per frame.
  EXPECT_EQ(video::pyrowave_frame_budget(pyrowave_config(1920, 1080, 60, 300000)), 625000u);
}

TEST(PyroWaveFrameBudget, AcceptsAFrameRateInThousandths) {
  EXPECT_EQ(
    video::pyrowave_frame_budget(pyrowave_config(1920, 1080, 60000, 300000)),
    video::pyrowave_frame_budget(pyrowave_config(1920, 1080, 60, 300000))
  );
}

TEST(PyroWaveFrameBudget, NeverExceedsAnUncompressedFrame) {
  // 2 Gbps at 30 fps would allow 8.3 MB, but a 1080p 4:2:0 frame is 3.1 MB.
  EXPECT_EQ(video::pyrowave_frame_budget(pyrowave_config(1920, 1080, 30, 2000000)), 1920u * 1080u * 3u / 2u);
}

TEST(PyroWaveFrameBudget, KeepsAFloorForTinyBitrates) {
  EXPECT_EQ(video::pyrowave_frame_budget(pyrowave_config(1920, 1080, 120, 500)), 16u * 1024u);
}

TEST(PyroWaveFrameBudget, SurvivesAMissingFrameRateOrBitrate) {
  EXPECT_EQ(video::pyrowave_frame_budget(pyrowave_config(1280, 720, 0, 0)), 16u * 1024u);
}

TEST(ForceSdr, AnAppSetToSdrIsNeverStreamedInHdr) {
  using enum video::colorspace_e;
  video::config_t config {};
  config.dynamicRange = 1;
  config.encoderCscMode = 1 << 1;
  EXPECT_EQ(video::colorspace_from_client_config(config, true).colorspace, bt2020);

  config.force_sdr = true;
  auto colorspace = video::colorspace_from_client_config(config, true);
  EXPECT_EQ(colorspace.colorspace, rec709);
  EXPECT_EQ(colorspace.bit_depth, 10u);
  EXPECT_TRUE(video::needs_sdr_tone_map(true, colorspace));
  EXPECT_FALSE(video::needs_sdr_tone_map(false, video::colorspace_from_client_config(config, false)));

  // The tone map makes BT.709, so a client's BT.2020 SDR is kept only without one.
  config.encoderCscMode = 2 << 1;
  EXPECT_EQ(video::colorspace_from_client_config(config, true).colorspace, rec709);
  EXPECT_EQ(video::colorspace_from_client_config(config, false).colorspace, bt2020sdr);
}

TEST(SdrToneMap, OnlyForAnSdrStreamOfAnHdrDisplay) {
  using enum video::colorspace_e;
  EXPECT_TRUE(video::needs_sdr_tone_map(true, {rec709, false, 8}));
  EXPECT_TRUE(video::needs_sdr_tone_map(true, {rec601, true, 8}));
  EXPECT_FALSE(video::needs_sdr_tone_map(true, {bt2020, false, 10}));
  EXPECT_FALSE(video::needs_sdr_tone_map(false, {rec709, false, 8}));
  EXPECT_FALSE(video::needs_sdr_tone_map(false, {rec709, false, 10}));
}

namespace {
  struct tone_map_device_t: platf::avcodec_encode_device_t {
    bool supported {true};
    std::vector<float> *peaks {};

    bool enable_sdr_tone_map(float source_peak_nits) override {
      peaks->push_back(source_peak_nits);
      return supported;
    }
  };

  struct hdr_display_t: platf::display_t {
    bool hdr {true};
    bool supported {true};
    std::string_view refusal;
    std::vector<float> peaks;

    platf::capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, bool *) override {
      return platf::capture_e::error;
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      return nullptr;
    }

    int dummy_img(platf::img_t *) override {
      return -1;
    }

    bool is_hdr() override {
      return hdr;
    }

    std::string_view hdr_stream_refusal() override {
      return refusal;
    }

    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      metadata = {};
      metadata.maxDisplayLuminance = 600;
      return hdr;
    }

    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e) override {
      auto device = std::make_unique<tone_map_device_t>();
      device->supported = supported;
      device->peaks = &peaks;
      return device;
    }
  };

  video::config_t stream_config(int dynamic_range) {
    video::config_t config {};
    config.encoderCscMode = 1 << 1;  // Rec. 709
    config.dynamicRange = dynamic_range;
    return config;
  }
}  // namespace

TEST(SdrToneMap, EachClientGetsWhatItAskedForFromOneHdrDisplay) {
  hdr_display_t display;
  ASSERT_TRUE(video::make_encode_device(display, video::software, stream_config(1)));
  EXPECT_TRUE(display.peaks.empty());
  const auto sdr = video::make_encode_device(display, video::software, stream_config(0));
  ASSERT_TRUE(sdr);
  EXPECT_FALSE(video::colorspace_is_hdr(sdr->colorspace));
  EXPECT_EQ(display.peaks, std::vector<float> {600});
}

TEST(SdrToneMap, SdrDisplaysAreLeftAlone) {
  hdr_display_t display;
  display.hdr = false;
  ASSERT_TRUE(video::make_encode_device(display, video::software, stream_config(0)));
  EXPECT_TRUE(display.peaks.empty());
}

// Refusing here would end the stream when HDR is turned on during it.
TEST(SdrToneMap, AnEncoderThatCannotConvertStillStreams) {
  hdr_display_t display;
  display.supported = false;
  EXPECT_TRUE(video::make_encode_device(display, video::software, stream_config(0)));
}

// An HDR client on Vulkan Video, when HDR is turned on in 8 bits during the stream.
TEST(SdrToneMap, AnHdrClientGetsSdrWhenItsEncoderCannotTakeTheHdrPicture) {
  hdr_display_t display;
  display.refusal = "8-bit picture";
  const auto device = video::make_encode_device(display, video::software, stream_config(1));
  ASSERT_TRUE(device);
  EXPECT_EQ(device->colorspace.colorspace, video::colorspace_e::rec709);
  EXPECT_EQ(device->colorspace.bit_depth, 10u);
  EXPECT_EQ(display.peaks, std::vector<float> {600});

  // Nothing to convert once HDR is off again.
  display.hdr = false;
  display.peaks.clear();
  ASSERT_TRUE(video::make_encode_device(display, video::software, stream_config(1)));
  EXPECT_TRUE(display.peaks.empty());
}

TEST(SdrToneMap, PeakIsTheBrighterValueOrAFallback) {
  EXPECT_EQ(video::sdr_tone_map_peak(600, 400), 600);
  EXPECT_EQ(video::sdr_tone_map_peak(600, 1500), 1500);
  EXPECT_EQ(video::sdr_tone_map_peak(0, 0), 1000);
  EXPECT_EQ(video::sdr_tone_map_peak(20000, 0), 1000);
}

/**
 * A client can request HDR before the virtual display is configured. The
 * readiness test must follow the display's actual color mode, not blindly
 * encode an HDR/PQ scanout with an SDR/H.264 configuration (#103).
 */
TEST(CaptureReadinessMode, SdrClientUsesSdrH264) {
  const auto mode = video::choose_capture_readiness_mode(false, false, true, true);
  ASSERT_TRUE(mode.has_value());
  EXPECT_EQ(mode->video_format, 0);
  EXPECT_EQ(mode->dynamic_range, 0);
}

TEST(CaptureReadinessMode, HdrClientAndHdrOutputUseHevcMain10) {
  const auto mode = video::choose_capture_readiness_mode(true, true, true, true);
  ASSERT_TRUE(mode.has_value());
  EXPECT_EQ(mode->video_format, 1);
  EXPECT_EQ(mode->dynamic_range, 1);
}

TEST(CaptureReadinessMode, HdrClientAndHdrOutputCanUseAv1Main10) {
  const auto mode = video::choose_capture_readiness_mode(true, true, false, true);
  ASSERT_TRUE(mode.has_value());
  EXPECT_EQ(mode->video_format, 2);
  EXPECT_EQ(mode->dynamic_range, 1);
}

TEST(CaptureReadinessMode, HdrRequestWithSdrOnlyOutputUsesSdrFallback) {
  const auto mode = video::choose_capture_readiness_mode(true, false, true, true);
  ASSERT_TRUE(mode.has_value());
  EXPECT_EQ(mode->video_format, 0);
  EXPECT_EQ(mode->dynamic_range, 0);
}

TEST(CaptureReadinessMode, SdrClientMustNotEncodeHdrOutputAsSdr) {
  EXPECT_FALSE(video::choose_capture_readiness_mode(false, true, true, true).has_value());
}

TEST(CaptureReadinessMode, HdrOutputRequiresAnHdrCodec) {
  EXPECT_FALSE(video::choose_capture_readiness_mode(true, true, false, false).has_value());
}

namespace {
  /// A display that allows one capture at a time, like private KWin, and
  /// delivers a scripted series of frames.
  struct scripted_display_t: platf::display_t {
    int starts {0};
    bool active {false};
    int frames {2};
    bool disconnect_after_frames {false};

    platf::capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &, bool *) override {
      if (active) {
        return platf::capture_e::error;  // A second screencast is refused.
      }
      active = true;
      ++starts;
      for (int i = 0; i < frames; ++i) {
        auto img = std::make_shared<platf::img_t>();
        img->frame_timestamp = std::chrono::steady_clock::time_point {} + std::chrono::milliseconds(i);
        if (!push(std::move(img), true)) {
          return platf::capture_e::ok;
        }
      }
      if (disconnect_after_frames) {
        return platf::capture_e::error;
      }
      for (;;) {
        if (!push(nullptr, false)) {
          return platf::capture_e::ok;
        }
      }
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      return std::make_shared<platf::img_t>();
    }

    int dummy_img(platf::img_t *) override {
      return 0;
    }
  };

  struct gpu_img_t: platf::img_t {
    platf::pixel_memory_e pixel_memory() const override {
      return platf::pixel_memory_e::gpu;
    }
  };

  struct cpu_img_t: platf::img_t {
    platf::pixel_memory_e pixel_memory() const override {
      return platf::pixel_memory_e::cpu;
    }
  };
}  // namespace

TEST(CapturedFrameCheck, ALateFirstFrameYieldsToTheNextFrameOfTheSameCapture) {
  scripted_display_t display;
  int checks = 0;
  const auto seen = video::detail::capture_checked_frame(display, std::chrono::steady_clock::now() + std::chrono::seconds(5), [&](platf::img_t &) {
    return ++checks == 1;  // The first frame is still being drawn.
  });
  EXPECT_TRUE(seen.checked);
  EXPECT_FALSE(seen.late);
  EXPECT_EQ(checks, 2);
  EXPECT_EQ(display.starts, 1);
}

TEST(CapturedFrameCheck, FramesThatStayLateEndAtTheDeadline) {
  scripted_display_t display;
  const auto seen = video::detail::capture_checked_frame(display, std::chrono::steady_clock::now() + std::chrono::milliseconds(50), [](platf::img_t &) {
    return true;
  });
  EXPECT_FALSE(seen.checked);
  EXPECT_TRUE(seen.late);
  EXPECT_TRUE(seen.timed_out);
  EXPECT_EQ(display.starts, 1);
}

TEST(CapturedFrameCheck, ADisconnectAfterALateFrameReportsTheCaptureError) {
  scripted_display_t display;
  display.frames = 1;
  display.disconnect_after_frames = true;
  const auto seen = video::detail::capture_checked_frame(display, std::chrono::steady_clock::now() + std::chrono::seconds(5), [](platf::img_t &) {
    return true;
  });
  EXPECT_FALSE(seen.checked);
  EXPECT_FALSE(seen.timed_out);
  EXPECT_EQ(seen.status, platf::capture_e::error);
}

TEST(CapturedFrameCheck, AFrameAfterTheDeadlineIsNotChecked) {
  scripted_display_t display;
  int checks = 0;
  const auto seen = video::detail::capture_checked_frame(display, std::chrono::steady_clock::now() - std::chrono::milliseconds(1), [&](platf::img_t &) {
    ++checks;
    return false;
  });
  EXPECT_FALSE(seen.checked);
  EXPECT_TRUE(seen.timed_out);
  EXPECT_EQ(checks, 0);
}

TEST(PixelTrace, FramesFromGpuMemoryStayGpuOnly) {
  video::pixel_trace_t trace;
  gpu_img_t gpu;
  trace.note(gpu);
  trace.note(gpu);
  EXPECT_EQ(trace.gpu_frames, 2u);
  EXPECT_TRUE(trace.gpu_only());
  EXPECT_EQ(trace.path(), "gpu");
}

TEST(PixelTrace, AFrameInCpuMemoryIsNotGpuOnly) {
  video::pixel_trace_t trace;
  gpu_img_t gpu;
  cpu_img_t cpu;
  trace.note(gpu);
  trace.note(cpu);
  EXPECT_EQ(trace.cpu_frames, 1u);
  EXPECT_FALSE(trace.gpu_only());
  EXPECT_EQ(trace.path(), "cpu");
}

TEST(PixelTrace, AFrameFromAnUnlabelledBackendIsNeverGpuOnly) {
  video::pixel_trace_t trace;
  gpu_img_t gpu;
  platf::img_t unlabelled;
  trace.note(gpu);
  trace.note(unlabelled);
  EXPECT_EQ(trace.unknown_frames, 1u);
  EXPECT_FALSE(trace.clean());
  EXPECT_FALSE(trace.gpu_only());
  EXPECT_EQ(trace.path(), "unknown");
}

TEST(PixelTrace, StandInPicturesAreNotCounted) {
  video::pixel_trace_t trace;
  cpu_img_t stand_in;
  stand_in.synthetic = true;
  trace.note(stand_in);
  EXPECT_EQ(trace.gpu_frames + trace.cpu_frames + trace.unknown_frames, 0u);
  EXPECT_TRUE(trace.clean());
  EXPECT_FALSE(trace.gpu_only()) << "no captured frame is no evidence";
}

TEST(PixelTrace, TheSoftwareEncoderIsNotGpuOnly) {
  video::pixel_trace_t trace;
  gpu_img_t gpu;
  trace.software_encode = true;
  trace.note(gpu);
  EXPECT_FALSE(trace.gpu_only());
  EXPECT_EQ(trace.path(), "cpu");
}
