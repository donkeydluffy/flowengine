// fe_text subgraphs and device templates (FR-GRAPH-007/008): subgraph documents, expansion of
// instances and templates into the flat graph (IDs, parameters, ports, determinism, errors with
// the instance and item concerned), canonical round trips, validation, compile report and the
// semantic diff of expansion results.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <variant>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/status.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

using fe_test::describe;

fe::ParamSpec param(std::string id, fe::ParamType type) {
  fe::ParamSpec spec;
  spec.id = std::move(id);
  spec.type = type;
  spec.update_mode = fe::UpdateMode::Hot;
  return spec;
}

void populate(fe::NodeRegistry& registry) {
  fe::NodeDescriptor source = describe("t.source", {}, {"out"});
  fe::NodeDescriptor sink = describe("t.sink", {"in"}, {});
  sink.inputs[0].fan_in = fe::FanIn::Merge;
  fe::NodeDescriptor capture = describe("t.capture", {"in"}, {"out"});
  capture.params = {param("exposure", fe::ParamType::Double),
                    param("device", fe::ParamType::String)};
  fe::OperationDescriptor reset;
  reset.id = "reset";
  capture.operations.push_back(reset);
  fe::NodeDescriptor scale = describe("t.scale", {"in"}, {"out"});
  scale.params = {param("factor", fe::ParamType::Int)};
  for (const fe::NodeDescriptor* d : {&source, &sink, &capture, &scale}) {
    fe_test::add_type(registry, *d, {});
  }
}

const fe::NodeRegistry& registry() {
  static const fe::NodeRegistry* const kRegistry = [] {
    auto* r = new fe::NodeRegistry();
    populate(*r);
    return r;
  }();
  return *kRegistry;
}

// Version 2 of subgraph "camera": capture -> scale, external ports trigger / frames.
std::string camera_subgraph(bool with_version = true) {
  return std::string(R"({"schemaVersion": 1, "kind": "flowengine.subgraph", "name": "camera",)") +
         (with_version ? R"("version": 2,)" : "") + R"(
    "nodes": [{"id": "capture", "type": "t.capture", "domain": "io"},
              {"id": "scale", "type": "t.scale", "config": {"factor": 2}}],
    "edges": [{"from": "capture.out", "to": "scale.in"}],
    "inputs": [{"name": "trigger", "to": "capture.in"}],
    "outputs": [{"name": "frames", "from": "scale.out"}],
    "params": [{"name": "exposure", "targets": ["capture.exposure"], "default": 10},
               {"name": "device", "targets": ["capture.device"], "required": true}],
    "operations": [{"name": "reset", "node": "capture", "operation": "reset"}],
    "resources": {"domains": [{"name": "io", "minWorkers": 2}]}})";
}

// A graph using the camera template for `items` ("dev0", ...), each item's device param set.
std::string camera_graph(const std::vector<std::string>& items, bool inline_subgraph = true) {
  std::string list;
  for (const std::string& item : items) {
    list += std::string(list.empty() ? "" : ", ") + R"({"key": ")" + item +
            R"(", "params": {"device": "/dev/)" + item + R"("}})";
  }
  return std::string(R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "rig",
    "nodes": [{"id": "src", "type": "t.source"}, {"id": "sink", "type": "t.sink"}],
    "edges": [{"from": "src.out", "to": "cams[*].trigger"},
              {"from": "cams[*].frames", "to": "sink.in"}],)") +
         (inline_subgraph ? R"("subgraphs": [)" + camera_subgraph() + "]," : "") +
         R"("instances": [{"id": "cams", "subgraph": "camera", "version": 2,
                     "params": {"exposure": 20}, "items": [)" +
         list + "]}]}";
}

fe::text::LoadOptions load_options() {
  fe::text::LoadOptions options;
  options.registry = &registry();
  return options;
}

fe::text::SubgraphResolver camera_resolver() {
  return [](std::string_view name, std::uint64_t version) -> fe::Result<std::string> {
    if (name == "camera" && version == 2) {
      return camera_subgraph(false);
    }
    return fe::not_found_error("no subgraph " + std::string(name));
  };
}

