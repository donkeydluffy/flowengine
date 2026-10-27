// fe_text documents: graph, Run Plan, deployment and run-config load/save round trips,
// schemaVersion and unknown-field handling, precise error paths.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/custom_matcher.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/reference_nodes.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"
#include "text/tables.h"

namespace {

using fe_test::describe;

fe::ParamSpec param(std::string id, fe::ParamType type) {
  fe::ParamSpec spec;
  spec.id = std::move(id);
  spec.type = type;
  spec.update_mode = fe::UpdateMode::Hot;
  return spec;
}

// Node types covering parameters of every type, declared Input Groups and traffic classes.
void populate(fe::NodeRegistry& registry) {
  fe::NodeDescriptor source = describe("t.source", {}, {"out"});
  fe::NodeDescriptor preview = describe("t.preview", {}, {"frame"});
  preview.outputs[0].traffic_class = fe::TrafficClass::Preview;
  fe::NodeDescriptor sink = describe("t.sink", {"in"}, {});
  sink.inputs[0].fan_in = fe::FanIn::Merge;

  fe::NodeDescriptor all = describe("t.all", {"in"}, {"out"});
  all.params = {param("b", fe::ParamType::Bool),         param("i", fe::ParamType::Int),
                param("d", fe::ParamType::Double),       param("s", fe::ParamType::String),
                param("ia", fe::ParamType::IntArray),    param("da", fe::ParamType::DoubleArray),
                param("sa", fe::ParamType::StringArray), param("e", fe::ParamType::Enum)};
  all.params.back().enum_values = {"fast", "slow"};
  fe::ParamSpec token = param("token", fe::ParamType::String);
  token.sensitive = true;
  all.params.push_back(token);
  for (fe::ParamSpec& spec : all.params) {
    spec.update_mode = spec.sensitive ? fe::UpdateMode::Cold : fe::UpdateMode::Hot;
  }

  fe::NodeDescriptor join = describe("t.join", {"primary", "other", "side"}, {"out", "late"});
  fe::InputGroupDescriptor group;
  group.id = "sync";
  group.ports = {"primary", "other", "side"};
  group.matchers = {fe::MatcherKind::NearestTimestamp, fe::MatcherKind::ZipByOrder};
  group.defaults = fe::InputGroupConfig::nearest_timestamp("primary", 1000);
  join.input_groups.push_back(group);

  for (const fe::NodeDescriptor* d : {&source, &preview, &sink, &all, &join}) {
    fe_test::add_type(registry, *d, {});
  }
}

fe::text::LoadOptions with(const fe::NodeRegistry& registry) {
  fe::text::LoadOptions options;
  options.registry = &registry;
  return options;
}

fe::GraphRevision rich_graph(const fe::NodeRegistry& registry) {
  fe::NodeOptions all;
  all.domain = "io";
  all.priority = -3;
  all.allow_blocking_on_low_latency = true;
  all.activation_timeout_ns = 5'000'000;
  all.activation_timeout_policy = fe::ActivationTimeoutPolicy::Drop;
  all.lifecycle.prepare_ns = 7;
  all.lifecycle.freeze_ns = 11;
  all.lifecycle.action = fe::TimeoutAction::Warn;
  all.matcher_budget = {8, 1 << 20};
  all.deadline = fe::DeadlineHint{5'000'000, fe::DeadlineMissPolicy::Degrade};
  REQUIRE(all.params.set_string("label", "café \"quoted\"").ok());
  REQUIRE(all.params.set_int("n", -1).ok());
  REQUIRE(all.params.set_double("ratio", 0.25).ok());
  REQUIRE(all.params.set_bool("flag", true).ok());
  all.config.set("b", fe::ParamValue{true})
      .set("i", fe::ParamValue{std::int64_t{-9223372036854775807 - 1}})
      .set("d", fe::ParamValue{2.0})
      .set("s", fe::ParamValue{std::string("text")})
      .set("ia", fe::ParamValue{std::vector<std::int64_t>{1, 2, 3}})
      .set("da", fe::ParamValue{std::vector<double>{}})
      .set("sa", fe::ParamValue{std::vector<std::string>{"x", "y"}})
      .set("e", fe::ParamValue{std::string("slow")})
      .set("token", fe::ParamValue{fe::SecretRef{"db-token"}});

  fe::NodeOptions join;
  fe::InputGroupConfig sync = fe::InputGroupConfig::nearest_timestamp("primary", 250);
  sync.roles = {{"side", fe::PortRole::Side}, {"other", fe::PortRole::Required}};
  sync.timeout_ns = 1'000'000;
  sync.missing = fe::MissingPolicy::UseDefault;
  sync.late = fe::LatePolicy::SideOutput;
  sync.late_output_port = "late";
  sync.timestamp_field = fe::PacketField::metadata("t");
  sync.max_packets = 32;
  fe::Packet fallback;
  fallback.header().sequence = 9;
  fallback.header().flags = fe::PacketFlags::Partial;
  REQUIRE(fallback.metadata().set_int("value", 0).ok());
  sync.defaults.push_back({"other", fallback});
  join.input_groups["sync"] = sync;

  fe::EdgeOptions spill = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::SpillToDisk, 4);
  spill.spill.max_packets = 100;
  fe::EdgeOptions sample = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Sample, 2);
  sample.sample_every = 3;
  sample.latency_budget_ns = 2'000'000;

  fe::GraphBuilder builder("rich", registry);
  builder.add_node("src", "t.source")
      .add_node("prev", "t.preview")
      .add_node("all", "t.all", all)
      .add_node("join", "t.join", join)
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"all", "in"}, spill)
      .connect({"all", "out"}, {"join", "primary"})
      .connect({"src", "out"}, {"join", "other"}, sample)
      .connect({"prev", "frame"}, {"join", "side"})
      .connect({"join", "out"}, {"sink", "in"})
      .add_input("extra", {"sink", "in"})
      .add_output("result", {"join", "out"},
                  fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2))
      .set_matcher_budget({1000, 0});
  fe::Result<fe::GraphRevision> graph = builder.build();
  INFO(graph.status().to_string());
  REQUIRE(graph.ok());
  return *graph;
}

std::string saved(const fe::GraphRevision& graph) {
  fe::Result<std::string> text = fe::text::save_graph(graph);
  INFO(text.status().to_string());
  REQUIRE(text.ok());
  return *text;
}

}  // namespace

