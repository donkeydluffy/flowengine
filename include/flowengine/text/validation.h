// Static validation and compile reports of graph and Run Plan documents (FR-GRAPH-004,
// FR-GRAPH-012; optional module fe_text).
//
// validate_document() checks a document without running anything and returns every problem
// it finds as a Diagnostic with a severity, a stable code and the JSON path of the element
// concerned. The structural checks are those of GraphBuilder::check() and RunPlanBuilder,
// so a document validates exactly when it loads; on top of them it checks what only a
// deployment can show. Codes by FR-GRAPH-004 category:
//   syntax / structure   json.syntax, document.schema, document.version, document.kind
//   ports and types      graph.port-ref, graph.port-type, graph.fan-in, graph.required-input,
//                        graph.edge-options, graph.duplicate, graph.node-id, graph.name
//   parameters, secrets  graph.params, params.missing-required, params.unknown-node,
//                        params.unknown-param, params.invalid, params.validator,
//                        params.secret-unknown
//   input groups         graph.input-group
//   platform/capability  graph.node-type (type not available in this build),
//                        platform.placement-unsupported (Prefer/Restrict the target cannot
//                        honour, under onPlacementFailure Fail: Engine::create() refuses it),
//                        platform.placement-degraded (warning: the same under DegradeToPrefer
//                        or IgnoreWithWarning; reported, never silently ignored, PRD §21.1),
//                        platform.qos-unsupported (warning), platform.gpu-queue (info:
//                        GpuQueueBound runs as InstanceSerial, on a device queue of its own
//                        while a DeviceBackend is registered)
//   memory domains       graph.memory-transfer (info: an edge between memory domains runs
//                        through an inserted fe.transfer node, FR-DATA-011); an edge between
//                        domains with no converter, and a GpuDevice port while no
//                        DeviceBackend is registered, are graph.port-type
//   cycles               graph.cycle
//   state and artifacts  plan.binding (artifact type / schema version / storage contracts
//                        between phases); state schema versions and migrators of node types
//                        are checked when a type is registered (validate_descriptor), and a
//                        checkpoint's against the graph when it is restored
//   budgets              graph.matcher-budget, budget.queue-memory, budget.resource-exceeded
//                        and budget.resource-unbounded (the deployment's resourceBudget against
//                        the plugin hosts and remote peers: check_resource_budget())
//   execution domains    domain.unknown, domain.invalid, domain.blocking-on-low-latency,
//                        domain.dedicated-thread (info), domain.inactive-phase (a node of a
//                        Run Plan phase on a domain whose activePhases leave that phase out;
//                        a warning for a graph document, which runs outside a Run unless a
//                        plan uses it, see check_domain_phase())
//   process / remote     remote.endpoint (a remote peer's endpoint is malformed or listed
//                        twice), remote.untrusted-endpoint (a non-loopback endpoint without
//                        trustedNetwork: RemoteNodeLoader::connect() refuses it, FR-REMOTE-005),
//                        remote.endpoint-undeclared (a node's type is served by a remote peer
//                        the given deployment does not list in remotePeers)
//   subgraphs and        subgraph.ref (an instance's subgraph version is unknown),
//   templates            subgraph.instance (instance IDs, item keys), subgraph.port
//                        (references to instance ports),
//                        subgraph.param (parameter names, targets, required values),
//                        subgraph.operation, subgraph.resources (undeclared domains; a domain of
//                        the given deployment with fewer workers than minWorkers),
//                        subgraph.unused (warning: an inline definition no instance uses);
//                        problems of the expanded graph carry the instance or item path
//   phase bindings       plan.graph-ref, plan.phase, plan.binding, plan.unfed-input (warning),
//                        plan.unused-graph (warning; such a graph is only checked to build),
//                        runconfig.unknown-phase, runconfig.unknown-input,
//                        runconfig.bound-input
// Process, network, serialization and trust boundaries come from who serves each node type
// (NodeRegistry::origin(): a dynamic plugin, a plugin host process, a remote host); the
// compile report lists them with the edges that cross them and the expected bandwidth.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/schema_registry.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

