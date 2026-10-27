// Versioned JSON documents for graphs, subgraphs, Run Plans, deployment profiles and run
// configs (FR-GRAPH-011, FR-PROTO-002; optional module fe_text). The C++ Builder API stays the
// authoritative interface (FR-PROTO-001): loading a document drives GraphBuilder /
// RunPlanBuilder, so a document is valid exactly when the builders accept it.
//
// Every document is a JSON object with "schemaVersion" (this release reads and writes 1;
// any other value is rejected) and "kind" (kGraphKind, kRunPlanKind, kDeploymentKind,
// kRunConfigKind or kSubgraphKind). Unknown fields are rejected, with the JSON path of the
// offending member ("$.nodes[2].tpye: unknown field"), so a typo never silently falls back
// to a default.
// Names of enumerations are the C++ enumerator names ("DropOldest", "NearestTimestamp").
// Field names are the C++ member names in lowerCamelCase; omitted fields keep the C++
// defaults, and savers omit fields equal to them, so saved documents are canonical:
// save(load(save(x))) == save(x).
//
// Graph document:
//   { "schemaVersion": 1, "kind": "flowengine.graph", "name": "basic",
//     "matcherBudget": {"maxPackets": 0, "maxBytes": 0},
//     "nodes":   [ {"id": "src", "type": "fe.ref.counter_source", "domain": "io",
//                   "config": {"count": 5}, "params": {...}, "priority": 0,
//                   "inputGroups": {"<group>": {"matcher": "NearestTimestamp", ...}},
//                   "matcherBudget": {...}, "activationTimeoutNs": 0,
//                   "activationTimeoutPolicy": "FailRun", "lifecycle": {...},
//                   "deadline": {"budgetNs": 5000000, "onMiss": "Drop"},
//                   "allowBlockingOnLowLatency": false} ],
//     "edges":   [ {"from": "src.out", "to": "sink.in", "options": {"policy": "Block", ...,
//                   "latencyBudgetNs": 2000000}} ],
//     "inputs":  [ {"name": "frames", "to": "node.port", "options": {...}} ],
//     "outputs": [ {"name": "result", "from": "node.port", "options": {...}} ] }
//   Ports are "<node>.<port>". An edge or port binding without "options" gets the defaults
//   of GraphBuilder::connect() / add_input() / add_output() (EdgeOptions::defaults_for(), or
//   one packet out of an fe.transfer node); "options" replaces them as a whole (omitted
//   fields take EdgeOptions' member defaults). "config" holds the Graph layer of the
//   declared parameters; "params" the free-form NodeOptions::params. "deadline" is
//   NodeOptions::deadline (absent = the type's Deadline Hint; "budgetNs" is always written)
//   and "latencyBudgetNs" EdgeOptions::latency_budget_ns (added without a schemaVersion
//   change: an older release refuses them as unknown fields).
//   An Input Group configuration starts from the factory defaults of its matcher
//   (InputGroupConfig::zip_by_order(), ::nearest_timestamp(), ...); packet fields are
//   written as PacketField::to_string() ("header.event_time_ns", "metadata:<key>").
//
// Parameter values (ParamValue): true / 42 / 0.5 / "text" / [1, 2] / [0.5, 1.0] / ["a"]
//   / {"secretRef": "<name>"} (only the reference is ever written, never a secret). Doubles
//   are written with a '.' or an exponent so they read back as doubles. An empty array, or
//   any value whose type would be ambiguous, may be written in the typed form
//   {"type": "DoubleArray", "value": []}; savers use it for empty arrays. When the node type
//   is registered, graph values are converted to the declared type (an integer for a
//   Double, an integer array for a DoubleArray, an empty array for any array type); values
//   in deployment and run-config documents are taken literally.
//
// Run Plan document: { ..., "kind": "flowengine.runplan", "name": "...",
//   "graphs": [ <graph document> | {"file": "relative/path.json"} ],
//   "phases": [ {"kind": "Main", "graph": "<graph name>", "options": {...}} ],
//   "bindings": [ {"kind": "Value", "from": "Prepare", "source": "...", "to": "Main",
//                  "target": "...", "valueType": "String", "required": true} ] }
//   Phases name their graph; GraphRevision::revision() numbers are process-local and never
//   written. {"file": ...} entries are read through LoadOptions::read_file. Savers write
//   every graph inline (once per distinct graph; two different graphs with one name fail).
//   "options": {"deviceTemplate": "<instance>"} on Main names the device template Prepare's
//   device list expands (PhaseOptions::device_template; added without a schemaVersion change:
//   an older release refuses it as an unknown field).
//
// Deployment document: { ..., "kind": "flowengine.deployment", "name": "lab",
//   "params": {"<node>": {"<param>": <value>}},
//   "executionDomains": [ {"name": "io", "workers": 2, "lowLatency": false,
//                          "maxInflightPerNode": 0, "placement": "Restrict",
//                          "cpus": {"logicalCpus": [2, 3], "physicalCores": 0,
//                                   "coreClass": "Performance", "numaNode": 0,
//                                   "avoidSmtSiblings": false, "preferSameLlc": false,
//                                   "include": [], "exclude": []},
//                          "onPlacementFailure": "DegradeToPrefer", "qos": "High",
//                          "activePhases": ["Main"], "useReleasedCpus": false} ],
//   "defaultDomainWorkers": 0,
//   "remotePeers": [ {"endpoint": "10.0.0.5:7000", "trustedNetwork": true,
//                     "callTimeoutNs": 0, "maxInflightBytes": 0,
//                     "maxBandwidthBytesPerS": 0} ],
//   "resourceBudget": {"memoryBytes": 0, "cpuMillicores": 0, "processes": 0,
//                      "bandwidthBytesPerS": 0} }
//   Exact CPU numbers live only here (FR-CPU-006): graphs name domains, never CPUs. Remote
//   peers live here for the same reason (FR-REMOTE-006: the graph model has no transport
//   concepts): a graph names node types, and the deployment says which remote host serves
//   them. The program that loads the profile at start (flowengine --profile,
//   flowengine-service --profile) connects each peer (flowengine/remote_node.h) and registers
//   its node types before graphs are loaded; so does the Control API when a profile is
//   published, deployed or used for a Run (ControlOptions::connect_remote_peers).
//   "remotePeers" is optional and was added without a schemaVersion change: documents without
//   it read as before, and an older release refuses a document that has it as an unknown
//   field. "maxBandwidthBytesPerS" (C3) is the declared rate the compile report uses.
//   "resourceBudget" (D12, optional, added the same way; 0 or absent = no budget for that
//   resource) bounds what the engine's plugin hosts and the deployment's remote sessions
//   request together on the host (ResourceBudget). "activePhases" and "useReleasedCpus" (E12,
//   ExecutionDomainOptions::active_phases / use_released_cpus, phase names as in "phases";
//   optional, added the same way) declare phase activation (FR-EXEC-004).
//
// Run config document: { ..., "kind": "flowengine.runconfig",
//   "params": {"<node>": {"<param>": <value>}},
//   "inputs": {"Main": {"<graph input>": [ <packet> ]}} }
//   Packets: {"header": {"sequence": 1, "eventTimeNs": 5, "streamKey": 0, ...,
//   "flags": ["Watermark"]}, "metadata": {"key": <bool|int|double|string>}}. Payloads
//   cannot be written in text (saving a packet with payloads fails).
//
// Subgraph document (FR-GRAPH-007): { ..., "kind": "flowengine.subgraph", "name": "camera",
//   "version": 2,
//   "nodes": [...], "edges": [...],                               as in a graph document
//   "inputs":  [ {"name": "trigger", "to": "capture.in"} ],        external input ports
//   "outputs": [ {"name": "frames", "from": "decode.out"} ],       external output ports
//   "params": [ {"name": "exposure", "targets": ["capture.exposureUs"], "default": 100,
//                "required": false} ],
//   "operations": [ {"name": "reset", "node": "capture", "operation": "reset"} ],
//   "resources": {"domains": [ {"name": "io", "minWorkers": 1} ],
//                 "matcherBudget": {"maxPackets": 0, "maxBytes": 0}} }
//   "version" (>= 1) is required where a graph defines the subgraph inline; in the Control API
//   repository the revision number is the version and a draft must not set it. External
//   ports take no "options" (edges to them have their own). A parameter's value becomes the
//   Graph-layer "config" value of every target; a required parameter has no default. Every
//   execution domain a node names must be listed in "resources.domains" (the default domain
//   need not be); "minWorkers" is checked against a deployment profile's domains. A subgraph
//   holds no instances of other subgraphs in this release.
//
// Instances and device templates (FR-GRAPH-008), in a graph document:
//   "subgraphs": [ <subgraph document with "version"> ],   (optional: inline definitions)
//   "instances": [ {"id": "cam", "subgraph": "camera", "version": 2, "params": {...}},
//                  {"id": "cams", "subgraph": "camera", "version": 2, "params": {...},
//                   "items": [ {"key": "dev0", "params": {"exposure": 50}}, ... ]} ]
//   An instance without "items" adds the subgraph's nodes once, with IDs "<id>__<node>"; a
//   template (with "items", possibly empty: a device or channel list) adds them once per item,
//   with IDs "<id>__<key>__<node>", so adding an item never renames another item's nodes.
//   Instance IDs and item keys use letters, digits, '_' and '-', never "__", and instance IDs
//   differ from node IDs. Edges and graph inputs/outputs name external ports as
//   "cam.trigger" or "cams[dev0].frames"; one end of an edge may name "cams[*].frames", which
//   adds one edge per item. Item parameters override the instance's, which override the
//   subgraph's defaults. Subgraphs come from "subgraphs", else LoadOptions::resolve_subgraph
//   (the Control API resolves published subgraph revisions). Instances are expanded when the
//   graph is loaded or validated: the GraphRevision holds the flat graph, and deployment and
//   run config parameters, Operations, checkpoints and recordings name its flat node IDs.
//   Saving it writes the document with its instances, in canonical form, with every subgraph
//   it uses inlined (so a published revision never changes under it); expand_graph() returns
//   the flat graph. Errors in an expanded element carry the path of the instance or item and
//   the subgraph element ("$.instances[1].items[0] -> camera@2:$.nodes[0].config").
//   "subgraphs" and "instances" were added without a schemaVersion change: documents without
//   them read as before.
//
// Not representable (saving fails with InvalidArgument naming the path): coalesce
// functions of Coalesce edges (EdgeOptions::coalesce; a Coalesce edge loaded from text
// replaces the newest packet), payloads of default or input packets, non-finite numbers
// and text that is not valid UTF-8. Semantic validators
// (NodeDescriptor::validate_params), factories and descriptors come from the NodeRegistry
// when loading, never from text.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