std::vector<std::string> node_ids(const fe::GraphRevision& graph) {
  std::vector<std::string> ids;
  for (const fe::GraphNode& node : graph.nodes()) {
    ids.push_back(node.id);
  }
  return ids;
}

}  // namespace

TEST_CASE("a template expands per item with stable node IDs, parameters and ports") {
  const fe::Result<fe::GraphRevision> graph =
      fe::text::load_graph(camera_graph({"dev0", "dev1"}), load_options());
  REQUIRE_MESSAGE(graph.ok(), graph.status().message());
  CHECK(node_ids(*graph) == std::vector<std::string>{"src", "sink", "cams__dev0__capture",
                                                     "cams__dev0__scale", "cams__dev1__capture",
                                                     "cams__dev1__scale"});
  const fe::GraphNode* capture = graph->find_node("cams__dev1__capture");
  REQUIRE(capture != nullptr);
  // Instance value over the default, converted to the declared Double; the item's device.
  CHECK(capture->options.config.get<double>("exposure") != nullptr);
  CHECK(*capture->options.config.get<double>("exposure") == doctest::Approx(20.0));
  CHECK(*capture->options.config.get<std::string>("device") == "/dev/dev1");
  CHECK(capture->options.domain == "io");
  CHECK(*graph->find_node("cams__dev0__scale")->options.config.get<std::int64_t>("factor") == 2);
  std::vector<std::string> edges;
  for (const fe::GraphEdge& edge : graph->edges()) {
    edges.push_back(edge.id);
  }
  std::sort(edges.begin(), edges.end());
  CHECK(edges == std::vector<std::string>{
                     "cams__dev0__capture.out->cams__dev0__scale.in",
                     "cams__dev0__scale.out->sink.in",
                     "cams__dev1__capture.out->cams__dev1__scale.in",
                     "cams__dev1__scale.out->sink.in",
                     "src.out->cams__dev0__capture.in",
                     "src.out->cams__dev1__capture.in",
                 });
}

TEST_CASE("adding an item keeps the other items' nodes; expansion is deterministic") {
  const auto two = fe::text::expand_graph(camera_graph({"dev0", "dev1"}), load_options());
  const auto three = fe::text::expand_graph(camera_graph({"dev0", "dev2", "dev1"}), load_options());
  const auto again = fe::text::expand_graph(camera_graph({"dev0", "dev1"}), load_options());
  REQUIRE(two.ok());
  REQUIRE(three.ok());
  REQUIRE(again.ok());
  CHECK(fe::text::write_json(two->document) == fe::text::write_json(again->document));
  REQUIRE(three->instances.size() == 3);
  CHECK(three->instances[1].id == "cams[dev2]");
  CHECK(three->instances[1].item == "dev2");
  CHECK(three->instances[1].subgraph == "camera");
  CHECK(three->instances[1].version == 2);
  CHECK(three->instances[1].nodes ==
        std::vector<std::string>{"cams__dev2__capture", "cams__dev2__scale"});
  CHECK(three->instances[1].operations.at("reset") == "cams__dev2__capture.reset");
  CHECK(three->instances[1].path == "$.instances[0].items[1]");
  // The flat document has no instances and loads on its own.
  CHECK(three->document.find("instances") == nullptr);
  CHECK(fe::text::load_graph(fe::text::write_json(three->document), load_options()).ok());
}

TEST_CASE("a graph with instances saves its source form with the subgraphs it uses inlined") {
  fe::text::LoadOptions options = load_options();
  options.resolve_subgraph = camera_resolver();
  const auto graph = fe::text::load_graph(camera_graph({"dev0"}, false), options);
  REQUIRE_MESSAGE(graph.ok(), graph.status().message());
  const fe::Result<std::string> saved = fe::text::save_graph(*graph);
  REQUIRE(saved.ok());
  CHECK(saved->find("\"instances\"") != std::string::npos);
  CHECK(saved->find("\"subgraphs\"") != std::string::npos);
  CHECK(saved->find("cams__dev0") == std::string::npos);
  // Self-contained: loads without a resolver, and save(load(save(x))) == save(x).
  const auto reloaded = fe::text::load_graph(*saved, load_options());
  REQUIRE_MESSAGE(reloaded.ok(), reloaded.status().message());
  CHECK(node_ids(*reloaded) == node_ids(*graph));
  CHECK(fe::text::save_graph(*reloaded).value() == *saved);
  // A graph derived from the revision is flat.
  const auto derived = fe::GraphBuilder(*graph, registry()).build();
  REQUIRE(derived.ok());
  CHECK(fe::text::save_graph(*derived)->find("\"instances\"") == std::string::npos);
}

