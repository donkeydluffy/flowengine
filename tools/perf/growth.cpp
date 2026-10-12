#include "growth.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <sstream>
#include <string>
#include <vector>

namespace fe::perf {
namespace {

constexpr double kSecondsPerHour = 3600.0;

double median(std::vector<double> values) {
  if (values.empty()) {
    return 0.0;
  }
  const std::size_t mid = values.size() / 2;
  std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
  const double upper = values[mid];
  if (values.size() % 2 != 0) {
    return upper;
  }
  const double lower =
      *std::max_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid));
  return (lower + upper) / 2.0;
}

struct Fit {
  double slope = 0.0;
  double residual_stddev = 0.0;
};

// Least-squares line through (t, v), t centred for numerical stability.
Fit fit_line(const std::vector<double>& t, const std::vector<double>& v) {
  Fit fit;
  const auto n = static_cast<double>(t.size());
  if (t.size() < 2) {
    return fit;
  }
  double mean_t = 0.0;
  double mean_v = 0.0;
  for (std::size_t i = 0; i < t.size(); ++i) {
    mean_t += t[i];
    mean_v += v[i];
  }
  mean_t /= n;
  mean_v /= n;
  double stt = 0.0;
  double stv = 0.0;
  for (std::size_t i = 0; i < t.size(); ++i) {
    stt += (t[i] - mean_t) * (t[i] - mean_t);
    stv += (t[i] - mean_t) * (v[i] - mean_v);
  }
  fit.slope = stt > 0.0 ? stv / stt : 0.0;
  double sse = 0.0;
  for (std::size_t i = 0; i < t.size(); ++i) {
    const double residual = v[i] - (mean_v + (fit.slope * (t[i] - mean_t)));
    sse += residual * residual;
  }
  fit.residual_stddev = std::sqrt(sse / n);
  return fit;
}

}  // namespace

GrowthResult analyze_growth(const std::vector<double>& times_s, const std::vector<double>& values,
                            const GrowthCriteria& criteria) {
  GrowthResult result;
  std::vector<double> t;
  std::vector<double> v;
  for (std::size_t i = 0; i < times_s.size() && i < values.size(); ++i) {
    if (times_s[i] >= criteria.warmup_s) {
      t.push_back(times_s[i]);
      v.push_back(values[i]);
    }
  }
  result.samples = t.size();
  if (t.size() < kMinGrowthSamples) {
    std::ostringstream reason;
    reason << "only " << t.size() << " sample(s) after the warm-up (need " << kMinGrowthSamples
           << ")";
    result.reason = reason.str();
    return result;
  }
  result.evaluated = true;

  const std::size_t head = std::min(t.size(), std::max<std::size_t>(3, t.size() / 10));
  result.baseline =
      median(std::vector<double>(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(head)));
  result.max = *std::max_element(v.begin(), v.end());
  result.last = v.back();
  result.growth = result.max - result.baseline;
  result.growth_ok = result.growth <= criteria.max_growth;

  const double mid = (t.front() + t.back()) / 2.0;
  std::vector<double> half_t;
  std::vector<double> half_v;
  for (std::size_t i = 0; i < t.size(); ++i) {
    if (t[i] >= mid) {
      half_t.push_back(t[i]);
      half_v.push_back(v[i]);
    }
  }
  const Fit fit = fit_line(half_t, half_v);
  result.slope_per_hour = fit.slope * kSecondsPerHour;
  result.residual_stddev = fit.residual_stddev;
  result.projected_rise = half_t.size() >= 2 ? fit.slope * (half_t.back() - half_t.front()) : 0.0;
  const double rise_bound = std::max(criteria.noise_floor, 3.0 * fit.residual_stddev);
  result.trend_ok =
      result.slope_per_hour <= criteria.max_slope_per_hour || result.projected_rise <= rise_bound;

  result.pass = result.growth_ok && result.trend_ok;
  std::ostringstream reason;
  if (!result.growth_ok) {
    reason << "rose " << result.growth << " above the baseline " << result.baseline << " (bound "
           << criteria.max_growth << ")";
  }
  if (!result.trend_ok) {
    if (!result.growth_ok) {
      reason << "; ";
    }
    reason << "kept rising in the second half: " << result.slope_per_hour << "/h (bound "
           << criteria.max_slope_per_hour << "/h), projected rise " << result.projected_rise
           << " > " << rise_bound;
  }
  result.reason = reason.str();
  return result;
}

}  // namespace fe::perf
