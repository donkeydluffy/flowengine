// fe_text static validation (FR-GRAPH-004), compile report (FR-GRAPH-012) and semantic
// diff (FR-GRAPH-006).
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

using fe::text::Diagnostic;
using fe::text::Severity;
using fe_test::describe;

void populate(fe::NodeRegistry& registry) {
  fe::NodeDescriptor source = describe("t.source", {}, {"out"});
  fe::NodeDescriptor text_source = describe("t.text_source", {}, {"out"});
  text_source.outputs[0].data_type = "test.text";
  fe::NodeDescriptor control = describe("t.control_source", {}, {"cmd"});
  control.outputs[0].traffic_class = fe::TrafficClass::Control;
  fe::NodeDescriptor pass = describe("t.pass", {"in"}, {"out"}, fe::Concurrency::reentrant());
  fe::NodeDescriptor sink = describe("t.sink", {"in"}, {});
  fe::NodeDescriptor blocking = describe("t.blocking", {"in"}, {"out"});
  blocking.may_block = true;
  blocking.thread_model = fe::ThreadModel::NodeManaged;
  fe::NodeDescriptor dedicated =
      describe("t.dedicated", {"in"}, {"out"}, fe::Concurrency::dedicated_thread());
  dedicated.may_block = true;  // runs on its own thread: low-latency domains do not apply
  dedicated.determinism = fe::Determinism::OrderOnly;
  fe::NodeDescriptor gpu = describe("t.gpu", {"in"}, {"out"}, fe::Concurrency::gpu_queue_bound());

  fe::NodeDescriptor configured = describe("t.configured", {"in"}, {"out"});
  fe::ParamSpec threshold;
  threshold.id = "threshold";
  threshold.type = fe::ParamType::Double;
  threshold.min = 0.0;
  threshold.max = 1.0;
  threshold.update_mode = fe::UpdateMode::Hot;
  fe::ParamSpec mode;
  mode.id = "mode";
  mode.type = fe::ParamType::String;  // no default: some layer must set it
  mode.update_mode = fe::UpdateMode::Warm;
  configured.params = {threshold, mode};
  configured.determinism = fe::Determinism::Numeric;
  configured.tolerance = {0.001, 0.0};
  configured.validate_params = [](const fe::ParamSet& values) {
    const auto* m = values.get<std::string>("mode");
    const auto* t = values.get<double>("threshold");
    if (m != nullptr && *m == "strict" && t != nullptr && *t < 0.5) {
      return fe::invalid_argument_error("strict mode needs threshold >= 0.5");
    }
    return fe::Status();
  };

  fe::NodeDescriptor secret = describe("t.secret", {"in"}, {});
  fe::ParamSpec token;
  token.id = "token";
  token.type = fe::ParamType::String;
  token.sensitive = true;
  token.category = fe::ParamCategory::Deployment;
  secret.params = {token};

  fe::NodeDescriptor join = describe("t.join", {"left", "right"}, {"out"});
  fe::InputGroupDescriptor group;
  group.id = "pair";
  group.ports = {"left", "right"};
  group.matchers = {fe::MatcherKind::ZipByOrder};
  group.defaults = fe::InputGroupConfig::zip_by_order();
  join.input_groups.push_back(group);

  for (const fe::NodeDescriptor* d : {&source, &text_source, &control, &pass, &sink, &blocking,
                                      &dedicated, &gpu, &configured, &secret, &join}) {
    fe_test::add_type(registry, *d, {});
  }
}

std::string graph_doc(const std::string& nodes, const std::string& edges,
                      const std::string& extra = {}) {
  return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "g", "nodes": [)" + nodes +
         R"(], "edges": [)" + edges + "]" + extra + "}";
}

const Diagnostic* find(const fe::text::ValidationReport& report, const std::string& code) {
  const auto it = std::find_if(report.diagnostics.begin(), report.diagnostics.end(),
                               [&code](const Diagnostic& d) { return d.code == code; });
  return it != report.diagnostics.end() ? &*it : nullptr;
}

std::string dump(const fe::text::ValidationReport& report) {
  return fe::text::format_diagnostics(report);
}

// Expects a diagnostic `code` with `severity` at `path` (in `document`).
void expect(const fe::text::ValidationReport& report, const std::string& code,
            const std::string& path, Severity severity = Severity::Error,
            const std::string& document = {}) {
  INFO(dump(report));
  const Diagnostic* d = find(report, code);
  REQUIRE(d != nullptr);
  CHECK(d->path == path);
  CHECK(d->severity == severity);
  CHECK(d->document == document);
}

struct Fixture {
  fe::NodeRegistry registry;
  fe::text::ValidationOptions options;

  Fixture() {
    populate(registry);
    options.registry = &registry;
  }

  fe::text::ValidationReport validate(const std::string& text) const {
    return fe::text::validate_document(text, options);
  }
};

const std::string kValidNodes =
    R"({"id": "a", "type": "t.source"}, {"id": "p", "type": "t.pass"}, {"id": "s", "type": "t.sink"})";
const std::string kValidEdges =
    R"({"from": "a.out", "to": "p.in"}, {"from": "p.out", "to": "s.in"})";

}  // namespace

TEST_CASE("a valid graph has no diagnostics") {
  Fixture f;
  const fe::text::ValidationReport report = f.validate(graph_doc(kValidNodes, kValidEdges));
  INFO(dump(report));
  CHECK(report.ok());
  CHECK(report.diagnostics.empty());
  REQUIRE(report.kind.has_value());
  CHECK(*report.kind == fe::text::DocumentKind::Graph);
}

TEST_CASE("syntax and document structure") {
  Fixture f;
  fe::text::ValidationReport report = f.validate("{\n  \"schemaVersion\": 1,\n  \"kind\" \"x\"}");
  expect(report, "json.syntax", "line 3, column 10");
  CHECK_FALSE(report.kind.has_value());

  report = f.validate(R"({"schemaVersion": 3, "kind": "flowengine.graph", "name": "g"})");
  expect(report, "document.version", "$.schemaVersion");
  report = f.validate(R"({"schemaVersion": 1, "kind": "flowengine.gruph", "name": "g"})");
  expect(report, "document.kind", "$.kind");
  report = f.validate(graph_doc(R"({"id": "a", "type": "t.source", "domian": "x"})", ""));
  expect(report, "document.schema", "$.nodes[0].domian");
}

TEST_CASE("ports and types") {
  Fixture f;
  fe::text::ValidationReport report = f.validate(graph_doc(
      R"({"id": "a", "type": "t.text_source"}, {"id": "b", "type": "t.source"},
         {"id": "s", "type": "t.sink"}, {"id": "u", "type": "t.sink"}, {"id": "c", "type": "t.control_source"},
         {"id": "v", "type": "t.sink"})",
      R"({"from": "a.out", "to": "s.in"}, {"from": "b.nope", "to": "u.in"},
         {"from": "b.out", "to": "v.in"}, {"from": "c.cmd", "to": "v.in", "options": {"policy": "DropOldest"}})"));
  expect(report, "graph.port-type", "$.edges[0]");
  expect(report, "graph.port-ref", "$.edges[1]");
  expect(report, "graph.edge-options", "$.edges[3].options");
  CHECK(find(report, "graph.port-type")->message.find("not compatible with input type") !=
        std::string::npos);

  report = f.validate(graph_doc(
      R"({"id": "a", "type": "t.source"}, {"id": "b", "type": "t.source"}, {"id": "s", "type": "t.sink"},
         {"id": "j", "type": "t.join"})",
      R"({"from": "a.out", "to": "s.in"}, {"from": "b.out", "to": "s.in"}, {"from": "a.out", "to": "j.left"})"));
  expect(report, "graph.fan-in", "$.nodes[2]");
  expect(report, "graph.required-input", "$.nodes[3]");
}