TEST_CASE("expansion errors name the instance or item concerned") {
  const auto fails = [](const std::string& json, const std::string& path, fe::StatusCode code) {
    const auto graph = fe::text::load_graph(json, load_options());
    REQUIRE_FALSE(graph.ok());
    CHECK(graph.status().code() == code);
    CHECK_MESSAGE(graph.status().message().rfind(path, 0) == 0, graph.status().message());
  };
  std::string json = camera_graph({"dev0", "dev1"});
  // A required parameter missing in one item.
  std::string missing = json;
  missing.replace(missing.find(R"("params": {"device": "/dev/dev1"})"),
                  std::string(R"("params": {"device": "/dev/dev1"})").size(), R"("params": {})");
  fails(missing, "$.instances[0].items[1]", fe::StatusCode::InvalidArgument);
  // A value of the wrong type for its target: the builder's check, at the item and the target
  // node in the subgraph.
  std::string wrong = json;
  wrong.replace(wrong.find(R"("/dev/dev1")"), std::string(R"("/dev/dev1")").size(), "5");
  fails(wrong, "$.instances[0].items[1] -> $.subgraphs[0].nodes[0].config",
        fe::StatusCode::InvalidArgument);
  // An unknown parameter, a duplicate key, an unknown port, a bad item reference.
  std::string unknown = json;
  unknown.replace(unknown.find(R"("exposure": 20)"), std::string(R"("exposure": 20)").size(),
                  R"("gain": 20)");
  fails(unknown, "$.instances[0].params.gain", fe::StatusCode::NotFound);
  fails(camera_graph({"dev0", "dev0"}), "$.instances[0].items[1].key",
        fe::StatusCode::AlreadyExists);
  std::string port = json;
  port.replace(port.find("cams[*].frames"), std::string("cams[*].frames").size(), "cams[*].images");
  fails(port, "$.edges[1].from", fe::StatusCode::NotFound);
  std::string item = json;
  item.replace(item.find("cams[*].frames"), std::string("cams[*].frames").size(),
               "cams[dev9].frames");
  fails(item, "$.edges[1].from", fe::StatusCode::NotFound);
  std::string bare = json;
  bare.replace(bare.find("cams[*].frames"), std::string("cams[*].frames").size(), "cams.frames");
  fails(bare, "$.edges[1].from", fe::StatusCode::InvalidArgument);
  // An unknown subgraph version, with no resolver.
  std::string version = json;
  version.replace(version.find(R"("version": 2,
                     "params")"),
                  std::string(R"("version": 2,
                     "params")")
                      .size(),
                  R"("version": 3, "params")");
  fails(version, "$.instances[0].subgraph", fe::StatusCode::NotFound);
  // An element of the subgraph that fails in the flat graph: path of the item, then of the
  // subgraph element.
  std::string domain = json;
  domain.replace(domain.find(R"("type": "t.scale",)"), std::string(R"("type": "t.scale",)").size(),
                 R"("type": "t.scale", "domain": "gpu",)");
  fails(domain, "$.subgraphs[0].nodes[1].domain", fe::StatusCode::InvalidArgument);
  // Two inline definitions of one name and version.
  std::string twice = json;
  twice.replace(twice.find(R"("subgraphs": [)"), std::string(R"("subgraphs": [)").size(),
                R"("subgraphs": [)" + camera_subgraph() + ",");
  fails(twice, "$.subgraphs[1].version", fe::StatusCode::AlreadyExists);
}