TEST_CASE("a graph survives save -> load -> save unchanged") {
  fe::NodeRegistry registry;
  populate(registry);
  const fe::GraphRevision graph = rich_graph(registry);
  const std::string text = saved(graph);

  fe::Result<fe::GraphRevision> loaded = fe::text::load_graph(text, with(registry));
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(saved(*loaded) == text);

  // Semantic content.
  REQUIRE(loaded->nodes().size() == graph.nodes().size());
  for (std::size_t i = 0; i < graph.nodes().size(); ++i) {
    const fe::GraphNode& a = graph.nodes()[i];
    const fe::GraphNode& b = loaded->nodes()[i];
    CHECK(a.id == b.id);
    CHECK(a.type_id == b.type_id);
    CHECK(a.options.config == b.options.config);
    CHECK(a.options.domain == b.options.domain);
    CHECK(a.options.priority == b.options.priority);
    CHECK(a.options.lifecycle.freeze_ns == b.options.lifecycle.freeze_ns);
    CHECK(a.options.params.entries() == b.options.params.entries());
    REQUIRE(a.options.deadline.has_value() == b.options.deadline.has_value());
    if (a.options.deadline.has_value()) {
      CHECK(a.options.deadline->budget_ns == b.options.deadline->budget_ns);
      CHECK(a.options.deadline->on_miss == b.options.deadline->on_miss);
    }
    CHECK(a.input_groups.size() == b.input_groups.size());
  }
  const fe::GraphNode* join = loaded->find_node("join");
  REQUIRE(join != nullptr);
  const fe::InputGroupConfig& sync = join->input_groups[0].config;
  CHECK(sync.matcher == fe::MatcherKind::NearestTimestamp);
  CHECK(sync.tolerance_ns == 250);
  CHECK(sync.role_of("side") == fe::PortRole::Side);
  CHECK(sync.timestamp_field.key == "t");
  REQUIRE(sync.defaults.size() == 1);
  CHECK(sync.defaults[0].packet.header().sequence == 9);
  CHECK(sync.defaults[0].packet.has_flag(fe::PacketFlags::Partial));
  REQUIRE(loaded->edges().size() == graph.edges().size());
  for (std::size_t i = 0; i < graph.edges().size(); ++i) {
    CHECK(loaded->edges()[i].id == graph.edges()[i].id);
    CHECK(loaded->edges()[i].options.policy == graph.edges()[i].options.policy);
    CHECK(loaded->edges()[i].options.max_packets == graph.edges()[i].options.max_packets);
    CHECK(loaded->edges()[i].options.spill.max_packets ==
          graph.edges()[i].options.spill.max_packets);
    CHECK(loaded->edges()[i].options.sample_every == graph.edges()[i].options.sample_every);
    CHECK(loaded->edges()[i].options.latency_budget_ns ==
          graph.edges()[i].options.latency_budget_ns);
  }
  CHECK(loaded->matcher_budget().max_packets == 1000);
  CHECK(loaded->inputs()[0].name == "extra");
  CHECK(loaded->outputs()[0].options.max_packets == 2);

  // Canonical form: scenario-default edge options are omitted, the secret appears by name.
  const fe::text::JsonValue doc = *fe::text::parse_json(text);
  CHECK(doc.find("schemaVersion")->as_int() == 1);
  CHECK(doc.find("kind")->as_string() == "flowengine.graph");
  const fe::text::JsonValue& edges = *doc.find("edges");
  CHECK(edges.items()[1].find("options") == nullptr);  // Data -> Block 16
  CHECK(edges.items()[3].find("options") == nullptr);  // Preview -> LatestOnly 1
  CHECK(edges.items()[0].find("options")->find("policy")->as_string() == "SpillToDisk");
  // Deadline Hint (FR-QOS-003): a node's override and an edge budget; absent when unset.
  CHECK(edges.items()[2].find("options")->find("latencyBudgetNs")->as_int() == 2'000'000);
  CHECK(edges.items()[0].find("options")->find("latencyBudgetNs") == nullptr);
  const fe::text::JsonValue& nodes = *doc.find("nodes");
  CHECK(nodes.items()[2].find("deadline")->find("budgetNs")->as_int() == 5'000'000);
  CHECK(nodes.items()[2].find("deadline")->find("onMiss")->as_string() == "Degrade");
  CHECK(nodes.items()[0].find("deadline") == nullptr);
  CHECK(text.find("\"token\": {\n          \"secretRef\": \"db-token\"") != std::string::npos);
  CHECK(text.find("\"da\": {\n          \"type\": \"DoubleArray\"") != std::string::npos);
  CHECK(text.find("\"d\": 2.0") != std::string::npos);
}

