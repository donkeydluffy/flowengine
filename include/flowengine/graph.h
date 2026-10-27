// Graph construction (C++ Builder API, FR-PROTO-001) and immutable graph revisions
// (FR-GRAPH-001..005), with bounded edges and queue-full policies (FR-QUEUE-001..003).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/schema_registry.h"
#include "flowengine/status.h"

namespace fe {

// What an edge does when a packet arrives and its queue is full (FR-QUEUE-002). "Full"
// means the queue holds max_packets data packets, or adding the packet would exceed
// max_bytes (an empty queue always accepts one packet, however large). Control packets
// (Watermark, EndOfStream, Barrier; see flowengine/packet.h) are exempt (FR-QUEUE-003/005):
// they are never dropped, sampled or coalesced, never evicted to make room, and never
// count against max_packets or max_bytes, so they always enter the queue (behind staged or
// spilled packets, keeping FIFO order). A watermark directly behind another queued
// watermark replaces it with the later time, so their number stays bounded.
enum class QueueFullPolicy : std::uint8_t {
  // Backpressure (FR-QUEUE-004): the packet is held on the producer side ("staged") and
  // the producer gets no new activation until the queue has room again; the backpressure
  // therefore propagates up the graph. Workers never block. Admission is checked when an
  // activation starts, so staging absorbs what already-admitted activations emit: at most
  // (producer activations in flight) x (packets each emits). More than
  // EdgeOptions::max_staged_packets staged packets on the edge fails the run with
  // ResourceExhausted; size it for the producer's concurrency.
  Block = 0,
  // Discard the oldest queued packets until the new one fits.
  DropOldest = 1,
  // Discard the arriving packet.
  DropNewest = 2,
  // Discard every queued packet and keep only the arriving one.
  LatestOnly = 3,
  // Keep one of every `sample_every` overflowing packets (it replaces the oldest queued
  // packets as in DropOldest); discard the others. The first overflow is kept when
  // sample_every == 1, the sample_every-th otherwise.
  Sample = 4,
  // Merge the arriving packet into the newest queued packet with
  // EdgeOptions::coalesce(newest, arriving); without a coalesce function the arriving
  // packet replaces the newest one. If the merged queue exceeds max_bytes, the oldest
  // packets are dropped until it fits (the merged packet is always kept).
  Coalesce = 5,
  // Serialize overflowing packets to local temporary files (bounded by
  // EdgeOptions::spill) and restore them in FIFO order as the queue drains. Once a packet
  // is spilled, later packets go to the spill store until it is empty, so order is kept.
  // When the spill store is full the edge behaves like Block. Payloads are restored into
  // EngineOptions::spill_pool, and stay alive while anything downstream holds them; while
  // it has no free buffer the next packet stays spilled until one is released (see
  // flowengine/engine.h for when that fails the run as a stall).
  SpillToDisk = 6,
  // Fail the run with ResourceExhausted naming the edge.
  Fail = 7,
};

std::string_view queue_full_policy_name(QueueFullPolicy policy) noexcept;

// Merges `incoming` into `queued` (the newest queued packet) for the Coalesce policy. Runs
// with the engine's scheduling lock held: it must be fast and must not call into the
// engine. An error fails the run.
using CoalesceFunction =
    std::function<Result<Packet>(const Packet& queued, const Packet& incoming)>;

// Bounds of the SpillToDisk store of one edge. Bytes are payload bytes.
struct SpillOptions {
  std::size_t max_packets = 4096;
  std::size_t max_bytes = std::size_t{1} << 30U;  // 1 GiB
};

// Queue configuration of one edge. Every edge is bounded by packet count and bytes
// (FR-QUEUE-001); both bounds must be >= 1. Byte accounting sums the lengths of a packet's
// payload views (a buffer shared by several queued packets is counted once per packet).
struct EdgeOptions {
  QueueFullPolicy policy = QueueFullPolicy::Block;
  std::size_t max_packets = 16;
  std::size_t max_bytes = std::size_t{256} << 20U;  // 256 MiB
  // Block (and a full SpillToDisk store): producer-side overflow bound, >= 1.
  std::size_t max_staged_packets = 16;
  // Sample: keep one of every `sample_every` overflowing packets (>= 1).
  std::uint32_t sample_every = 2;
  // Coalesce: merge function (optional).
  CoalesceFunction coalesce;
  // SpillToDisk: bounds of the spill store.
  SpillOptions spill;
  // Deadline Hint (FR-QOS-003, flowengine/node.h): the latency budget of a packet on this
  // edge, from its entry into the queue to the start of the consumer activation that receives
  // it; 0 = the consumer node's budget (DeadlineHint::budget_ns), >= 0. The consumer's miss
  // policy applies. A packet the consumer receives as a side input (PortRole::Side) carries no
  // deadline. On an edge split by an inserted fe.transfer node (GraphTransfer) both edges get
  // the budget: the transfer node's activation and then the consumer's count it from the
  // packet's entry into their own edge.
  std::int64_t latency_budget_ns = 0;

