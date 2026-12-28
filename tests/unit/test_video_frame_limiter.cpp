/**
 * @file tests/unit/test_video_frame_limiter.cpp
 * @brief Which captured pictures a stream sends, how late, and with what time.
 */
#include "../tests_common.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <random>
#include <src/video_frame_limiter.h>
#include <vector>

using namespace std::literals;

namespace {
  using limiter_t = video::frame_limiter_t<std::size_t>;
  using time_point = limiter_t::clock_t::time_point;
  using duration = limiter_t::clock_t::duration;

  constexpr time_point start {1h};
  constexpr duration idle = 100ms;
  /// From the capture of a picture until the encoder can have it.
  constexpr duration latency = 3ms;

  constexpr duration period(double fps) {
    return std::chrono::duration_cast<duration>(std::chrono::duration<double>(1.0 / fps));
  }

  /// Capture times of @p count pictures at @p fps, each up to @p jitter early or late.
  std::vector<time_point> captures(double fps, std::size_t count, duration jitter = 0ns) {
    std::mt19937 random {1};
    std::vector<time_point> out;
    for (std::size_t i = 0; i < count; ++i) {
      auto at = start + period(fps / static_cast<double>(i + 1));
      if (jitter > 0ns) {
        // Not a standard distribution, whose values differ between libraries.
        at += duration {static_cast<duration::rep>(random() % static_cast<std::uint32_t>(2 * jitter.count()))} - jitter;
      }
      out.push_back(at);
    }
    std::ranges::sort(out);
    return out;
  }

  struct sent_t {
    std::size_t picture;
    time_point at;
    time_point stamp;
  };

  struct result_t {
    std::size_t sent {};
    std::size_t lost {};
    std::size_t delayed {};
    duration longest_delay {};
    duration worst_stamp {};
    bool last_sent {};
  };

  /// The encode loop's use of the limiter: pictures arrive one @ref latency after their capture.
  /// @param longest_wait What the minimum frame rate allows between frames.
  std::vector<sent_t> run(const std::vector<time_point> &pictures, duration frame, duration longest_wait = idle) {
    limiter_t limiter {frame};
    std::vector<sent_t> out;
    auto now = start;
    for (std::size_t i = 0; i < pictures.size() || limiter.holding();) {
      const auto timeout = now + limiter.wait(now, longest_wait);
      std::optional<limiter_t::frame_t> arrived;
      if (i < pictures.size() && (!limiter.holding() || pictures[i] + latency <= timeout)) {
        now = std::max(now, pictures[i] + latency);
        arrived = limiter_t::frame_t {i, pictures[i]};
        ++i;
      } else {
        now = timeout;
      }
      if (const auto frame_out = limiter.next(arrived, now)) {
        out.push_back({frame_out->picture, now, frame_out->captured});
      }
    }
    return out;
  }

  /// What the encode loop did before: a fixed grid that dropped early pictures and moved the times of others.
  std::vector<sent_t> run_grid(const std::vector<time_point> &pictures, duration frame) {
    std::vector<sent_t> out;
    time_point grid;
    for (std::size_t i = 0; i < pictures.size(); ++i) {
      const auto diff = pictures[i] - grid;
      if (diff < -frame / 4) {
        continue;
      }
      const auto stamp = diff < frame / 4 ? grid : pictures[i];
      out.push_back({i, pictures[i] + latency, stamp});
      grid = stamp + frame;
    }
    return out;
  }

  result_t measure(const std::vector<time_point> &pictures, const std::vector<sent_t> &sent) {
    result_t result;
    result.sent = sent.size();
    result.lost = pictures.size() - sent.size();
    for (const auto &frame : sent) {
      const auto delay = frame.at - pictures[frame.picture] - latency;
      result.delayed += delay > 0ns;
      result.longest_delay = std::max(result.longest_delay, delay);
      result.worst_stamp = std::max(result.worst_stamp, std::chrono::abs(frame.stamp - pictures[frame.picture]));
    }
    result.last_sent = !sent.empty() && sent.back().picture + 1 == pictures.size();
    return result;
  }