namespace fe::text {

enum class Severity : std::uint8_t {
  Error = 0,
  Warning = 1,
  Info = 2,
};

std::string_view severity_name(Severity severity) noexcept;

struct Diagnostic {
  Severity severity = Severity::Error;
  // Stable code "<area>.<check>" (see the header comment).
  std::string code;
  // The document concerned: empty for the validated document, "deployment" or
  // "run-config" for ValidationOptions::deployment / run_config.
  std::string document;
  // JSON path in that document ("$.nodes[1].type"); "line L, column C" for json.syntax.
  std::string path;
  std::string message;
};

struct ValidationOptions {
  // Node types; nullptr = NodeRegistry::global().
  const NodeRegistry* registry = nullptr;
  // Resolves {"file": ...} graph references of Run Plans.
  FileReader read_file;
  JsonParseOptions json;
  // The deployment and run config the document will run with (optional): their parameter
  // layers and execution domains are checked against the graphs.
  const DeploymentDocument* deployment = nullptr;
  const RunConfigDocument* run_config = nullptr;
  // What the target platform supports (PRD §21.1); by default this platform's engines
  // (engine_capabilities()).
  EngineCapabilities capabilities = engine_capabilities();
  // Secrets the target's resolver knows; when set, a SecretRef naming another fails.
  std::optional<std::vector<std::string>> known_secrets;
  // Bound on the bytes the edge queues of one graph may hold together (0 = none).
  std::size_t queue_memory_budget = 0;
  // Resolves the subgraphs of instances a graph does not define inline
  // (LoadOptions::resolve_subgraph).
  SubgraphResolver resolve_subgraph;
};

struct ValidationReport {
  // Kind of the validated document (unset when its header is unreadable).
  std::optional<DocumentKind> kind;
  std::vector<Diagnostic> diagnostics;