TEST_CASE("parameters and secrets across layers") {
  Fixture f;
  const std::string nodes =
      R"({"id": "a", "type": "t.source"}, {"id": "c", "type": "t.configured", "config": {"threshold": 2}},
         {"id": "k", "type": "t.secret"})";
  const std::string edges = R"({"from": "a.out", "to": "c.in"}, {"from": "c.out", "to": "k.in"})";
  fe::text::ValidationReport report = f.validate(graph_doc(nodes, edges));
  expect(report, "graph.params", "$.nodes[1].config");             // 2 > max 1
  expect(report, "params.missing-required", "$.nodes[1].config");  // mode
  CHECK(find(report, "params.missing-required")->message.find("'mode'") != std::string::npos);

  // Layers: the deployment sets mode and the secret; a run config names unknown things.
  fe::text::DeploymentDocument deployment;
  deployment.profile.params["c"].set("mode", fe::ParamValue{std::string("strict")});
  deployment.profile.params["k"].set("token", fe::ParamValue{fe::SecretRef{"db-token"}});
  deployment.profile.params["ghost"].set("x", fe::ParamValue{true});
  fe::text::RunConfigDocument run_config;
  run_config.params["c"].set("threshold", fe::ParamValue{0.25});
  run_config.params["c"].set("speed", fe::ParamValue{std::int64_t{1}});
  run_config.params["k"].set("token", fe::ParamValue{std::string("plain-text")});
  f.options.deployment = &deployment;
  f.options.run_config = &run_config;
  report =
      f.validate(graph_doc(R"({"id": "a", "type": "t.source"}, {"id": "c", "type": "t.configured"},
                                   {"id": "k", "type": "t.secret"})",
                           edges));
  expect(report, "params.unknown-node", "$.params.ghost", Severity::Error, "deployment");
  expect(report, "params.unknown-param", "$.params.c.speed", Severity::Error, "run-config");
  expect(report, "params.invalid", "$.params.k.token", Severity::Error, "run-config");
  CHECK(find(report, "params.invalid")->message.find("sensitive") != std::string::npos);
  // strict + 0.25 (run config over graph) fails the type's semantic validator.
  expect(report, "params.validator", "$.nodes[1].config");
  CHECK(find(report, "params.missing-required") == nullptr);

  // Secret references are checked against what the target can resolve.
  run_config.params.erase("k");
  run_config.params["c"].erase("speed");
  run_config.params["c"].set("threshold", fe::ParamValue{0.75});
  deployment.profile.params.erase("ghost");
  f.options.known_secrets = std::vector<std::string>{"other"};
  report =
      f.validate(graph_doc(R"({"id": "a", "type": "t.source"}, {"id": "c", "type": "t.configured"},
                                   {"id": "k", "type": "t.secret"})",
                           edges));
  expect(report, "params.secret-unknown", "$.params.k.token", Severity::Error, "deployment");
  CHECK(find(report, "params.secret-unknown")->message.find("db-token") != std::string::npos);
  f.options.known_secrets = std::vector<std::string>{"db-token"};
  report =
      f.validate(graph_doc(R"({"id": "a", "type": "t.source"}, {"id": "c", "type": "t.configured"},
                                   {"id": "k", "type": "t.secret"})",
                           edges));
  INFO(dump(report));
  CHECK(report.ok());
}

TEST_CASE("input groups, cycles and budgets") {
  Fixture f;
  fe::text::ValidationReport report = f.validate(graph_doc(
      R"({"id": "a", "type": "t.source"}, {"id": "b", "type": "t.source"},
         {"id": "j", "type": "t.join", "inputGroups": {"pair": {"matcher": "AnyInput"}}})",
      R"({"from": "a.out", "to": "j.left"}, {"from": "b.out", "to": "j.right"})"));
  expect(report, "graph.input-group", "$.nodes[2].inputGroups");

  report =
      f.validate(graph_doc(R"({"id": "p", "type": "t.pass"}, {"id": "q", "type": "t.pass"})",
                           R"({"from": "p.out", "to": "q.in"}, {"from": "q.out", "to": "p.in"})"));
  expect(report, "graph.cycle", "$.edges");

  report = f.validate(graph_doc(
      R"({"id": "a", "type": "t.source"}, {"id": "b", "type": "t.source"}, {"id": "j", "type": "t.join"})",
      R"({"from": "a.out", "to": "j.left"}, {"from": "b.out", "to": "j.right"})",
      R"(, "matcherBudget": {"maxPackets": 1})"));
  expect(report, "graph.matcher-budget", "$.matcherBudget");

  f.options.queue_memory_budget = 1000;
  report = f.validate(graph_doc(kValidNodes, kValidEdges));
  expect(report, "budget.queue-memory", "$.edges");
  CHECK(find(report, "budget.queue-memory")->message.find("536870912 bytes") != std::string::npos);
}

TEST_CASE("platform capabilities and execution domains") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  deployment.domains.push_back(
      fe_test::domain_spec("rt", 2, true, 0, fe::PlacementMode::Automatic));
  deployment.domains.push_back(
      fe_test::domain_spec("pinned", 1, false, 0, fe::PlacementMode::Restrict));
  deployment.domains.push_back(
      fe_test::domain_spec("bad name", 0, false, 0, fe::PlacementMode::Prefer));
  deployment.domains.push_back(
      fe_test::domain_spec("rt", 1, false, 0, fe::PlacementMode::Automatic));
  const std::string nodes =
      R"({"id": "a", "type": "t.source", "domain": "io"}, {"id": "b", "type": "t.blocking", "domain": "rt"},
         {"id": "d", "type": "t.dedicated", "domain": "rt"}, {"id": "g", "type": "t.gpu"},
         {"id": "s", "type": "t.sink"}, {"id": "x", "type": "t.unknown"})";
  const std::string edges = R"({"from": "a.out", "to": "b.in"}, {"from": "b.out", "to": "d.in"},
                               {"from": "d.out", "to": "g.in"}, {"from": "g.out", "to": "s.in"})";

  // Without a deployment, an undefined domain is a warning (the engine may define it).
  fe::text::ValidationReport report = f.validate(graph_doc(nodes, edges));
  expect(report, "domain.unknown", "$.nodes[0].domain", Severity::Warning);
  expect(report, "graph.node-type", "$.nodes[5].type");
  expect(report, "platform.gpu-queue", "$.nodes[3].type", Severity::Info);
  expect(report, "domain.dedicated-thread", "$.nodes[2].domain", Severity::Info);

  f.options.deployment = &deployment;
  // A target that supports Automatic placement only.
  f.options.capabilities.placement_prefer = false;
  f.options.capabilities.placement_restrict = false;
  report = f.validate(graph_doc(nodes, edges));
  expect(report, "domain.unknown", "$.nodes[0].domain");
  expect(report, "domain.blocking-on-low-latency", "$.nodes[1].domain");
  expect(report, "platform.placement-unsupported", "$.executionDomains[1].placement",
         Severity::Error, "deployment");
  CHECK(
      std::count_if(report.diagnostics.begin(), report.diagnostics.end(), [](const Diagnostic& d) {
        return d.code == "platform.placement-unsupported";
      }) == 2);  // Restrict and Prefer
  // One problem per domain (as Engine::create() reports it), plus the duplicate name.
  CHECK(std::count_if(report.diagnostics.begin(), report.diagnostics.end(),
                      [](const Diagnostic& d) { return d.code == "domain.invalid"; }) == 2);
  // Only the blocking node on the low-latency domain: the DedicatedThread node "d" (which
  // also may block) gets its own thread, as Engine::instantiate() decides.
  CHECK(std::count_if(
            report.diagnostics.begin(), report.diagnostics.end(),
            [](const Diagnostic& d) { return d.code == "domain.blocking-on-low-latency"; }) == 1);

  // A platform that supports Restrict accepts it.
  f.options.capabilities.placement_restrict = true;
  f.options.capabilities.placement_prefer = true;
  report = f.validate(graph_doc(kValidNodes, kValidEdges));
  CHECK(find(report, "platform.placement-unsupported") == nullptr);

  // A deployment document validated on its own (for an Automatic-only target).
  f.options = {};
  f.options.registry = &f.registry;
  f.options.capabilities = fe::EngineCapabilities{};
  report = f.validate(*fe::text::save_deployment(deployment));
  REQUIRE(report.kind.has_value());
  CHECK(*report.kind == fe::text::DocumentKind::Deployment);
  expect(report, "platform.placement-unsupported", "$.executionDomains[1].placement");
}

