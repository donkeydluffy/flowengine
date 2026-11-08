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

struct SubgraphSpec;

// Parameter values by name, as written in a document.
using ValueMap = std::map<std::string, JsonValue, std::less<>>;

// One item of a template instance: a device, channel or partition.
struct ItemSpec {
  std::string key;
  // Subgraph parameter values of this item, as written (converted when expanded).
  ValueMap params;
  std::string path;
};

// A use of a versioned subgraph in a graph ("instances"): one instance, or with `items` a
// template expanded once per item.
struct InstanceSpec {
  std::string id;
  std::string subgraph;
  std::uint64_t version = 0;
  // Subgraph parameter values of every item, as written.
  ValueMap params;
  bool templated = false;
  std::vector<ItemSpec> items;
  std::string path;
};

// What GraphBuilder builds: the graph of a document, or of a subgraph definition.
struct GraphBody {
  std::string name;
  MatcherBudget matcher_budget;
  std::vector<NodeSpec> nodes;
  std::vector<EdgeSpec> edges;
  std::vector<PortBindingSpec> inputs;
  std::vector<PortBindingSpec> outputs;
  // Path of the document ("$", "$.graphs[0]" or "<file>:$").
  std::string path;
};

struct GraphSpec : GraphBody {
  // Subgraph definitions written inline ("subgraphs") and the instances ("instances"); ports
  // of edges and bindings may then name "<instance>.<port>", "<template>[<item>].<port>" or,
  // in edges, "<template>[*].<port>" (one edge per item).
  std::vector<SubgraphSpec> subgraphs;
  std::vector<InstanceSpec> instances;
};

// A subgraph parameter: the value of an instance (or its default) becomes the Graph-layer
// value of every target node parameter.
struct SubgraphParamSpec {
  std::string name;
  // ("<node>", "<param>") pairs.
  std::vector<std::pair<std::string, std::string>> targets;
  std::optional<JsonValue> default_value;
  bool required = false;
  std::string path;
};

// An Operation of the subgraph: Operation `operation` of node `node`.
struct SubgraphOperationSpec {
  std::string name;
  std::string node;
  std::string operation;
  std::string path;
};

// An execution domain the subgraph's nodes need, with the workers it needs at least.
struct SubgraphDomainSpec {
  std::string name;
  std::uint32_t min_workers = 1;
  std::string path;
};

// A versioned subgraph (FR-GRAPH-007): its nodes and edges, its external ports (graph.inputs
// and graph.outputs: "<name>" -> "<node>.<port>"), parameters, Operations and resource
// requirements (execution domains and the matcher budget, graph.matcher_budget).
struct SubgraphSpec {
  std::string name;
  // 0 = not given (a repository draft or revision, whose revision is the version).
  std::uint64_t version = 0;
  GraphBody graph;
  std::vector<SubgraphParamSpec> params;
  std::vector<SubgraphOperationSpec> operations;
  std::vector<SubgraphDomainSpec> domains;
  std::string path;
};

// What one instance (or template item) expanded to.
struct ExpandedInstance {
  InstanceExpansion info;
  bool templated = false;
};