namespace fe::text {

inline constexpr std::int64_t kSchemaVersion = 1;
inline constexpr std::string_view kGraphKind = "flowengine.graph";
inline constexpr std::string_view kRunPlanKind = "flowengine.runplan";
inline constexpr std::string_view kDeploymentKind = "flowengine.deployment";
inline constexpr std::string_view kRunConfigKind = "flowengine.runconfig";
inline constexpr std::string_view kSubgraphKind = "flowengine.subgraph";

enum class DocumentKind : std::uint8_t {
  Graph = 0,
  RunPlan = 1,
  Deployment = 2,
  RunConfig = 3,
  Subgraph = 4,
};

std::string_view document_kind_name(DocumentKind kind) noexcept;

// Checks "schemaVersion" and "kind" of a document: InvalidArgument when either is missing,
// of the wrong type or unknown; FailedPrecondition for a schemaVersion this release does
// not support.
Result<DocumentKind> document_kind(const JsonValue& document);

// Reads the document a Run Plan references with {"file": path}; NotFound when absent.
using FileReader = std::function<Result<std::string>(std::string_view path)>;
// Returns the text of version `version` of subgraph `name` (a subgraph document); NotFound
// when there is none.
using SubgraphResolver =
    std::function<Result<std::string>(std::string_view name, std::uint64_t version)>;

struct LoadOptions {
  // Node types of graphs; nullptr = NodeRegistry::global().
  const NodeRegistry* registry = nullptr;
  // Resolves {"file": ...} graph references of Run Plans; empty = such references fail.
  FileReader read_file;
  JsonParseOptions json;
  // Resolves the subgraphs graph instances use that the graph does not define inline;
  // empty = such instances fail (NotFound).
  SubgraphResolver resolve_subgraph;
};

// A remote host whose node types a deployment uses (RemoteNodeLoader::connect() and the
// RemoteNodeOptions of the same names; 0 keeps the option's default).
struct RemotePeerSpec {
  std::string endpoint;
  bool trusted_network = false;
  std::int64_t call_timeout_ns = 0;
  std::uint64_t max_inflight_bytes = 0;
  std::uint64_t max_bandwidth_bytes_per_s = 0;
};

// What a deployment may request together on its host (D12, FR-SEC-009); 0 = no budget for
// that resource. The requests are the limits of every plugin host the engine runs
// (ProcessPluginOptions: max_memory_bytes, max_cpu_millicores, max_processes) and the
// bandwidth of the deployment's remote peers (maxBandwidthBytesPerS, each way). A request
// without a limit cannot be counted: under a budget for its resource it is an error, as is a
// sum above the budget (check_resource_budget() in flowengine/text/validation.h).
struct ResourceBudget {
  std::uint64_t memory_bytes = 0;
  std::uint64_t cpu_millicores = 0;
  std::uint64_t processes = 0;
  std::uint64_t bandwidth_bytes_per_s = 0;
};

// A deployment profile with the execution domains it deploys onto (EngineOptions::domains
// and default_domain_workers), which the static validation checks against the target's
// capabilities (PRD §21.1), the remote peers that serve some of its node types, and its
// resource budget.
struct DeploymentDocument {
  DeploymentProfile profile;
  std::vector<ExecutionDomainOptions> domains;
  std::uint32_t default_domain_workers = 0;
  std::vector<RemotePeerSpec> remote_peers;
  ResourceBudget budget;
};

// The per-Run inputs of a Run Plan execution: the Run Config layer and the input packets
// (RunRequest::run_config and RunRequest::inputs).
struct RunConfigDocument {
  ConfigOverlay params;
  std::map<PhaseKind, std::map<std::string, std::vector<Packet>>> inputs;
};

// Loaders accept a document text (parsed with LoadOptions::json) or a parsed value. Errors
// carry the JSON path: InvalidArgument for syntax/structure problems, NotFound for an
// unknown node type ("$.nodes[1].type: ..."), and the builders' statuses prefixed with the
// path of the element they concern.
Result<GraphRevision> load_graph(std::string_view json, const LoadOptions& options = {});
Result<GraphRevision> load_graph(const JsonValue& document, const LoadOptions& options = {});
Result<RunPlan> load_run_plan(std::string_view json, const LoadOptions& options = {});
Result<RunPlan> load_run_plan(const JsonValue& document, const LoadOptions& options = {});
Result<DeploymentDocument> load_deployment(std::string_view json,
                                           const JsonParseOptions& options = {});
Result<DeploymentDocument> load_deployment(const JsonValue& document);
Result<RunConfigDocument> load_run_config(std::string_view json,
                                          const JsonParseOptions& options = {});
Result<RunConfigDocument> load_run_config(const JsonValue& document);

// Checks a subgraph document (it builds as a graph whose inputs and outputs are its external
// ports; parameter targets, Operations and domains name its nodes; with a registry, targets
// are declared parameters and Operations declared Operations) and returns its canonical
// text. InvalidArgument / NotFound with the JSON path otherwise.
Result<std::string> canonical_subgraph(std::string_view json, const LoadOptions& options = {});

// One instance (or template item) of a graph and what it expanded to.
struct InstanceExpansion {
  // "<instance>" or "<template>[<item>]".
  std::string id;
  std::string instance;
  // The item key (empty for a plain instance).
  std::string item;
  std::string subgraph;
  std::uint64_t version = 0;
  // Effective parameter values (item over instance over the subgraph's default).
  std::map<std::string, ParamValue, std::less<>> params;
  // Flat node IDs, and the edges ("<from>-><to>") it contributed.
  std::vector<std::string> nodes;
  std::vector<std::string> edges;
  // Its Operations: name -> "<flat node>.<operation>".
  std::map<std::string, std::string, std::less<>> operations;
  // Its resource requirements: execution domain -> minimum workers.
  std::map<std::string, std::uint32_t, std::less<>> domains;
  // JSON path of the instance or item.
  std::string path;
};

struct GraphExpansion {
  // The flat graph document (no "instances"), as the engine runs it.
  JsonValue document;
  std::vector<InstanceExpansion> instances;
};

// The DeviceTemplateExpander of graphs loaded from documents (FR-PREP-005,
// flowengine/run_plan.h "Device lists"): the graph's document with the template's "items"
// replaced by the devices of the PreparedRunContext ({"key": <device>, "params": <its
// parameters>}), loaded as load_graph() would, so every check of a published graph applies to
// the list. load_run_plan() sets it on the plans it builds. It keeps options.registry
// (nullptr = NodeRegistry::global(), which must outlive the plan's Runs) and options.json.
DeviceTemplateExpander device_template_expander(const LoadOptions& options = {});

// Expands the instances of a graph document into the flat graph (see "Subgraphs and device
// templates" above), without building it; load_graph() errors otherwise.
Result<GraphExpansion> expand_graph(std::string_view json, const LoadOptions& options = {});

// Savers return the canonical document (see above).
// graph_to_json() of a graph loaded from a document with instances returns that document in
// canonical form (instances kept, every subgraph it uses inlined), not the flat graph.
Result<JsonValue> graph_to_json(const GraphRevision& graph);
Result<JsonValue> run_plan_to_json(const RunPlan& plan);
Result<JsonValue> deployment_to_json(const DeploymentDocument& deployment);
Result<JsonValue> run_config_to_json(const RunConfigDocument& run_config);
// write_json() of the above, indented by 2.
Result<std::string> save_graph(const GraphRevision& graph);
Result<std::string> save_run_plan(const RunPlan& plan);
Result<std::string> save_deployment(const DeploymentDocument& deployment);
Result<std::string> save_run_config(const RunConfigDocument& run_config);

// JSON form of single values, as used inside documents.
JsonValue param_value_to_json(const ParamValue& value);
Result<ParamValue> param_value_from_json(const JsonValue& value);

}  // namespace fe::text
