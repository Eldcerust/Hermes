/**
 * @file tests/unit/test_video_encoder_retry.cpp
 * @brief When a session gives up on an encoder that keeps failing.
 */
#include "../tests_common.h"

#include <src/video_encoder_retry.h>

using namespace std::chrono_literals;

namespace {
  using video::encoder_retry_t;

  /// Failures that are followed by another try, before the session ends.
  int retries(encoder_retry_t &retry, std::chrono::steady_clock::duration encoded_for) {
    int count = 0;
    while (count < 1000 && retry.failed(encoded_for)) {
      ++count;
    }
    return count;
  }
}  // namespace

TEST(VideoEncoderRetry, GivesUpOnAnEncoderThatNeverStarts) {
  encoder_retry_t retry;
  EXPECT_EQ(retries(retry, 0ns), encoder_retry_t::MAX_FAILURES - 1);
}

TEST(VideoEncoderRetry, GivesUpOnAnEncoderThatFailsAfterAFewFrames) {
  encoder_retry_t retry;
  EXPECT_EQ(retries(retry, 80ms), encoder_retry_t::MAX_FAILURES - 1);
}

TEST(VideoEncoderRetry, KeepsGoingWhenTheEncoderWorkedInBetween) {
  encoder_retry_t retry;
  for (int i = 0; i < 10 * encoder_retry_t::MAX_FAILURES; ++i) {
    ASSERT_TRUE(retry.failed(encoder_retry_t::WORKING_RUN));
  }
  // The last of them is the first of the new count.
  EXPECT_EQ(retries(retry, 0ns), encoder_retry_t::MAX_FAILURES - 2);
}

namespace {
  using video::encoder_run_t;
  using enum encoder_run_t::picture_e;

  constexpr encoder_run_t::clock_t::time_point START {1h};
}  // namespace

TEST(VideoEncoderRun, WorksFromTheFirstToTheLastGoodPicture) {
  encoder_run_t run;
  EXPECT_EQ(run.worked_for(), 0ns);
  run.encoded(captured, START);
  EXPECT_EQ(run.worked_for(), 0ns);
  run.encoded(captured, START + 16ms);
  EXPECT_EQ(run.worked_for(), 16ms);
  // A still desktop repeats its picture.
  run.encoded(repeated, START + 2s);
  EXPECT_EQ(run.worked_for(), 2s);
}

TEST(VideoEncoderRun, TheBlankStartPictureIsNotWork) {
  encoder_run_t run;
  run.encoded(repeated, START);
  run.encoded(repeated, START + 5s);
  EXPECT_EQ(run.worked_for(), 0ns);
}

TEST(VideoEncoderRun, WaitingForPicturesThatNeverFinishIsNotWork) {
  encoder_run_t run;
  run.encoded(captured, START);
  run.encoded(late, START + 500ms);
  run.encoded(late, START + 1000ms);
  run.encoded(late, START + 1500ms);
  EXPECT_EQ(run.worked_for(), 0ns);
}

TEST(VideoEncoderRun, RepeatsWhileWaitingForALatePictureAreNotWork) {
  encoder_run_t run;
  run.encoded(captured, START);
  run.encoded(late, START + 500ms);
  run.encoded(repeated, START + 600ms);
  run.encoded(late, START + 1500ms);
  run.encoded(repeated, START + 1600ms);
  EXPECT_EQ(run.worked_for(), 0ns);
  // The wait is over once a picture arrives.
  run.encoded(captured, START + 1700ms);
  run.encoded(repeated, START + 1800ms);
  EXPECT_EQ(run.worked_for(), 1800ms);
}
