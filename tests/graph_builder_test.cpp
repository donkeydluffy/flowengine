// Node registry, descriptors and graph validation (FR-NODE-001..003, FR-GRAPH-001..005).
#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

using fe_test::describe;

class StaticNode final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    return describe("test.static_registration", {"in"}, {"out"});
  }
  fe::Status process(fe::ProcessContext& /*ctx*/) override { return {}; }
};

FE_REGISTER_NODE(StaticNode);

// Registry with a few node types used by the validation tests.
void populate(fe::NodeRegistry& registry) {
  fe_test::add_type(registry, describe("t.source", {}, {"out"}), {});
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), {});
  fe_test::add_type(registry, describe("t.pass", {"in"}, {"out"}), {});

  fe::NodeDescriptor join = describe("t.join", {"left", "right"}, {"out"});
  fe_test::add_type(registry, join, {});

  fe::NodeDescriptor merge = describe("t.merge", {"in"}, {"out"});
  merge.inputs[0].fan_in = fe::FanIn::Merge;
  fe_test::add_type(registry, merge, {});

  fe::NodeDescriptor optional = describe("t.optional_in", {"in"}, {"out"});
  optional.inputs[0].required = false;
  fe_test::add_type(registry, optional, {});

  fe::NodeDescriptor text = describe("t.text_sink", {"in"}, {});
  text.inputs[0].data_type = "test.text";
  fe_test::add_type(registry, text, {});

  fe::NodeDescriptor device = describe("t.device_sink", {"in"}, {});
  device.inputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
  fe_test::add_type(registry, device, {});

  fe::NodeDescriptor control = describe("t.control_source", {}, {"cmd"});
  control.outputs[0].traffic_class = fe::TrafficClass::Control;
  fe_test::add_type(registry, control, {});

  fe::NodeDescriptor preview = describe("t.preview_source", {}, {"frame"});
  preview.outputs[0].traffic_class = fe::TrafficClass::Preview;
  fe_test::add_type(registry, preview, {});

  fe::NodeDescriptor schema_out = describe("t.schema_source", {}, {"out"});
  schema_out.outputs[0].schema_id = 7;
  schema_out.outputs[0].schema_version = 2;
  fe_test::add_type(registry, schema_out, {});
  fe::NodeDescriptor schema_in = describe("t.schema_sink", {"in"}, {});
  schema_in.inputs[0].schema_id = 7;
  schema_in.inputs[0].schema_version = 3;
  fe_test::add_type(registry, schema_in, {});
}

fe::Status build_status(const fe::GraphBuilder& builder) {
  return builder.build().status();
}

void check_error(const fe::GraphBuilder& builder, fe::StatusCode code, const std::string& text) {
  const fe::Status status = build_status(builder);
  INFO(status.to_string());
  CHECK(status.code() == code);
  CHECK(status.message().find(text) != std::string::npos);
}

}  // namespace

TEST_CASE("descriptor validation rejects malformed node types") {
  fe::NodeRegistry registry;
  const auto factory = [] { return std::unique_ptr<fe::Node>(new fe_test::LambdaNode({})); };

  CHECK(registry.register_node(describe("bad type id", {}, {}), factory).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry.register_node(describe("t.dup_port", {"in", "in"}, {}), factory).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry.register_node(describe("t.bad_port", {"in put"}, {}), factory).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry
            .register_node(describe("t.zero_cap", {}, {}, fe::Concurrency::max_concurrency(0)),
                           factory)
            .code() == fe::StatusCode::InvalidArgument);
  fe::NodeDescriptor fan_out = describe("t.fan_out_flag", {}, {"out"});
  fan_out.outputs[0].fan_in = fe::FanIn::Merge;
  CHECK(registry.register_node(fan_out, factory).code() == fe::StatusCode::InvalidArgument);
  CHECK(registry.register_node(describe("t.no_factory", {}, {}), {}).code() ==
        fe::StatusCode::InvalidArgument);

  REQUIRE(registry.register_node(describe("vendor.cat/name-1_x", {}, {"out"}), factory).ok());
  CHECK(registry.register_node(describe("vendor.cat/name-1_x", {}, {"out"}), factory).code() ==
        fe::StatusCode::AlreadyExists);
  CHECK(registry.contains("vendor.cat/name-1_x"));
  CHECK(registry.descriptor("missing").status().code() == fe::StatusCode::NotFound);
  CHECK(registry.type_ids() == std::vector<std::string>{"vendor.cat/name-1_x"});

  const fe::Result<fe::NodeDescriptor> descriptor = registry.descriptor("vendor.cat/name-1_x");
  REQUIRE(descriptor.ok());
  CHECK(descriptor->version == fe::SemVer{1, 0, 0});
  CHECK(descriptor->version.to_string() == "1.0.0");
  CHECK(descriptor->output_index("out") == 0);
  CHECK(descriptor->output_index("nope") == fe::NodeDescriptor::kNoPort);
}