TEST_CASE("CPU placement in deployments: degradation warnings, QoS and selector checks") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  fe::ExecutionDomainOptions degraded =
      fe_test::domain_spec("rt", 1, false, 0, fe::PlacementMode::Restrict);
  degraded.cpus.core_class = fe::CoreClass::Performance;
  degraded.on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
  degraded.qos = fe::ThreadQos::High;
  fe::ExecutionDomainOptions bad =
      fe_test::domain_spec("bad", 1, false, 0, fe::PlacementMode::Prefer);
  bad.cpus.logical_cpus = {1, 2};
  bad.cpus.exclude = {2};
  fe::ExecutionDomainOptions selector_on_automatic =
      fe_test::domain_spec("auto", 1, false, 0, fe::PlacementMode::Automatic);
  selector_on_automatic.cpus.physical_cores = 2;
  fe::ExecutionDomainOptions shared =
      fe_test::domain_spec("default", 2, false, 0, fe::PlacementMode::Restrict);
  deployment.domains = {degraded, bad, selector_on_automatic, shared};
  f.options.capabilities = fe::EngineCapabilities{};  // Automatic only, no QoS

  fe::text::ValidationReport report = f.validate(*fe::text::save_deployment(deployment));
  expect(report, "platform.placement-degraded", "$.executionDomains[0].placement",
         Severity::Warning);
  expect(report, "platform.qos-unsupported", "$.executionDomains[0].qos", Severity::Warning);
  CHECK(find(report, "platform.placement-degraded")->message.find("DegradeToPrefer") !=
        std::string::npos);
  std::vector<std::string> invalid;
  for (const Diagnostic& d : report.diagnostics) {
    if (d.code == "domain.invalid") {
      invalid.push_back(d.path + ": " + d.message);
    }
  }
  INFO(dump(report));
  REQUIRE(invalid.size() == 3);
  CHECK(invalid[0].find("$.executionDomains[1]: execution domain 'bad': CPU 2 is both") == 0);
  CHECK(invalid[1].find("a CPU selector needs Prefer or Restrict") != std::string::npos);
  CHECK(invalid[2].find("NFR-PERF-005") != std::string::npos);

  // A target that binds and applies QoS: no platform diagnostics.
  f.options.capabilities.placement_prefer = true;
  f.options.capabilities.placement_restrict = true;
  f.options.capabilities.thread_qos = true;
  report = f.validate(*fe::text::save_deployment(deployment));
  CHECK(find(report, "platform.placement-degraded") == nullptr);
  CHECK(find(report, "platform.qos-unsupported") == nullptr);
}

TEST_CASE("NUMA memory hints in deployments: errors under Fail, warnings when degraded") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  fe::ExecutionDomainOptions strict =
      fe_test::domain_spec("strict", 1, false, 0, fe::PlacementMode::Prefer);
  strict.cpus.logical_cpus = {0};
  strict.memory.policy = fe::NumaPolicy::FollowDomain;
  fe::ExecutionDomainOptions degraded =
      fe_test::domain_spec("degraded", 1, false, 0, fe::PlacementMode::Automatic);
  degraded.memory = {fe::NumaPolicy::Node, {1}, fe::NumaFailurePolicy::DegradeToPrefer};
  fe::ExecutionDomainOptions automatic =
      fe_test::domain_spec("automatic", 1, false, 0, fe::PlacementMode::Automatic);
  automatic.memory.policy = fe::NumaPolicy::FollowDomain;
  deployment.domains = {strict, degraded, automatic};
  f.options.capabilities.placement_prefer = true;
  f.options.capabilities.numa_placement = false;

  fe::text::ValidationReport report = f.validate(*fe::text::save_deployment(deployment));
  INFO(dump(report));
  expect(report, "platform.numa-unsupported", "$.executionDomains[0].memory", Severity::Error);
  expect(report, "platform.numa-degraded", "$.executionDomains[1].memory", Severity::Warning);
  CHECK(find(report, "platform.numa-degraded")->message.find("DegradeToPrefer") !=
        std::string::npos);
  // FollowDomain on an Automatic domain has no CPUs to follow.
  expect(report, "domain.invalid", "$.executionDomains[2]");

  f.options.capabilities.numa_placement = true;
  report = f.validate(*fe::text::save_deployment(deployment));
  CHECK(find(report, "platform.numa-unsupported") == nullptr);
  CHECK(find(report, "platform.numa-degraded") == nullptr);
}