TEST_CASE("a Custom matcher selection survives save -> load -> save") {
  fe::NodeRegistry registry;
  fe::NodeDescriptor pair = describe("t.pair", {"left", "right"}, {});
  fe::InputGroupDescriptor group;
  group.id = "pair";
  group.ports = {"left", "right"};
  group.matchers = {fe::MatcherKind::Custom, fe::MatcherKind::ZipByOrder};
  group.defaults = fe::InputGroupConfig::zip_by_order();
  fe::CustomMatcherType type;
  type.id = "by-key";
  type.factory = [](const fe::InputGroupConfig&) -> fe::Result<std::unique_ptr<fe::CustomMatcher>> {
    return fe::Status(fe::StatusCode::Unimplemented, "not instantiated in this test");
  };
  group.custom_matchers = {type};
  pair.input_groups = {group};
  fe_test::add_type(registry, pair, {});

  fe::NodeOptions options;
  fe::InputGroupConfig custom = fe::InputGroupConfig::custom("by-key");
  REQUIRE(custom.custom_params.set_string("field", "frame_id").ok());
  custom.max_packets = 16;
  options.input_groups["pair"] = custom;
  fe::GraphBuilder builder("custom", registry);
  builder.add_node("p", "t.pair", options)
      .add_input("l", {"p", "left"})
      .add_input("r", {"p", "right"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const std::string text = saved(graph);
  CHECK(text.find("\"matcher\": \"Custom\"") != std::string::npos);
  CHECK(text.find("\"customMatcher\": \"by-key\"") != std::string::npos);

  fe::Result<fe::GraphRevision> loaded = fe::text::load_graph(text, with(registry));
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(saved(*loaded) == text);
  const fe::InputGroupConfig& config = loaded->find_node("p")->input_groups[0].config;
  CHECK(config.matcher == fe::MatcherKind::Custom);
  CHECK(config.custom_matcher == "by-key");
  CHECK(*config.custom_params.get<std::string>("field") == "frame_id");
  CHECK(config.max_packets == 16);

  std::string unknown = text;
  unknown.replace(unknown.find("by-key"), 6, "by-tag");
  const fe::Status status = fe::text::load_graph(unknown, with(registry)).status();
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message().find("custom matcher 'by-tag' is not provided by the node type") !=
        std::string::npos);
}

TEST_CASE("parameter values cover every ParamValue alternative") {
  const std::vector<fe::ParamValue> values = {
      fe::ParamValue{false},
      fe::ParamValue{std::int64_t{42}},
      fe::ParamValue{0.5},
      fe::ParamValue{std::string("x")},
      fe::ParamValue{std::vector<std::int64_t>{}},
      fe::ParamValue{std::vector<std::int64_t>{-1, 2}},
      fe::ParamValue{std::vector<double>{1.0, 2.5}},
      fe::ParamValue{std::vector<std::string>{}},
      fe::ParamValue{std::vector<std::string>{"a"}},
      fe::ParamValue{fe::SecretRef{"key"}},
  };
  for (const fe::ParamValue& value : values) {
    const fe::text::JsonValue json = fe::text::param_value_to_json(value);
    INFO(fe::text::write_json(json, {0}));
    fe::Result<fe::ParamValue> back =
        fe::text::param_value_from_json(*fe::text::parse_json(fe::text::write_json(json)));
    REQUIRE(back.ok());
    CHECK(*back == value);
  }
  // Typed forms and literal ambiguity.
  CHECK(*fe::text::param_value_from_json(
            *fe::text::parse_json(R"({"type": "Double", "value": 3})")) == fe::ParamValue{3.0});
  const auto empty = fe::text::param_value_from_json(*fe::text::parse_json("[]"));
  CHECK(empty.status().message().find("empty array has no type") != std::string::npos);
  CHECK_FALSE(fe::text::param_value_from_json(*fe::text::parse_json("[1, \"a\"]")).ok());
  CHECK_FALSE(fe::text::param_value_from_json(*fe::text::parse_json("18446744073709551615")).ok());
  CHECK_FALSE(
      fe::text::param_value_from_json(*fe::text::parse_json(R"({"secretRef": "a", "x": 1})")).ok());
}

TEST_CASE("graph values are converted to the declared parameter types") {
  fe::NodeRegistry registry;
  populate(registry);
  const std::string text = R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "g",
    "nodes": [
      {"id": "src", "type": "t.source"},
      {"id": "all", "type": "t.all",
       "config": {"d": 3, "da": [1, 2], "ia": [], "sa": [], "token": {"secretRef": "t"}}},
      {"id": "sink", "type": "t.sink"}],
    "edges": [{"from": "src.out", "to": "all.in"}, {"from": "all.out", "to": "sink.in"}]
  })";
  fe::Result<fe::GraphRevision> graph = fe::text::load_graph(text, with(registry));
  INFO(graph.status().to_string());
  REQUIRE(graph.ok());
  const fe::ParamSet& config = graph->find_node("all")->options.config;
  CHECK(*config.get<double>("d") == 3.0);
  CHECK(*config.get<std::vector<double>>("da") == std::vector<double>{1.0, 2.0});
  CHECK(config.get<std::vector<std::int64_t>>("ia")->empty());
  CHECK(config.get<std::vector<std::string>>("sa")->empty());
}

TEST_CASE("documents are rejected with precise paths") {
  fe::NodeRegistry registry;
  populate(registry);
  const auto load = [&](const std::string& text) {
    return fe::text::load_graph(text, with(registry)).status();
  };
  const std::string head = R"("schemaVersion": 1, "kind": "flowengine.graph", "name": "g")";

  fe::Status status = load(R"({"schemaVersion": 2, "kind": "flowengine.graph", "name": "g"})");
  CHECK(status.code() == fe::StatusCode::FailedPrecondition);
  CHECK(status.message() == "$.schemaVersion: unsupported schemaVersion 2 (this release reads 1)");

  status = load(R"({"kind": "flowengine.graph", "name": "g"})");
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message() == "$: missing required field \"schemaVersion\"");

  status = load(R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "g"})");
  CHECK(status.message().find("$.kind: expected \"flowengine.graph\"") == 0);

  status = load("{" + head + R"(, "nodes": [{"id": "a", "tpye": "t.source"}]})");
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message().find("$.nodes[0]: missing required field \"type\"") == 0);

  status = load("{" + head + R"(, "nodes": [{"id": "a", "type": "t.source", "colour": 1}]})");
  CHECK(status.message() == "$.nodes[0].colour: unknown field \"colour\"");

  status = load("{" + head +
                R"(, "nodes": [{"id": "a", "type": "t.source"}, {"id": "b", "type": "t.nope"}]})");
  CHECK(status.code() == fe::StatusCode::NotFound);
  CHECK(status.message().find(
            "$.nodes[1].type: graph 'g': node 'b': node type 't.nope' is not registered") == 0);

  status = load(
      "{" + head +
      R"(, "nodes": [{"id": "a", "type": "t.source"}], "edges": [{"from": "a", "to": "b.in"}]})");
  CHECK(status.message().find("$.edges[0].from: expected \"<node>.<port>\"") == 0);

  status = load(
      "{" + head +
      R"(, "nodes": [{"id": "a", "type": "t.source"}, {"id": "b", "type": "t.sink"}], "edges": [{"from": "a.out", "to": "b.in", "options": {"policy": "Sometimes"}}]})");
  CHECK(status.message().find("$.edges[0].options.policy: expected one of Block, DropOldest") == 0);

  status = load(
      "{" + head +
      R"(, "nodes": [{"id": "a", "type": "t.source"}, {"id": "b", "type": "t.sink"}], "edges": [{"from": "a.out", "to": "b.nope"}]})");
  CHECK(status.code() == fe::StatusCode::NotFound);
  CHECK(status.message().find("$.edges[0]: ") == 0);

  status = load("{" + head + R"(, "nodes": [{"id": "a", "type": "t.all", "config": {"i": "x"}}]})");
  CHECK(status.message().find("$.nodes[0].config: ") == 0);

  status = load(
      "{" + head +
      R"(, "nodes": [{"id": "a", "type": "t.sink", "deadline": {"budgetNs": 5, "onMiss": "Later"}}]})");
  CHECK(status.message().find("$.nodes[0].deadline.onMiss: expected one of Continue, Drop") == 0);
  status = load("{" + head +
                R"(, "nodes": [{"id": "a", "type": "t.sink", "deadline": {"budgetNs": -5}}]})");
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message().find("the deadline budget must not be negative") != std::string::npos);
  status = load(
      "{" + head +
      R"(, "nodes": [{"id": "a", "type": "t.source"}, {"id": "b", "type": "t.sink"}], "edges": [{"from": "a.out", "to": "b.in", "options": {"latencyBudgetNs": -1}}]})");
  CHECK(status.message().find("latency_budget_ns must not be negative") != std::string::npos);

  status = load("{" + head + R"(, "nodes": {}})");
  CHECK(status.message() == "$.nodes: expected an array, found an object");

  status = load("{" + head + R"(, "matcherBudget": {"maxPackets": -1}})");
  CHECK(status.message().find("$.matcherBudget.maxPackets: expected a non-negative integer") == 0);

  status = load("[1]");
  CHECK(status.message() == "$: expected an object, found an array");
  status = load("{\n" + head + ",\n  \"nodes\": [,]}");
  CHECK(status.message().find("line 3, column 13") == 0);
}

