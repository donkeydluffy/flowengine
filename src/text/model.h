// Text-level model of the documents: what a document says before the builders turn it into
// a GraphRevision / RunPlan, with the JSON path of every element (for diagnostics), plus
// the encoders and decoders shared by loading, saving, validation and diff.
#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "text/codec.h"

namespace fe::text::detail {

struct NodeSpec {
  std::string id;
  std::string type;
  NodeOptions options;
  std::string path;
};

struct EdgeSpec {
  OutputPortRef from;
  InputPortRef to;
  std::optional<EdgeOptions> options;
  std::string path;
};

struct PortBindingSpec {
  std::string name;
  std::string node;
  std::string port;
  std::optional<EdgeOptions> options;
  std::string path;
};

struct GraphSpec {
  std::string name;
  MatcherBudget matcher_budget;
  std::vector<NodeSpec> nodes;
  std::vector<EdgeSpec> edges;
  std::vector<PortBindingSpec> inputs;
  std::vector<PortBindingSpec> outputs;
  // Path of the document ("$", "$.graphs[0]" or "<file>:$").
  std::string path;
};

struct GraphEntry {
  // Empty for inline graphs.
  std::string file;
  GraphSpec spec;
};

struct PhaseSpec {
  PhaseKind kind = PhaseKind::Main;
  std::string graph;
  PhaseOptions options;
  std::string path;
};

struct BindingSpec {
  PhaseBinding binding;
  std::string path;
};

struct PlanSpec {
  std::string name;
  std::vector<GraphEntry> graphs;
  std::vector<PhaseSpec> phases;
  std::vector<BindingSpec> bindings;
};

// Reads "schemaVersion" and "kind" of a document into `kind`; false (with the failure
// recorded in `decoder`) when either is missing or invalid.
bool decode_header(Decoder& decoder, ObjectReader& in, DocumentKind& kind);

// Decoders. `registry` (may be null) converts graph parameter values to their declared
// types; without it values are taken literally. `read_file` resolves {"file": ...} graphs.
void decode_graph(Decoder& decoder, const JsonValue& document, const std::string& path,
                  const NodeRegistry* registry, GraphSpec& out);
void decode_plan(Decoder& decoder, const JsonValue& document, const NodeRegistry* registry,
                 const FileReader& read_file, const JsonParseOptions& json, PlanSpec& out);
void decode_deployment(Decoder& decoder, const JsonValue& document, DeploymentDocument& out);
void decode_run_config(Decoder& decoder, const JsonValue& document, RunConfigDocument& out);

// Encoders; `all` writes members equal to their defaults too (canonical form for diffs).
// Unrepresentable content (coalesce functions, payloads) is recorded in `errors`.
JsonValue encode_graph(const GraphSpec& graph, bool all, Decoder& errors);
JsonValue encode_plan(const PlanSpec& plan, bool all, Decoder& errors);
JsonValue encode_deployment(const DeploymentDocument& deployment, bool all);
JsonValue encode_run_config(const RunConfigDocument& run_config, bool all, Decoder& errors);

// A builder holding the spec's calls, in document order (GraphIssue indices then map to
// spec.nodes / edges / inputs / outputs).
GraphBuilder make_builder(const GraphSpec& graph, const NodeRegistry& registry);
// JSON path of the element a GraphIssue concerns.
std::string issue_path(const GraphSpec& graph, const GraphIssue& issue);
// GraphBuilder::build() with the first problem prefixed by its JSON path.
Result<GraphRevision> build_graph(const GraphSpec& graph, const NodeRegistry& registry);

// The spec a revision was built from, in canonical form (edge options equal to the
// scenario defaults connect() would pick are omitted).
GraphSpec spec_from_revision(const GraphRevision& graph);
Result<PlanSpec> spec_from_plan(const RunPlan& plan);

// Builds every graph of a plan, by name; errors carry the path of the element concerned.
Result<std::map<std::string, GraphRevision, std::less<>>> build_plan_graphs(
    const PlanSpec& plan, const NodeRegistry& registry);
// Plan-level problems with the path they concern: a phase naming an unknown graph, phase
// problems ("$.phases"), else each binding RunPlanBuilder rejects on its own, else a
// problem of the bindings together ("$.bindings"). Empty when the plan builds.
std::vector<std::pair<std::string, Status>> plan_issues(
    const PlanSpec& plan, const std::map<std::string, GraphRevision, std::less<>>& graphs);
// Builds every graph and the plan; errors carry the path of the element concerned.
Result<RunPlan> build_plan(const PlanSpec& plan, const NodeRegistry& registry);

std::string port_text(const std::string& node, const std::string& port);

}  // namespace fe::text::detail