TEST_CASE("Run Plans: graph references, phases, bindings and inputs") {
  Fixture f;
  const std::string graph_a = graph_doc(kValidNodes, kValidEdges);
  const std::string graph_b = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "h",
    "nodes": [{"id": "s", "type": "t.sink"}], "inputs": [{"name": "in", "to": "s.in"}]})";
  const auto plan = [&](const std::string& phases, const std::string& bindings) {
    return R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" +
           graph_a + "," + graph_b + R"(], "phases": [)" + phases + R"(], "bindings": [)" +
           bindings + "]}";
  };

  fe::text::ValidationReport report =
      f.validate(plan(R"({"kind": "Main", "graph": "g"}, {"kind": "Finalize", "graph": "h"})", ""));
  INFO(dump(report));
  CHECK(report.ok());
  expect(report, "plan.unfed-input", "$.phases[1]", Severity::Warning);

  report = f.validate(plan(R"({"kind": "Main", "graph": "nope"})", ""));
  expect(report, "plan.graph-ref", "$.phases[0].graph");

  report = f.validate(plan(R"({"kind": "Cleanup", "graph": "g"})", ""));
  expect(report, "plan.phase", "$.phases");

  // Artifact contract mismatch (state / artifact versions) and an unknown producer value.
  report = f.validate(plan(
      R"({"kind": "Main", "graph": "g", "options": {"artifacts": [{"name": "m", "type": "acme.model", "schemaVersion": 2}]}},
         {"kind": "Finalize", "graph": "h"})",
      R"({"kind": "Artifact", "from": "Main", "source": "m", "to": "Finalize", "target": "m",
          "artifactType": "acme.model", "schemaVersion": 1, "storage": "Memory"},
         {"kind": "Value", "from": "Main", "source": "nope", "to": "Finalize", "target": "v"},
         {"kind": "Packets", "from": "Main", "source": "x", "to": "Finalize", "target": "in"})"));
  INFO(dump(report));
  expect(report, "plan.binding", "$.bindings[0]");
  CHECK(find(report, "plan.binding")->message.find("v1") != std::string::npos);
  CHECK(std::count_if(report.diagnostics.begin(), report.diagnostics.end(),
                      [](const Diagnostic& d) { return d.code == "plan.binding"; }) == 3);

  // Run config inputs must name a planned phase, an existing input and no bound input.
  fe::text::RunConfigDocument run_config;
  run_config.inputs[fe::PhaseKind::Prepare]["x"] = {};
  run_config.inputs[fe::PhaseKind::Finalize]["nope"] = {};
  run_config.inputs[fe::PhaseKind::Finalize]["in"] = {};
  f.options.run_config = &run_config;
  report =
      f.validate(plan(R"({"kind": "Main", "graph": "g"}, {"kind": "Finalize", "graph": "h"})", ""));
  expect(report, "runconfig.unknown-phase", "$.inputs.Prepare", Severity::Error, "run-config");
  expect(report, "runconfig.unknown-input", "$.inputs.Finalize.nope", Severity::Error,
         "run-config");
  CHECK(find(report, "plan.unfed-input") == nullptr);

  fe::NodeDescriptor producer = describe("t.producer", {}, {"out"});
  fe_test::add_type(f.registry, producer, {});
  const std::string graph_c = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "c",
    "nodes": [{"id": "s", "type": "t.producer"}], "outputs": [{"name": "o", "from": "s.out"}]})";
  run_config.inputs.erase(fe::PhaseKind::Prepare);
  run_config.inputs[fe::PhaseKind::Finalize].erase("nope");
  report = f.validate(
      R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" + graph_c +
      "," + graph_b +
      R"(], "phases": [{"kind": "Main", "graph": "c"}, {"kind": "Finalize", "graph": "h"}],
                      "bindings": [{"kind": "Packets", "from": "Main", "source": "o", "to": "Finalize", "target": "in"}]})");
  expect(report, "runconfig.bound-input", "$.inputs.Finalize.in", Severity::Error, "run-config");
}

TEST_CASE("graphs and plans built in C++ validate through their documents") {
  Fixture f;
  fe::GraphBuilder builder("g", f.registry);
  builder.add_node("a", "t.source").add_node("s", "t.sink").connect({"a", "out"}, {"s", "in"});
  fe::NodeOptions io;
  io.domain = "io";
  builder.add_node("b", "t.source", io).connect({"b", "out"}, {"s", "in"});
  // Fan-in on a Single port: build() fails, so validate the buildable part instead.
  fe::GraphBuilder ok("g", f.registry);
  ok.add_node("a", "t.source", io).add_node("s", "t.sink").connect({"a", "out"}, {"s", "in"});
  const fe::GraphRevision graph = *ok.build();
  fe::text::ValidationReport report = fe::text::validate_graph(graph, f.options);
  expect(report, "domain.unknown", "$.nodes[0].domain", Severity::Warning);

  fe::EdgeOptions coalesce = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Coalesce, 2);
  coalesce.coalesce = [](const fe::Packet& queued, const fe::Packet&) {
    return fe::Result<fe::Packet>(queued);
  };
  fe::GraphBuilder merged("m", f.registry);
  merged.add_node("a", "t.source")
      .add_node("s", "t.sink")
      .connect({"a", "out"}, {"s", "in"}, coalesce);
  report = fe::text::validate_graph(*merged.build(), f.options);
  expect(report, "document.schema", "$");

  fe::RunPlanBuilder plan("p");
  plan.set_phase(fe::PhaseKind::Main, graph);
  report = fe::text::validate_run_plan(*plan.build(), f.options);
  INFO(dump(report));
  CHECK(report.ok());
}

TEST_CASE("diagnostics render as text and JSON") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  deployment.profile.params["ghost"].set("x", fe::ParamValue{true});
  f.options.deployment = &deployment;
  const fe::text::ValidationReport report =
      f.validate(graph_doc(kValidNodes + R"(, {"id": "z", "type": "t.nope"})", kValidEdges));
  const std::string text = fe::text::format_diagnostics(report);
  CHECK(text.find("error graph.node-type $.nodes[3].type: graph 'g': node 'z'") !=
        std::string::npos);
  CHECK(text.find("error params.unknown-node deployment:$.params.ghost: ") != std::string::npos);
  const fe::text::JsonValue json = fe::text::diagnostics_to_json(report);
  CHECK_FALSE(json.find("ok")->as_bool());
  CHECK(json.find("errors")->as_int() == 2);
  CHECK(json.find("kind")->as_string() == "flowengine.graph");
  const fe::text::JsonValue& first = json.find("diagnostics")->items()[0];
  CHECK(first.find("severity")->as_string() == "error");
  CHECK(first.find("path")->as_string() == "$.nodes[3].type");
  CHECK(fe::text::severity_name(Severity::Warning) == "warning");
}