TEST_CASE("FE_REGISTER_NODE registers into the global registry") {
  CHECK(fe::NodeRegistry::global().contains("test.static_registration"));
  CHECK(fe::NodeRegistry::global().static_registration_status().ok());
  fe::GraphBuilder builder("static");
  builder.add_node("a", "test.static_registration").add_input("in", {"a", "in"});
  CHECK(builder.build().ok());
}

TEST_CASE("a valid multi-input multi-output graph builds into an immutable revision") {
  fe::NodeRegistry registry;
  populate(registry);
  fe::GraphBuilder builder("diamond", registry);
  builder.add_node("a", "t.source")
      .add_node("b", "t.source")
      .add_node("j", "t.join")
      .add_node("s", "t.pass")
      .add_node("sink1", "t.sink")
      .add_node("sink2", "t.sink")
      .connect({"a", "out"}, {"j", "left"})
      .connect({"b", "out"}, {"j", "right"})
      .connect({"j", "out"}, {"s", "in"})
      .connect({"s", "out"}, {"sink1", "in"})
      .connect({"s", "out"}, {"sink2", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 3))
      .add_output("result", {"s", "out"});
  const fe::GraphRevision graph = fe_test::build(builder);

  CHECK(graph.name() == "diamond");
  CHECK(graph.nodes().size() == 6);
  CHECK(graph.edges().size() == 5);
  CHECK(graph.edges()[0].id == "a.out->j.left");
  CHECK(graph.edges()[0].options.policy == fe::QueueFullPolicy::Block);
  CHECK(graph.edges()[4].options.policy == fe::QueueFullPolicy::DropOldest);
  CHECK(graph.edges()[4].options.max_packets == 3);
  REQUIRE(graph.find_node("j") != nullptr);
  CHECK(graph.find_node("j")->descriptor.inputs.size() == 2);
  CHECK(graph.find_node("zzz") == nullptr);

  // Topological order: every edge goes forward.
  std::vector<std::size_t> position(graph.nodes().size());
  for (std::size_t i = 0; i < graph.topological_order().size(); ++i) {
    position[graph.topological_order()[i]] = i;
  }
  for (const fe::GraphEdge& edge : graph.edges()) {
    const auto index = [&](const std::string& id) {
      return static_cast<std::size_t>(graph.find_node(id) - graph.nodes().data());
    };
    CHECK(position[index(edge.from.node)] < position[index(edge.to.node)]);
  }

  // Revisions are immutable; a derived builder makes a new revision.
  fe::GraphBuilder derived(graph, registry);
  derived.add_node("sink3", "t.sink").connect({"s", "out"}, {"sink3", "in"});
  const fe::GraphRevision next = fe_test::build(derived);
  CHECK(next.revision() > graph.revision());
  CHECK(next.nodes().size() == 7);
  CHECK(graph.nodes().size() == 6);
}

