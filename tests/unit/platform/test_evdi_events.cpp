/**
 * @file tests/unit/platform/test_evdi_events.cpp
 * @brief Test the EVDI event pump on eventfds in place of EVDI devices.
 */
#include "../../tests_common.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <src/platform/linux/evdi_wait.h>
#include <src/platform/linux/virtual_display.h>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::literals;

namespace VDISPLAY {
  void set_evdi_displays_for_test(const std::vector<int> &fds, std::function<bool(std::string_view, int)> on_call);
  void stop_evdi_events_for_test();
}  // namespace VDISPLAY

namespace {
  using steady = std::chrono::steady_clock;

  /** A descriptor whose device is gone: poll() reports POLLHUP and never POLLIN. */
  int gone_descriptor() {
    int fds[2];
    EXPECT_EQ(::pipe(fds), 0);
    ::close(fds[1]);
    return fds[0];
  }

  class EvdiEvents: public ::testing::Test {
  protected:
    void TearDown() override {
      VDISPLAY::stop_evdi_events_for_test();
      for (const int fd : opened) {
        ::close(fd);
      }
    }

    int event(unsigned int count = 0, int flags = 0) {
      return opened.emplace_back(::eventfd(count, EFD_CLOEXEC | EFD_NONBLOCK | flags));
    }

    void run(const std::vector<int> &fds) {
      VDISPLAY::set_evdi_displays_for_test(fds, [this](std::string_view call, int) {
        if (call == "get_event_ready") {
          ++checks;
        } else if (call == "handle_events") {
          return update_ready.load();
        } else if (call == "request_update") {
          ++requests;
          return frame_waiting.load();
        } else {
          std::this_thread::sleep_for(grab_time);
        }
        return false;
      });
    }

    /** How many frames the display on this descriptor has delivered. */
    static uint64_t frames(int fd) {
      return VDISPLAY::getEvdiBuffer("evdi-test-" + std::to_string(fd))->frame_number();
    }

    static bool eventually(const std::function<bool()> &condition) {
      for (const auto end = steady::now() + 5s; steady::now() < end; std::this_thread::sleep_for(1ms)) {
        if (condition()) {
          return true;
        }
      }
      return false;
    }

    std::vector<int> opened;
    std::chrono::milliseconds grab_time {0};
    std::atomic<int> checks {0};
    std::atomic<int> requests {0};
    /** Whether an event means a new frame, and not a power or mode change. */
    std::atomic<bool> update_ready {true};
    /** The answer to a request: a frame can be grabbed without an event. */
    std::atomic<bool> frame_waiting {false};
  };
}  // namespace

TEST(EvdiWait, AnEventEndsTheWait) {
  const int fd = ::eventfd(0, EFD_CLOEXEC);
  std::vector<pollfd> descriptors {{fd, POLLIN, 0}};
  const auto started = steady::now();
  std::jthread signal {[fd] {
    std::this_thread::sleep_for(20ms);
    ::eventfd_write(fd, 1);
  }};
  VDISPLAY::wait_for_evdi_event(descriptors, started + 5s);
  EXPECT_GE(steady::now() - started, 20ms);
  EXPECT_LT(steady::now() - started, 4s);
  signal.join();
  ::close(fd);
}

TEST(EvdiWait, WithoutAnEventItLastsUntilTheDeadline) {
  const int fd = ::eventfd(0, EFD_CLOEXEC);
  for (std::vector<pollfd> descriptors : {std::vector<pollfd> {}, std::vector<pollfd> {{fd, POLLIN, 0}}, std::vector<pollfd> {{-1, POLLIN, 0}}}) {
    const auto deadline = steady::now() + 10ms;
    VDISPLAY::wait_for_evdi_event(descriptors, deadline);
    EXPECT_GE(steady::now(), deadline);
  }
  ::close(fd);
}

TEST(EvdiWait, ADeadlineInThePastStillLeavesAPause) {
  const int fd = ::eventfd(1, EFD_CLOEXEC);
  std::vector<pollfd> descriptors {{fd, POLLIN, 0}};
  const auto started = steady::now();
  VDISPLAY::wait_for_evdi_event(descriptors, started - 1ms);
  EXPECT_GE(steady::now() - started, 1ms);
  ::close(fd);
}

TEST(EvdiWait, ADeadDescriptorNeitherEndsTheWaitNorHidesOthers) {
  const int gone = gone_descriptor();
  const int closed = ::dup(gone);
  ::close(closed);
  std::vector<pollfd> descriptors {{gone, POLLIN, 0}, {closed, POLLIN, 0}};
  const auto deadline = steady::now() + 10ms;
  VDISPLAY::wait_for_evdi_event(descriptors, deadline);
  EXPECT_GE(steady::now(), deadline);

  const int fd = ::eventfd(1, EFD_CLOEXEC);
  descriptors = {{gone, POLLIN, 0}, {fd, POLLIN, 0}};
  const auto started = steady::now();
  VDISPLAY::wait_for_evdi_event(descriptors, started + 5s);
  EXPECT_LT(steady::now() - started, 4s);
  ::close(fd);
  ::close(gone);
}

TEST_F(EvdiEvents, AQuietDisplayIsNotCheckedEveryMillisecond) {
  const int fd = event();
  const auto started = steady::now();
  run({fd});
  std::this_thread::sleep_for(300ms);
  const int checked = checks;
  EXPECT_LE(checked, 2 * ((steady::now() - started) / 5ms));
  ::eventfd_write(fd, 1);
  EXPECT_TRUE(eventually([&] {
    return frames(fd) == 1;
  }));
}

