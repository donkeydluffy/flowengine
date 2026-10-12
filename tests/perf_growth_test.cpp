// Growth detection of flowengine-soak on synthetic series, the process resource sampler on
// this platform and the report writer (tools/perf, docs/benchmarking.md).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "doctest/doctest.h"
#include "growth.h"
#include "platform/process_stats.h"
#include "report.h"

namespace {

using fe::perf::analyze_growth;
using fe::perf::GrowthCriteria;
using fe::perf::GrowthResult;

constexpr double kHour = 3600.0;

// The soak's default RSS criteria, in MiB, with the given warm-up.
GrowthCriteria rss_criteria(double warmup_s) {
  GrowthCriteria c;
  c.warmup_s = warmup_s;
  c.max_growth = 64.0;
  c.max_slope_per_hour = 4.0;
  c.noise_floor = 8.0;
  return c;
}

GrowthCriteria thread_criteria(double warmup_s) {
  GrowthCriteria c;
  c.warmup_s = warmup_s;
  c.max_growth = 4.0;
  c.max_slope_per_hour = 1.0;
  c.noise_floor = 2.0;
  return c;
}

struct Series {
  std::vector<double> t;
  std::vector<double> v;
};

Series make_series(std::size_t samples, double duration_s,
                   const std::function<double(double)>& value) {
  Series s;
  for (std::size_t i = 0; i < samples; ++i) {
    const double t = duration_s * static_cast<double>(i) / static_cast<double>(samples - 1);
    s.t.push_back(t);
    s.v.push_back(value(t));
  }
  return s;
}

// Deterministic noise in [-1, 1].
class Noise {
 public:
  double next() {
    state_ = state_ * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<double>(state_ >> 11U) / static_cast<double>(1ULL << 53U) * 2.0 - 1.0;
  }

 private:
  std::uint64_t state_ = 42;
};

GrowthResult judge(const Series& s, const GrowthCriteria& c) {
  return analyze_growth(s.t, s.v, c);
}

}  // namespace

TEST_CASE("a flat series passes") {
  const Series s = make_series(600, 600.0, [](double) { return 100.0; });
  const GrowthResult r = judge(s, rss_criteria(60.0));
  CHECK(r.evaluated);
  CHECK(r.pass);
  CHECK(r.growth == doctest::Approx(0.0));
  CHECK(r.slope_per_hour == doctest::Approx(0.0));
  CHECK(r.reason.empty());
}

TEST_CASE("a slow leak over 72 hours fails on total growth") {
  // 2 MiB per hour: below the 4 MiB/h slope bound, but it adds up to well over 64 MiB.
  const Series s = make_series(4096, 72 * kHour, [](double t) { return 200.0 + 2.0 * t / kHour; });
  const GrowthResult r = judge(s, rss_criteria(0.1 * 72 * kHour));
  CHECK(r.evaluated);
  CHECK_FALSE(r.pass);
  CHECK_FALSE(r.growth_ok);
  CHECK(r.trend_ok);
  CHECK(r.slope_per_hour == doctest::Approx(2.0));
  CHECK(r.reason.find("rose") != std::string::npos);
}

TEST_CASE("a leak in a 30-minute run fails on its trend before reaching the growth bound") {
  // 1 MiB per minute: 27 MiB after the warm-up (under 64), 13.5 MiB over the second half.
  const Series s = make_series(1800, 1800.0, [](double t) { return 100.0 + t / 60.0; });
  const GrowthResult r = judge(s, rss_criteria(180.0));
  CHECK(r.growth_ok);
  CHECK_FALSE(r.trend_ok);
  CHECK_FALSE(r.pass);
  CHECK(r.slope_per_hour == doctest::Approx(60.0));
  CHECK(r.projected_rise > 8.0);
  CHECK(r.reason.find("kept rising") != std::string::npos);
}

TEST_CASE("a warm-up spike followed by a flat series passes") {
  // Pools and caches fill during the first minute (up to 300 MiB), then settle at 120 MiB.
  const Series s =
      make_series(600, 600.0, [](double t) { return t < 50.0 ? 100.0 + 4.0 * t : 120.0; });
  const GrowthResult r = judge(s, rss_criteria(60.0));
  CHECK(r.pass);
  CHECK(r.baseline == doctest::Approx(120.0));
  // Without the warm-up the spike is judged and fails.
  CHECK_FALSE(judge(s, rss_criteria(0.0)).pass);
}

