// runs.metrics through the Control API: the node and edge metrics of the graph instance a Run's
// current phase executes, the empty answer when no phase instance is live, and the refusals.
#include <chrono>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control_support.h"
#include "doctest/doctest.h"

namespace {

using fe::text::DocumentKind;
using fe::text::JsonValue;
using fe_test::kAdmin;

JsonValue parse(const std::string& json) {
  fe::Result<JsonValue> value = fe::text::parse_json(json);
  REQUIRE(value.ok());
  return std::move(value).value();
}

JsonValue call(fe::control::ControlPlane& plane, const std::string& command,
               const std::string& args) {
  fe::Result<JsonValue> result = fe::control::dispatch(plane, kAdmin, command, parse(args));
  INFO(command << ": " << result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

std::string with_id(std::uint64_t id) {
  return R"({"id": )" + std::to_string(id) + "}";
}

// Main runs graph "scan" (c.source -> c.sink) as a stream until canceled.
constexpr const char* kStreamingPlan = R"({
  "schemaVersion": 1, "kind": "flowengine.runplan", "name": "streaming",
  "graphs": [ {"file": "scan.json"} ],
  "phases": [ {"kind": "Main", "graph": "scan", "options": {"mode": "ContinuousStream"}} ]
})";

struct Fixture {
  Fixture() {
    fe_test::register_control_types(registry);
    plane = fe_test::make_control(fe_test::control_options(registry));
    fe_test::publish_control_documents(*plane);
    REQUIRE(plane->put_draft(kAdmin, DocumentKind::RunPlan, "streaming", kStreamingPlan).ok());
    const fe::Result<std::uint64_t> published =
        plane->publish(kAdmin, DocumentKind::RunPlan, "streaming");
    INFO(published.status().to_string());
    REQUIRE(published.ok());
  }

  std::uint64_t start(const std::string& args) {
    const JsonValue started = call(*plane, "runs.start", args);
    return started.find("id")->as_uint();
  }
  JsonValue wait(std::uint64_t run) {
    return call(*plane, "runs.wait",
                R"({"id": )" + std::to_string(run) + R"(, "timeoutNs": 30000000000})");
  }

  fe::NodeRegistry registry;
  std::unique_ptr<fe::control::ControlPlane> plane;
};

// No phase instance is live: no phase or graph, no nodes or edges.
void check_idle(const JsonValue& metrics) {
  CHECK(metrics.find("phase")->is_null());
  CHECK(metrics.find("attempt")->is_null());
  CHECK(metrics.find("graph")->is_null());
  CHECK(metrics.find("graphRevision")->is_null());
  CHECK(metrics.find("nodes")->size() == 0);
  CHECK(metrics.find("edges")->size() == 0);
}

}  // namespace

TEST_CASE("runs.metrics: a running Run shows its current phase graph, then nothing once done") {
  Fixture f;
  const std::uint64_t run = f.start(R"({"plan": "streaming"})");
  // runs.get names the current phase before its instance exists: wait for the instance.
  JsonValue metrics;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (true) {
    metrics = call(*f.plane, "runs.metrics", with_id(run));
    const JsonValue* edges = metrics.find("edges");
    if (!metrics.find("phase")->is_null() && edges->size() == 1 &&
        edges->items()[0].find("pushed")->as_uint() > 0) {
      break;
    }
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(metrics.find("phase")->as_string() == "Main");
  CHECK(metrics.find("attempt")->as_uint() == 1);
  CHECK(metrics.find("graph")->as_string() == "scan");
  CHECK(metrics.find("graphRevision")->as_uint() > 0);
  // Shaped like deployments.metrics: the graph's nodes and edges.
  std::set<std::string> nodes;
  for (const JsonValue& node : metrics.find("nodes")->items()) {
    nodes.insert(node.find("id")->as_string());
    CHECK(node.find("warmup") != nullptr);
    CHECK(node.find("deadline") != nullptr);
  }
  CHECK(nodes == std::set<std::string>{"source", "sink"});
  CHECK(metrics.find("edges")->items()[0].find("id")->as_string() == "source.out->sink.in");

  call(*f.plane, "runs.cancel", with_id(run));
  f.wait(run);
  check_idle(call(*f.plane, "runs.metrics", with_id(run)));
}

TEST_CASE("runs.metrics: a finished Run answers without a phase; refusals carry their code") {
  Fixture f;
  const std::uint64_t run = f.start(
      R"({"plan": "batch", "runConfig": {"schemaVersion": 1, "kind": "flowengine.runconfig",
          "inputs": {"Main": {"frames": [{"header": {"sequence": 1}}]}}}})");
  CHECK(f.wait(run).find("outcome")->as_string() == "Succeeded");
  check_idle(call(*f.plane, "runs.metrics", with_id(run)));

  const auto code = [&f](const std::string& args) {
    return fe::control::dispatch(*f.plane, kAdmin, "runs.metrics", parse(args)).status().code();
  };
  CHECK(code(R"({"id": 987654})") == fe::StatusCode::NotFound);
  CHECK(code("{}") == fe::StatusCode::InvalidArgument);
  CHECK(code(R"({"id": 1, "bogus": 1})") == fe::StatusCode::InvalidArgument);
}