TEST_CASE("edge defaults follow the port traffic class (FR-QUEUE-003)") {
  fe::NodeRegistry registry;
  populate(registry);
  fe::NodeDescriptor any_sink = describe("t.any_sink", {"in"}, {});
  any_sink.inputs[0].data_type = std::string(fe::kAnyDataType);
  fe_test::add_type(registry, any_sink, {});
  fe::GraphBuilder builder("defaults", registry);
  builder.add_node("p", "t.preview_source")
      .add_node("c", "t.control_source")
      .add_node("d", "t.source")
      .add_node("ps", "t.any_sink")
      .add_node("cs", "t.any_sink")
      .add_node("ds", "t.sink")
      .connect({"p", "frame"}, {"ps", "in"})
      .connect({"c", "cmd"}, {"cs", "in"})
      .connect({"d", "out"}, {"ds", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  CHECK(graph.edges()[0].options.policy == fe::QueueFullPolicy::LatestOnly);
  CHECK(graph.edges()[0].options.max_packets == 1);
  CHECK(graph.edges()[1].options.policy == fe::QueueFullPolicy::Block);
  CHECK(graph.edges()[1].options.max_packets == 64);
  CHECK(graph.edges()[2].options.policy == fe::QueueFullPolicy::Block);
  CHECK(graph.edges()[2].options.max_packets == 16);
  // A Preview output feeding a Control input gets the never-dropping Control default.
  fe::NodeDescriptor control_sink = describe("t.control_sink", {"cmd"}, {});
  control_sink.inputs[0].traffic_class = fe::TrafficClass::Control;
  control_sink.inputs[0].data_type = std::string(fe::kAnyDataType);
  fe_test::add_type(registry, control_sink, {});
  fe::GraphBuilder mixed("mixed", registry);
  mixed.add_node("p", "t.preview_source")
      .add_node("c", "t.control_sink")
      .connect({"p", "frame"}, {"c", "cmd"});
  const fe::GraphRevision mixed_graph = fe_test::build(mixed);
  CHECK(mixed_graph.edges()[0].options.policy == fe::QueueFullPolicy::Block);
  CHECK(mixed_graph.edges()[0].options.max_packets == 64);
}

TEST_CASE("invalid graphs are rejected with a precise status") {
  fe::NodeRegistry registry;
  populate(registry);

  SUBCASE("unknown node type") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("x", "t.nope");
    check_error(builder, fe::StatusCode::NotFound,
                "node 'x': node type 't.nope' is not registered");
  }
  SUBCASE("duplicate node id") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("x", "t.source").add_node("x", "t.source");
    check_error(builder, fe::StatusCode::AlreadyExists, "duplicate node id 'x'");
  }
  SUBCASE("invalid node id") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a.b", "t.source");
    check_error(builder, fe::StatusCode::InvalidArgument, "invalid node id 'a.b'");
  }
  SUBCASE("unknown port") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source").add_node("b", "t.sink").connect({"a", "nope"}, {"b", "in"});
    check_error(builder, fe::StatusCode::NotFound,
                "node 'a' (type t.source) has no output port 'nope'");
  }
  SUBCASE("unknown node in edge") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source").connect({"a", "out"}, {"ghost", "in"});
    check_error(builder, fe::StatusCode::NotFound, "edge 'a.out->ghost.in': unknown node 'ghost'");
  }
  SUBCASE("incompatible data types") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.text_sink")
        .connect({"a", "out"}, {"b", "in"});
    check_error(builder, fe::StatusCode::InvalidArgument,
                "output type 'test.frame' is not compatible with input type 'test.text'");
  }
  SUBCASE("schema version mismatch") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.schema_source")
        .add_node("b", "t.schema_sink")
        .connect({"a", "out"}, {"b", "in"});
    check_error(builder, fe::StatusCode::InvalidArgument, "does not match input schema");
  }
  SUBCASE("memory domain mismatch") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.device_sink")
        .connect({"a", "out"}, {"b", "in"});
    check_error(builder, fe::StatusCode::InvalidArgument, "memory domains differ");
  }
  SUBCASE("fan-in not declared") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.source")
        .add_node("c", "t.sink")
        .connect({"a", "out"}, {"c", "in"})
        .connect({"b", "out"}, {"c", "in"});
    check_error(builder, fe::StatusCode::InvalidArgument,
                "input port 'c.in' has 2 upstream edges but declares FanIn::Single");
  }
  SUBCASE("fan-in declared as Merge is accepted") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.source")
        .add_node("m", "t.merge")
        .connect({"a", "out"}, {"m", "in"})
        .connect({"b", "out"}, {"m", "in"});
    CHECK(build_status(builder).ok());
  }
  SUBCASE("required input not connected") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source").add_node("j", "t.join").connect({"a", "out"}, {"j", "left"});
    check_error(builder, fe::StatusCode::InvalidArgument,
                "required input port 'j.right' is not connected");
  }
  SUBCASE("optional input may stay unconnected") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("o", "t.optional_in");
    CHECK(build_status(builder).ok());
  }
  SUBCASE("duplicate edge") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("m", "t.merge")
        .connect({"a", "out"}, {"m", "in"})
        .connect({"a", "out"}, {"m", "in"});
    check_error(builder, fe::StatusCode::AlreadyExists, "duplicate edge");
  }
  SUBCASE("cycle") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.pass")
        .add_node("b", "t.pass")
        .add_node("c", "t.pass")
        .connect({"a", "out"}, {"b", "in"})
        .connect({"b", "out"}, {"c", "in"})
        .connect({"c", "out"}, {"a", "in"});
    check_error(builder, fe::StatusCode::InvalidArgument, "graph contains a cycle: ");
    check_error(builder, fe::StatusCode::InvalidArgument, "feedback loops are not supported");
    const std::string message = build_status(builder).message();
    CHECK((message.find("a -> b -> c -> a") != std::string::npos ||
           message.find("b -> c -> a -> b") != std::string::npos ||
           message.find("c -> a -> b -> c") != std::string::npos));
  }
  SUBCASE("zero-capacity edge") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.sink")
        .connect({"a", "out"}, {"b", "in"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 0));
    check_error(builder, fe::StatusCode::InvalidArgument, "max_packets must be >= 1");
  }
  SUBCASE("zero byte bound") {
    fe::EdgeOptions options;
    options.max_bytes = 0;
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.sink")
        .connect({"a", "out"}, {"b", "in"}, options);
    check_error(builder, fe::StatusCode::InvalidArgument, "max_bytes must be >= 1");
  }
  SUBCASE("dropping policy on a control port") {
    fe::NodeDescriptor control_sink = describe("t.control_sink", {"cmd"}, {});
    control_sink.inputs[0].traffic_class = fe::TrafficClass::Control;
    fe_test::add_type(registry, control_sink, {});
    fe::GraphBuilder builder("g", registry);
    builder.add_node("c", "t.control_source")
        .add_node("s", "t.control_sink")
        .connect({"c", "cmd"}, {"s", "cmd"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 4));
    check_error(builder, fe::StatusCode::InvalidArgument,
                "policy DropOldest may drop packets, which Control/State ports forbid");
  }
  SUBCASE("duplicate graph input name") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("m", "t.merge").add_input("x", {"m", "in"}).add_input("x", {"m", "in"});
    check_error(builder, fe::StatusCode::AlreadyExists, "graph input 'x': duplicate name");
  }
  SUBCASE("a graph input counts as an upstream for fan-in") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.sink")
        .connect({"a", "out"}, {"b", "in"})
        .add_input("x", {"b", "in"});
    check_error(builder, fe::StatusCode::InvalidArgument,
                "input port 'b.in' has 2 upstream edges but declares FanIn::Single");
  }
  SUBCASE("SpillToDisk on a non-host memory domain") {
    fe::NodeDescriptor device_source = describe("t.device_source", {}, {"out"});
    device_source.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
    fe_test::add_type(registry, device_source, {});
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.device_source")
        .add_node("b", "t.device_sink")
        .connect({"a", "out"}, {"b", "in"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::SpillToDisk, 4));
    check_error(builder, fe::StatusCode::InvalidArgument, "SpillToDisk requires HostHeap payloads");
  }
  SUBCASE("graph input to unknown port") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("b", "t.sink").add_input("x", {"b", "nope"});
    check_error(builder, fe::StatusCode::NotFound, "has no input port 'nope'");
  }
  SUBCASE("empty graph name") {
    fe::GraphBuilder builder("", registry);
    CHECK(build_status(builder).code() == fe::StatusCode::InvalidArgument);
  }
}

