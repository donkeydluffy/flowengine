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
  // When the spill store is full the edge behaves like Block.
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

  // Default options with `policy` and a capacity of `max_packets`.
  static EdgeOptions with_policy(QueueFullPolicy policy, std::size_t max_packets);
  // Scenario defaults (FR-QUEUE-003), used when connect() gets no options:
  //   Data    -> Block, 16 packets, 256 MiB   (core/raw data is never dropped silently)
  //   Preview -> LatestOnly, 1 packet          (real-time preview keeps the newest frame)
  //   Control -> Block, 64 packets             (control data is never dropped)
  //   State   -> Block, 64 packets             (state data is never dropped)
  static EdgeOptions defaults_for(TrafficClass traffic_class);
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
struct LifecycleTimeouts {
  std::int64_t configure_ns = 0;
  std::int64_t prepare_ns = 0;
  std::int64_t initialize_state_ns = 0;
  std::int64_t warmup_ns = 0;
  std::int64_t start_ns = 0;
  std::int64_t flush_ns = 0;
  std::int64_t stop_ns = 0;
  TimeoutAction action = TimeoutAction::Fail;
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
  // "from.port->to.port".
  std::string id;
  OutputPortRef from;
  InputPortRef to;
  EdgeOptions options;
};

// A named graph input (fed by SingleShotRequest::inputs) or output (collected into
// SingleShotResult::outputs), bound to a node port through an edge.
struct GraphPortBinding {
  std::string name;
  std::string node;
  std::string port;
  EdgeOptions options;
};

namespace detail {
struct GraphData;
struct GraphAccess;
class Validator;
}  // namespace detail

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
//   NotFound        unknown node type, node, port or Input Group, or a NodeOptions::config
//                   entry the type does not declare
//   AlreadyExists   duplicate node ID, edge, or graph input/output name
//   InvalidArgument bad identifier, incompatible port types/schemas/memory domains,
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
  // class, or of the input port's when that is Control or State.
  GraphBuilder& connect(OutputPortRef from, InputPortRef to,
                        std::optional<EdgeOptions> options = std::nullopt);
  // Graph input `name` feeds input port `to`.
  GraphBuilder& add_input(std::string name, InputPortRef to,
                          std::optional<EdgeOptions> options = std::nullopt);
  // Output port `from` is collected as graph output `name`.
  GraphBuilder& add_output(std::string name, OutputPortRef from,
                           std::optional<EdgeOptions> options = std::nullopt);
  // Graph-wide bound on the group buffers of all nodes (FR-MATCH-023, PRD §10.5).
  GraphBuilder& set_matcher_budget(MatcherBudget budget);

  Result<GraphRevision> build() const;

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

  Status add_nodes(detail::Validator& validator) const;
  Status add_connections(detail::Validator& validator) const;

  std::string name_;
  const NodeRegistry* registry_;
  std::vector<PendingNode> nodes_;
  std::vector<PendingEdge> edges_;
  std::vector<PendingBinding> inputs_;
  std::vector<PendingBinding> outputs_;
  MatcherBudget matcher_budget_;
};

}  // namespace fe