TEST_CASE("content text cannot represent is refused when saving") {
  fe::NodeRegistry registry;
  populate(registry);
  fe::EdgeOptions coalesce = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Coalesce, 4);
  coalesce.coalesce = [](const fe::Packet& queued, const fe::Packet&) {
    return fe::Result<fe::Packet>(queued);
  };
  fe::GraphBuilder builder("g", registry);
  builder.add_node("a", "t.source")
      .add_node("b", "t.sink")
      .connect({"a", "out"}, {"b", "in"}, coalesce);
  fe::Result<std::string> text = fe::text::save_graph(*builder.build());
  CHECK(text.status().message() ==
        "$.edges[0].options: a coalesce function cannot be represented in text");

  fe::BufferPoolOptions pool_options;
  pool_options.size_classes.push_back({64, 1, 0});
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(pool_options);
  REQUIRE(pool.ok());
  fe::Result<fe::WritableLease> lease = pool->acquire(8);
  REQUIRE(lease.ok());
  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(std::move(*lease).publish())).ok());
  fe::text::RunConfigDocument run_config;
  run_config.inputs[fe::PhaseKind::Main]["in"].push_back(packet);
  CHECK(fe::text::save_run_config(run_config).status().message() ==
        "$.inputs.Main.in[0]: packet payloads cannot be represented in text");
}