TEST_CASE("subgraph documents are checked and saved canonically") {
  const fe::Result<std::string> canonical =
      fe::text::canonical_subgraph(camera_subgraph(false), load_options());
  REQUIRE_MESSAGE(canonical.ok(), canonical.status().message());
  CHECK(canonical->find("\"version\"") == std::string::npos);
  CHECK(fe::text::canonical_subgraph(*canonical, load_options()).value() == *canonical);
  std::string bad_op = camera_subgraph(false);
  bad_op.replace(bad_op.find(R"("operation": "reset")"),
                 std::string(R"("operation": "reset")").size(), R"("operation": "flush")");
  const auto op = fe::text::canonical_subgraph(bad_op, load_options());
  REQUIRE_FALSE(op.ok());
  CHECK(op.status().message().rfind("$.operations[0].operation", 0) == 0);
  std::string bad_target = camera_subgraph(false);
  bad_target.replace(bad_target.find("capture.exposure"), std::string("capture.exposure").size(),
                     "capture.gain");
  const auto target = fe::text::canonical_subgraph(bad_target, load_options());
  REQUIRE_FALSE(target.ok());
  CHECK(target.status().message().rfind("$.params[0].targets[0]", 0) == 0);
}

namespace {

std::vector<fe::text::DiffEntry> diff(const std::string& before, const std::string& after) {
  fe::text::DiffOptions options;
  options.registry = &registry();
  const auto entries = fe::text::diff_documents(before, after, options);
  REQUIRE_MESSAGE(entries.ok(), entries.status().message());
  return *entries;
}

}  // namespace

TEST_CASE("the diff shows an added or removed template item as one instance entry") {
  const std::string two = camera_graph({"dev0", "dev1"});
  const std::string three = camera_graph({"dev0", "dev1", "dev2"});
  const std::vector<fe::text::DiffEntry> added = diff(two, three);
  REQUIRE_MESSAGE(added.size() == 1, fe::text::format_diff(added));
  CHECK(added[0].change == fe::text::DiffChange::Added);
  CHECK(added[0].category == "instance");
  CHECK(added[0].path == "instances[cams[dev2]]");
  CHECK(added[0].after.find("subgraph")->as_string() == "camera");
  CHECK(added[0].after.find("nodes")->size() == 2);
  CHECK(fe::text::format_diff(added).rfind("+ instance instances[cams[dev2]]: ", 0) == 0);

  const std::vector<fe::text::DiffEntry> removed = diff(three, two);
  REQUIRE_MESSAGE(removed.size() == 1, fe::text::format_diff(removed));
  CHECK(removed[0].change == fe::text::DiffChange::Removed);
  CHECK(removed[0].path == "instances[cams[dev2]]");

  // Reordering items changes nothing in the expansion result.
  CHECK(diff(three, camera_graph({"dev2", "dev0", "dev1"})).empty());
  CHECK(diff(two, two).empty());
}

TEST_CASE("changes inside an instance name it as their origin") {
  const std::string before = camera_graph({"dev0", "dev1"});
  std::string after = before;
  after.replace(after.find(R"("/dev/dev1")"), std::string(R"("/dev/dev1")").size(),
                R"("/dev/video1")");
  const std::vector<fe::text::DiffEntry> entries = diff(before, after);
  REQUIRE_MESSAGE(entries.size() == 2, fe::text::format_diff(entries));
  // The flat node's configuration, and the instance's effective parameter.
  CHECK(entries[0].category == "param");
  CHECK(entries[0].path == "nodes[cams__dev1__capture].config.device");
  CHECK(entries[0].origin == "cams[dev1]");
  CHECK(entries[1].category == "instance");
  CHECK(entries[1].path == "instances[cams[dev1]].params.device");
  CHECK(fe::text::format_diff(entries).find("(cams[dev1])\n") != std::string::npos);
  const fe::text::JsonValue json = fe::text::diff_to_json(entries);
  CHECK(json.find("entries")->items()[0].find("origin")->as_string() == "cams[dev1]");
  // The graph's own elements have no origin.
  std::string own = before;
  own.replace(own.find(R"({"id": "sink", "type": "t.sink"})"),
              std::string(R"({"id": "sink", "type": "t.sink"})").size(),
              R"({"id": "sink", "type": "t.sink", "priority": 3})");
  const std::vector<fe::text::DiffEntry> sink = diff(before, own);
  REQUIRE(sink.size() == 1);
  CHECK(sink[0].origin.empty());
}

