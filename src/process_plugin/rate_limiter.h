// Paces payload bytes to a rate: the bandwidth limits of remote sessions (FR-SEC-009), on the
// remote host (per session, each direction) and on the engine (per peer, each direction).
// A token bucket that holds a quarter second of bytes (at least 4 KiB) and lets a sender go
// into debt: a payload larger than the bucket passes, and the next one waits until the debt
// is paid. Senders wait in short slices so that a stopped session releases them at once.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include "internal/clock.h"

namespace fe::process_plugin {

class RateLimiter {
 public:
  // `bytes_per_s` > 0.
  explicit RateLimiter(std::uint64_t bytes_per_s) noexcept
      : rate_(static_cast<double>(bytes_per_s)),
        capacity_(std::max(rate_ / 4.0, 4096.0)),
        tokens_(capacity_),
        last_ns_(detail::monotonic_ns()) {}

  // Takes `bytes`, then waits while the bucket is in debt or until `stop()` returns true.
  // False when it stopped waiting.
  bool take(std::uint64_t bytes, const std::function<bool()>& stop) {
    std::int64_t wait_ns = 0;
    {
      const std::scoped_lock lock(mutex_);
      refill();
      tokens_ -= static_cast<double>(bytes);
      if (tokens_ < 0.0) {
        wait_ns = static_cast<std::int64_t>(-tokens_ / rate_ * 1e9);
      }
    }
    const std::int64_t until = detail::saturating_add(detail::monotonic_ns(), wait_ns);
    for (;;) {
      if (stop()) {
        return false;
      }
      const std::int64_t left = until - detail::monotonic_ns();
      if (left <= 0) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<std::int64_t>(left, kSliceNs)));
    }
  }

 private:
  static constexpr std::int64_t kSliceNs = 20'000'000;

  // With mutex_ held.
  void refill() noexcept {
    const std::int64_t now = detail::monotonic_ns();
    tokens_ = std::min(capacity_, tokens_ + (rate_ * static_cast<double>(now - last_ns_) / 1e9));
    last_ns_ = now;
  }

  const double rate_;
  const double capacity_;
  std::mutex mutex_;
  double tokens_;
  std::int64_t last_ns_;
};

}  // namespace fe::process_plugin
