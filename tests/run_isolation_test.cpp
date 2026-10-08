// Run isolation (FR-MAIN-002) and concurrency: Runs of the same plan never share node
// state, outputs, values or artifact files; many concurrent Runs with random cancels end
// cleanly and leak no buffers (checked with FE_DEBUG_BUFFER_TRACKING builds).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

using fe::PhaseKind;
using fe::PhaseState;
using fe::RunOutcome;

// Counts the packets it consumes in its own member (per node instance), forwards them,
// and at flush publishes the count as a value and as a file artifact.
class CountingNode final : public fe::Node {
 public:
  explicit CountingNode(std::atomic<int>* in_main) : in_main_(in_main) {}

  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    // Both Runs are inside Main at the same time before either consumes anything.
    in_main_->fetch_add(1);
    if (!fe_test::eventually([this] { return in_main_->load() >= 2; })) {
      return fe::internal_error("the other Run never reached Main");
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    ++count_;
    return ctx.emit(0, ctx.input_ref(0));
  }
  fe::Status flush(fe::ProcessContext& ctx) override {
    fe::PhaseContext phase = ctx.phase();
    FE_RETURN_IF_ERROR(phase.set_value("count", count_));
    FE_ASSIGN_OR_RETURN(const std::string path, phase.create_file_artifact("report"));
    fe_test::write_file(path, "run " + std::to_string(phase.run_id()) + " counted " +
                                  std::to_string(count_));
    return phase.publish_file_artifact("report");
  }

 private:
  std::atomic<int>* in_main_;
  std::int64_t count_ = 0;
};

}  // namespace

TEST_CASE("two concurrent Runs of the same plan are isolated (FR-MAIN-002)") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  std::atomic<int> in_main{0};
  REQUIRE(registry
              .register_node(fe_test::describe("t.count", {"in"}, {"out"}),
                             [&in_main] { return std::make_unique<CountingNode>(&in_main); })
              .ok());
  fe::GraphBuilder graph("count", registry);
  graph.add_node("count", "t.count").add_input("in", {"count", "in"}).add_output("out", {"count", "out"});
  fe::PhaseOptions main;
  main.mode = fe::RunMode::FiniteBatch;
  main.values = {{"count", fe::ValueType::Int, true}};
  main.artifacts = {{"report", "test.report", 1, fe::StorageDomain::File, true}};
  fe::RunPlanBuilder builder("isolated");
  builder.set_phase(PhaseKind::Main, fe_test::build(graph), main);
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));

  fe::RunRequest a;
  a.inputs[PhaseKind::Main]["in"] = fe_test::seq_packets(3);
  fe::RunRequest b;
  b.inputs[PhaseKind::Main]["in"] = fe_test::seq_packets(5, 100);
  auto run_a = engine->start_run(plan, std::move(a));
  auto run_b = engine->start_run(plan, std::move(b));
  REQUIRE(run_a.ok());
  REQUIRE(run_b.ok());
  const fe::PlanRunResult ra = (*run_a)->wait().value();
  const fe::PlanRunResult rb = (*run_b)->wait().value();
  REQUIRE(ra.outcome == RunOutcome::Succeeded);
  REQUIRE(rb.outcome == RunOutcome::Succeeded);
  CHECK(ra.run_id != rb.run_id);

  const fe::PhaseResult& ma = *ra.phase(PhaseKind::Main);
  const fe::PhaseResult& mb = *rb.phase(PhaseKind::Main);
  CHECK(std::get<std::int64_t>(ma.values.at("count")) == 3);
  CHECK(std::get<std::int64_t>(mb.values.at("count")) == 5);
  CHECK(fe_test::sequences(ma.outputs.at("out")) == std::vector<std::uint64_t>{0, 1, 2});
  CHECK(fe_test::sequences(mb.outputs.at("out")) ==
        std::vector<std::uint64_t>{100, 101, 102, 103, 104});
  CHECK(ma.stats.run_id != mb.stats.run_id);
  const fe::ArtifactInfo& fa = ma.artifacts.at("report").info();
  const fe::ArtifactInfo& fb = mb.artifacts.at("report").info();
  CHECK(fa.uri != fb.uri);
  CHECK(fa.id != fb.id);
  CHECK(fe_test::read_file(fa.uri) == "run " + std::to_string(ra.run_id) + " counted 3");
  CHECK(fe_test::read_file(fb.uri) == "run " + std::to_string(rb.run_id) + " counted 5");
  CHECK(engine->artifacts().size() == 2);
}

