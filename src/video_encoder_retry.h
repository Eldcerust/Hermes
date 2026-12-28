/**
 * @file src/video_encoder_retry.h
 * @brief When to stop restarting an encoder that keeps failing.
 */
#pragma once

// standard includes
#include <chrono>
#include <optional>

namespace video {
  /**
   * @brief How long one encoder run delivered captured pictures.
   *
   * Runs from the first captured picture to the last good one. The blank
   * picture a run starts with doesn't count, nor does time spent waiting for a
   * picture or for the call that failed in the end.
   */
  class encoder_run_t {
  public:
    using clock_t = std::chrono::steady_clock;

    /// What an encoded picture was made from.
    enum class picture_e {
      captured,  ///< A new picture from the display.
      repeated,  ///< The previous picture: nothing changed on the display.
      late,  ///< The previous picture: the new one wasn't ready in time.
    };

    /// Record a picture that was encoded.
    void encoded(picture_e picture, clock_t::time_point now = clock_t::now()) {
      if (picture == picture_e::captured && !first) {
        first = now;
      }
      // Once a picture is late, repeats only fill the wait for it.
      if (picture != picture_e::repeated) {
        waiting = picture == picture_e::late;
      }
      if (first && !waiting) {
        last = now;
      }
    }

    [[nodiscard]] clock_t::duration worked_for() const {
      return first ? last - *first : clock_t::duration::zero();
    }

  private:
    std::optional<clock_t::time_point> first;
    clock_t::time_point last;
    bool waiting = false;
  };

  /**
   * @brief Counts the encoder failures of one display.
   *
   * A single failure can be the display changing under the encoder, so the
   * session tries again. An encoder that fails every time would otherwise be
   * restarted forever while the client waits for a picture that never comes.
   */
  class encoder_retry_t {
  public:
    /// Pause before the next attempt.
    static constexpr std::chrono::milliseconds DELAY {100};
    /// Failures in a row before the session ends: about two seconds of pauses.
    static constexpr int MAX_FAILURES = 20;
    /// A run that worked at least this long starts a new count.
    static constexpr std::chrono::seconds WORKING_RUN {1};

    /**
     * @brief Record a failed run.
     * @param worked_for How long it delivered pictures (encoder_run_t); zero
     *                   when it could not start.
     * @return Whether to try again.
     */
    [[nodiscard]] bool failed(std::chrono::steady_clock::duration worked_for) {
      if (worked_for >= WORKING_RUN) {
        failures = 0;
      }
      return ++failures < MAX_FAILURES;
    }

  private:
    int failures = 0;
  };
}  // namespace video
