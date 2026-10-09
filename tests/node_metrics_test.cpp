// Node metrics (FR-OBS-002): execution latency percentiles from a fixed-memory histogram,
// activation, error and packet counters.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/metrics.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

using fe_test::describe;

// The exact q-quantile (nearest rank) of sorted `values`.
std::uint64_t exact(const std::vector<std::uint64_t>& sorted, double q) {
  const auto rank = static_cast<std::size_t>(std::max(1.0, std::ceil(q * sorted.size())));
  return sorted[rank - 1];
}

// Graph input "in" -> "work" (sleeps `pause`, forwards; fails on sequence `fail_at`) ->
// output "out".
fe::GraphRevision work_graph(fe::NodeRegistry& registry, std::chrono::microseconds pause,
                             std::uint64_t fail_at = UINT64_MAX) {
  fe_test::NodeHooks hooks;
  hooks.process = [pause, fail_at](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(pause);
    if (ctx.input(0)->header().sequence == fail_at) {
      return fe::internal_error("bad frame");
    }
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe("t.work", {"in"}, {"out"}), hooks);
  fe::GraphBuilder builder("work", registry);
  builder.add_node("work", "t.work")
      .add_input("in", {"work", "in"})
      .add_output("out", {"work", "out"});
  return fe_test::build(builder);
}

fe::SingleShotRequest packets(std::uint64_t count) {
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(count);
  return request;
}

}  // namespace

TEST_CASE("latency histogram percentiles stay within one bucket of the exact value") {
  fe::LatencyHistogram histogram;
  CHECK(histogram.percentile(0.5) == 0);
  CHECK(histogram.summary().count == 0);

  // Small values are exact.
  for (std::uint64_t v = 0; v < 8; ++v) {
    histogram.record(v);
  }
  CHECK(histogram.percentile(0.5) == 3);
  CHECK(histogram.percentile(1.0) == 7);
  histogram.reset();
  CHECK(histogram.count() == 0);

  // Uniform 1..1000.
  for (std::uint64_t v = 1; v <= 1000; ++v) {
    histogram.record(v);
  }
  const fe::LatencySummary uniform = histogram.summary();
  CHECK(uniform.count == 1000);
  CHECK(uniform.total_ns == 500500);
  CHECK(uniform.max_ns == 1000);
  CHECK(uniform.p50_ns >= 500);
  CHECK(uniform.p50_ns <= 500 + 500 / 8);
  CHECK(uniform.p95_ns >= 950);
  CHECK(uniform.p95_ns <= 950 + 950 / 8);
  CHECK(uniform.p99_ns >= 990);
  CHECK(uniform.p99_ns <= 1000);  // capped at the maximum

  // A long-tailed distribution over many magnitudes (deterministic LCG).
  histogram.reset();
  std::vector<std::uint64_t> values;
  std::uint64_t state = 12345;
  for (int i = 0; i < 20000; ++i) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    const unsigned magnitude = static_cast<unsigned>((state >> 33) % 30);  // up to ~1 s
    const std::uint64_t value = (std::uint64_t{1} << magnitude) + ((state >> 7) & 1023);
    values.push_back(value);
    histogram.record(value);
  }
  std::sort(values.begin(), values.end());
  for (const double q : {0.5, 0.9, 0.95, 0.99, 0.999}) {
    CAPTURE(q);
    const std::uint64_t truth = exact(values, q);
    const std::uint64_t reported = histogram.percentile(q);
    CHECK(reported >= truth);
    CHECK(static_cast<double>(reported) <= static_cast<double>(truth) * 1.125 + 1.0);
  }
  CHECK(histogram.max_ns() == values.back());

  // Values beyond the range share the last bucket and report the maximum.
  histogram.reset();
  histogram.record(std::uint64_t{1} << 50U);
  CHECK(histogram.percentile(0.99) == std::uint64_t{1} << 50U);
}

TEST_CASE("node metrics count activations, packets and errors and report latency percentiles") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = work_graph(registry, std::chrono::microseconds(1000));
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot(packets(20)).ok());

  const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
  REQUIRE(metrics.size() == 1);  // graph inputs/outputs are not user nodes
  const fe::NodeMetrics& work = metrics.front();
  CHECK(work.id == "work");
  CHECK(work.type_id == "t.work");
  CHECK(work.domain == "default");
  CHECK(work.activations == 21);  // 20 process + 1 flush
  CHECK(work.errors == 0);
  CHECK(work.inputs == 20);
  CHECK(work.outputs == 20);
  CHECK(work.in_flight == 0);
  // Every activation is timed, the flush included.
  CHECK(work.latency.count == work.activations);
  CHECK(work.latency.p50_ns >= 1'000'000);
  CHECK(work.latency.p50_ns <= work.latency.p95_ns);
  CHECK(work.latency.p95_ns <= work.latency.p99_ns);
  CHECK(work.latency.p99_ns <= work.latency.max_ns);
  CHECK(work.timestamp_ns > 0);
}

TEST_CASE("a failing activation counts as an error") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = work_graph(registry, std::chrono::microseconds(0), 3);
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  CHECK_FALSE((*instance)->run_single_shot(packets(10)).ok());
  const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
  REQUIRE(metrics.size() == 1);
  CHECK(metrics.front().errors == 1);
  CHECK(metrics.front().outputs == 3);
}

TEST_CASE("latency histograms can be turned off") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = work_graph(registry, std::chrono::microseconds(0));
  fe::EngineOptions options;
  options.node_latency_metrics = false;
  const auto engine = fe_test::make_engine(std::move(options));
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot(packets(5)).ok());
  const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
  REQUIRE(metrics.size() == 1);
  CHECK(metrics.front().inputs == 5);
  CHECK(metrics.front().latency.count == 0);
}
