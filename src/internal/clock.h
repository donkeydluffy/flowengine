// Monotonic clock used for scheduling and queue metrics, and the wall clock.
#pragma once

#include <chrono>
#include <cstdint>
#include <limits>

namespace fe::detail {

inline std::int64_t monotonic_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Wall clock (system_clock since the epoch), nanoseconds.
inline std::int64_t wall_clock_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// a + b for b >= 0, saturating at the int64 maximum (a "never" deadline).
inline std::int64_t saturating_add(std::int64_t a, std::int64_t b) noexcept {
  return b > std::numeric_limits<std::int64_t>::max() - a ? std::numeric_limits<std::int64_t>::max()
                                                          : a + b;
}

}  // namespace fe::detail