  std::size_t count(Severity severity) const noexcept;
  bool ok() const noexcept { return count(Severity::Error) == 0; }
};

// The resource budget of `deployment` (ResourceBudget, D12) against the requests of the
// plugin hosts that serve node types of `registry` and of the deployment's remote peers: per
// budgeted resource, budget.resource-unbounded naming the contributors without a limit, else
// budget.resource-exceeded listing every contributor when the sum is above the budget.
// Empty without a budget, or within it. validate_document() reports them for a deployment,
// and the Control API refuses to deploy or run with a profile that has any.
std::vector<Diagnostic> check_resource_budget(const DeploymentDocument& deployment,
                                              const NodeRegistry& registry);

ValidationReport validate_document(std::string_view json, const ValidationOptions& options = {});
ValidationReport validate_document(const JsonValue& document,
                                   const ValidationOptions& options = {});
// Graphs and plans built in C++, validated through their canonical documents.
ValidationReport validate_graph(const GraphRevision& graph, const ValidationOptions& options = {});
ValidationReport validate_run_plan(const RunPlan& plan, const ValidationOptions& options = {});

// One line per diagnostic: "error graph.port-type $.edges[3]: <message>" (the document
// name, when not the validated one, prefixes the path: "deployment:$.params.a.b").
std::string format_diagnostics(const ValidationReport& report);
// {"ok": bool, "errors": n, "warnings": n, "kind": "...", "diagnostics": [...]}.
JsonValue diagnostics_to_json(const ValidationReport& report);

// ---- Compile report (FR-GRAPH-012) ----

// A node of a graph and where it runs.
struct ReportPlacement {
  std::string node;
  std::string type;
  // The execution domain ("default" when unset), or "dedicated:<node>" for a
  // DedicatedThread node, which gets its own thread.
  std::string domain;
  ConcurrencyModel concurrency = ConcurrencyModel::InstanceSerial;
  // Concurrent activations allowed (0 = bounded by the domain only).
  std::uint32_t max_concurrency = 1;
  // The node type's thread model and what the domain's CPU placement covers (FR-CPU-008).
  ThreadModel thread_model = ThreadModel::EngineManaged;
  PlacementGuarantee guarantee = PlacementGuarantee::AllThreads;
  // The node type's declared determinism and tolerance (NFR-DET-002): what replay comparison
  // applies to the node's graph outputs unless the caller names a comparator.
  Determinism determinism = Determinism::Deterministic;
  ComparisonTolerance tolerance;
};

// A place where payload bytes may be copied or moved.
struct ReportCopy {
  // "fan-out" (shared, zero copy; a writing consumer copies on write), "spill" (serialized
  // to disk and copied back), "coalesce" (the merge function may copy), "memory-domain"
  // (payloads converted by an fe.transfer node, CopyReason::Transfer), "serialization" (packets
  // cross a process or remote boundary: header and metadata serialized, payloads copied,
  // CopyReason::Ipc).
  std::string kind;
  // Edge ID or "<node>.<port>".
  std::string where;
  std::string detail;
};

// A memory domain conversion (FR-DATA-011): an fe.transfer node the builder inserted on an
// edge between ports of different memory domains, or one the graph names.
struct ReportTransfer {
  std::string node;
  // Inserted: the edge as connected ("from.port->to.port"); empty for a node of the graph.
  std::string edge;
  MemoryDomain from = MemoryDomain::HostHeap;
  MemoryDomain to = MemoryDomain::HostHeap;
  bool inserted = false;
};

// A node whose code runs behind a boundary (FR-GRAPH-004, FR-GRAPH-012, FR-PLUGIN-003).
struct ReportBoundary {
  std::string node;
  std::string type;
  // Who serves the type (never InProcess here).
  NodeHosting hosting = NodeHosting::Plugin;
  // The plugin library, or the remote endpoint ("10.0.0.5:7000").
  std::string location;
  // The boundaries crossed, of "process", "network", "serialization", "trust": a plugin is
  // only a trust boundary; a plugin host adds process and serialization; a remote host adds
  // the network.
  std::vector<std::string> crosses;
  // RemoteHost: "loopback" or "trusted network" (the endpoint was declared trusted).
  std::string network;
  // ProcessHost: the OS sandbox of the plugin host (NodeOrigin::sandbox: "none",
  // "strict, network none", ...).
  std::string sandbox;
  // Plugin and ProcessHost: the library's code signature (NodeOrigin::signature: "unchecked",
  // "signed (<signer>)").
  std::string signature;
  // Process and remote hosts: the edge IDs and graph ports ("input:<name>", "output:<name>")
  // whose packets cross into or out of the node, serialized and copied each way.
  std::vector<std::string> crossings;
  // Process and remote hosts: expected payload bytes per second each way, from a declared
  // rate (the deployment's maxBandwidthBytesPerS for the peer); 0 = unknown.
  std::uint64_t bandwidth_bytes_per_s = 0;
  // The rate's source, or why it is unknown.
  std::string bandwidth;
};

// How the schemas of an edge's ports were matched (FR-DATA-030, FR-GRAPH-002): only edges
// whose ports both declare a schema ID are listed.
struct ReportSchemaMatch {
  // The edge as connected ("from.port->to.port").
  std::string edge;
  // The rule used: kind Exact (equal versions, or one left unspecified; the only rule for a
  // schema that is not registered) or Range (a registered schema read at an older version).
  SchemaMatch match;
};

struct ReportBottleneck {
  std::string node;
  ConcurrencyModel concurrency = ConcurrencyModel::InstanceSerial;
  std::string domain;
  std::string reason;
};

struct ReportParam {
  std::string node;
  std::string param;
  UpdateMode mode = UpdateMode::Cold;
  ParamCategory category = ParamCategory::Runtime;
};

struct GraphReport {
  std::string graph;
  // The Run Plan phases running this graph (empty for a graph document).
  std::vector<PhaseKind> phases;
  std::size_t nodes = 0;
  std::size_t edges = 0;
  // Execution boundaries: the nodes served by a plugin, a plugin host or a remote host
  // (none when every node runs in the engine's process), and the placement of every node.
  std::vector<ReportBoundary> boundaries;
  std::vector<ReportPlacement> placements;
  std::vector<ReportCopy> copies;
  // Memory domain conversions, also listed in `copies` (kind "memory-domain").
  std::vector<ReportTransfer> transfers;
  // The schema match used on each edge whose ports declare a schema.
  std::vector<ReportSchemaMatch> schema_matches;
  // Queue budget: sums over every edge (graph input/output edges included) of
  // max_packets / max_bytes / max_staged_packets and of the SpillToDisk store bounds, and
  // the Input Group buffers (GraphRevision::matcher_demand()) against the graph budget.
  std::size_t queue_packets = 0;
  std::size_t queue_bytes = 0;
  std::size_t staged_packets = 0;
  std::size_t spill_packets = 0;
  std::size_t spill_bytes = 0;
  MatcherBudget matcher_demand;
  MatcherBudget matcher_budget;
  // Nodes that run one activation at a time on a data path.
  std::vector<ReportBottleneck> bottlenecks;
  // Domain and CPU placement conflicts (e.g. a blocking node allowed on a low-latency
  // domain, a domain the deployment does not define, a placement the target lacks), and the
  // nodes on a domain that is active only in some Run phases (FR-EXEC-004).
  std::vector<std::string> domain_conflicts;
  // Parameters that cannot change without pausing (Warm) or a new revision (Cold).
  std::vector<ReportParam> non_hot_params;
  // Expansion provenance: what each subgraph instance or template item expanded to.
  std::vector<InstanceExpansion> instances;
};

struct CompileReport {
  std::optional<DocumentKind> kind;
  std::vector<GraphReport> graphs;
  // The validation of the document (the report is empty when it has errors).
  ValidationReport validation;
};

// Validates the document and, when it has no errors, reports on every graph in it.
CompileReport compile_report(std::string_view json, const ValidationOptions& options = {});
std::string format_report(const CompileReport& report);
JsonValue report_to_json(const CompileReport& report);

}  // namespace fe::text