TEST_CASE("the compile report covers boundaries, copies, budgets, bottlenecks and params") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  deployment.domains.push_back(
      fe_test::domain_spec("rt", 4, true, 0, fe::PlacementMode::Automatic));
  // A memory hint a target without a NUMA placement API cannot place.
  deployment.domains.back().memory = {
      fe::NumaPolicy::Node, {0}, fe::NumaFailurePolicy::DegradeToPrefer};
  f.options.capabilities.numa_placement = false;
  f.options.deployment = &deployment;
  const std::string text = graph_doc(
      R"({"id": "a", "type": "t.source"}, {"id": "p", "type": "t.pass"},
         {"id": "b", "type": "t.blocking", "domain": "rt", "allowBlockingOnLowLatency": true},
         {"id": "d", "type": "t.dedicated", "domain": "rt"}, {"id": "c", "type": "t.configured", "config": {"mode": "x", "threshold": 0.5}},
         {"id": "s", "type": "t.sink"}, {"id": "s2", "type": "t.sink"})",
      R"({"from": "a.out", "to": "p.in", "options": {"policy": "SpillToDisk", "maxPackets": 2}},
         {"from": "p.out", "to": "b.in"}, {"from": "p.out", "to": "d.in"},
         {"from": "b.out", "to": "s.in"}, {"from": "d.out", "to": "c.in"}, {"from": "c.out", "to": "s2.in"})");
  const fe::text::CompileReport report = fe::text::compile_report(text, f.options);
  INFO(fe::text::format_diagnostics(report.validation));
  REQUIRE(report.validation.ok());
  REQUIRE(report.graphs.size() == 1);
  const fe::text::GraphReport& g = report.graphs[0];
  CHECK(g.nodes == 7);
  CHECK(g.edges == 6);
  CHECK(g.boundaries.empty());
  const auto placed = [&g](const std::string& node) {
    return std::find_if(g.placements.begin(), g.placements.end(),
                        [&node](const fe::text::ReportPlacement& p) { return p.node == node; });
  };
  CHECK(placed("d")->domain == "dedicated:d");
  CHECK(placed("b")->domain == "rt");
  CHECK(placed("p")->max_concurrency == 0);
  CHECK(placed("s")->max_concurrency == 1);
  // What the domain's CPU placement covers (FR-CPU-008).
  CHECK(placed("b")->thread_model == fe::ThreadModel::NodeManaged);
  CHECK(placed("b")->guarantee == fe::PlacementGuarantee::EntryThread);
  CHECK(placed("p")->thread_model == fe::ThreadModel::EngineManaged);
  CHECK(placed("p")->guarantee == fe::PlacementGuarantee::AllThreads);
  // Declared non-determinism and the tolerance replay comparison applies (NFR-DET-002).
  CHECK(placed("p")->determinism == fe::Determinism::Deterministic);
  CHECK(placed("d")->determinism == fe::Determinism::OrderOnly);
  CHECK(placed("c")->determinism == fe::Determinism::Numeric);
  CHECK(placed("c")->tolerance.abs == 0.001);

  const auto has_copy = [&g](const std::string& kind, const std::string& where) {
    return std::any_of(g.copies.begin(), g.copies.end(), [&](const fe::text::ReportCopy& c) {
      return c.kind == kind && c.where == where;
    });
  };
  CHECK(has_copy("fan-out", "p.out"));
  CHECK(has_copy("spill", "a.out->p.in"));
  CHECK(g.queue_packets == 2 + (5 * 16));
  CHECK(g.spill_packets == 4096);
  CHECK(g.matcher_demand.max_packets == 6);  // one per node with an input

  const auto bottleneck = [&g](const std::string& node) {
    return std::any_of(g.bottlenecks.begin(), g.bottlenecks.end(),
                       [&node](const fe::text::ReportBottleneck& b) { return b.node == node; });
  };
  CHECK(bottleneck("d"));
  CHECK(bottleneck("c"));
  CHECK_FALSE(bottleneck("p"));  // Reentrant
  CHECK_FALSE(bottleneck("a"));  // source
  CHECK(std::any_of(g.domain_conflicts.begin(), g.domain_conflicts.end(), [](const std::string& c) {
    return c.find("'b' may block on low-latency domain 'rt'") != std::string::npos;
  }));
  CHECK(std::any_of(g.domain_conflicts.begin(), g.domain_conflicts.end(), [](const std::string& c) {
    return c.find("'d' is DedicatedThread") != std::string::npos;
  }));
  CHECK(std::any_of(g.domain_conflicts.begin(), g.domain_conflicts.end(), [](const std::string& c) {
    return c.find(
               "'b' runs on domain 'rt', whose NUMA memory hint (Node) the target platform "
               "does not support (DegradeToPrefer)") != std::string::npos;
  }));
  REQUIRE(g.non_hot_params.size() == 1);
  CHECK(g.non_hot_params[0].param == "mode");
  CHECK(g.non_hot_params[0].mode == fe::UpdateMode::Warm);

  const std::string rendered = fe::text::format_report(report);
  CHECK(rendered.find("execution boundaries: none") != std::string::npos);
  CHECK(rendered.find("spill a.out->p.in") != std::string::npos);
  CHECK(rendered.find("c.mode (Warm, Runtime)") != std::string::npos);
  CHECK(rendered.find("remote bandwidth: none") != std::string::npos);
  CHECK(rendered.find("b (t.blocking) on rt, InstanceSerial (max 1), NodeManaged threads: "
                      "placement covers the entry thread only") != std::string::npos);
  CHECK(rendered.find("EngineManaged threads: placement covers all threads (Thread Service)") !=
        std::string::npos);
  CHECK(rendered.find("c (t.configured) on default, ") != std::string::npos);
  CHECK(rendered.find("outputs Numeric (abs=0.001 rel=0) in replay comparison") !=
        std::string::npos);
  CHECK(rendered.find("outputs OrderOnly in replay comparison") != std::string::npos);
  const fe::text::JsonValue json = fe::text::report_to_json(report);
  const fe::text::JsonValue& graph = json.find("graphs")->items()[0];
  CHECK(graph.find("queueBudget")->find("spillPackets")->as_int() == 4096);
  bool listed = false;
  for (const fe::text::JsonValue& p : graph.find("placements")->items()) {
    if (p.find("node")->as_string() == "b") {
      listed = true;
      CHECK(p.find("threadModel")->as_string() == "NodeManaged");
      CHECK(p.find("placementGuarantee")->as_string() == "EntryThread");
    } else if (p.find("node")->as_string() == "p") {
      CHECK(p.find("threadModel")->as_string() == "EngineManaged");
      CHECK(p.find("placementGuarantee")->as_string() == "AllThreads");
      CHECK(p.find("determinism")->as_string() == "Deterministic");
    } else if (p.find("node")->as_string() == "c") {
      CHECK(p.find("determinism")->as_string() == "Numeric");
      CHECK(p.find("tolerance")->find("abs")->as_double() == 0.001);
      CHECK(p.find("tolerance")->find("rel")->as_double() == 0.0);
    }
  }
  CHECK(listed);
  CHECK(graph.find("bottlenecks")->size() == g.bottlenecks.size());
  CHECK(json.find("validation")->find("ok")->as_bool());

  // A document with errors gets no report.
  const fe::text::CompileReport failed =
      fe::text::compile_report(graph_doc(R"({"id": "x", "type": "t.nope"})", ""), f.options);
  CHECK_FALSE(failed.validation.ok());
  CHECK(failed.graphs.empty());
}

TEST_CASE("semantic diff of graphs ignores form and matches by identity") {
  const std::string a = graph_doc(
      R"({"id": "a", "type": "t.source", "config": {"x": 1}}, {"id": "s", "type": "t.sink"})",
      R"({"from": "a.out", "to": "s.in"})");
  // Same content: other member order, explicit defaults, other formatting.
  const std::string same = R"({"kind": "flowengine.graph", "name": "g", "schemaVersion": 1,
    "edges": [{"to": "s.in", "from": "a.out"}],
    "nodes": [{"type": "t.source", "id": "a", "config": {"x": 1}, "priority": 0, "domain": ""},
              {"id": "s", "type": "t.sink", "lifecycle": {"action": "Fail"}}]})";
  fe::Result<std::vector<fe::text::DiffEntry>> entries = fe::text::diff_documents(a, same);
  INFO(entries.status().to_string());
  REQUIRE(entries.ok());
  CHECK(entries->empty());

  const std::string b = graph_doc(
      R"({"id": "s", "type": "t.sink", "domain": "io"},
         {"id": "a", "type": "t.source2", "config": {"x": 2}, "inputGroups": {"default": {"matcher": "AnyInput"}}},
         {"id": "n", "type": "t.sink"})",
      R"({"from": "a.out", "to": "s.in", "options": {"maxPackets": 4}}, {"from": "a.out", "to": "n.in"})",
      R"(, "outputs": [{"name": "o", "from": "a.out"}])");
  entries = fe::text::diff_documents(a, b);
  REQUIRE(entries.ok());
  const std::string text = fe::text::format_diff(*entries);
  INFO(text);
  CHECK(text.find("~ node     nodes[a].type: \"t.source\" -> \"t.source2\"") != std::string::npos);
  CHECK(text.find("~ param    nodes[a].config.x: 1 -> 2") != std::string::npos);
  CHECK(text.find("+ matcher  nodes[a].inputGroups.default:") != std::string::npos);
  CHECK(text.find("~ domain   nodes[s].domain: \"\" -> \"io\"") != std::string::npos);
  CHECK(text.find("+ node     nodes[n]:") != std::string::npos);
  CHECK(text.find("+ edge     edges[a.out->n.in]:") != std::string::npos);
  CHECK(text.find("+ edge     edges[a.out->s.in].options:") != std::string::npos);
  CHECK(text.find("+ output   outputs[o]:") != std::string::npos);
  CHECK(entries->size() == 8);
  const fe::text::JsonValue json = fe::text::diff_to_json(*entries);
  CHECK(json.find("differences")->as_int() == 8);
  CHECK_FALSE(json.find("identical")->as_bool());
  CHECK(json.find("entries")->items()[0].find("change")->as_string() == "changed");
}

