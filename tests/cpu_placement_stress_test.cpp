// Placed domains (Restrict, Prefer, QoS) under concurrent runs, stops and metric reads; run
// under TSan in CI.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

TEST_CASE("placed domains under concurrent run/stop and metric reads") {
  fe::EngineOptions options;
  fe::ExecutionDomainOptions rt;
  rt.name = "rt";
  rt.workers = 2;
  rt.placement = fe::PlacementMode::Restrict;  // binds, or degrades on macOS/iOS
  rt.on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
  rt.cpus.physical_cores = 1;
  fe::ExecutionDomainOptions hint;
  hint.name = "hint";
  hint.workers = 2;
  hint.placement = fe::PlacementMode::Prefer;
  hint.on_placement_failure = fe::CpuFailurePolicy::IgnoreWithWarning;
  hint.qos = fe::ThreadQos::Low;
  options.domains = {rt, hint};
  options.default_domain_workers = 2;
  const auto engine = fe_test::make_engine(std::move(options));

  fe::NodeRegistry registry;
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("t.fwd", {"in"}, {"out"}), forward);
  fe::GraphBuilder builder("stress", registry);
  builder.add_node("a", "t.fwd", fe_test::on_domain("rt"))
      .add_node("b", "t.fwd", fe_test::on_domain("hint"))
      .add_node("c", "t.fwd")
      .connect({"a", "out"}, {"b", "in"})
      .connect({"b", "out"}, {"c", "in"})
      .add_input("in", {"a", "in"})
      .add_output("out", {"c", "out"});
  const fe::GraphRevision graph = fe_test::build(builder);

  constexpr int kThreads = 4;
  const int iterations = fe_test::kSanitized ? 15 : 40;
  std::atomic<bool> done{false};
  std::atomic<int> runs{0};
  std::uint64_t reads = 0;
  std::thread reader([&] {
    while (!done.load()) {
      reads += engine->domain_metrics().size();
      std::this_thread::yield();
    }
  });
  std::vector<std::thread> drivers;
  for (int t = 0; t < kThreads; ++t) {
    drivers.emplace_back([&, t] {
      for (int i = 0; i < iterations; ++i) {
        auto instance = engine->instantiate(graph);
        REQUIRE(instance.ok());
        fe::RunOptions run;
        run.mode = fe::RunMode::FiniteBatch;
        run.inputs["in"] = fe_test::seq_packets(64);
        run.on_output = [](std::string_view, const fe::PacketRef&) {};
        REQUIRE((*instance)->start(std::move(run)).ok());
        if ((i + t) % 3 == 0) {
          (void)(*instance)->stop(fe::StopRequest::immediate());
        } else if ((i + t) % 3 == 1) {
          (void)(*instance)->stop(fe::StopRequest::graceful());
        }
        const auto result = (*instance)->wait();
        REQUIRE(result.ok());
        CHECK(fe::is_terminal(result->state));
        runs.fetch_add(1);
      }
    });
  }
  for (std::thread& driver : drivers) {
    driver.join();
  }
  done.store(true);
  reader.join();
  CHECK(runs.load() == kThreads * iterations);
  CHECK(reads > 0);
  for (const fe::DomainMetrics& m : engine->domain_metrics()) {
    CHECK(m.queued == 0);
    if (m.name == "rt" && fe::engine_capabilities().placement_restrict) {
      CHECK(m.cpu.effective_placement == fe::PlacementMode::Restrict);
      CHECK(m.cpu.effective == m.cpu.resolved);
    }
  }
}
