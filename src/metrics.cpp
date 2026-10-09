#include "flowengine/metrics.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace fe {
namespace {

// Index of the highest set bit of v > 0.
unsigned floor_log2(std::uint64_t v) noexcept {
  unsigned r = 0;
  for (unsigned shift = 32; shift > 0; shift /= 2) {
    if (v >= (std::uint64_t{1} << shift)) {
      v >>= shift;
      r += shift;
    }
  }
  return r;
}

}  // namespace

std::size_t LatencyHistogram::bucket_of(std::uint64_t ns) noexcept {
  constexpr std::uint64_t kSub = std::uint64_t{1} << kSubBits;
  if (ns < kSub) {
    return static_cast<std::size_t>(ns);
  }
  const unsigned exponent = floor_log2(ns);
  if (exponent > kMaxExponent) {
    return kBuckets - 1;
  }
  const std::uint64_t mantissa = (ns >> (exponent - kSubBits)) & (kSub - 1);
  return static_cast<std::size_t>(kSub + ((exponent - kSubBits) * kSub) + mantissa);
}

std::uint64_t LatencyHistogram::upper_bound(std::size_t bucket) noexcept {
  constexpr std::size_t kSub = std::size_t{1} << kSubBits;
  if (bucket < kSub) {
    return bucket;
  }
  const std::size_t shift = (bucket - kSub) / kSub;
  const std::uint64_t mantissa = (bucket - kSub) % kSub;
  return ((kSub + mantissa + 1) << shift) - 1;
}

void LatencyHistogram::record(std::uint64_t ns) noexcept {
  ++counts_[bucket_of(ns)];
  ++count_;
  total_ns_ += ns;
  max_ns_ = std::max(max_ns_, ns);
}

void LatencyHistogram::reset() noexcept {
  counts_.fill(0);
  count_ = 0;
  total_ns_ = 0;
  max_ns_ = 0;
}

std::uint64_t LatencyHistogram::percentile(double q) const noexcept {
  if (count_ == 0) {
    return 0;
  }
  const double clamped = std::clamp(q, 0.0, 1.0);
  const auto rank = std::max<std::uint64_t>(
      1, static_cast<std::uint64_t>(std::ceil(clamped * static_cast<double>(count_))));
  std::uint64_t seen = 0;
  for (std::size_t bucket = 0; bucket < kBuckets; ++bucket) {
    seen += counts_[bucket];
    if (seen >= rank) {
      // The last bucket is open-ended: its values are only bounded by the maximum.
      return bucket == kBuckets - 1 ? max_ns_ : std::min(upper_bound(bucket), max_ns_);
    }
  }
  return max_ns_;
}

LatencySummary LatencyHistogram::summary() const noexcept {
  LatencySummary summary;
  summary.count = count_;
  summary.total_ns = total_ns_;
  summary.max_ns = max_ns_;
  summary.p50_ns = percentile(0.50);
  summary.p95_ns = percentile(0.95);
  summary.p99_ns = percentile(0.99);
  return summary;
}

}  // namespace fe