TEST_CASE("check() reports every problem and build() the first one") {
  fe::NodeRegistry registry;
  populate(registry);

  SUBCASE("a valid graph has no issues") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source").add_node("b", "t.sink").connect({"a", "out"}, {"b", "in"});
    CHECK(builder.check().empty());
    CHECK(builder.build().ok());
  }

  SUBCASE("independent problems are all reported, consequences are not") {
    fe::GraphBuilder builder("g", registry);
    builder
        .add_node("a", "t.source")            // node 0
        .add_node("b", "t.nope")              // node 1: unknown type
        .add_node("c", "t.pass")              // node 2
        .add_node("x.y", "t.source")          // node 3: invalid id
        .add_node("t", "t.text_sink")         // node 4
        .add_node("s", "t.sink")              // node 5: required input never connected
        .connect({"a", "out"}, {"c", "in"})   // edge 0
        .connect({"a", "out"}, {"b", "in"})   // edge 1: skipped (b was not accepted)
        .connect({"c", "nope"}, {"t", "in"})  // edge 2: unknown port
        .connect({"c", "out"}, {"t", "in"})   // edge 3: incompatible types
        .add_output("o", {"b", "out"});       // skipped (b was not accepted)
    const std::vector<fe::GraphIssue> issues = builder.check();
    REQUIRE(issues.size() == 5);
    CHECK(issues[0].element == fe::GraphElement::Node);
    CHECK(issues[0].index == 1);
    CHECK(issues[0].check == fe::GraphCheck::NodeType);
    CHECK(issues[0].status.code() == fe::StatusCode::NotFound);
    CHECK(issues[1].index == 3);
    CHECK(issues[1].check == fe::GraphCheck::NodeId);
    CHECK(issues[2].element == fe::GraphElement::Edge);
    CHECK(issues[2].index == 2);
    CHECK(issues[2].check == fe::GraphCheck::PortRef);
    CHECK(issues[3].index == 3);
    CHECK(issues[3].check == fe::GraphCheck::PortType);
    // t has failed incoming edges, so only s is checked for missing inputs.
    CHECK(issues[4].element == fe::GraphElement::Node);
    CHECK(issues[4].index == 5);
    CHECK(issues[4].check == fe::GraphCheck::RequiredInput);
    CHECK(issues[0].status == build_status(builder));
  }

  SUBCASE("a config problem keeps the node, so its edges are still checked") {
    fe::NodeDescriptor gain = describe("t.gain", {"in"}, {"out"});
    fe::ParamSpec spec;
    spec.id = "gain";
    spec.type = fe::ParamType::Double;
    spec.default_value = 1.0;
    gain.params.push_back(spec);
    fe_test::add_type(registry, gain, {});
    fe::NodeOptions bad;
    bad.config.set("gain", fe::ParamValue{std::string("loud")}).set("other", fe::ParamValue{true});
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("g", "t.gain", bad)
        .add_node("b", "t.sink")
        .connect({"a", "out"}, {"g", "in"})
        .connect({"g", "out"}, {"b", "in"});
    const std::vector<fe::GraphIssue> issues = builder.check();
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].check == fe::GraphCheck::Params);
    CHECK(issues[0].index == 1);
  }

  SUBCASE("cycles are reported only for a complete graph") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("p", "t.pass")
        .add_node("q", "t.pass")
        .connect({"p", "out"}, {"q", "in"})
        .connect({"q", "out"}, {"p", "in"});
    std::vector<fe::GraphIssue> issues = builder.check();
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].element == fe::GraphElement::Graph);
    CHECK(issues[0].check == fe::GraphCheck::Cycle);

    builder.add_node("z", "t.nope");
    issues = builder.check();
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].check == fe::GraphCheck::NodeType);
  }

  SUBCASE("fan-in and budget problems name their node or the graph") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.source")
        .add_node("b", "t.source")
        .add_node("s", "t.sink")
        .add_node("j", "t.join")
        .connect({"a", "out"}, {"s", "in"})
        .connect({"b", "out"}, {"s", "in"})
        .connect({"a", "out"}, {"j", "left"})
        .connect({"b", "out"}, {"j", "right"})
        .set_matcher_budget({2, 0});
    const std::vector<fe::GraphIssue> issues = builder.check();
    REQUIRE(issues.size() == 2);
    CHECK(issues[0].check == fe::GraphCheck::FanIn);
    CHECK(issues[0].index == 2);
    CHECK(issues[1].check == fe::GraphCheck::MatcherBudget);
    CHECK(issues[1].element == fe::GraphElement::Graph);
    CHECK(fe::graph_check_name(fe::GraphCheck::FanIn) == "FanIn");
    CHECK(fe::graph_element_name(fe::GraphElement::Edge) == "Edge");
  }
}

