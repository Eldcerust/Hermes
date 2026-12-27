/**
 * @file src/display_refusal.h
 * @brief A display that is there, but can't be streamed the way it is set up.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <utility>

namespace platf {
  /**
   * @brief Tells a refused display from one that isn't ready yet.
   *
   * While capture restarts during a stream, opening the display can fail
   * because it isn't ready: the desktop is changing mode, restarting or asleep.
   * That passes by itself. A refusal, such as colours Hermes can't convert,
   * lasts until someone changes the display's settings, so it is worth saying
   * once, and not worth filling the log with. Both are retried for as long as
   * the stream lasts.
   */
  class display_refusal_t {
  public:
    /// Pause after a display that isn't ready.
    static constexpr std::chrono::milliseconds NOT_READY_DELAY {200};
    /// Pause after a lasting refusal.
    static constexpr std::chrono::milliseconds REFUSED_DELAY {1000};

    /// Call before each attempt to open the display.
    void begin_attempt() {
      refused_now = false;
    }

    /// The display is on and shows a picture, but can't be captured as it is.
    void refuse(std::string why) {
      if (why != last_reason) {
        last_reason = std::move(why);
        times = 0;
      }
      refused_now = true;
      ++times;
    }

    /// The last attempt was refused.
    [[nodiscard]] bool refused() const {
      return refused_now;
    }

    /// Refused twice for the same reason. Once can be a display in mid-change.
    [[nodiscard]] bool lasting() const {
      return times >= 2;
    }

    /// Whether to report the refusal after this attempt: once per reason.
    [[nodiscard]] bool report() const {
      return refused_now && times == 2;
    }

    [[nodiscard]] const std::string &reason() const {
      return last_reason;
    }

    /// How long to wait before the next attempt.
    [[nodiscard]] std::chrono::milliseconds delay() const {
      return refused_now && lasting() ? REFUSED_DELAY : NOT_READY_DELAY;
    }

  private:
    std::string last_reason;
    int times = 0;
    bool refused_now = false;
  };

  /**
   * @brief Pause between two attempts to open a display, unless the stream ends.
   * @param pause How long to wait.
   * @param keep_trying Returns false once nobody needs the display any more. May be empty.
   * @return False when @p keep_trying ended the pause.
   */
  inline bool pause_between_attempts(std::chrono::milliseconds pause, const std::function<bool()> &keep_trying) {
    constexpr std::chrono::steady_clock::duration step = std::chrono::milliseconds {20};
    const auto end = std::chrono::steady_clock::now() + pause;
    for (;;) {
      if (keep_trying && !keep_trying()) {
        return false;
      }
      const auto left = end - std::chrono::steady_clock::now();
      if (left <= left.zero()) {
        return true;
      }
      std::this_thread::sleep_for(std::min(step, left));
    }
  }
}  // namespace platf