TEST_CASE("a Run Plan diff folds the instances of its graphs") {
  const auto plan = [](const std::string& graph) {
    return R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p", "graphs": [)" +
           graph + R"(], "phases": [{"kind": "Main", "graph": "rig"}]})";
  };
  const std::vector<fe::text::DiffEntry> entries =
      diff(plan(camera_graph({"dev0"})), plan(camera_graph({"dev0", "dev1"})));
  REQUIRE_MESSAGE(entries.size() == 1, fe::text::format_diff(entries));
  CHECK(entries[0].path == "graphs[rig].instances[cams[dev1]]");
  CHECK(entries[0].category == "instance");
}

namespace {

fe::text::ValidationOptions validation_options() {
  fe::text::ValidationOptions options;
  options.registry = &registry();
  return options;
}

bool has(const fe::text::ValidationReport& report, const std::string& code,
         const std::string& path) {
  return std::any_of(
      report.diagnostics.begin(), report.diagnostics.end(),
      [&](const fe::text::Diagnostic& d) { return d.code == code && d.path == path; });
}

}  // namespace

TEST_CASE("validation reports every expansion problem with the instance or item concerned") {
  CHECK(fe::text::validate_document(camera_graph({"dev0", "dev1"}), validation_options()).ok());

  std::string json = camera_graph({"dev0", "dev1"});
  json.replace(json.find(R"("params": {"device": "/dev/dev1"})"),
               std::string(R"("params": {"device": "/dev/dev1"})").size(), R"("params": {})");
  json.replace(json.find("cams[*].frames"), std::string("cams[*].frames").size(),
               "cams[dev7].frames");
  const fe::text::ValidationReport report = fe::text::validate_document(json, validation_options());
  INFO(fe::text::format_diagnostics(report));
  CHECK_FALSE(report.ok());
  CHECK(has(report, "subgraph.param", "$.instances[0].items[1]"));
  CHECK(has(report, "subgraph.port", "$.edges[1].from"));

  // An inline definition no instance uses is a warning; with a resolver the graph need not
  // define its subgraphs.
  std::string unused = camera_graph({"dev0"});
  unused.replace(unused.find(R"("version": 2,
                     "params")"),
                 std::string(R"("version": 2,
                     "params")")
                     .size(),
                 R"("version": 3, "params")");
  fe::text::ValidationOptions options = validation_options();
  options.resolve_subgraph = [](std::string_view,
                                std::uint64_t version) -> fe::Result<std::string> {
    std::string text = camera_subgraph(false);
    if (version == 3) {
      return text;
    }
    return fe::not_found_error("no such version");
  };
  const fe::text::ValidationReport warned = fe::text::validate_document(unused, options);
  INFO(fe::text::format_diagnostics(warned));
  CHECK(warned.ok());
  CHECK(has(warned, "subgraph.unused", "$.subgraphs[0]"));
}

TEST_CASE("subgraph documents validate, and minWorkers is checked against a deployment") {
  CHECK(fe::text::validate_document(camera_subgraph(false), validation_options()).ok());
  std::string bad = camera_subgraph(false);
  bad.replace(bad.find(R"("resources": {"domains": [{"name": "io", "minWorkers": 2}]})"),
              std::string(R"("resources": {"domains": [{"name": "io", "minWorkers": 2}]})").size(),
              R"("resources": {})");
  bad.replace(bad.find(R"("node": "capture")"), std::string(R"("node": "capture")").size(),
              R"("node": "grab")");
  const fe::text::ValidationReport report = fe::text::validate_document(bad, validation_options());
  INFO(fe::text::format_diagnostics(report));
  CHECK(report.kind == fe::text::DocumentKind::Subgraph);
  CHECK(has(report, "subgraph.resources", "$.nodes[0].domain"));
  CHECK(has(report, "subgraph.operation", "$.operations[0].node"));

  fe::text::DeploymentDocument deployment;
  fe::ExecutionDomainOptions io;
  io.name = "io";
  io.workers = 1;
  deployment.domains.push_back(io);
  fe::text::ValidationOptions options = validation_options();
  options.deployment = &deployment;
  const fe::text::ValidationReport small =
      fe::text::validate_document(camera_graph({"dev0"}), options);
  INFO(fe::text::format_diagnostics(small));
  CHECK(has(small, "subgraph.resources", "$.instances[0].items[0]"));
  deployment.domains[0].workers = 2;
  CHECK(fe::text::validate_document(camera_graph({"dev0"}), options).ok());
}