struct Expansion {
  // The graph without instances: their nodes and edges are added (flat node IDs
  // "<instance>__<node>" / "<template>__<item>__<node>") and the ports naming them resolved.
  GraphSpec flat;
  std::vector<ExpandedInstance> instances;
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
// A subgraph document (kind "flowengine.subgraph"), or a subgraph inlined in a graph.
void decode_subgraph(Decoder& decoder, const JsonValue& document, const std::string& path,
                     const NodeRegistry* registry, SubgraphSpec& out);
void decode_plan(Decoder& decoder, const JsonValue& document, const NodeRegistry* registry,
                 const FileReader& read_file, const JsonParseOptions& json, PlanSpec& out);
void decode_deployment(Decoder& decoder, const JsonValue& document, DeploymentDocument& out);
void decode_run_config(Decoder& decoder, const JsonValue& document, RunConfigDocument& out);

// Encoders; `all` writes members equal to their defaults too (canonical form for diffs).
// Unrepresentable content (coalesce functions, payloads) is recorded in `errors`.
JsonValue encode_graph(const GraphSpec& graph, bool all, Decoder& errors);
JsonValue encode_subgraph(const SubgraphSpec& subgraph, bool all, Decoder& errors);
JsonValue encode_plan(const PlanSpec& plan, bool all, Decoder& errors);
JsonValue encode_deployment(const DeploymentDocument& deployment, bool all);
JsonValue encode_run_config(const RunConfigDocument& run_config, bool all, Decoder& errors);

// A problem of a subgraph or of an expansion: a validation code ("subgraph.ref",
// "subgraph.instance", "subgraph.port", "subgraph.param", "subgraph.operation",
// "subgraph.resources"), the JSON path concerned and the status loading reports.
struct TextIssue {
  std::string code;
  std::string path;
  Status status;
};

// Expands the instances of `source` (FR-GRAPH-008) into `out`: deterministic, with node IDs
// derived from the instance ID, item key and subgraph node ID, never from positions. Subgraphs
// come from `source.subgraphs`, else from `resolve` (then added to `source.subgraphs`), so
// that `source` ends up holding every subgraph it uses. `registry` (may be null) converts
// parameter values to the declared types of their targets. Returns the problems, with the
// path of the instance, item or edge concerned; the expansion is complete only without any.
std::vector<TextIssue> expand_graph(GraphSpec& source, const NodeRegistry* registry,
                                    const SubgraphResolver& resolve, const JsonParseOptions& json,
                                    Expansion& out);
// Keeps only the subgraphs the instances of `source` use, ordered by name and version.
void prune_subgraphs(GraphSpec& source);
// Problems of a subgraph definition beyond what GraphBuilder::check() finds in its graph
// (external ports as graph inputs and outputs): parameter targets, Operations and domains.
// With a registry, targets must be declared parameters and Operations declared Operations.
std::vector<TextIssue> subgraph_issues(const SubgraphSpec& subgraph, const NodeRegistry* registry);
// The subgraph's resource bound on group buffers (resources.matcherBudget) against its nodes
// (GraphBuilder::check()'s matcher budget problems), as code "subgraph.resources".
std::vector<TextIssue> subgraph_budget_issues(const SubgraphSpec& subgraph,
                                              const NodeRegistry& registry);
// GraphBuilder::check()'s problems of the subgraph's external ports (its graph inputs and
// outputs): what a subgraph defined in a graph needs checked beyond its expansion, which
// only resolves the ports instances use.
std::vector<GraphIssue> subgraph_port_issues(const SubgraphSpec& subgraph,
                                             const NodeRegistry& registry);
// Builds a graph spec: with instances, expanded, the revision carrying the canonical source
// document (GraphData::document). Errors carry the path of the element concerned.
Result<GraphRevision> build_source_graph(GraphSpec& source, const NodeRegistry& registry,
                                         const SubgraphResolver& resolve,
                                         const JsonParseOptions& json);
// `graph` (built from the expansion of `source`, which has instances) carrying the canonical
// source document and its device templates, as build_source_graph() returns it. Prunes the
// subgraphs no instance uses from `source`.
Result<GraphRevision> with_source_document(GraphSpec& source, const GraphRevision& graph);

// A builder holding the spec's calls, in document order (GraphIssue indices then map to
// spec.nodes / edges / inputs / outputs).
GraphBuilder make_builder(const GraphBody& graph, const NodeRegistry& registry);
// JSON path of the element a GraphIssue concerns.
std::string issue_path(const GraphBody& graph, const GraphIssue& issue);
// GraphBuilder::build() with the first problem prefixed by its JSON path.
Result<GraphRevision> build_graph(const GraphBody& graph, const NodeRegistry& registry);

// The spec a revision was built from, in canonical form (edge options equal to the
// scenario defaults connect() would pick are omitted).
GraphSpec spec_from_revision(const GraphRevision& graph);
Result<PlanSpec> spec_from_plan(const RunPlan& plan);

// Builds every graph of a plan, by name; errors carry the path of the element concerned.
Result<std::map<std::string, GraphRevision, std::less<>>> build_plan_graphs(
    PlanSpec& plan, const NodeRegistry& registry, const SubgraphResolver& resolve,
    const JsonParseOptions& json);
// Plan-level problems with the path they concern: a phase naming an unknown graph, phase
// problems ("$.phases"), else each binding RunPlanBuilder rejects on its own, else a
// problem of the bindings together ("$.bindings"). Empty when the plan builds.
// `expander` is the plan's DeviceTemplateExpander.
std::vector<std::pair<std::string, Status>> plan_issues(
    const PlanSpec& plan, const std::map<std::string, GraphRevision, std::less<>>& graphs,
    const DeviceTemplateExpander& expander);
// Builds every graph and the plan; errors carry the path of the element concerned.
Result<RunPlan> build_plan(PlanSpec& plan, const NodeRegistry& registry,
                           const SubgraphResolver& resolve, const JsonParseOptions& json);

std::string port_text(const std::string& node, const std::string& port);

}  // namespace fe::text::detail