TEST_CASE("semantic diff of plans and deployments") {
  const std::string graph = graph_doc(R"({"id": "a", "type": "t.source"})", "");
  const auto plan = [&graph](const std::string& phases, const std::string& bindings) {
    return R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" +
           graph + R"(], "phases": [)" + phases + R"(], "bindings": [)" + bindings + "]}";
  };
  fe::Result<std::vector<fe::text::DiffEntry>> entries = fe::text::diff_documents(
      plan(R"({"kind": "Main", "graph": "g"})", ""),
      plan(
          R"({"kind": "Main", "graph": "g", "options": {"mode": "FiniteBatch"}}, {"kind": "Cleanup", "graph": "g"})",
          R"({"kind": "Value", "from": "Main", "source": "k", "to": "Cleanup", "target": "k", "required": false})"));
  REQUIRE(entries.ok());
  const std::string text = fe::text::format_diff(*entries);
  INFO(text);
  CHECK(text.find("~ phase    phases[Main].options.mode: \"SingleShot\" -> \"FiniteBatch\"") !=
        std::string::npos);
  CHECK(text.find("+ phase    phases[Cleanup]:") != std::string::npos);
  CHECK(text.find("+ binding  bindings[Value:Cleanup:k]:") != std::string::npos);

  const std::string changed_graph = plan(R"({"kind": "Main", "graph": "g"})", "");
  std::string other = changed_graph;
  other.replace(other.find("t.source"), 8, "t.other");
  entries = fe::text::diff_documents(changed_graph, other);
  REQUIRE(entries.ok());
  REQUIRE(entries->size() == 1);
  CHECK((*entries)[0].path == "graphs[g].nodes[a].type");
  CHECK((*entries)[0].category == "node");

  fe::text::DeploymentDocument before;
  before.profile.params["n"].set("p", fe::ParamValue{1.0});
  before.domains.push_back(fe_test::domain_spec("io", 2, false, 0, fe::PlacementMode::Automatic));
  fe::text::DeploymentDocument after = before;
  after.profile.params["n"].set("p", fe::ParamValue{2.0});
  after.domains[0].workers = 4;
  entries = fe::text::diff_documents(*fe::text::save_deployment(before),
                                     *fe::text::save_deployment(after));
  REQUIRE(entries.ok());
  REQUIRE(entries->size() == 2);
  CHECK((*entries)[0].category == "param");
  CHECK((*entries)[1].category == "domain");
  CHECK((*entries)[1].path == "executionDomains[io].workers");

  const fe::Status mismatch =
      fe::text::diff_documents(graph, *fe::text::save_deployment(before)).status();
  CHECK(mismatch.message().find("cannot compare a flowengine.graph document") != std::string::npos);
  CHECK(fe::text::diff_documents("{", graph).status().message().find("first document: line 1") ==
        0);
  CHECK(fe::text::diff_change_name(fe::text::DiffChange::Added) == "added");
}

TEST_CASE("Run Plans: only graphs that phases run are instantiated") {
  Fixture f;
  // "u" is run by no phase: its nodes are never configured or placed, and layers cannot
  // configure them (Engine::start_run() looks at phase graphs only).
  const std::string used = graph_doc(kValidNodes, kValidEdges);
  const std::string unused = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "u",
    "nodes": [{"id": "c", "type": "t.configured", "domain": "nowhere"}, {"id": "a2", "type": "t.source"}],
    "edges": [{"from": "a2.out", "to": "c.in"}]})";
  const std::string plan =
      R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" + used +
      "," + unused + R"(], "phases": [{"kind": "Main", "graph": "g"}]})";
  fe::text::ValidationReport report = f.validate(plan);
  INFO(dump(report));
  CHECK(report.ok());
  expect(report, "plan.unused-graph", "$.graphs[1]", Severity::Warning);
  CHECK(find(report, "params.missing-required") == nullptr);
  CHECK(find(report, "domain.unknown") == nullptr);

  fe::text::RunConfigDocument run_config;
  run_config.params["c"].set("mode", fe::ParamValue{std::string("x")});
  f.options.run_config = &run_config;
  report = f.validate(plan);
  expect(report, "params.unknown-node", "$.params.c", Severity::Error, "run-config");

  // An unused graph must still build: the plan loads every graph.
  const std::string broken = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "u",
    "nodes": [{"id": "x", "type": "t.nope"}]})";
  f.options.run_config = nullptr;
  report =
      f.validate(R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" +
                 used + "," + broken + R"(], "phases": [{"kind": "Main", "graph": "g"}]})");
  expect(report, "graph.node-type", "$.graphs[1].nodes[0].type");
}

TEST_CASE("the built-in default domain and nested kinds are checked as the engine does") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  deployment.default_domain_workers = 1000;
  f.options.deployment = &deployment;
  fe::text::ValidationReport report = f.validate(graph_doc(kValidNodes, kValidEdges));
  expect(report, "domain.invalid", "$.defaultDomainWorkers", Severity::Error, "deployment");
  deployment.domains.push_back(
      fe_test::domain_spec("default", 2, false, 0, fe::PlacementMode::Automatic));
  report = f.validate(graph_doc(kValidNodes, kValidEdges));  // the named domain replaces it
  INFO(dump(report));
  CHECK(report.ok());

  // A "kind" or "schemaVersion" inside the document is not the document header.
  f.options = {};
  f.options.registry = &f.registry;
  report = f.validate(R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p",
    "phases": [{"kind": "Bogus", "graph": "g"}]})");
  expect(report, "document.schema", "$.phases[0].kind");
  report = f.validate(R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p",
    "graphs": [{"schemaVersion": 2, "kind": "flowengine.graph", "name": "g"}]})");
  expect(report, "document.version", "$.graphs[0].schemaVersion");
}

TEST_CASE("an invalid domain named default replaces the built-in one") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  deployment.default_domain_workers = 1000;  // unused: a domain named "default" exists
  deployment.domains.push_back(
      fe_test::domain_spec("default", 0, false, 0, fe::PlacementMode::Automatic));
  f.options.deployment = &deployment;
  const fe::text::ValidationReport report = f.validate(graph_doc(kValidNodes, kValidEdges));
  expect(report, "domain.invalid", "$.executionDomains[0]", Severity::Error, "deployment");
  CHECK(std::count_if(report.diagnostics.begin(), report.diagnostics.end(),
                      [](const Diagnostic& d) { return d.code == "domain.invalid"; }) == 1);
}