  /// True capture times in order, and never more than the client's rate plus a short burst.
  void expect_sound(const std::vector<time_point> &pictures, const std::vector<sent_t> &sent, duration frame) {
    ASSERT_FALSE(sent.empty());
    for (std::size_t i = 0; i < sent.size(); ++i) {
      EXPECT_EQ(sent[i].stamp, pictures[sent[i].picture]);
      if (i > 0) {
        EXPECT_GT(sent[i].picture, sent[i - 1].picture);
      }
    }
    // The furthest any stretch of the stream gets ahead of the client's rate.
    duration ahead {};
    duration lowest {};
    for (std::size_t i = 0; i < sent.size(); ++i) {
      const auto drift = static_cast<duration::rep>(i) * frame - (sent[i].at - sent[0].at);
      lowest = std::min(lowest, drift);
      ahead = std::max(ahead, drift - lowest);
    }
    EXPECT_LE(ahead, 2 * frame);
    EXPECT_TRUE(measure(pictures, sent).last_sent);
    EXPECT_LE(measure(pictures, sent).longest_delay, frame * 5 / 4);
  }
}  // namespace

TEST(VideoFrameLimiter, SendsEveryPictureUpToTheStreamRate) {
  struct {
    double display, stream;
    duration jitter;
  } const cases[] {
    {60, 60, 0ns},
    {120, 120, 0ns},
    {59.94, 60, 100us},
    {120, 120, 1ms},
    {83, 120, 1ms},
    {45, 120, 2ms},
  };

  for (const auto &test : cases) {
    SCOPED_TRACE(std::to_string(test.display) + " on " + std::to_string(test.stream));
    const auto pictures = captures(test.display, 5000, test.jitter);
    const auto sent = run(pictures, period(test.stream));
    expect_sound(pictures, sent, period(test.stream));
    EXPECT_EQ(sent.size(), pictures.size());
    EXPECT_EQ(measure(pictures, sent).delayed, 0);
  }
}

TEST(VideoFrameLimiter, KeepsTheAverageAndAddsNoDelayWhenTheDisplayIsFaster) {
  for (const double display : {120.05, 144.0, 165.0, 240.0, 360.0}) {
    SCOPED_TRACE(display);
    const auto pictures = captures(display, static_cast<std::size_t>(display * 60), 200us);
    const auto sent = run(pictures, period(120));
    expect_sound(pictures, sent, period(120));
    EXPECT_GE(sent.size(), 7200 * 99 / 100);
    // Only the last picture may have to wait.
    EXPECT_LE(measure(pictures, sent).delayed, 1);
  }
}

TEST(VideoFrameLimiter, SendsALastEarlyPictureBeforeTheDisplayGoesStill) {
  // A menu that opens in two redraws, then nothing more.
  const std::vector pictures {start, start + 8ms, start + 9ms};
  const auto sent = run(pictures, period(120));
  expect_sound(pictures, sent, period(120));
  ASSERT_EQ(sent.size(), 3);
  EXPECT_EQ(sent[2].at, pictures[2] + latency + period(120) * 5 / 4);
}

TEST(VideoFrameLimiter, SendsTheNewestPictureOfABurstAfterAStall) {
  auto pictures = captures(120, 20);
  const auto resumed = pictures.back() + 200ms;
  for (const auto after : {0ms, 1ms, 2ms, 3ms}) {
    pictures.push_back(resumed + after);
  }
  const auto sent = run(pictures, period(120));
  expect_sound(pictures, sent, period(120));
  ASSERT_EQ(sent.size(), 22);
  EXPECT_EQ(sent[20].at, resumed + latency);  // the first one at once
  EXPECT_EQ(sent[21].picture, 23);  // then the newest
}

TEST(VideoFrameLimiter, SendsAHeldPictureAtOnceForAKeyFrame) {
  limiter_t limiter {period(60)};
  EXPECT_TRUE(limiter.next(limiter_t::frame_t {0, start}, start));
  EXPECT_FALSE(limiter.next(limiter_t::frame_t {1, start + 1ms}, start + 1ms));
  ASSERT_TRUE(limiter.holding());
  const auto frame = limiter.next(std::nullopt, start + 2ms, true);
  ASSERT_TRUE(frame);
  EXPECT_EQ(frame->picture, 1);
  EXPECT_FALSE(limiter.holding());
  // The rate counts from the key frame's picture.
  EXPECT_FALSE(limiter.next(limiter_t::frame_t {2, start + 3ms}, start + 3ms));
  EXPECT_TRUE(limiter.next(limiter_t::frame_t {3, start + 15ms}, start + 15ms));
}