TEST_CASE("edge defaults follow the stricter end") {
  fe::PortDescriptor preview = fe::PortDescriptor::of("p");
  preview.traffic_class = fe::TrafficClass::Preview;
  fe::PortDescriptor control = fe::PortDescriptor::of("c");
  control.traffic_class = fe::TrafficClass::Control;
  const fe::PortDescriptor data = fe::PortDescriptor::of("d");
  CHECK(fe::EdgeOptions::defaults_for(preview, data).policy == fe::QueueFullPolicy::LatestOnly);
  CHECK(fe::EdgeOptions::defaults_for(preview, control).policy == fe::QueueFullPolicy::Block);
  CHECK(fe::EdgeOptions::defaults_for(preview, control).max_packets == 64);
  CHECK(fe::EdgeOptions::defaults_for(data, data).max_packets == 16);
}

TEST_CASE("check(): a rejected duplicate ID or a bad binding hides no other problem") {
  fe::NodeRegistry registry;
  populate(registry);
  // The second "a" is rejected; edges naming "a" still resolve to the accepted one.
  for (const bool bad_first : {false, true}) {
    fe::GraphBuilder builder("g", registry);
    if (bad_first) {
      builder.add_node("a", "t.nope").add_node("a", "t.pass");
    } else {
      builder.add_node("a", "t.pass").add_node("a", "t.nope");
    }
    builder.add_node("s", "t.source").connect({"a", "out"}, {"a", "bogus"});
    const std::vector<fe::GraphIssue> issues = builder.check();
    INFO(bad_first);
    const bool port_ref = std::any_of(issues.begin(), issues.end(), [](const fe::GraphIssue& i) {
      return i.check == fe::GraphCheck::PortRef;
    });
    CHECK(port_ref);
  }
  // A bad graph input binding does not turn off the cycle check.
  fe::GraphBuilder cyclic("g", registry);
  cyclic.add_node("p", "t.pass")
      .add_node("q", "t.pass")
      .connect({"p", "out"}, {"q", "in"})
      .connect({"q", "out"}, {"p", "in"})
      .add_input("bad name", {"p", "in"});
  const std::vector<fe::GraphIssue> issues = cyclic.check();
  CHECK(std::any_of(issues.begin(), issues.end(),
                    [](const fe::GraphIssue& i) { return i.check == fe::GraphCheck::Cycle; }));
}

