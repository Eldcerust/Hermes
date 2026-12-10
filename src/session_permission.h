/**
 * @file src/session_permission.h
 * @brief A stream's permissions, ordered by the registry record they came from.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>

// local includes
#include "crypto.h"

namespace stream {

  /**
   * @brief The permissions a running stream enforces.
   * @details The Web UI thread applies a device's edited record to its streams,
   * and a starting stream applies the record it re-read at admission. Either can
   * arrive second. Each record carries the revision it was published with, and
   * an update older than the one already applied is ignored, so the newest
   * record always wins. The permission and its revision share one atomic word.
   */
  class session_permission_t {
  public:
    void reset(crypto::PERM perm, std::uint32_t revision) {
      state.store(pack(perm, revision));
    }

    crypto::PERM get() const {
      return static_cast<crypto::PERM>(static_cast<std::uint32_t>(state.load()));
    }

    std::uint32_t revision() const {
      return static_cast<std::uint32_t>(state.load() >> 32);
    }

    /**
     * @brief Apply a record's permissions unless a newer record was applied already.
     * @return False when the update was older and ignored.
     */
    bool apply(crypto::PERM perm, std::uint32_t revision) {
      const auto next = pack(perm, revision);
      auto current = state.load();
      do {
        if (static_cast<std::uint32_t>(current >> 32) > revision) {
          return false;
        }
      } while (!state.compare_exchange_weak(current, next));
      return true;
    }

  private:
    static constexpr std::uint64_t pack(crypto::PERM perm, std::uint32_t revision) {
      return (static_cast<std::uint64_t>(revision) << 32) | static_cast<std::uint32_t>(perm);
    }

    std::atomic<std::uint64_t> state {0};
  };

}  // namespace stream
