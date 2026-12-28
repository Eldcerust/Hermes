/**
 * @file src/wakeup.h
 * @brief Wakes a thread that waits on file descriptors.
 */
#pragma once

// standard includes
#include <cstdint>

// platform includes
#include <sys/eventfd.h>
#include <unistd.h>

namespace util {
  /**
   * @brief A file descriptor other threads make readable to end a poll().
   *
   * It stays readable until clear(), so a wake-up sent before the wait starts
   * is not lost, and several of them end one wait only.
   */
  class wakeup_t {
  public:
    wakeup_t():
        _fd {::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)} {
    }

    ~wakeup_t() {
      if (_fd >= 0) {
        ::close(_fd);
      }
    }

    wakeup_t(const wakeup_t &) = delete;
    wakeup_t &operator=(const wakeup_t &) = delete;

    void signal() const noexcept {
      const std::uint64_t one = 1;
      [[maybe_unused]] const auto written = ::write(_fd, &one, sizeof(one));
    }

    void clear() const noexcept {
      std::uint64_t count;
      [[maybe_unused]] const auto read = ::read(_fd, &count, sizeof(count));
    }

    /// Negative when the system had no descriptor left; poll() skips it then.
    [[nodiscard]] int native_handle() const noexcept {
      return _fd;
    }

  private:
    int _fd;
  };
}  // namespace util