  // Default options with `policy` and a capacity of `max_packets`.
  static EdgeOptions with_policy(QueueFullPolicy policy, std::size_t max_packets);
  // Scenario defaults (FR-QUEUE-003), used when connect() gets no options:
  //   Data    -> Block, 16 packets, 256 MiB   (core/raw data is never dropped silently)
  //   Preview -> LatestOnly, 1 packet          (real-time preview keeps the newest frame)
  //   Control -> Block, 64 packets             (control data is never dropped)
  //   State   -> Block, 64 packets             (state data is never dropped)
  static EdgeOptions defaults_for(TrafficClass traffic_class);
  // The options GraphBuilder gives an edge from `from` to `to` without explicit ones:
  // defaults_for() of the output port's traffic class, or of the input port's when that is
  // Control or State (data headed to a Control/State input is never dropped by default).
  // Graph inputs and outputs pass their port as both ends. An edge out of an fe.transfer
  // node is the exception: GraphBuilder gives it Block with one packet (GraphTransfer).
  static EdgeOptions defaults_for(const PortDescriptor& from, const PortDescriptor& to);
};

// What the engine does when a lifecycle call overruns its timeout (FR-NODE-018). Node
// code is never preempted: in both cases on_cancel() is called at the deadline and the
// engine waits for the call to return.
enum class TimeoutAction : std::uint8_t {
  // The step fails with DeadlineExceeded once the call returns (instantiation fails, or
  // the run fails and stops with StopMode::Abort).
  Fail = 0,
  // A warning is logged; the call's own result is used.
  Warn = 1,
};

// Lifecycle call timeouts of a node instance in nanoseconds; 0 = no timeout. Configure,
// Prepare, InitializeState and Warmup run in Engine::instantiate; Start and Stop at the
// beginning and end of every run. Flush is the flush activation and is timed like one
// (activation_timeout_ns applies when flush_ns is 0): with TimeoutAction::Fail the run
// fails at the deadline (as ActivationTimeoutPolicy::FailRun), with Warn it is logged.
// Freeze bounds each call of a Finalize freeze (prepare_freeze, snapshot, export_artifact).
struct LifecycleTimeouts {
  std::int64_t configure_ns = 0;
  std::int64_t prepare_ns = 0;
  std::int64_t initialize_state_ns = 0;
  std::int64_t warmup_ns = 0;
  std::int64_t start_ns = 0;
  std::int64_t flush_ns = 0;
  std::int64_t stop_ns = 0;
  TimeoutAction action = TimeoutAction::Fail;
  // After `action`, so aggregate initializers of the fields above keep their meaning.
  std::int64_t freeze_ns = 0;
};

// What happens to an activation that exceeds NodeOptions::activation_timeout_ns
// (FR-NODE-017). The timeout runs from the start of process() to the activation's
// completion (for a deferred activation: until its AsyncCompletion completes).
enum class ActivationTimeoutPolicy : std::uint8_t {
  // The run fails with DeadlineExceeded (and stops with StopMode::Abort). A deferred
  // activation is completed by the engine at once; a process() call still running is
  // waited for.
  FailRun = 0,
  // A deferred activation is completed by the engine as dropped (its inputs are released,
  // its later emits fail) and the run continues; RunStats::activation_timeouts counts it.
  // A process() call still running cannot be dropped: a warning is logged and it is
  // waited for.
  Drop = 1,
};

// Per-instance options of a node in a graph.
struct NodeOptions {
  // Execution domain name (FR-EXEC-001); empty selects the "default" domain.
  std::string domain;
  // Free-form parameters passed to Node::configure unchecked (NodeConfig::params).
  Metadata params;
  // Graph Revision values of the type's declared parameters (NodeDescriptor::params, the
  // "Graph" layer of the override chain, flowengine/config.h); checked against the schema
  // by GraphBuilder::build().
  ParamSet config;
  // Activation priority within the domain (higher runs first).
  std::int32_t priority = 0;
  // Allows a node that declares may_block to run on a low-latency domain (FR-SCHED-006).
  bool allow_blocking_on_low_latency = false;
  // Per Input Group ID: the configuration this instance selects (FR-MATCH-001). It
  // replaces the group's declared defaults as a whole and must stay within the type's
  // supported matchers and limits. Groups without an entry use the declared defaults.
  std::map<std::string, InputGroupConfig, std::less<>> input_groups;
  // Bound on the sum of this node's group buffers (FR-MATCH-023); 0 fields = no bound.
  MatcherBudget matcher_budget;
  // Per-activation timeout in nanoseconds (0 = none) and what happens when it expires.
  std::int64_t activation_timeout_ns = 0;
  ActivationTimeoutPolicy activation_timeout_policy = ActivationTimeoutPolicy::FailRun;
  // Lifecycle call timeouts (FR-NODE-018).
  LifecycleTimeouts lifecycle;
  // Deadline Hint (FR-QOS-003, flowengine/node.h): replaces the type's
  // NodeDescriptor::deadline as a whole when set (a zero budget removes the type's).
  std::optional<DeadlineHint> deadline;
};

struct OutputPortRef {
  std::string node;
  std::string port;
};

struct InputPortRef {
  std::string node;
  std::string port;
};

struct GraphNode {
  std::string id;
  std::string type_id;
  NodeDescriptor descriptor;
  NodeOptions options;
  // Effective Input Groups (declared or implicit) with the selected configurations.
  std::vector<InputGroupSpec> input_groups;
};

struct GraphEdge {
  // "from.port->to.port"; the edge into an inserted transfer node keeps the ID of the edge as
  // connected (GraphTransfer).
  std::string id;
  OutputPortRef from;
  InputPortRef to;
  EdgeOptions options;
  // How the schemas of the two ports were matched (FR-DATA-030); kind None when a port has
  // no schema ID. For an edge split by an inserted transfer node, the edge with the edge's
  // ID carries the match.
  SchemaMatch schema;
};

// A named graph input (fed by SingleShotRequest::inputs) or output (collected into
// SingleShotResult::outputs), bound to a node port through an edge.
struct GraphPortBinding {
  std::string name;
  std::string node;
  std::string port;
  EdgeOptions options;
};

// An fe.transfer node GraphBuilder inserted on an edge whose ports are in different memory
// domains (FR-DATA-011, flowengine/memory_transfer.h). The edge `from` -> `to` runs as two
// edges: `from` -> node.in, with the edge's ID and options, and node.out -> `to`
// ("<node>.out->to.port"), Block with one packet (so the first edge's policy decides the
// queueing). The edge's ID thus names the edge that carries the producer's packets, in the
// producer's memory domain: edge breakpoints, edge recording points, debug injection and
// EdgeMetrics find it under the ID it was connected with. The node ID is
// "fe-transfer-<from node>-<from port>-<to node>-<to port>", with "-2", "-3"... appended
// when another node has that ID; it is the same whenever the same graph is built.
struct GraphTransfer {
  std::string node;
  // The edge as connected: "from.port->to.port".
  std::string edge;
  OutputPortRef from;
  InputPortRef to;
  MemoryDomain from_domain = MemoryDomain::HostHeap;
  MemoryDomain to_domain = MemoryDomain::HostHeap;
};

namespace detail {
struct GraphData;
struct GraphAccess;
class Validator;
}  // namespace detail

// The part of a graph a GraphBuilder problem concerns: the graph as a whole, or one builder
// call (add_node, connect, add_input, add_output), see GraphIssue::index.
enum class GraphElement : std::uint8_t {
  Graph = 0,
  Node = 1,
  Edge = 2,
  Input = 3,
  Output = 4,
};

std::string_view graph_element_name(GraphElement element) noexcept;

// What a GraphBuilder check found wrong (static validation, FR-GRAPH-004).
enum class GraphCheck : std::uint8_t {
  // Empty graph name.
  GraphName = 0,
  // Invalid or duplicate node ID.
  NodeId = 1,
  // Node type not registered.
  NodeType = 2,
  // A NodeOptions::config value the type does not declare or its schema rejects.
  Params = 3,
  // Invalid per-node options (negative timeouts, an invalid Deadline Hint).
  NodeOptions = 4,
  // Invalid Input Group selection or configuration (unknown group, unsupported matcher,
  // value outside the declared limits, inconsistent roles/fields/policies).
  InputGroup = 5,
  // Group buffers exceeding the node or graph MatcherBudget.
  MatcherBudget = 6,
  // An edge or binding naming an unknown node or port.
  PortRef = 7,
  // Incompatible port data types, schemas or memory domains, a node with a GpuDevice port
  // while no DeviceBackend is registered, or a graph input or output on a GpuDevice port
  // (flowengine/device_backend.h).
  PortType = 8,
  // Duplicate edge, or an invalid or duplicate graph input/output name.
  Duplicate = 9,
  // Invalid edge queue options, or a dropping policy on a Control/State port.
  EdgeOptions = 10,
  // Several upstream edges on a FanIn::Single input.
  FanIn = 11,
  // A required input port (or a Required Input Group port) is not connected.
  RequiredInput = 12,
  // The graph contains a cycle.
  Cycle = 13,
};

std::string_view graph_check_name(GraphCheck check) noexcept;

// One problem found by GraphBuilder::check().
struct GraphIssue {
  GraphElement element = GraphElement::Graph;
  // Index of the builder call among the calls of the same kind, in call order (the third
  // connect() is Edge 2); 0 for GraphElement::Graph. Problems of a node's inputs (FanIn,
  // RequiredInput) refer to the node's add_node() call.
  std::size_t index = 0;
  GraphCheck check = GraphCheck::GraphName;
  // The Status build() would report for this problem.
  Status status;
};

// Validated, immutable graph version (FR-GRAPH-005). Copies share the same data. To
// change a graph, start a GraphBuilder from a revision and build a new one.
class GraphRevision {
 public:
  const std::string& name() const noexcept;
  // Process-unique, increasing revision number.
  std::uint64_t revision() const noexcept;
  const std::vector<GraphNode>& nodes() const noexcept;
  const std::vector<GraphEdge>& edges() const noexcept;
  const std::vector<GraphPortBinding>& inputs() const noexcept;
  const std::vector<GraphPortBinding>& outputs() const noexcept;
  // The transfer nodes GraphBuilder inserted (they are in nodes() and their edges in
  // edges()). Saving the graph as a document or starting a GraphBuilder from it gives back
  // the edges as connected, without these nodes.
  const std::vector<GraphTransfer>& transfers() const noexcept;
  // The registered schemas (flowengine/schema_registry.h) that ports of the graph's nodes
  // refer to, as the NodeRegistry the graph was built with had them, by ascending ID. Code
  // that checks packets against the graph's ports (debug injection, replay) applies the same
  // version ranges as the build did; a later change to the registry does not affect them.
  const std::vector<SchemaInfo>& schemas() const noexcept;
  // nullptr when the schema was not registered.
  const SchemaInfo* find_schema(std::uint32_t id) const noexcept;
  // Node indices (into nodes()) in a topological order.
  const std::vector<std::size_t>& topological_order() const noexcept;
  const MatcherBudget& matcher_budget() const noexcept;
  // Sum of the group buffer bounds of every node (bytes of groups with max_bytes = 0 are
  // not counted).
  MatcherBudget matcher_demand() const noexcept;
  // nullptr if absent.
  const GraphNode* find_node(std::string_view id) const noexcept;