TEST_CASE("process and remote boundaries: validation and the compile report") {
  Fixture f;
  const auto add = [&f](const char* type, fe::NodeOrigin origin) {
    REQUIRE(f.registry
                .register_node(
                    describe(type, {"in"}, {"out"}), [] { return std::unique_ptr<fe::Node>(); },
                    std::move(origin))
                .ok());
  };
  add("t.remote", {fe::NodeHosting::RemoteHost, "10.0.0.5:7000", true});
  add("t.hosted", {fe::NodeHosting::ProcessHost, "/opt/acme/libacme.so", false});
  fe::NodeOrigin signed_plugin{fe::NodeHosting::Plugin, "/opt/acme/libplugin.so", false};
  signed_plugin.signature = "signed (Acme, team ABCDE12345)";
  add("t.plugin", std::move(signed_plugin));
  const std::string text = graph_doc(
      R"({"id": "a", "type": "t.source"}, {"id": "r", "type": "t.remote"},
         {"id": "h", "type": "t.hosted"}, {"id": "g", "type": "t.plugin"},
         {"id": "s", "type": "t.sink"})",
      R"({"from": "a.out", "to": "r.in"}, {"from": "r.out", "to": "h.in"},
         {"from": "h.out", "to": "g.in"}, {"from": "g.out", "to": "s.in"})");

  SUBCASE("the report lists every boundary, its crossings and the expected bandwidth") {
    const fe::text::CompileReport report = fe::text::compile_report(text, f.options);
    INFO(fe::text::format_diagnostics(report.validation));
    REQUIRE(report.validation.ok());
    const fe::text::GraphReport& g = report.graphs.at(0);
    REQUIRE(g.boundaries.size() == 3);
    const fe::text::ReportBoundary& remote = g.boundaries[0];
    CHECK(remote.node == "r");
    CHECK(remote.hosting == fe::NodeHosting::RemoteHost);
    CHECK(remote.location == "10.0.0.5:7000");
    CHECK(remote.network == "trusted network");
    CHECK(remote.crosses ==
          std::vector<std::string>{"process", "network", "serialization", "trust"});
    CHECK(remote.crossings == std::vector<std::string>{"a.out->r.in", "r.out->h.in"});
    CHECK(remote.bandwidth_bytes_per_s == 0);
    CHECK(remote.bandwidth.find("unknown") == 0);
    const fe::text::ReportBoundary& hosted = g.boundaries[1];
    CHECK(hosted.hosting == fe::NodeHosting::ProcessHost);
    CHECK(hosted.crosses == std::vector<std::string>{"process", "serialization", "trust"});
    CHECK(hosted.network.empty());
    const fe::text::ReportBoundary& plugin = g.boundaries[2];
    CHECK(plugin.hosting == fe::NodeHosting::Plugin);
    CHECK(plugin.crosses == std::vector<std::string>{"trust"});
    CHECK(plugin.crossings.empty());
    CHECK(plugin.signature == "signed (Acme, team ABCDE12345)");
    CHECK(hosted.signature == "unchecked");
    CHECK(remote.signature.empty());
    // Every crossing of a process or remote boundary is a serialization point.
    const auto serialized = [&g](const std::string& where) {
      return std::count_if(g.copies.begin(), g.copies.end(), [&](const fe::text::ReportCopy& c) {
        return c.kind == "serialization" && c.where == where;
      });
    };
    CHECK(serialized("a.out->r.in") == 1);
    CHECK(serialized("r.out->h.in") == 2);  // leaves the remote host, enters the plugin host
    CHECK(serialized("g.out->s.in") == 0);

    const std::string rendered = fe::text::format_report(report);
    CHECK(rendered.find("r (t.remote) remote 10.0.0.5:7000 [trusted network]: process, network, "
                        "serialization, trust; crossed by a.out->r.in, r.out->h.in") !=
          std::string::npos);
    CHECK(rendered.find("remote bandwidth:\n    r at 10.0.0.5:7000: unknown") != std::string::npos);
    const fe::text::JsonValue json = fe::text::report_to_json(report);
    const fe::text::JsonValue& graph = json.find("graphs")->items()[0];
    CHECK(graph.find("boundaries")->size() == 3);
    CHECK(graph.find("boundaries")->items()[0].find("hosting")->as_string() == "remote");
    CHECK(graph.find("boundaries")->items()[0].find("signature") == nullptr);
    CHECK(graph.find("boundaries")->items()[1].find("signature")->as_string() == "unchecked");
    CHECK(graph.find("boundaries")->items()[2].find("signature")->as_string() ==
          "signed (Acme, team ABCDE12345)");
    CHECK(rendered.find("g (t.plugin) plugin /opt/acme/libplugin.so [signature: signed (Acme, team "
                        "ABCDE12345)]: trust") != std::string::npos);
    CHECK(graph.find("remoteBandwidth")->size() == 1);
  }

  SUBCASE("a remote node needs its peer in the deployment") {
    fe::text::DeploymentDocument deployment;
    f.options.deployment = &deployment;
    fe::text::ValidationReport report = f.validate(text);
    const Diagnostic* undeclared = find(report, "remote.endpoint-undeclared");
    REQUIRE(undeclared != nullptr);
    CHECK(undeclared->path == "$.nodes[1].type");
    CHECK(undeclared->message.find("remote peer '10.0.0.5:7000'") != std::string::npos);

    // Declared but not trusted: connecting would refuse a non-loopback endpoint.
    fe::text::RemotePeerSpec peer;
    peer.endpoint = "10.0.0.5:7000";
    deployment.remote_peers.push_back(peer);
    report = f.validate(text);
    CHECK(find(report, "remote.endpoint-undeclared") == nullptr);
    const Diagnostic* untrusted = find(report, "remote.untrusted-endpoint");
    REQUIRE(untrusted != nullptr);
    CHECK(untrusted->document == "deployment");
    CHECK(untrusted->path == "$.remotePeers[0].endpoint");

    // Trusted, with a declared rate: valid, and the report uses the rate.
    deployment.remote_peers[0].trusted_network = true;
    deployment.remote_peers[0].max_bandwidth_bytes_per_s = 1'000'000;
    report = f.validate(text);
    INFO(fe::text::format_diagnostics(report));
    CHECK(report.ok());
    const fe::text::CompileReport compiled = fe::text::compile_report(text, f.options);
    REQUIRE(compiled.graphs.size() == 1);
    CHECK(compiled.graphs[0].boundaries[0].bandwidth_bytes_per_s == 1'000'000);
    CHECK(compiled.graphs[0].boundaries[0].bandwidth.find("at most 1000000 bytes/s") == 0);
  }

  SUBCASE("a deployment's peers: endpoints, duplicates and the loopback rule") {
    const fe::text::ValidationReport report = f.validate(
        R"({"schemaVersion": 1, "kind": "flowengine.deployment", "remotePeers": [
             {"endpoint": "10.0.0.5"}, {"endpoint": "127.0.0.1:7000"},
             {"endpoint": "127.0.0.1:7000"}, {"endpoint": "gpu-host:7000"},
             {"endpoint": "[::1]:7001"}]})");
    std::vector<std::string> found;
    for (const Diagnostic& d : report.diagnostics) {
      found.push_back(d.code + " " + d.path);
    }
    CHECK(found == std::vector<std::string>{"remote.endpoint $.remotePeers[0].endpoint",
                                            "remote.endpoint $.remotePeers[2].endpoint",
                                            "remote.untrusted-endpoint $.remotePeers[3].endpoint"});
  }
}

