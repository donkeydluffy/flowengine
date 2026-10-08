// Monotonic clock used for scheduling and queue metrics.
#pragma once

#include <chrono>
#include <cstdint>

namespace fe::detail {

inline std::int64_t monotonic_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace fe::detail