 private:
  friend struct detail::GraphAccess;
  explicit GraphRevision(std::shared_ptr<const detail::GraphData> data) noexcept;

  std::shared_ptr<const detail::GraphData> data_;
};

// Builds a GraphRevision. Calls record the graph; build() validates it as a whole and
// reports the first problem with a precise Status:
//   NotFound        unknown node type, node, port or Input Group, a NodeOptions::config
//                   entry the type does not declare, or no converter for the domains of
//                   an fe.transfer node
//   AlreadyExists   duplicate node ID, edge, or graph input/output name
//   InvalidArgument bad identifier, incompatible port types/schemas, memory domains with
//                   no registered converter (otherwise a transfer node is inserted),
//                   undeclared fan-in, unconnected required input, invalid edge options,
//                   dropping policy on a Control/State port, invalid Input Group
//                   configuration (unsupported matcher, value outside the declared
//                   limits, inconsistent roles/fields/policies), or a cycle (feedback
//                   loops, FR-GRAPH-010, are not supported in this release), or a
//                   NodeOptions::config value that fails check_param()
//   ResourceExhausted group buffer bounds exceeding the node or graph MatcherBudget
class GraphBuilder {
 public:
  // `registry` must outlive build() calls.
  explicit GraphBuilder(std::string name, const NodeRegistry& registry = NodeRegistry::global());
  // Starts from an existing revision (nodes, edges and bindings are copied).
  explicit GraphBuilder(const GraphRevision& base,
                        const NodeRegistry& registry = NodeRegistry::global());