TEST_CASE("the resource budget of a deployment against plugin hosts and remote peers") {
  Fixture f;
  const auto add = [&f](const char* type, const char* library, std::uint64_t memory,
                        std::uint64_t cpu, std::uint64_t processes) {
    fe::NodeOrigin origin{fe::NodeHosting::ProcessHost, library, false};
    origin.max_memory_bytes = memory;
    origin.max_cpu_millicores = cpu;
    origin.max_processes = processes;
    REQUIRE(f.registry
                .register_node(
                    describe(type, {"in"}, {"out"}), [] { return std::unique_ptr<fe::Node>(); },
                    std::move(origin))
                .ok());
  };
  constexpr std::uint64_t kGiB = std::uint64_t{1} << 30U;
  // Two types of one host count once.
  add("t.a1", "/opt/a/liba.so", kGiB, 1000, 64);
  add("t.a2", "/opt/a/liba.so", kGiB, 1000, 64);
  add("t.b", "/opt/b/libb.so", 2 * kGiB, 0, 32);
  fe::text::DeploymentDocument deployment;
  f.options.deployment = &deployment;
  const std::string graph = graph_doc(kValidNodes, kValidEdges);

  SUBCASE("no budget, or one the requests fit: no diagnostics") {
    fe::text::ValidationReport report = f.validate(graph);
    INFO(dump(report));
    CHECK(report.diagnostics.empty());
    deployment.budget.memory_bytes = 3 * kGiB;
    deployment.budget.processes = 96;
    report = f.validate(graph);
    INFO(dump(report));
    CHECK(report.diagnostics.empty());
    CHECK(fe::text::check_resource_budget(deployment, f.registry).empty());
  }
  SUBCASE("a sum above the budget lists every contributor") {
    deployment.budget.memory_bytes = 2 * kGiB;
    const fe::text::ValidationReport report = f.validate(graph);
    expect(report, "budget.resource-exceeded", "$.resourceBudget.memoryBytes", Severity::Error,
           "deployment");
    const std::string& message = find(report, "budget.resource-exceeded")->message;
    CHECK(message.find("memory budget of 2147483648 bytes") != std::string::npos);
    CHECK(message.find("request 3221225472 bytes together") != std::string::npos);
    CHECK(message.find("plugin host for '/opt/a/liba.so' 1073741824 bytes") != std::string::npos);
    CHECK(message.find("plugin host for '/opt/b/libb.so' 2147483648 bytes") != std::string::npos);
  }
  SUBCASE("a host without a limit cannot be counted under a budget") {
    deployment.budget.cpu_millicores = 8000;
    const std::vector<Diagnostic> issues = fe::text::check_resource_budget(deployment, f.registry);
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].code == "budget.resource-unbounded");
    CHECK(issues[0].path == "$.resourceBudget.cpuMillicores");
    CHECK(issues[0].message.find("plugin host for '/opt/b/libb.so' set(s) no cpu limit") !=
          std::string::npos);
    CHECK(issues[0].message.find("liba") == std::string::npos);
  }
  SUBCASE("remote peers count against the bandwidth budget; the document itself validates") {
    fe::text::RemotePeerSpec fast;
    fast.endpoint = "127.0.0.1:7000";
    fast.max_bandwidth_bytes_per_s = 80'000'000;
    fe::text::RemotePeerSpec slow = fast;
    slow.endpoint = "127.0.0.1:7001";
    slow.max_bandwidth_bytes_per_s = 40'000'000;
    deployment.remote_peers = {fast, slow};
    deployment.budget.bandwidth_bytes_per_s = 100'000'000;
    f.options.deployment = nullptr;
    const fe::Result<std::string> text = fe::text::save_deployment(deployment);
    REQUIRE(text.ok());
    fe::text::ValidationReport report = f.validate(*text);
    expect(report, "budget.resource-exceeded", "$.resourceBudget.bandwidthBytesPerS");
    CHECK(find(report, "budget.resource-exceeded")
              ->message.find("remote peer '127.0.0.1:7001' 40000000 bytes/s") != std::string::npos);
    deployment.remote_peers[1].max_bandwidth_bytes_per_s = 0;
    report = f.validate(*fe::text::save_deployment(deployment));
    expect(report, "budget.resource-unbounded", "$.resourceBudget.bandwidthBytesPerS");
  }
}

TEST_CASE("phase activation: a node on a domain inactive in its phase is reported") {
  Fixture f;
  fe::text::DeploymentDocument deployment;
  fe::ExecutionDomainOptions post = fe_test::domain("post", 1);
  post.active_phases = {fe::PhaseKind::Finalize, fe::PhaseKind::Cleanup};
  deployment.domains = {post};
  f.options.deployment = &deployment;
  const auto graph = [](const std::string& name) {
    return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": ")" + name +
           R"(", "nodes": [{"id": "a", "type": "t.source", "domain": "post"}, {"id": "s", "type": "t.sink"}],
           "edges": [{"from": "a.out", "to": "s.in"}]})";
  };
  const auto plan = [&graph](const std::string& phases) {
    return R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" +
           graph("m") + "," + graph("f") + R"(], "phases": [)" + phases + "]}";
  };

  // Main runs graph "m": its node may not run on "post".
  fe::text::ValidationReport report =
      f.validate(plan(R"({"kind": "Main", "graph": "m"}, {"kind": "Finalize", "graph": "f"})"));
  expect(report, "domain.inactive-phase", "$.graphs[0].nodes[0].domain");
  CHECK(find(report, "domain.inactive-phase")->message ==
        "node 'a' must run in phase Main: execution domain 'post' is active only in Run phase(s) "
        "Finalize, Cleanup, not in phase Main");
  CHECK(std::count_if(report.diagnostics.begin(), report.diagnostics.end(),
                      [](const Diagnostic& d) { return d.code == "domain.inactive-phase"; }) ==
        1);  // graph "f" runs in Finalize only

  // Finalize and Cleanup only: valid, and the compile report lists the phase restriction.
  const std::string valid =
      plan(R"({"kind": "Finalize", "graph": "f"}, {"kind": "Cleanup", "graph": "m"})");
  report = f.validate(valid);
  INFO(dump(report));
  CHECK(report.ok());
  const fe::text::CompileReport compiled = fe::text::compile_report(valid, f.options);
  REQUIRE(compiled.graphs.size() == 2);
  const std::vector<std::string>& conflicts = compiled.graphs[0].domain_conflicts;
  CHECK(std::any_of(conflicts.begin(), conflicts.end(), [](const std::string& c) {
    return c ==
           "node 'a' runs on domain 'post', active only in phase(s) Finalize, Cleanup (parked, "
           "with its CPUs released, in the other phases and outside Runs)";
  }));

  // A graph document runs outside a Run unless a plan uses it: a warning.
  report = f.validate(graph("g"));
  expect(report, "domain.inactive-phase", "$.nodes[0].domain", Severity::Warning);
  CHECK(report.ok());

  // The deployment's own declaration is checked as validate_execution_domain() checks it.
  deployment.domains[0].active_phases = {fe::PhaseKind::Main, fe::PhaseKind::Main};
  report = f.validate(graph("g"));
  expect(report, "domain.invalid", "$.executionDomains[0]", Severity::Error, "deployment");
}