TEST_CASE("the compile report shows the expansion provenance") {
  const fe::text::CompileReport report =
      fe::text::compile_report(camera_graph({"dev0", "dev1"}), validation_options());
  REQUIRE_MESSAGE(report.validation.ok(), fe::text::format_diagnostics(report.validation));
  REQUIRE(report.graphs.size() == 1);
  const fe::text::GraphReport& graph = report.graphs[0];
  CHECK(graph.nodes == 6);
  REQUIRE(graph.instances.size() == 2);
  const fe::text::InstanceExpansion& dev1 = graph.instances[1];
  CHECK(dev1.id == "cams[dev1]");
  CHECK(dev1.instance == "cams");
  CHECK(dev1.item == "dev1");
  CHECK(dev1.path == "$.instances[0].items[1]");
  CHECK(dev1.nodes == std::vector<std::string>{"cams__dev1__capture", "cams__dev1__scale"});
  CHECK(dev1.edges.size() == 3);  // internal, and one per "[*]" edge
  CHECK(dev1.domains.at("io") == 2);
  CHECK(std::get<std::string>(dev1.params.at("device")) == "/dev/dev1");
  const std::string text = fe::text::format_report(report);
  CHECK(text.find("  subgraph instances:\n    cams[dev0]: camera@2 from $.instances[0].items[0]") !=
        std::string::npos);
  CHECK(text.find("operation reset = cams__dev1__capture.reset") != std::string::npos);
  const fe::text::JsonValue json = fe::text::report_to_json(report);
  const fe::text::JsonValue& instances = *json.find("graphs")->items()[0].find("instances");
  REQUIRE(instances.size() == 2);
  CHECK(instances.items()[1].find("minWorkers")->find("io")->as_uint() == 2);
}

TEST_CASE("a Run Plan with a templated graph loads, saves its source form and validates") {
  const std::string plan = R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p",
    "graphs": [)" + camera_graph({"dev0", "dev1"}) +
                           R"(], "phases": [{"kind": "Main", "graph": "rig"}]})";
  const auto loaded = fe::text::load_run_plan(plan, load_options());
  REQUIRE_MESSAGE(loaded.ok(), loaded.status().message());
  CHECK(loaded->phase(fe::PhaseKind::Main)->graph.find_node("cams__dev1__capture") != nullptr);
  const auto saved = fe::text::save_run_plan(*loaded);
  REQUIRE(saved.ok());
  CHECK(saved->find("\"instances\"") != std::string::npos);
  CHECK(saved->find("cams__dev1") == std::string::npos);
  const auto reloaded = fe::text::load_run_plan(*saved, load_options());
  REQUIRE(reloaded.ok());
  CHECK(fe::text::save_run_plan(*reloaded).value() == *saved);
  const fe::text::CompileReport report = fe::text::compile_report(plan, validation_options());
  REQUIRE_MESSAGE(report.validation.ok(), fe::text::format_diagnostics(report.validation));
  REQUIRE(report.graphs.size() == 1);
  CHECK(report.graphs[0].instances.size() == 2);
}

TEST_CASE("a subgraph's matcher budget bounds its own nodes wherever it is used") {
  std::string json = camera_graph({"dev0"});
  const std::string resources = R"("resources": {"domains": [{"name": "io", "minWorkers": 2}]})";
  json.replace(json.find(resources), resources.size(),
               R"("resources": {"domains": [{"name": "io", "minWorkers": 2}],
                                "matcherBudget": {"maxPackets": 1}})");
  const fe::text::ValidationReport report = fe::text::validate_document(json, validation_options());
  INFO(fe::text::format_diagnostics(report));
  CHECK(has(report, "subgraph.resources", "$.subgraphs[0].resources.matcherBudget"));
  const auto loaded = fe::text::load_graph(json, load_options());
  REQUIRE_FALSE(loaded.ok());
  CHECK(loaded.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(loaded.status().message().rfind("$.subgraphs[0].resources.matcherBudget", 0) == 0);
}

