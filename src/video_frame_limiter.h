/**
 * @file src/video_frame_limiter.h
 * @brief Keeps a stream at the frame rate the client asked for.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

namespace video {
  /**
   * @brief Chooses which captured pictures to encode when a display is faster than the stream.
   *
   * Each encoded picture uses up one frame period. A picture may come up to
   * three quarters of a period before its turn, so uneven game frames and small
   * clock differences cost nothing, while the average stays at the client's
   * rate. The capture time is only read here, never changed.
   *
   * A picture that comes even earlier is held. While the display keeps moving,
   * the next one replaces it, and a picture whose turn it is never waits. When
   * nothing follows, the held one is the last picture before the display went
   * still, and it is encoded a little late instead of being lost.
   *
   * @tparam Picture What was captured; released as soon as a newer one replaces it.
   */
  template<class Picture>
  class frame_limiter_t {
  public:
    using clock_t = std::chrono::steady_clock;

    struct frame_t {
      Picture picture;
      clock_t::time_point captured;
    };

    /// @param period Time between frames at the client's rate.
    explicit frame_limiter_t(clock_t::duration period):
        period {period},
        early {period * 3 / 4},
        // Longer than a period: at a display rate just above the stream's, the
        // next picture must win, or every one would be sent late from then on.
        // Not shortened by a high minimum frame rate, for the same reason: each
        // late picture would also move the next turn further ahead of the clock.
        hold {period * 5 / 4} {}

    /// Whether a picture is waiting for a newer one.
    [[nodiscard]] bool holding() const {
      return held.has_value();
    }

    /// How long to wait for a captured picture; @p idle when none is held.
    [[nodiscard]] clock_t::duration wait(clock_t::time_point now, clock_t::duration idle) const {
      return held ? std::clamp(held_until - now, clock_t::duration::zero(), idle) : idle;
    }

    /**
     * @brief Choose the picture to encode now.
     * @param arrived The picture just captured, if any. It replaces a held one.
     * @param at_once The client needs a frame now: take the newest picture, early or not.
     * @return Nothing when there is no picture or it is held for now.
     */
    [[nodiscard]] std::optional<frame_t> next(std::optional<frame_t> arrived, clock_t::time_point now, bool at_once = false) {
      if (arrived) {
        held = std::move(arrived);
        held_until = now + hold;
      }
      if (!held || (!at_once && now < held_until && held->captured < turn - early)) {
        return std::nullopt;
      }
      // After a pause, or a frame out of turn, count from this picture.
      turn = (at_once ? held->captured : std::max(turn, held->captured)) + period;
      return std::exchange(held, std::nullopt);
    }

  private:
    clock_t::duration period;
    clock_t::duration early;
    clock_t::duration hold;
    clock_t::time_point turn;  ///< When the next picture is due.
    std::optional<frame_t> held;
    clock_t::time_point held_until;
  };
}  // namespace video
