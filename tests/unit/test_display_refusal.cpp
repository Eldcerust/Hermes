/**
 * @file tests/unit/test_display_refusal.cpp
 * @brief Telling a display that can't be streamed from one that isn't ready.
 */
#include "../tests_common.h"

#include <atomic>
#include <chrono>
#include <src/display_refusal.h>
#include <thread>

using namespace std::literals;
using platf::display_refusal_t;

TEST(DisplayRefusal, ADisplayThatIsNotReadyIsRetriedQuicklyWithoutAReport) {
  display_refusal_t refusal;
  for (int attempt = 0; attempt < 1000; ++attempt) {
    refusal.begin_attempt();
    EXPECT_FALSE(refusal.refused());
    EXPECT_FALSE(refusal.lasting());
    EXPECT_FALSE(refusal.report());
    EXPECT_EQ(refusal.delay(), display_refusal_t::NOT_READY_DELAY);
  }
}

TEST(DisplayRefusal, OneRefusalCanBeADisplayInMidChange) {
  display_refusal_t refusal;
  refusal.begin_attempt();
  refusal.refuse("wide colours");
  EXPECT_TRUE(refusal.refused());
  EXPECT_FALSE(refusal.lasting());
  EXPECT_FALSE(refusal.report());
  EXPECT_EQ(refusal.delay(), display_refusal_t::NOT_READY_DELAY);
}

TEST(DisplayRefusal, ALastingRefusalIsReportedOnceAndRetriedSlowly) {
  display_refusal_t refusal;
  int reports = 0;
  for (int attempt = 0; attempt < 100; ++attempt) {
    refusal.begin_attempt();
    refusal.refuse("wide colours");
    reports += refusal.report();
  }
  EXPECT_EQ(reports, 1);
  EXPECT_TRUE(refusal.lasting());
  EXPECT_EQ(refusal.reason(), "wide colours");
  EXPECT_EQ(refusal.delay(), display_refusal_t::REFUSED_DELAY);
}

TEST(DisplayRefusal, ANewReasonIsReportedAgain) {
  display_refusal_t refusal;
  int reports = 0;
  for (const auto *reason : {"wide colours", "wide colours", "format", "format", "format"}) {
    refusal.begin_attempt();
    refusal.refuse(reason);
    reports += refusal.report();
  }
  EXPECT_EQ(reports, 2);
  EXPECT_EQ(refusal.reason(), "format");
}

// The desktop can restart while its display is refused.
TEST(DisplayRefusal, ADisplayThatStopsBeingReadyIsRetriedQuicklyAgain) {
  display_refusal_t refusal;
  for (int attempt = 0; attempt < 2; ++attempt) {
    refusal.begin_attempt();
    refusal.refuse("wide colours");
  }
  refusal.begin_attempt();
  EXPECT_FALSE(refusal.refused());
  EXPECT_FALSE(refusal.report());
  EXPECT_EQ(refusal.delay(), display_refusal_t::NOT_READY_DELAY);

  // Back with the same colours: already reported.
  refusal.begin_attempt();
  refusal.refuse("wide colours");
  EXPECT_FALSE(refusal.report());
  EXPECT_EQ(refusal.delay(), display_refusal_t::REFUSED_DELAY);
}

TEST(DisplayRefusal, ThePauseBetweenAttemptsEndsWithTheStream) {
  std::atomic<bool> running = true;
  std::jthread closing {[&]() {
    std::this_thread::sleep_for(50ms);
    running = false;
  }};
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(platf::pause_between_attempts(60s, [&]() {
    return running.load();
  }));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 30s);
}

TEST(DisplayRefusal, ThePauseBetweenAttemptsIsKeptWhileTheStreamRuns) {
  for (const auto &keep_trying : {std::function<bool()> {}, std::function<bool()> {[]() {
                                    return true;
                                  }}}) {
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(platf::pause_between_attempts(60ms, keep_trying));
    EXPECT_GE(std::chrono::steady_clock::now() - start, 60ms);
  }
}
