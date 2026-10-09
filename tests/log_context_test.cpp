// Structured log context (FR-OBS-010): records the engine and nodes write carry the graph,
// node, Run, phase, Config Epoch, packet and error code where known.
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

using fe_test::describe;

// Owned copy of a LogRecord.
struct Captured {
  fe::LogLevel level = fe::LogLevel::Info;
  std::string component;
  std::string message;
  fe::StatusCode code = fe::StatusCode::Ok;
  std::uint64_t run_id = 0;
  std::uint64_t plan_run_id = 0;
  std::string phase;
  std::string graph;
  std::string node;
  std::uint64_t config_epoch = 0;
  bool has_packet = false;
  std::uint64_t packet_id = 0;
  std::uint64_t packet_sequence = 0;
  std::uint64_t trace_id_low = 0;
};

class RecordingSink final : public fe::LogSink {
 public:
  void write(const fe::LogRecord& record) noexcept override {
    Captured c;
    c.level = record.level;
    c.component = record.component;
    c.message = record.message;
    c.code = record.code;
    c.run_id = record.run_id;
    c.plan_run_id = record.plan_run_id;
    c.phase = record.phase;
    c.graph = record.graph;
    c.node = record.node;
    c.config_epoch = record.config_epoch;
    c.has_packet = record.has_packet;
    c.packet_id = record.packet_id;
    c.packet_sequence = record.packet_sequence;
    c.trace_id_low = record.trace_id_low;
    const std::scoped_lock lock(mutex_);
    records_.push_back(std::move(c));
  }
  // The first record whose message is `message`.
  Captured find(const std::string& message) const {
    const std::scoped_lock lock(mutex_);
    for (const Captured& c : records_) {
      if (c.message == message) {
        return c;
      }
    }
    FAIL("no record '" << message << "'");
    return {};
  }
  std::vector<Captured> with_component(const std::string& component) const {
    const std::scoped_lock lock(mutex_);
    std::vector<Captured> out;
    for (const Captured& c : records_) {
      if (c.component == component) {
        out.push_back(c);
      }
    }
    return out;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<Captured> records_;
};

// A forwarding node that logs from start() and process().
fe::GraphRevision logging_graph(fe::NodeRegistry& registry) {
  fe_test::NodeHooks hooks;
  hooks.start = [](fe::LifecycleContext& ctx) {
    ctx.log(fe::LogLevel::Warn, "starting");
    return fe::Status();
  };
  hooks.process = [](fe::ProcessContext& ctx) {
    ctx.log(fe::LogLevel::Warn, "processing");
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe("t.logger", {"in"}, {"out"}), hooks);
  fe::GraphBuilder builder("logged", registry);
  builder.add_node("fwd", "t.logger")
      .add_input("in", {"fwd", "in"})
      .add_output("out", {"fwd", "out"});
  return fe_test::build(builder);
}

fe::Packet traced_packet() {
  fe::Packet packet = fe_test::seq_packet(41);
  packet.header().packet_id = 7;
  packet.header().trace.trace_id_low = 99;
  return packet;
}

}  // namespace

TEST_CASE("process and lifecycle logs carry graph, node, run, epoch and packet context") {
  RecordingSink sink;
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = logging_graph(registry);
  fe::EngineOptions options;
  options.hooks.log_sink = &sink;
  const auto engine = fe_test::make_engine(std::move(options));
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(traced_packet());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot(std::move(request));
  REQUIRE(result.ok());

  const Captured process = sink.find("processing");
  CHECK(process.level == fe::LogLevel::Warn);
  CHECK(process.component == "fwd");
  CHECK(process.graph == "logged");
  CHECK(process.node == "fwd");
  CHECK(process.run_id == result->stats.run_id);
  CHECK(process.run_id != 0);
  CHECK(process.plan_run_id == 0);
  CHECK(process.phase.empty());
  CHECK(process.config_epoch == 1);
  CHECK(process.has_packet);
  CHECK(process.packet_id == 7);
  CHECK(process.packet_sequence == 41);
  CHECK(process.trace_id_low == 99);

  const Captured start = sink.find("starting");
  CHECK(start.graph == "logged");
  CHECK(start.node == "fwd");
  CHECK_FALSE(start.has_packet);
}

TEST_CASE("logs inside a Run Plan phase carry the Run and the phase") {
  RecordingSink sink;
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = logging_graph(registry);
  fe::EngineOptions options;
  options.hooks.log_sink = &sink;
  const auto engine = fe_test::make_engine(std::move(options));
  const fe::Result<fe::RunPlan> plan =
      fe::RunPlanBuilder("plan").set_phase(fe::PhaseKind::Main, graph).build();
  REQUIRE(plan.ok());
  fe::RunRequest request;
  request.inputs[fe::PhaseKind::Main]["in"].push_back(traced_packet());
  const fe::Result<fe::PlanRunResult> result = engine->run_plan(*plan, std::move(request));
  REQUIRE(result.ok());
  REQUIRE(result->outcome == fe::RunOutcome::Succeeded);

  const Captured process = sink.find("processing");
  CHECK(process.plan_run_id == result->run_id);
  CHECK(process.phase == "Main");
  CHECK(process.graph == "logged");
  const Captured start = sink.find("starting");
  CHECK(start.plan_run_id == result->run_id);
  CHECK(start.phase == "Main");

  // The Run's own audit records name the Run, the phase and its graph.
  const std::vector<Captured> run_records = sink.with_component("run");
  bool found = false;
  for (const Captured& c : run_records) {
    found = found || (c.plan_run_id == result->run_id && c.phase == "Main" && c.graph == "logged");
  }
  CHECK(found);
}