TEST(VideoFrameLimiter, RepeatsWaitTheIdleTimeAndDoNotDelayTheNextPicture) {
  limiter_t limiter {period(60)};
  EXPECT_EQ(limiter.wait(start, idle), idle);
  EXPECT_TRUE(limiter.next(limiter_t::frame_t {0, start}, start));
  // Nothing new: the encode loop repeats the previous picture.
  EXPECT_FALSE(limiter.next(std::nullopt, start + idle));
  EXPECT_FALSE(limiter.holding());
  EXPECT_TRUE(limiter.next(limiter_t::frame_t {1, start + idle + 1ms}, start + idle + 1ms));
}

TEST(VideoFrameLimiter, AMinimumFrameRateAboveTheStreamsSendsNothingLateOrTooOften) {
  for (const double display : {60.05, 75.0, 120.0, 144.0, 240.0}) {
    for (const double minimum : {30.0, 60.0, 120.0, 240.0, 1000.0}) {
      SCOPED_TRACE(std::to_string(display) + " on 60, at least " + std::to_string(minimum));
      const auto pictures = captures(display, static_cast<std::size_t>(display * 60), 200us);
      const auto sent = run(pictures, period(60), period(minimum));
      expect_sound(pictures, sent, period(60));
      EXPECT_GE(sent.size(), 3600 * 99 / 100);
      // Only the last picture may have to wait.
      EXPECT_LE(measure(pictures, sent).delayed, 1);
    }
  }
}

TEST(VideoFrameLimiter, ReleasesAReplacedPicture) {
  // Held pictures are capture buffers, which the display needs back.
  video::frame_limiter_t<std::shared_ptr<int>> limiter {period(60)};
  EXPECT_TRUE(limiter.next({{std::make_shared<int>(0), start}}, start));
  auto held = std::make_shared<int>(1);
  EXPECT_FALSE(limiter.next({{held, start + 1ms}}, start + 1ms));
  EXPECT_EQ(held.use_count(), 2);
  EXPECT_FALSE(limiter.next({{std::make_shared<int>(2), start + 2ms}}, start + 2ms));
  EXPECT_EQ(held.use_count(), 1);
}

TEST(VideoFrameLimiter, LosesNoMoreThanTheFixedGridDid) {
  struct {
    double display, stream;
    duration jitter;
  } const cases[] {
    {60, 60, 100us},
    {60, 59.94, 100us},
    {59.94, 60, 100us},
    {120, 120, 500us},
    {120, 120, 3ms},
    {120.05, 120, 100us},
    {130, 120, 3ms},
    {144, 120, 500us},
    {165, 120, 500us},
    {240, 120, 500us},
    {83, 120, 1ms},
    {45, 120, 2ms},
  };

  const auto ms = [](duration value) {
    return std::chrono::duration<double, std::milli>(value).count();
  };
  for (const auto &test : cases) {
    const auto pictures = captures(test.display, static_cast<std::size_t>(test.display * 60), test.jitter);
    const auto sent = run(pictures, period(test.stream));
    const auto now = measure(pictures, sent);
    const auto before = measure(pictures, run_grid(pictures, period(test.stream)));

    std::array<char, 256> line {};
    std::snprintf(line.data(), line.size(), "%6.2f on %6.2f, +-%.1f ms: sent %5zu -> %5zu, lost %5zu -> %5zu, delayed 0 -> %zu (at most %.1f ms), stamps off by up to %.2f -> %.2f ms", test.display, test.stream, ms(test.jitter), before.sent, now.sent, before.lost, now.lost, now.delayed, ms(now.longest_delay), ms(before.worst_stamp), ms(now.worst_stamp));
    SCOPED_TRACE(line.data());
    std::puts(line.data());

    expect_sound(pictures, sent, period(test.stream));
    EXPECT_GE(now.sent, before.sent);
  }
}
