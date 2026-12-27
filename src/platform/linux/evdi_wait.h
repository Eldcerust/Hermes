/**
 * @file src/platform/linux/evdi_wait.h
 * @brief How the EVDI event pump waits between two passes.
 */
#pragma once

// standard includes
#include <chrono>
#include <ctime>
#include <thread>
#include <vector>

// platform includes
#include <poll.h>

namespace VDISPLAY {
  /**
   * Wait until one of the descriptors can be read, or until the deadline.
   *
   * A deadline that has already passed still means a 1 ms pause, so that other
   * threads can take the lock the pump has just released. A descriptor that only
   * reports an error (its device is gone) would end every wait at once, so it is
   * set to -1, which ppoll() skips.
   */
  inline void wait_for_evdi_event(std::vector<pollfd> &descriptors, std::chrono::steady_clock::time_point deadline) {
    constexpr std::chrono::milliseconds pause {1};
    for (;;) {
      const auto left = deadline - std::chrono::steady_clock::now();
      if (left <= left.zero()) {
        std::this_thread::sleep_for(pause);
        return;
      }
      const auto seconds = std::chrono::floor<std::chrono::seconds>(left);
      const timespec timeout {static_cast<time_t>(seconds.count()), static_cast<long>(std::chrono::nanoseconds {left - seconds}.count())};
      const int ready = ::ppoll(descriptors.data(), descriptors.size(), &timeout, nullptr);
      if (ready < 0) {
        std::this_thread::sleep_for(pause);
      }
      if (ready <= 0) {
        return;
      }
      for (auto &descriptor : descriptors) {
        if (descriptor.revents & POLLIN) {
          return;
        }
        if (descriptor.revents) {
          descriptor.fd = -1;
        }
      }
    }
  }
}  // namespace VDISPLAY