TEST_CASE("determinism declarations are validated and kept in the registry (NFR-DET-002)") {
  fe::NodeRegistry registry;
  const auto make = [](fe::Determinism determinism, double abs, double rel) {
    fe::NodeDescriptor d = describe("t.noisy", {"in"}, {"out"});
    d.determinism = determinism;
    d.tolerance = {abs, rel};
    return d;
  };
  const fe::NodeFactory factory = [] { return std::unique_ptr<fe::Node>(); };

  // The default is deterministic with no tolerance.
  const fe::NodeDescriptor plain = describe("t.plain", {"in"}, {"out"});
  CHECK(plain.determinism == fe::Determinism::Deterministic);
  CHECK(plain.tolerance.abs == 0.0);
  CHECK(plain.tolerance.rel == 0.0);

  CHECK(fe::validate_descriptor(make(fe::Determinism::Deterministic, 0.0, 0.0)).ok());
  CHECK(fe::validate_descriptor(make(fe::Determinism::OrderOnly, 0.0, 0.0)).ok());
  CHECK(fe::validate_descriptor(make(fe::Determinism::Arbitrary, 0.0, 0.0)).ok());
  CHECK(fe::validate_descriptor(make(fe::Determinism::Numeric, 1e-3, 0.0)).ok());
  CHECK(fe::validate_descriptor(make(fe::Determinism::Numeric, 0.0, 1e-3)).ok());

  // A tolerance is for Numeric only; negative and non-finite values are refused.
  const fe::Status stray = fe::validate_descriptor(make(fe::Determinism::OrderOnly, 1e-3, 0.0));
  CHECK(stray.code() == fe::StatusCode::InvalidArgument);
  CHECK(stray.message().find("applies to determinism Numeric only") != std::string::npos);
  CHECK(fe::validate_descriptor(make(fe::Determinism::Numeric, -1.0, 0.0)).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::validate_descriptor(make(fe::Determinism::Numeric, 0.0, std::nan(""))).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::validate_descriptor(make(fe::Determinism::Numeric, HUGE_VAL, 0.0)).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::validate_descriptor(make(static_cast<fe::Determinism>(9), 0.0, 0.0)).code() ==
        fe::StatusCode::InvalidArgument);

  // The registry refuses a bad declaration and hands out a good one unchanged.
  CHECK(registry.register_node(make(fe::Determinism::Numeric, -1.0, 0.0), factory).code() ==
        fe::StatusCode::InvalidArgument);
  REQUIRE(registry.register_node(make(fe::Determinism::Numeric, 1e-3, 1e-6), factory).ok());
  const auto found = registry.descriptor("t.noisy");
  REQUIRE(found.ok());
  CHECK(found->determinism == fe::Determinism::Numeric);
  CHECK(found->tolerance.abs == 1e-3);
  CHECK(found->tolerance.rel == 1e-6);
  CHECK(fe::determinism_name(found->determinism) == "Numeric");
  CHECK(fe::tolerance_text(found->tolerance) == "abs=0.001 rel=1e-06");
}
