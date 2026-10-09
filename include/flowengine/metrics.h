// Fixed-memory latency histogram (FR-OBS-002).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace fe {

// Percentiles of a latency distribution, nanoseconds (0 when nothing was recorded).
struct LatencySummary {
  std::uint64_t count = 0;
  std::uint64_t total_ns = 0;
  std::uint64_t max_ns = 0;
  std::uint64_t p50_ns = 0;
  std::uint64_t p95_ns = 0;
  std::uint64_t p99_ns = 0;
};

// Log-linear histogram: exact below 8 ns, then 8 buckets per power of two, so a reported
// percentile is at most 12.5% above the true value (and never above the maximum). Values
// from 2^41 ns (about 37 minutes) on share the last bucket. Memory is fixed (about
// 2.5 KiB); recording is a few arithmetic operations. Not thread-safe.
class LatencyHistogram {
 public:
  void record(std::uint64_t ns) noexcept;
  void reset() noexcept;

  std::uint64_t count() const noexcept { return count_; }
  std::uint64_t total_ns() const noexcept { return total_ns_; }
  std::uint64_t max_ns() const noexcept { return max_ns_; }
  // The upper bound of the bucket holding the `q`-quantile (q in (0, 1]), capped at the
  // maximum; 0 when empty.
  std::uint64_t percentile(double q) const noexcept;
  LatencySummary summary() const noexcept;

 private:
  static constexpr unsigned kSubBits = 3;
  static constexpr unsigned kMaxExponent = 40;
  static constexpr std::size_t kBuckets =
      (std::size_t{1} << kSubBits) * (kMaxExponent - kSubBits + 2);

  static std::size_t bucket_of(std::uint64_t ns) noexcept;
  static std::uint64_t upper_bound(std::size_t bucket) noexcept;

  std::array<std::uint64_t, kBuckets> counts_{};
  std::uint64_t count_ = 0;
  std::uint64_t total_ns_ = 0;
  std::uint64_t max_ns_ = 0;
};

}  // namespace fe