TEST_CASE("deployment placement fields are checked when loading") {
  const auto load = [](const std::string& domain) {
    return fe::text::load_deployment(
        R"({"schemaVersion": 1, "kind": "flowengine.deployment", "executionDomains": [)" + domain +
        "]}");
  };
  CHECK(load(R"({"name": "rt", "placement": "Restrict", "cpus": {"logicalCpus": [0, 1]}})").ok());
  CHECK(load(R"({"name": "rt", "cpus": {"logicalCpus": [-1]}})").status().message() ==
        "$.executionDomains[0].cpus.logicalCpus[0]: expected a CPU ID in [0, 65536), found -1");
  CHECK(load(R"({"name": "rt", "cpus": {"coreClass": "Big"}})").status().message() ==
        "$.executionDomains[0].cpus.coreClass: expected one of Any, Performance, Efficiency");
  CHECK(load(R"({"name": "rt", "cpus": {"cores": 2}})").status().message() ==
        "$.executionDomains[0].cpus.cores: unknown field \"cores\"");
  CHECK(load(R"({"name": "rt", "onPlacementFailure": "Retry"})").status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(load(R"({"name": "rt", "qos": "Realtime"})").status().message() ==
        "$.executionDomains[0].qos: expected one of Default, Background, Low, High");
  CHECK(load(R"({"name": "rt", "cpus": {"numaNode": -2}})").status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(
      load(
          R"({"name": "rt", "memory": {"numa": "Node", "node": 2, "onFailure": "DegradeToPrefer"}})")
          .ok());
  CHECK(load(R"({"name": "rt", "memory": {"numa": "Interleave"}})").status().message() ==
        "$.executionDomains[0].memory.numa: expected one of Any, FollowDomain, Node");
  CHECK(load(R"({"name": "rt", "memory": {"numa": "Node", "node": 1024}})").status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(
      load(R"({"name": "rt", "memory": {"numa": "Node", "onFailure": "Retry"}})").status().code() ==
      fe::StatusCode::InvalidArgument);
  CHECK(load(R"({"name": "rt", "memory": {"nodes": [1]}})").status().message() ==
        "$.executionDomains[0].memory.nodes: unknown field \"nodes\"");
}

TEST_CASE("deployment remote peers round-trip and stay optional") {
  fe::text::DeploymentDocument deployment;
  fe::text::RemotePeerSpec gpu;
  gpu.endpoint = "10.0.0.5:7000";
  gpu.trusted_network = true;
  gpu.call_timeout_ns = 2'000'000'000;
  gpu.max_inflight_bytes = 1U << 20U;
  gpu.max_bandwidth_bytes_per_s = 50'000'000;
  deployment.remote_peers.push_back(gpu);
  fe::text::RemotePeerSpec local;
  local.endpoint = "127.0.0.1:7001";
  deployment.remote_peers.push_back(local);
  fe::Result<std::string> text = fe::text::save_deployment(deployment);
  REQUIRE(text.ok());
  CHECK(text->find("\"trustedNetwork\": true") != std::string::npos);
  fe::Result<fe::text::DeploymentDocument> back = fe::text::load_deployment(*text);
  INFO(back.status().to_string());
  REQUIRE(back.ok());
  REQUIRE(back->remote_peers.size() == 2);
  CHECK(back->remote_peers[0].endpoint == gpu.endpoint);
  CHECK(back->remote_peers[0].trusted_network);
  CHECK(back->remote_peers[0].call_timeout_ns == gpu.call_timeout_ns);
  CHECK(back->remote_peers[0].max_inflight_bytes == gpu.max_inflight_bytes);
  CHECK(back->remote_peers[0].max_bandwidth_bytes_per_s == gpu.max_bandwidth_bytes_per_s);
  CHECK(back->remote_peers[1].max_bandwidth_bytes_per_s == 0);
  CHECK_FALSE(back->remote_peers[1].trusted_network);
  CHECK(*fe::text::save_deployment(*back) == *text);

  // Without peers nothing is written: existing documents keep their canonical form.
  const fe::Result<std::string> plain = fe::text::save_deployment(fe::text::DeploymentDocument{});
  REQUIRE(plain.ok());
  CHECK(plain->find("remotePeers") == std::string::npos);
  // A peer needs its endpoint; unknown fields are refused with their path.
  const auto missing = fe::text::load_deployment(
      R"({"schemaVersion": 1, "kind": "flowengine.deployment", "remotePeers": [{}]})");
  CHECK(missing.status().message().find("$.remotePeers[0]") != std::string::npos);
  CHECK(missing.status().message().find("\"endpoint\"") != std::string::npos);
  const auto typo = fe::text::load_deployment(
      R"({"schemaVersion": 1, "kind": "flowengine.deployment",
          "remotePeers": [{"endpoint": "127.0.0.1:1", "trusted": true}]})");
  CHECK(typo.status().message().find("$.remotePeers[0].trusted") != std::string::npos);
}

TEST_CASE("a deployment's resource budget round-trips; without one nothing is written") {
  fe::text::DeploymentDocument deployment;
  deployment.budget.memory_bytes = std::uint64_t{8} << 30U;
  deployment.budget.cpu_millicores = 4000;
  deployment.budget.processes = 256;
  deployment.budget.bandwidth_bytes_per_s = 100'000'000;
  fe::Result<std::string> text = fe::text::save_deployment(deployment);
  REQUIRE(text.ok());
  CHECK(text->find("\"resourceBudget\"") != std::string::npos);
  fe::Result<fe::text::DeploymentDocument> back = fe::text::load_deployment(*text);
  INFO(back.status().to_string());
  REQUIRE(back.ok());
  CHECK(back->budget.memory_bytes == deployment.budget.memory_bytes);
  CHECK(back->budget.cpu_millicores == 4000);
  CHECK(back->budget.processes == 256);
  CHECK(back->budget.bandwidth_bytes_per_s == 100'000'000);
  CHECK(*fe::text::save_deployment(*back) == *text);

  const fe::Result<std::string> plain = fe::text::save_deployment(fe::text::DeploymentDocument{});
  REQUIRE(plain.ok());
  CHECK(plain->find("resourceBudget") == std::string::npos);
  const auto typo = fe::text::load_deployment(
      R"({"schemaVersion": 1, "kind": "flowengine.deployment",
          "resourceBudget": {"memory": 1}})");
  CHECK(typo.status().message().find("$.resourceBudget.memory") != std::string::npos);
}

TEST_CASE("deployment and run-config documents round-trip") {
  fe::text::DeploymentDocument deployment;
  deployment.profile.name = "lab";
  deployment.profile.params["cam"].set("exposure", fe::ParamValue{1.5});
  deployment.profile.params["db"].set("password", fe::ParamValue{fe::SecretRef{"db"}});
  deployment.domains.push_back(
      fe_test::domain_spec("io", 2, false, 0, fe::PlacementMode::Automatic));
  deployment.domains.push_back(fe_test::domain_spec("rt", 1, true, 4, fe::PlacementMode::Restrict));
  fe::CpuSelector& cpus = deployment.domains.back().cpus;
  cpus.logical_cpus = {2, 3};
  cpus.physical_cores = 1;
  cpus.core_class = fe::CoreClass::Performance;
  cpus.numa_node = 0;
  cpus.avoid_smt_siblings = true;
  cpus.prefer_same_llc = true;
  cpus.include = {6};
  cpus.exclude = {7};
  deployment.domains.back().on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
  deployment.domains.back().qos = fe::ThreadQos::High;
  deployment.domains.back().memory = {
      fe::NumaPolicy::FollowDomain, {}, fe::NumaFailurePolicy::IgnoreWithWarning};
  deployment.domains.front().memory = {fe::NumaPolicy::Node, {1}, fe::NumaFailurePolicy::Fail};
  deployment.default_domain_workers = 3;
  fe::Result<std::string> text = fe::text::save_deployment(deployment);
  REQUIRE(text.ok());
  fe::Result<fe::text::DeploymentDocument> back = fe::text::load_deployment(*text);
  INFO(back.status().to_string());
  REQUIRE(back.ok());
  CHECK(back->profile.name == "lab");
  CHECK(back->profile.params == deployment.profile.params);
  REQUIRE(back->domains.size() == 2);
  CHECK(back->domains[1].low_latency);
  CHECK(back->domains[1].max_inflight_per_node == 4);
  CHECK(back->domains[1].placement == fe::PlacementMode::Restrict);
  const fe::CpuSelector& read = back->domains[1].cpus;
  CHECK(read.logical_cpus == cpus.logical_cpus);
  CHECK(read.physical_cores == 1);
  CHECK(read.core_class == fe::CoreClass::Performance);
  CHECK(read.numa_node == 0);
  CHECK(read.avoid_smt_siblings);
  CHECK(read.prefer_same_llc);
  CHECK(read.include == cpus.include);
  CHECK(read.exclude == cpus.exclude);
  CHECK(back->domains[1].on_placement_failure == fe::CpuFailurePolicy::DegradeToPrefer);
  CHECK(back->domains[1].qos == fe::ThreadQos::High);
  CHECK(back->domains[0].cpus.empty());
  CHECK(back->domains[1].memory.policy == fe::NumaPolicy::FollowDomain);
  CHECK(back->domains[1].memory.nodes.empty());
  CHECK(back->domains[1].memory.on_failure == fe::NumaFailurePolicy::IgnoreWithWarning);
  CHECK(back->domains[0].memory.policy == fe::NumaPolicy::Node);
  CHECK(back->domains[0].memory.nodes == std::vector<std::int32_t>{1});
  CHECK(back->domains[0].memory.on_failure == fe::NumaFailurePolicy::Fail);
  CHECK(text->find(R"("numa": "Node")") != std::string::npos);
  CHECK(back->default_domain_workers == 3);
  CHECK(*fe::text::save_deployment(*back) == *text);

  fe::text::RunConfigDocument run_config;
  run_config.params["src"].set("count", fe::ParamValue{std::int64_t{3}});
  fe::Packet packet;
  packet.header().sequence = 4;
  packet.header().event_time_ns = -5;
  packet.header().stream_key = 18446744073709551615ULL;
  packet.header().trace.trace_id_low = 7;
  packet.header().flags = fe::PacketFlags::Watermark | fe::PacketFlags::Replay;
  REQUIRE(packet.metadata().set_string("k", "v").ok());
  REQUIRE(packet.metadata().set_double("d", 1.0).ok());
  run_config.inputs[fe::PhaseKind::Main]["frames"] = {packet, fe::Packet{}};
  text = fe::text::save_run_config(run_config);
  REQUIRE(text.ok());
  fe::Result<fe::text::RunConfigDocument> loaded = fe::text::load_run_config(*text);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->params == run_config.params);
  const std::vector<fe::Packet>& frames = loaded->inputs[fe::PhaseKind::Main]["frames"];
  REQUIRE(frames.size() == 2);
  CHECK(frames[0].header().sequence == 4);
  CHECK(frames[0].header().event_time_ns == -5);
  CHECK(frames[0].header().stream_key == 18446744073709551615ULL);
  CHECK(frames[0].header().trace.trace_id_low == 7);
  CHECK(frames[0].has_flag(fe::PacketFlags::Replay));
  CHECK(frames[0].has_flag(fe::PacketFlags::Watermark));
  CHECK(*frames[0].metadata().get<double>("d") == 1.0);
  CHECK(frames[0].metadata().entries()[0].first == "k");
  CHECK(*fe::text::save_run_config(*loaded) == *text);

  // Values in profiles are literal: an empty array needs the typed form.
  const fe::Status bad =
      fe::text::load_deployment(
          R"({"schemaVersion": 1, "kind": "flowengine.deployment", "params": {"n": {"p": []}}})")
          .status();
  CHECK(bad.message().find("$.params.n.p: an empty array has no type") == 0);
  const fe::Status phase =
      fe::text::load_run_config(
          R"({"schemaVersion": 1, "kind": "flowengine.runconfig", "inputs": {"Middle": {}}})")
          .status();
  CHECK(phase.message().find("$.inputs.Middle: expected a phase") == 0);
}