TEST_CASE("a Main deviceTemplate validates as it loads: validation sees the graph's templates") {
  std::string plan = R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "p",
    "graphs": [)" + camera_graph({"dev0", "dev1"}) +
                     R"(], "phases": [{"kind": "Main", "graph": "rig",
                                       "options": {"deviceTemplate": "cams"}}]})";
  const auto loaded = fe::text::load_run_plan(plan, load_options());
  REQUIRE_MESSAGE(loaded.ok(), loaded.status().message());
  const fe::text::ValidationReport report = fe::text::validate_document(plan, validation_options());
  INFO(fe::text::format_diagnostics(report));
  CHECK(report.ok());
  CHECK_FALSE(has(report, "plan.phase", "$.phases"));

  // A name that is no device template is still refused by both.
  plan.replace(plan.find(R"("deviceTemplate": "cams")"),
               std::string(R"("deviceTemplate": "cams")").size(), R"("deviceTemplate": "nope")");
  CHECK_FALSE(fe::text::load_run_plan(plan, load_options()).ok());
  const fe::text::ValidationReport refused =
      fe::text::validate_document(plan, validation_options());
  INFO(fe::text::format_diagnostics(refused));
  CHECK(has(refused, "plan.phase", "$.phases"));
}

TEST_CASE("an inline subgraph's external ports are checked as in a subgraph document") {
  const std::string inputs = R"("inputs": [{"name": "trigger", "to": "capture.in"}])";
  const std::string outputs = R"("outputs": [{"name": "frames", "from": "scale.out"}])";
  // An external input no instance uses, naming an unknown port.
  std::string unknown = camera_graph({"dev0"});
  unknown.replace(unknown.find(inputs), inputs.size(),
                  R"("inputs": [{"name": "trigger", "to": "capture.in"},
                                {"name": "t", "to": "scale.zz"}])");
  // Two external outputs with one name.
  std::string duplicate = camera_graph({"dev0"});
  duplicate.replace(duplicate.find(outputs), outputs.size(),
                    R"("outputs": [{"name": "frames", "from": "scale.out"},
                                   {"name": "frames", "from": "capture.out"}])");
  struct Case {
    const std::string* json;
    const char* code;
    const char* path;
  };
  for (const Case& c : {Case{&unknown, "graph.port-ref", "$.subgraphs[0].inputs[1]"},
                        Case{&duplicate, "graph.duplicate", "$.subgraphs[0].outputs[1]"}}) {
    const fe::text::ValidationReport report =
        fe::text::validate_document(*c.json, validation_options());
    INFO(fe::text::format_diagnostics(report));
    CHECK(has(report, c.code, c.path));
    // Loading (documents.publish, a Run) refuses it too.
    const auto loaded = fe::text::load_graph(*c.json, load_options());
    REQUIRE_FALSE(loaded.ok());
    CHECK(loaded.status().message().rfind(c.path, 0) == 0);
  }

  // A definition no instance uses is only warned about, by both (loading prunes it).
  std::string unused = unknown;
  const std::string instance = R"("subgraph": "camera", "version": 2,)";
  unused.replace(unused.find(instance), instance.size(), R"("subgraph": "camera", "version": 3,)");
  fe::text::ValidationOptions options = validation_options();
  options.resolve_subgraph = [](std::string_view, std::uint64_t) -> fe::Result<std::string> {
    std::string text = camera_subgraph(false);
    return text;
  };
  const fe::text::ValidationReport warned = fe::text::validate_document(unused, options);
  INFO(fe::text::format_diagnostics(warned));
  CHECK(warned.ok());
  CHECK(has(warned, "subgraph.unused", "$.subgraphs[0]"));
  fe::text::LoadOptions load = load_options();
  load.resolve_subgraph = options.resolve_subgraph;
  const auto loaded = fe::text::load_graph(unused, load);
  CHECK_MESSAGE(loaded.ok(), loaded.status().message());
}
