// Sustained-growth detection over a sampled resource series (NFR-STAB-001), used by
// flowengine-soak and unit-tested on synthetic series (tests/perf_growth_test.cpp).
//
// A series passes when, after the warm-up, it neither rose far above its baseline nor kept
// rising through the second half of the run (docs/benchmarking.md):
//   post        the samples taken at or after `warmup_s` (at least kMinSamples of them,
//               otherwise the series is not evaluated and fails).
//   baseline    the median of the first max(3, n/10) post samples.
//   growth      max(post) - baseline; fails above `max_growth`.
//   trend       the least-squares slope of the second half of the post samples (by time),
//               per hour; fails when it exceeds `max_slope_per_hour` AND the rise it
//               projects over the second half exceeds max(`noise_floor`, 3 x the residual
//               standard deviation). The second condition keeps noise and one-off steps of a
//               short run from reading as a trend; on a long run the slope bound dominates.
// The smallest leak a run detects through the trend is about `noise_floor` per half run, so
// longer runs detect slower leaks; growth catches any leak that adds `max_growth` in total.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace fe::perf {

struct GrowthCriteria {
  double warmup_s = 0.0;
  double max_growth = 0.0;
  double max_slope_per_hour = 0.0;
  double noise_floor = 0.0;
};

struct GrowthResult {
  // False when there were too few samples after the warm-up (the series then fails).
  bool evaluated = false;
  bool pass = false;
  std::size_t samples = 0;
  double baseline = 0.0;
  double max = 0.0;
  double last = 0.0;
  double growth = 0.0;
  double slope_per_hour = 0.0;
  // Rise projected by the slope over the second half, and the residual standard deviation
  // of the second half around the fitted line.
  double projected_rise = 0.0;
  double residual_stddev = 0.0;
  bool growth_ok = false;
  bool trend_ok = false;
  // Why it failed, empty when it passed.
  std::string reason;
};

inline constexpr std::size_t kMinGrowthSamples = 4;

// `times_s` (seconds since the start, increasing) and `values` have the same length.
GrowthResult analyze_growth(const std::vector<double>& times_s, const std::vector<double>& values,
                            const GrowthCriteria& criteria);

}  // namespace fe::perf
