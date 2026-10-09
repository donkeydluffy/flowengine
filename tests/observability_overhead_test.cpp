// Cost of the default metrics and the event stream on the data plane (NFR-PERF-004): a
// no-op forwarding chain run with everything off, with the defaults (latency histograms and
// event history), and with the defaults plus a subscriber on every kind. The numbers are
// reported; the check is only a loose sanity bound, not a benchmark gate.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

using fe_test::describe;

constexpr int kStages = 4;

// Graph input "in" -> f0 -> f1 -> f2 -> f3 -> output "out", zero-copy forwarding.
fe::GraphRevision chain(fe::NodeRegistry& registry) {
  fe_test::NodeHooks hooks;
  hooks.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, describe("t.fwd", {"in"}, {"out"}), hooks);
  fe::GraphBuilder builder("chain", registry);
  for (int i = 0; i < kStages; ++i) {
    builder.add_node("f" + std::to_string(i), "t.fwd");
    if (i > 0) {
      builder.connect({"f" + std::to_string(i - 1), "out"}, {"f" + std::to_string(i), "in"});
    }
  }
  builder.add_input("in", {"f0", "in"})
      .add_output("out", {"f" + std::to_string(kStages - 1), "out"});
  return fe_test::build(builder);
}

enum class Setup { Off, Defaults, Subscribed };

// Best wall time per packet over `reps` SingleShot runs of `count` packets, nanoseconds.
double ns_per_packet(const fe::GraphRevision& graph, Setup setup, std::uint64_t count, int reps) {
  fe::EngineOptions options;
  options.default_domain_workers = 2;
  if (setup == Setup::Off) {
    options.node_latency_metrics = false;
    options.event_history = 0;
  }
  const auto engine = fe_test::make_engine(std::move(options));
  std::unique_ptr<fe::EventSubscription> subscription;
  std::atomic<bool> done{false};
  std::thread consumer;
  if (setup == Setup::Subscribed) {
    fe::Result<std::unique_ptr<fe::EventSubscription>> subscribed = engine->subscribe();
    REQUIRE(subscribed.ok());
    subscription = std::move(subscribed).value();
    consumer = std::thread([&subscription, &done] {
      while (!done.load()) {
        (void)subscription->poll(1'000'000);
      }
    });
  }
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  double best = 0.0;
  for (int rep = 0; rep < reps; ++rep) {
    fe::SingleShotRequest request;
    request.inputs["in"] = fe_test::seq_packets(count);
    request.max_output_packets = count;
    const auto started = std::chrono::steady_clock::now();
    const fe::Result<fe::SingleShotResult> result =
        (*instance)->run_single_shot(std::move(request));
    const auto elapsed = std::chrono::steady_clock::now() - started;
    REQUIRE(result.ok());
    REQUIRE(result->outputs.at("out").size() == count);
    const double per_packet =
        std::chrono::duration<double, std::nano>(elapsed).count() / static_cast<double>(count);
    best = rep == 0 ? per_packet : std::min(best, per_packet);
  }
  done.store(true);
  if (consumer.joinable()) {
    consumer.join();
  }
  return best;
}

}  // namespace

TEST_CASE("default metrics and a subscriber barely change forwarding throughput") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = chain(registry);
  const std::uint64_t count = fe_test::kSanitized ? 1'000 : 5'000;
  const int reps = fe_test::kSanitized ? 2 : 3;
  // Interleaved, so drift of the machine affects every setup alike.
  double off = 0.0;
  double defaults = 0.0;
  double subscribed = 0.0;
  for (int round = 0; round < 2; ++round) {
    const double o = ns_per_packet(graph, Setup::Off, count, reps);
    const double d = ns_per_packet(graph, Setup::Defaults, count, reps);
    const double s = ns_per_packet(graph, Setup::Subscribed, count, reps);
    off = round == 0 ? o : std::min(off, o);
    defaults = round == 0 ? d : std::min(defaults, d);
    subscribed = round == 0 ? s : std::min(subscribed, s);
  }
  MESSAGE("ns/packet through " << kStages << " forwarding nodes: off " << off << ", defaults "
                               << defaults << " (" << (defaults / off - 1.0) * 100.0
                               << "%), defaults + subscriber " << subscribed << " ("
                               << (subscribed / off - 1.0) * 100.0 << "%)");
  // Sanity bound only, reported as a warning: shared CI machines running tests in parallel
  // are too noisy for a gate (NFR-PERF-004's 5% is measured on reference hardware).
  WARN(defaults < off * 1.5);
  WARN(subscribed < off * 1.5);
}