TEST_CASE("a Run Plan survives save -> load -> save and keeps its semantics") {
  fe::NodeRegistry registry;
  populate(registry);
  fe::GraphBuilder prepare("prep", registry);
  prepare.add_node("src", "t.source").add_output("calib", {"src", "out"});
  fe::GraphBuilder main("main", registry);
  main.add_node("sink", "t.sink").add_input("calib", {"sink", "in"});
  const fe::GraphRevision prep_graph = *prepare.build();
  const fe::GraphRevision main_graph = *main.build();

  fe::PhaseOptions prep_options;
  prep_options.mode = fe::RunMode::FiniteBatch;
  prep_options.values.push_back({"scan.id", fe::ValueType::String, true});
  prep_options.values.push_back({"gain", fe::ValueType::Double, false});
  fe::ArtifactDecl model{"model", "acme.model", 2, fe::StorageDomain::File, true};
  prep_options.artifacts.push_back(model);
  prep_options.max_retries = 2;
  prep_options.retry_delay_ns = 10;
  fe::PhaseOptions main_options;
  main_options.timeout_ns = 1'000'000'000;
  main_options.freeze = true;
  main_options.skip_if.push_back(
      fe::PhaseCondition::value_equals(fe::PhaseKind::Prepare, "scan.id", std::string("skip")));
  main_options.skip_if.push_back(
      fe::PhaseCondition::phase_state_is(fe::PhaseKind::Prepare, fe::PhaseState::Skipped));
  fe::PhaseOptions cleanup_options;
  cleanup_options.cleanup_trigger = fe::CleanupTrigger::Always;

  fe::RunPlanBuilder builder("plan");
  builder.set_phase(fe::PhaseKind::Prepare, prep_graph, prep_options)
      .set_phase(fe::PhaseKind::Main, main_graph, main_options)
      .set_phase(fe::PhaseKind::Cleanup, main_graph, cleanup_options)
      .add_binding(fe::PhaseBinding::value(fe::PhaseKind::Prepare, "scan.id", fe::PhaseKind::Main,
                                           "scan", fe::ValueType::String))
      .add_binding(fe::PhaseBinding::artifact(fe::PhaseKind::Prepare, "model", fe::PhaseKind::Main,
                                              "model", model))
      .add_binding(
          fe::PhaseBinding::packets(fe::PhaseKind::Prepare, "calib", fe::PhaseKind::Main, "calib"))
      .add_binding(fe::PhaseBinding::value(fe::PhaseKind::Prepare, "gain", fe::PhaseKind::Cleanup,
                                           "gain", fe::ValueType::Double, false));
  fe::Result<fe::RunPlan> plan = builder.build();
  INFO(plan.status().to_string());
  REQUIRE(plan.ok());

  fe::Result<std::string> text = fe::text::save_run_plan(*plan);
  INFO(text.status().to_string());
  REQUIRE(text.ok());
  fe::Result<fe::RunPlan> loaded = fe::text::load_run_plan(*text, with(registry));
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(*fe::text::save_run_plan(*loaded) == *text);

  CHECK(loaded->name() == "plan");
  CHECK(loaded->phases() == plan->phases());
  const fe::PhasePlan* p = loaded->phase(fe::PhaseKind::Prepare);
  REQUIRE(p != nullptr);
  CHECK(p->options.mode == fe::RunMode::FiniteBatch);
  CHECK(p->options.values.size() == 2);
  CHECK(p->options.artifacts[0].storage == fe::StorageDomain::File);
  CHECK(p->options.max_retries == 2);
  CHECK(p->graph.name() == "prep");
  // One graph shared by two phases is written once and loaded as one revision.
  CHECK(loaded->phase(fe::PhaseKind::Main)->graph.revision() ==
        loaded->phase(fe::PhaseKind::Cleanup)->graph.revision());
  CHECK(fe::text::parse_json(*text)->find("graphs")->size() == 2);
  const fe::PhasePlan* m = loaded->phase(fe::PhaseKind::Main);
  CHECK(m->options.freeze);
  CHECK_FALSE(p->options.freeze);
  REQUIRE(m->options.skip_if.size() == 2);
  CHECK(std::get<std::string>(m->options.skip_if[0].value) == "skip");
  CHECK(m->options.skip_if[1].state == fe::PhaseState::Skipped);
  REQUIRE(loaded->bindings().size() == 4);
  CHECK(loaded->bindings()[1].schema_version == 2);
  CHECK(loaded->bindings()[1].artifact_type == "acme.model");
  CHECK(loaded->bindings()[2].kind == fe::BindingKind::Packets);
  CHECK_FALSE(loaded->bindings()[3].required);
  CHECK(loaded->phase(fe::PhaseKind::Cleanup)->options.cleanup_trigger ==
        fe::CleanupTrigger::Always);
}