TEST_F(EvdiEvents, ALostDeviceDoesNotSpinOrStopTheOthers) {
  const int gone = opened.emplace_back(gone_descriptor());
  const int fd = event();
  const auto started = steady::now();
  run({gone, fd});
  std::this_thread::sleep_for(300ms);
  const int checked = checks;
  EXPECT_LE(checked, 4 * ((steady::now() - started) / 5ms));
  ::eventfd_write(fd, 1);
  EXPECT_TRUE(eventually([&] {
    return frames(fd) == 1;
  }));
}

TEST_F(EvdiEvents, AReusedDescriptorNumberBelongsToTheNewDisplay) {
  const int fd = event();
  run({fd});
  ASSERT_TRUE(eventually([&] {
    return checks > 0;
  }));
  // The pump is most likely waiting on this number while it is replaced.
  run({});
  const int replacement = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  ASSERT_EQ(::dup3(replacement, fd, O_CLOEXEC), fd);
  ::close(replacement);
  run({fd});
  EXPECT_EQ(frames(fd), 0);
  ::eventfd_write(fd, 1);
  EXPECT_TRUE(eventually([&] {
    return frames(fd) == 1;
  }));
}

TEST_F(EvdiEvents, ABusyDisplayKeepsItsGrabLimitAndLeavesRoomForOthers) {
  // One readable event for every read, so this display always has a frame.
  const int busy = event(1000000, EFD_SEMAPHORE);
  const int fd = event();
  const auto started = steady::now();
  run({busy, fd});
  std::this_thread::sleep_for(200ms);
  const auto grabbed = frames(busy);
  const int checked = checks;
  const auto limit = (steady::now() - started) / 4167us + 1;
  EXPECT_GT(grabbed, 0);
  EXPECT_LE(grabbed, limit);
  EXPECT_LE(checked, 4 * limit);
  ::eventfd_write(fd, 1);
  EXPECT_TRUE(eventually([&] {
    return frames(fd) == 1;
  }));
}

TEST_F(EvdiEvents, SlowGrabsDoNotLockOutOtherThreads) {
  grab_time = 6ms;
  const int busy = event(1000000, EFD_SEMAPHORE);
  run({busy});
  ASSERT_TRUE(eventually([&] {
    return frames(busy) > 0;
  }));
  const auto started = steady::now();
  for (int i = 0; i < 20; ++i) {
    frames(busy);
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_LT(steady::now() - started, 1s);
}

TEST_F(EvdiEvents, ALostAnswerIsRequestedAgainAfterASecond) {
  run({event()});
  ASSERT_TRUE(eventually([&] {
    return requests == 1;
  }));
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(requests, 1);
  EXPECT_TRUE(eventually([&] {
    return requests == 2;
  }));
}

TEST_F(EvdiEvents, APowerEventIsNoFrameAndDoesNotDelayTheNextOne) {
  const int fd = event();
  run({fd});
  ASSERT_TRUE(eventually([&] {
    return requests == 1;
  }));
  // After a grab, the limit would hold back the next frame for 4.2 ms.
  auto fastest = steady::duration::max();
  for (int round = 0; round < 30; ++round) {
    const int asked = requests;
    update_ready = false;
    const auto started = steady::now();
    ::eventfd_write(fd, 1);
    // A reconnect drops the pending request, so the pump has to ask again.
    ASSERT_TRUE(eventually([&] {
      return requests > asked;
    }));
    ASSERT_EQ(frames(fd), round);
    update_ready = true;
    ::eventfd_write(fd, 1);
    ASSERT_TRUE(eventually([&] {
      return frames(fd) == round + 1;
    }));
    fastest = std::min(fastest, steady::now() - started);
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_LT(fastest, 4ms);
}

TEST_F(EvdiEvents, AFrameThatIsAlreadyWaitingIsGrabbedAfterAPowerEvent) {
  const int fd = event();
  run({fd});
  ASSERT_TRUE(eventually([&] {
    return requests == 1;
  }));
  update_ready = false;
  frame_waiting = true;
  ::eventfd_write(fd, 1);
  EXPECT_TRUE(eventually([&] {
    return frames(fd) > 0;
  }));
}

TEST_F(EvdiEvents, FailedGrabsKeepTheLimit) {
  // A failed grab still completes the page flip, so the next frame can be
  // waiting at once, again and again.
  frame_waiting = true;
  const int fd = event();
  const auto started = steady::now();
  run({fd});
  std::this_thread::sleep_for(200ms);
  const auto grabbed = frames(fd);
  const int requested = requests;
  const auto limit = (steady::now() - started) / 4167us + 1;
  EXPECT_GT(grabbed, 0);
  EXPECT_LE(grabbed, limit);
  EXPECT_LE(requested, 2 * limit);
}

TEST(EvdiBuffer, AFrameIsNotCountedWhileAWaiterHoldsTheMutex) {
  VDISPLAY::EvdiBuffer buffer {1, 1};
  // Stands for a waiter between its check and its sleep, when it has the mutex.
  buffer.begin_write();
  auto marked = std::async(std::launch::async, [&] {
    buffer.mark_updated();
  });
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(buffer.frame_number(), 0);
  buffer.end_write();
  marked.get();
  EXPECT_EQ(buffer.wait_for_update(0, 0ms), 1);
}