  // Node IDs use letters, digits, '_' and '-'.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): ID then type, as in every graph DSL.
  GraphBuilder& add_node(std::string id, std::string type_id, NodeOptions options = {});
  // Without options the edge uses EdgeOptions::defaults_for() of the output port's traffic
  // class, or of the input port's when that is Control or State; out of an fe.transfer node,
  // Block with one packet, as out of an inserted one (explicit options are kept as given).
  GraphBuilder& connect(OutputPortRef from, InputPortRef to,
                        std::optional<EdgeOptions> options = std::nullopt);
  // Graph input `name` feeds input port `to`.
  GraphBuilder& add_input(std::string name, InputPortRef to,
                          std::optional<EdgeOptions> options = std::nullopt);
  // Output port `from` is collected as graph output `name`. Without options the binding uses
  // EdgeOptions::defaults_for() of the port; out of an fe.transfer node, Block with one packet.
  GraphBuilder& add_output(std::string name, OutputPortRef from,
                           std::optional<EdgeOptions> options = std::nullopt);
  // Graph-wide bound on the group buffers of all nodes (FR-MATCH-023, PRD §10.5).
  GraphBuilder& set_matcher_budget(MatcherBudget budget);

  Result<GraphRevision> build() const;

  // Checks the graph like build() but does not stop at the first problem: returns every
  // problem found, in the order build() checks them, so the first one carries the Status
  // build() returns. Empty when build() succeeds. Problems that follow from an earlier one
  // are not reported: edges and bindings touching a node that was not accepted are skipped,
  // the inputs of a node with a failed or skipped incoming edge are not checked for
  // completeness, and cycles are looked for only when every node and edge was accepted.
  std::vector<GraphIssue> check() const;

 private:
  struct PendingEdge {
    OutputPortRef from;
    InputPortRef to;
    std::optional<EdgeOptions> options;
  };
  struct PendingBinding {
    std::string name;
    std::string node;
    std::string port;
    std::optional<EdgeOptions> options;
  };
  struct PendingNode {
    std::string id;
    std::string type_id;
    NodeOptions options;
    // Set when the builder starts from a revision whose types need not be registered.
    std::optional<NodeDescriptor> descriptor;
    NodeFactory factory;
  };

  // Each returns false once checking should stop (first-problem mode of build()).
  bool run_checks(detail::Validator& validator) const;
  bool add_nodes(detail::Validator& validator) const;
  bool add_connections(detail::Validator& validator) const;

  std::string name_;
  const NodeRegistry* registry_;
  std::vector<PendingNode> nodes_;
  std::vector<PendingEdge> edges_;
  std::vector<PendingBinding> inputs_;
  std::vector<PendingBinding> outputs_;
  MatcherBudget matcher_budget_;
};

}  // namespace fe