TEST_CASE("artifact policies and cross-Run bindings round-trip") {
  fe::NodeRegistry registry;
  populate(registry);
  fe::GraphBuilder main("main", registry);
  main.add_node("sink", "t.sink").add_input("calib", {"sink", "in"});
  const fe::GraphRevision main_graph = *main.build();
  fe::PhaseOptions options;
  fe::ArtifactDecl model;
  model.name = "model";
  model.type = "acme.model";
  model.storage = fe::StorageDomain::File;
  options.artifacts.push_back(model);
  fe::ArtifactPolicy& policy = options.artifact_policies["model"];
  policy.keep_for_ns = 3'600'000'000'000;
  policy.keep_last = 3;
  policy.shareable_across_runs = true;
  policy.remote_readable = true;
  policy.failure_cleanup = fe::FailureCleanup::Delete;
  fe::RunPlanBuilder builder("plan");
  builder.set_phase(fe::PhaseKind::Main, main_graph, options)
      .add_binding(fe::PhaseBinding::previous_run_artifact(fe::PhaseKind::Main, "model",
                                                           fe::PhaseKind::Main, "previous", model));
  fe::Result<fe::RunPlan> plan = builder.build();
  INFO(plan.status().to_string());
  REQUIRE(plan.ok());
  const std::string text = *fe::text::save_run_plan(*plan);
  fe::Result<fe::RunPlan> loaded = fe::text::load_run_plan(text, with(registry));
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(*fe::text::save_run_plan(*loaded) == text);
  const fe::ArtifactPolicy& back =
      loaded->phase(fe::PhaseKind::Main)->options.artifact_policies.at("model");
  CHECK(back.keep_for_ns == policy.keep_for_ns);
  CHECK(back.keep_last == 3);
  CHECK(back.shareable_across_runs);
  CHECK(back.remote_readable);
  CHECK(back.failure_cleanup == fe::FailureCleanup::Delete);
  CHECK(back.encryption == "none");
  REQUIRE(loaded->bindings().size() == 1);
  CHECK(loaded->bindings()[0].cross_run);
  CHECK(loaded->bindings()[0].selector == fe::ArtifactSelector::Latest);
  // Encryption other than "none" is refused when the plan is built.
  std::string encrypted = text;
  const std::string from = "\"failureCleanup\": \"Delete\"";
  REQUIRE(encrypted.find(from) != std::string::npos);
  encrypted.replace(encrypted.find(from), from.size(), from + ", \"encryption\": \"aes\"");
  CHECK(fe::text::load_run_plan(encrypted, with(registry)).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("a cross-Run binding by handle round-trips") {
  fe::NodeRegistry registry;
  populate(registry);
  fe::GraphBuilder main("main", registry);
  main.add_node("sink", "t.sink").add_input("calib", {"sink", "in"});
  fe::ArtifactDecl model;
  model.name = "model";
  model.type = "acme.model";
  model.storage = fe::StorageDomain::File;
  fe::PhaseBinding binding = fe::PhaseBinding::previous_run_artifact(
      fe::PhaseKind::Main, "model", fe::PhaseKind::Main, "pinned", model);
  binding.handle = "artifact://site-b/12";
  fe::RunPlanBuilder builder("plan");
  builder.set_phase(fe::PhaseKind::Main, *main.build()).add_binding(binding);
  fe::Result<fe::RunPlan> plan = builder.build();
  INFO(plan.status().to_string());
  REQUIRE(plan.ok());
  const std::string text = *fe::text::save_run_plan(*plan);
  CHECK(text.find("\"handle\": \"artifact://site-b/12\"") != std::string::npos);
  fe::Result<fe::RunPlan> loaded = fe::text::load_run_plan(text, with(registry));
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  REQUIRE(loaded->bindings().size() == 1);
  CHECK(loaded->bindings()[0].handle == "artifact://site-b/12");
  CHECK(*fe::text::save_run_plan(*loaded) == text);
  // A handle that does not parse is refused when the plan is built.
  std::string bad = text;
  bad.replace(bad.find("artifact://site-b/12"), 20, "artifact://site-b/00");
  CHECK(fe::text::load_run_plan(bad, with(registry)).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("Run Plans reference graph files and report plan errors with paths") {
  fe::NodeRegistry registry;
  populate(registry);
  const std::string graph = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "g",
    "nodes": [{"id": "src", "type": "t.source"}, {"id": "sink", "type": "t.sink"}],
    "edges": [{"from": "src.out", "to": "sink.in"}]})";
  fe::text::LoadOptions options = with(registry);
  options.read_file = [&graph](std::string_view path) -> fe::Result<std::string> {
    if (path == "g.json") {
      return graph;
    }
    return fe::not_found_error("no file '" + std::string(path) + "'");
  };
  const std::string head = R"("schemaVersion": 1, "kind": "flowengine.runplan", "name": "p")";
  fe::Result<fe::RunPlan> plan = fe::text::load_run_plan(
      "{" + head +
          R"(, "graphs": [{"file": "g.json"}], "phases": [{"kind": "Main", "graph": "g"}]})",
      options);
  INFO(plan.status().to_string());
  REQUIRE(plan.ok());
  CHECK(plan->phase(fe::PhaseKind::Main)->graph.nodes().size() == 2);

  fe::Status status =
      fe::text::load_run_plan(
          "{" + head + R"(, "graphs": [{"file": "missing.json"}], "phases": []})", options)
          .status();
  CHECK(status.code() == fe::StatusCode::NotFound);
  CHECK(status.message() == "$.graphs[0].file: no file 'missing.json'");

  status =
      fe::text::load_run_plan(
          "{" + head +
              R"(, "graphs": [{"file": "g.json"}], "phases": [{"kind": "Main", "graph": "h"}]})",
          options)
          .status();
  CHECK(status.code() == fe::StatusCode::NotFound);
  CHECK(status.message() == "$.phases[0].graph: the plan defines no graph named 'h'");

  status = fe::text::load_run_plan(
               "{" + head +
                   R"(, "graphs": [{"file": "g.json"}], "phases": [{"kind": "Main", "graph": "g"}],
      "bindings": [{"kind": "Value", "from": "Prepare", "source": "x", "to": "Main", "target": "x"}]})",
               options)
               .status();
  CHECK(status.code() == fe::StatusCode::NotFound);
  CHECK(status.message().find("$.bindings[0]: run plan 'p': ") == 0);

  options.read_file = nullptr;
  status = fe::text::load_run_plan(
               "{" + head + R"(, "graphs": [{"file": "g.json"}], "phases": []})", options)
               .status();
  CHECK(status.message() == "$.graphs[0].file: graph file references need a file reader");
}

#ifdef FE_TEST_REFERENCE_NODES
TEST_CASE("a Run Plan loaded from text runs on the engine") {
  fe::NodeRegistry registry;
  REQUIRE(fe::reference_nodes::register_all(registry).ok());
  const std::string text = R"({
    "schemaVersion": 1, "kind": "flowengine.runplan", "name": "basic",
    "graphs": [{"schemaVersion": 1, "kind": "flowengine.graph", "name": "basic_graph",
      "nodes": [
        {"id": "source", "type": "fe.ref.counter_source", "config": {"count": 4, "start": 1}},
        {"id": "fanout", "type": "fe.ref.fanout"},
        {"id": "add", "type": "fe.ref.add"}],
      "edges": [{"from": "source.out", "to": "fanout.in"},
                {"from": "fanout.a", "to": "add.a"}, {"from": "fanout.b", "to": "add.b"}],
      "outputs": [{"name": "sum", "from": "add.out"}]}],
    "phases": [{"kind": "Main", "graph": "basic_graph", "options": {"mode": "FiniteBatch"}}]})";
  fe::Result<fe::RunPlan> plan = fe::text::load_run_plan(text, with(registry));
  INFO(plan.status().to_string());
  REQUIRE(plan.ok());
  auto engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::RunRequest request;
  request.run_config["source"].set("step", fe::ParamValue{std::int64_t{2}});
  fe::Result<fe::PlanRunResult> result = (*engine)->run_plan(*plan, std::move(request));
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Succeeded);
  const std::vector<fe::PacketRef>& sums = result->phase(fe::PhaseKind::Main)->outputs.at("sum");
  REQUIRE(sums.size() == 4);
  CHECK(*sums[3]->metadata().get<std::int64_t>("value") == 2 * (1 + (3 * 2)));
}
#endif

namespace {

// Every name of `table` equals the core's name for the value, and the table covers every
// enumerator (the core names the value past the last one "Unknown").
template <typename E, std::size_t N, typename CoreName>
void check_table(const fe::text::detail::EnumTable<E, N>& table, CoreName core_name) {
  for (std::size_t i = 0; i <= N; ++i) {
    const auto value = static_cast<E>(i);
    INFO(i);
    if (i == N) {
      CHECK(core_name(value) == "Unknown");
    } else {
      CHECK(fe::text::detail::enum_name(table, value) == core_name(value));
    }
  }
}

}  // namespace