TEST_CASE("stress: concurrent Runs with random cancels end cleanly without leaks") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  const fe::BufferPool pool = fe_test::make_pool(1024, 256);
  fe_test::add_emitter_type(registry, "t.emit", [&pool](fe::ProcessContext& ctx) {
    for (std::uint64_t i = 0; i < 8; ++i) {
      fe::Packet packet = fe_test::seq_packet(i);
      REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 256))).ok());
      if (!ctx.emit(0, std::move(packet)).ok()) {
        break;
      }
    }
    return ctx.phase().publish_artifact("blob", fe::BufferView(fe_test::make_filled(pool, 64)));
  });
  fe_test::NodeHooks slow;
  slow.process = [](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    return ctx.cancelled() ? fe::Status(fe::StatusCode::Cancelled, "stop") : fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.slow", {"in"}, {}), slow);
  fe_test::add_step_type(registry, "t.step", [](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    return ctx.phase().cancelled() ? fe::Status(fe::StatusCode::Cancelled, "stop")
                                   : fe::Status();
  });
  fe::PhaseOptions prepare;
  prepare.artifacts = {{"blob", "test.blob", 1, fe::StorageDomain::Memory, true}};
  fe::PhaseOptions main;
  main.mode = fe::RunMode::FiniteBatch;
  fe::PhaseOptions cleanup;
  cleanup.cleanup_trigger = fe::CleanupTrigger::Always;
  fe::RunPlanBuilder builder("stress");
  builder.set_phase(PhaseKind::Prepare, fe_test::emitter_graph(registry, "p", "t.emit"), prepare)
      .set_phase(PhaseKind::Main, fe_test::sink_graph(registry, "m", "t.slow"), main)
      .set_phase(PhaseKind::Finalize, fe_test::step_graph(registry, "f", "t.step"))
      .set_phase(PhaseKind::Cleanup, fe_test::step_graph(registry, "c", "t.step"), cleanup)
      .add_binding(fe::PhaseBinding::packets(PhaseKind::Prepare, "out", PhaseKind::Main, "in"))
      .add_binding(fe::PhaseBinding::artifact(PhaseKind::Prepare, "blob", PhaseKind::Finalize,
                                              "blob", prepare.artifacts[0]));
  const fe::RunPlan plan = fe_test::build_plan(builder);
  {
    const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
    const int rounds = fe_test::kSanitized ? 3 : 10;
    std::mt19937 random(1234);
    for (int round = 0; round < rounds; ++round) {
      std::vector<std::unique_ptr<fe::Run>> runs;
      for (int i = 0; i < 6; ++i) {
        auto run = engine->start_run(plan, {});
        REQUIRE(run.ok());
        runs.push_back(std::move(run).value());
      }
      for (std::size_t i = 0; i < runs.size(); ++i) {
        if (random() % 2 == 0) {
          std::this_thread::sleep_for(std::chrono::microseconds(random() % 3000));
          runs[i]->cancel();
        }
      }
      for (const auto& run : runs) {
        const fe::PlanRunResult result = run->wait().value();
        CHECK((result.outcome == RunOutcome::Succeeded || result.outcome == RunOutcome::Canceled));
        if (result.outcome == RunOutcome::Canceled) {
          CHECK(result.status.code() == fe::StatusCode::Cancelled);
        }
        // Cleanup always runs; a cancel that arrives while it runs cancels it.
        const PhaseState cleanup_state = fe_test::state_of(result, PhaseKind::Cleanup);
        CHECK((cleanup_state == PhaseState::Succeeded || cleanup_state == PhaseState::Canceled));
      }
      // Runs ended: no artifact is referenced any more.
      fe::ArtifactCatalog catalog = engine->artifacts();
      for (const fe::ArtifactInfo& info : catalog.list()) {
        CHECK(catalog.references(info.id).value() == 0);
        REQUIRE(catalog.remove(info.id).ok());
      }
    }
  }
  const fe::BufferTrackingReport report = pool.tracking_report();
  if (report.enabled) {
    CHECK(report.outstanding.empty());
  }
  CHECK(dir.files().empty());
}