TEST_CASE("a noisy flat series passes") {
  Noise noise;
  const Series s = make_series(3600, 3600.0, [&](double) { return 150.0 + 6.0 * noise.next(); });
  const GrowthResult r = judge(s, rss_criteria(360.0));
  CHECK(r.pass);
  CHECK(r.growth < 13.0);
  CHECK(r.residual_stddev > 1.0);
}

TEST_CASE("a one-off step after the warm-up passes") {
  const Series s = make_series(600, 600.0, [](double t) { return t < 200.0 ? 100.0 : 110.0; });
  const GrowthResult r = judge(s, rss_criteria(60.0));
  CHECK(r.pass);
  CHECK(r.growth == doctest::Approx(10.0));
}

TEST_CASE("thread counts: flat passes, a thread per minute fails") {
  const Series flat = make_series(600, 600.0, [](double) { return 13.0; });
  CHECK(judge(flat, thread_criteria(60.0)).pass);
  const Series leak =
      make_series(600, 600.0, [](double t) { return 13.0 + static_cast<int>(t / 60.0); });
  const GrowthResult r = judge(leak, thread_criteria(60.0));
  CHECK_FALSE(r.pass);
  CHECK_FALSE(r.growth_ok);
  CHECK_FALSE(r.trend_ok);
}

TEST_CASE("too few samples after the warm-up are not evaluated and fail") {
  const Series s = make_series(10, 10.0, [](double) { return 1.0; });
  const GrowthResult r = judge(s, rss_criteria(8.0));
  CHECK_FALSE(r.evaluated);
  CHECK_FALSE(r.pass);
  CHECK(r.reason.find("sample") != std::string::npos);
}

TEST_CASE("the process sampler returns sane values on this platform") {
  const fe::platform::ProcessStats before = fe::platform::sample_process_stats();
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
  REQUIRE(before.rss_bytes.has_value());
  REQUIRE(before.threads.has_value());
#endif
  if (before.rss_bytes) {
    CHECK(*before.rss_bytes > (std::uint64_t{1} << 20U));
    CHECK(*before.rss_bytes < (std::uint64_t{1} << 40U));
    if (before.peak_rss_bytes) {
      CHECK(*before.peak_rss_bytes >= *before.rss_bytes);
    }
  }
  // One more thread and one more open file are seen while they exist.
  std::atomic<bool> release{false};
  std::atomic<bool> started{false};
  std::thread extra([&] {
    started = true;
    while (!release) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  while (!started) {
    std::this_thread::yield();
  }
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "flowengine_perf_sampler_test.tmp";
  std::FILE* file =
      std::fopen(path.string().c_str(), "wb");  // NOLINT(cppcoreguidelines-owning-memory)
  REQUIRE(file != nullptr);
  const fe::platform::ProcessStats during = fe::platform::sample_process_stats();
  std::fclose(file);  // NOLINT(cppcoreguidelines-owning-memory)
  std::filesystem::remove(path);
  release = true;
  extra.join();
  if (before.threads && during.threads) {
    CHECK(*during.threads >= *before.threads + 1);
    CHECK(*during.threads < 10000);
  }
  if (before.open_handles && during.open_handles) {
    CHECK(*during.open_handles >= *before.open_handles + 1);
  } else {
    MESSAGE("open handles unsupported here (" << fe::platform::handle_kind() << ")");
  }
}

TEST_CASE("the report nests dotted paths (JSON) or lists them (CSV)") {
  fe::perf::Report report;
  report.set("verdict", std::string("pass"));
  report.set("metrics.rss.growth", 1.5);
  report.set("metrics.rss.samples", std::uint64_t{42});
  report.set("metrics.threads.supported", true);
  report.append("failures", "a, \"quoted\" one");
  report.set("metrics.rss.growth", 2.5);
  const std::string text = report.to_text();
  if (fe::perf::Report::json()) {
    CHECK(text.find("\"metrics\": {") != std::string::npos);
    CHECK(text.find("\"growth\": 2.5") != std::string::npos);
    CHECK(text.find("\"samples\": 42") != std::string::npos);
    CHECK(text.find("\"failures\": [\"a, \\\"quoted\\\" one\"]") != std::string::npos);
  } else {
    CHECK(text.find("metrics.rss.growth,2.5\n") != std::string::npos);
    CHECK(text.find("failures,\"a, \"\"quoted\"\" one\"\n") != std::string::npos);
  }
  CHECK(text.find("1.5") == std::string::npos);
}