TEST_CASE("document enum names are the core enumerator names") {
  namespace d = fe::text::detail;
  check_table(d::kQueueFullPolicies, fe::queue_full_policy_name);
  check_table(d::kMatcherKinds, fe::matcher_kind_name);
  check_table(d::kPortRoles, fe::port_role_name);
  check_table(d::kMissingPolicies, fe::missing_policy_name);
  check_table(d::kLatePolicies, fe::late_policy_name);
  check_table(d::kDuplicatePolicies, fe::duplicate_policy_name);
  check_table(d::kOverflowPolicies, fe::overflow_policy_name);
  check_table(d::kPhaseKinds, fe::phase_kind_name);
  check_table(d::kPhaseStates, fe::phase_state_name);
  check_table(d::kRunModes, fe::run_mode_name);
  check_table(d::kValueTypes, fe::value_type_name);
  check_table(d::kStorageDomains, fe::storage_domain_name);
  check_table(d::kFailureCleanups, fe::failure_cleanup_name);
  check_table(d::kParamTypes, fe::param_type_name);
  check_table(d::kNumaPolicies, fe::numa_policy_name);
  check_table(d::kNumaFailurePolicies, fe::numa_failure_policy_name);
  check_table(d::kDeadlineMissPolicies, fe::deadline_miss_policy_name);
}

TEST_CASE("text output escapes control characters taken from documents") {
  CHECK(fe::text::printable("plain é") == "plain é");
  CHECK(fe::text::printable("a\nb\x1b]52;c\x07\x7f") == "a\\nb\\u001b]52;c\\u0007\\u007f");
  CHECK(fe::text::printable("x\xc2\x9b"
                            "31m \xc2\xa0") == "x\\u009b31m \xc2\xa0");
  // A key with a newline cannot fake an extra diagnostic line.
  const std::string text = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "g",
    "x\nx.json: valid flowengine.graph": 1})";
  fe::NodeRegistry registry;
  fe::text::ValidationOptions options;
  options.registry = &registry;
  const std::string lines =
      fe::text::format_diagnostics(fe::text::validate_document(text, options));
  CHECK(lines.find("\\nx.json: valid") != std::string::npos);
  CHECK(std::count(lines.begin(), lines.end(), '\n') == 1);
}

TEST_CASE("large objects parse in linear time") {
  std::string text = "{";
  constexpr int kMembers = 200000;
  for (int i = 0; i < kMembers; ++i) {
    text += (i == 0 ? "\"k" : ",\"k") + std::to_string(i) + "\":" + std::to_string(i);
  }
  text += "}";
  const fe::Result<fe::text::JsonValue> value = fe::text::parse_json(text);
  REQUIRE(value.ok());
  CHECK(value->size() == kMembers);
  CHECK(value->members().back().first == "k199999");
}

TEST_CASE("saved documents always load back to the same document") {
  fe::NodeRegistry registry;
  populate(registry);
  // An integer given for a Double parameter is written as the double it loads as.
  fe::NodeOptions all;
  all.config.set("d", fe::ParamValue{std::int64_t{5}});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("all", "t.all", all)
      .connect({"src", "out"}, {"all", "in"});
  const std::string first = saved(*builder.build());
  CHECK(first.find("\"d\": 5.0") != std::string::npos);
  CHECK(saved(*fe::text::load_graph(first, with(registry))) == first);

  // Values JSON cannot carry fail the save instead of writing an unloadable document.
  fe::NodeOptions bad;
  REQUIRE(bad.params.set_double("x", std::numeric_limits<double>::quiet_NaN()).ok());
  fe::GraphBuilder nan("g", registry);
  nan.add_node("src", "t.source", bad);
  CHECK(fe::text::save_graph(*nan.build()).status().message() ==
        "$.nodes[0].params.x: a non-finite number cannot be represented in JSON");
  fe::NodeOptions bytes;
  REQUIRE(bytes.params.set_string("x", "\xff\xfe").ok());
  fe::GraphBuilder utf8("g", registry);
  utf8.add_node("src", "t.source", bytes);
  CHECK(fe::text::save_graph(*utf8.build()).status().message() ==
        "$.nodes[0].params.x: text that is not valid UTF-8 cannot be represented in JSON");

  // A phase listed without inputs is kept.
  fe::text::RunConfigDocument run_config;
  run_config.inputs[fe::PhaseKind::Main];
  const std::string text = *fe::text::save_run_config(run_config);
  CHECK(*fe::text::save_run_config(*fe::text::load_run_config(text)) == text);
}

TEST_CASE("deployment phase activation fields round-trip and stay optional") {
  const auto load = [](const std::string& domain) {
    return fe::text::load_deployment(
        R"({"schemaVersion": 1, "kind": "flowengine.deployment", "executionDomains": [)" + domain +
        "]}");
  };
  const auto loaded = load(
      R"({"name": "work", "placement": "Restrict", "cpus": {"logicalCpus": [1]},
          "activePhases": ["Finalize", "Cleanup"], "useReleasedCpus": true})");
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  REQUIRE(loaded->domains.size() == 1);
  const fe::ExecutionDomainOptions& work = loaded->domains[0];
  CHECK(work.active_phases ==
        std::vector<fe::PhaseKind>{fe::PhaseKind::Finalize, fe::PhaseKind::Cleanup});
  CHECK(work.use_released_cpus);
  const auto saved = fe::text::save_deployment(*loaded);
  REQUIRE(saved.ok());
  CHECK(saved->find(R"("activePhases": ["Finalize", "Cleanup"])") != std::string::npos);
  CHECK(saved->find(R"("useReleasedCpus": true)") != std::string::npos);
  const auto again = fe::text::load_deployment(*saved);
  REQUIRE(again.ok());
  CHECK(fe::text::save_deployment(*again).value() == *saved);

  // Absent: always active, and nothing is written.
  const auto plain = load(R"({"name": "io"})");
  REQUIRE(plain.ok());
  CHECK(plain->domains[0].active_phases.empty());
  CHECK_FALSE(plain->domains[0].use_released_cpus);
  CHECK(fe::text::save_deployment(*plain)->find("activePhases") == std::string::npos);

  CHECK(load(R"({"name": "io", "activePhases": ["Main", "Teardown"]})").status().message() ==
        "$.executionDomains[0].activePhases[1]: expected one of Prepare, Main, Finalize, Cleanup");
  CHECK(load(R"({"name": "io", "activePhases": "Main"})").status().code() ==
        fe::StatusCode::InvalidArgument);
}
