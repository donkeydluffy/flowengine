// Engine, execution domains and graph instances (PRD §12.1, §12.3, FR-MAIN-001 SingleShot).
//
// Scheduling model (FR-SCHED-001): the unit of scheduling is an Activation = node instance
// + its consumed input packets + priority. An Activation is created only when the node is
// started, its inputs are ready, a concurrency slot is free and every Block edge it
// produces into has room. Activations are queued on the node's execution domain, whose
// persistent workers run them. Each domain has its own ready queue, worker count and
// per-node concurrency limit (FR-EXEC-001..003); it serves nodes round-robin within the
// highest pending priority so one busy source or long queue cannot monopolize it
// (FR-SCHED-004). Cancelling or failing a run purges its queued activations, releases its
// queued packets and notifies its nodes (FR-SCHED-005).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe {

inline constexpr std::string_view kDefaultDomain = "default";

// CPU placement mode (FR-CPU-002). Milestone A supports Automatic only; the others are
// rejected with Unimplemented and reported as unsupported by Engine::capabilities().
enum class PlacementMode : std::uint8_t {
  Automatic = 0,
  Prefer = 1,
  Restrict = 2,
};

struct ExecutionDomainOptions {
  // Letters, digits, '_' and '-'.
  std::string name;
  // Persistent worker threads, 1..256.
  std::uint32_t workers = 1;
  // Low-latency domains reject nodes that declare may_block (FR-SCHED-006).
  bool low_latency = false;
  // Cap on queued + running activations per Reentrant/KeySerial node; 0 = `workers`.
  std::uint32_t max_inflight_per_node = 0;
  PlacementMode placement = PlacementMode::Automatic;
};

struct EngineOptions {
  // Services used by the engine and offered to nodes. The pointed-to objects must outlive
  // the engine and every graph instance created from it.
  RuntimeHooks hooks;
  // Named domains. A domain named "default" overrides the built-in default domain.
  std::vector<ExecutionDomainOptions> domains;
  // Workers of the built-in default domain; 0 = hardware concurrency clamped to [2, 8].
  std::uint32_t default_domain_workers = 0;
  // Directory for SpillToDisk files; empty = the system temporary directory.
  std::string spill_directory;
  // Pool that restored spilled payloads are copied into (counted as CopyReason::Spill in
  // its CopyStats). If invalid, the engine creates one with lazily allocated size classes
  // up to 256 MiB per payload. A restore the pool cannot serve fails the run with a
  // status naming the edge.
  BufferPool spill_pool;
  // Engine-wide bound on group buffers (FR-MATCH-023): instantiate() reserves each graph's
  // GraphRevision::matcher_demand() against it until the instance is destroyed.
  MatcherBudget matcher_budget;
};

struct EngineCapabilities {
  bool placement_automatic = true;
  bool placement_prefer = false;
  bool placement_restrict = false;
  // Per-domain current CPU / migration / affinity metrics.
  bool cpu_metrics = false;
};

// CPU-related domain metrics. Unsupported in this release: `supported` is false and the
// fields keep their defaults.
struct CpuMetrics {
  bool supported = false;
  std::int32_t current_cpu = -1;
  std::uint64_t migrations = 0;
  std::uint64_t degradations = 0;
  std::uint64_t affinity_failures = 0;
};

// Execution domain metrics (FR-EXEC-005).
struct DomainMetrics {
  std::string name;
  PlacementMode placement = PlacementMode::Automatic;
  std::uint32_t workers = 0;
  bool low_latency = false;
  // True for the private thread of a DedicatedThread node.
  bool dedicated = false;
  // Activations dispatched to a worker (including ones skipped because their run was
  // cancelled after they were dequeued).
  std::uint64_t activations = 0;
  std::size_t queued = 0;
  std::uint32_t running = 0;
  // Busy time / (workers x lifetime), 0..1.
  double utilization = 0.0;
  std::uint64_t busy_ns = 0;
  // Enqueue -> start of execution.
  std::uint64_t total_queue_latency_ns = 0;
  std::uint64_t max_queue_latency_ns = 0;
  // Synchronous part of process()/flush() (a deferred activation's asynchronous part is
  // not included).
  std::uint64_t total_exec_latency_ns = 0;
  std::uint64_t max_exec_latency_ns = 0;
  CpuMetrics cpu;
};

// Edge queue metrics (FR-QUEUE-006). Counters are cumulative over the instance lifetime.
struct EdgeMetrics {
  std::string id;
  QueueFullPolicy policy = QueueFullPolicy::Block;
  std::size_t max_packets = 0;
  std::size_t max_bytes = 0;
  // Current queue depth and bytes, and their high-water marks.
  std::size_t depth = 0;
  std::size_t bytes = 0;
  std::size_t peak_depth = 0;
  std::size_t peak_bytes = 0;
  // Producer-side packets held back by backpressure, current and peak.
  std::size_t staged = 0;
  std::size_t peak_staged = 0;
  std::uint64_t pushed = 0;
  std::uint64_t popped = 0;
  // Arrivals that could not enter the queue directly: it was full, or earlier packets
  // were still staged or spilled.
  std::uint64_t overflows = 0;
  // Packets discarded by DropOldest/DropNewest/LatestOnly/Sample/Coalesce.
  std::uint64_t dropped = 0;
  std::uint64_t coalesced = 0;
  // SpillToDisk: packets written / restored, and the current spill store contents.
  std::uint64_t spilled = 0;
  std::uint64_t restored = 0;
  std::size_t spill_depth = 0;
  std::size_t spill_bytes = 0;
  // Time packets waited in the in-memory queue (entry into the queue -> consumption);
  // time spent staged or spilled before entering the queue is not included.
  std::uint64_t total_wait_ns = 0;
  std::uint64_t max_wait_ns = 0;
  // Time the edge spent applying backpressure (a producer was held back), including an
  // ongoing period, and how many such periods started.
  std::uint64_t backpressure_ns = 0;
  std::uint64_t backpressure_events = 0;
};

struct SingleShotRequest {
  // Packets per graph input name. Every name must be a graph input; inputs without an
  // entry receive nothing.
  std::map<std::string, std::vector<Packet>> inputs;
  // Bound on packets collected per graph output; exceeding it fails the run with
  // ResourceExhausted.
  std::size_t max_output_packets = 4096;
};

struct RunStats {
  std::uint64_t run_id = 0;
  // Process and flush activations that ran.
  std::uint64_t activations = 0;
  // Packets left in edge queues or Input Group buffers (never consumed) or discarded by
  // cancellation/failure.
  std::uint64_t unconsumed_packets = 0;
  std::int64_t duration_ns = 0;
};

struct SingleShotResult {
  // Packets per graph output name, in arrival order.
  std::map<std::string, std::vector<PacketRef>> outputs;
  RunStats stats;
};

namespace detail {
class EngineCore;
class InstanceCore;
}  // namespace detail

// A graph revision instantiated on an engine: nodes created, configured, prepared, state
// initialized and warmed up. Runs execute one at a time: a run_single_shot() call made
// while another is still executing (including stopping its nodes) fails with
// FailedPrecondition. Destroying the instance destroys its nodes; it must not be destroyed
// while one of its runs is executing, nor from a node callback.
class GraphInstance {
 public:
  GraphInstance(const GraphInstance&) = delete;
  GraphInstance& operator=(const GraphInstance&) = delete;
  GraphInstance(GraphInstance&&) = delete;
  GraphInstance& operator=(GraphInstance&&) = delete;
  ~GraphInstance();

  // SingleShot mode: starts the nodes, feeds the request's input set, runs until no more
  // activations are possible and no Input Group timer is pending, then, node by node in
  // topological order, closes the node's Input Groups (MatchReason::EndOfInput) and
  // flushes it; finally stops the nodes and returns the collected outputs. Fails with the
  // first error of the run (node failure, Fail policy, matcher policy, ...), Cancelled
  // after cancel(), Aborted when sources can no longer make progress (e.g. backpressure
  // from a node that never gets matching inputs), and FailedPrecondition when another run
  // is active or the engine was destroyed.
  Result<SingleShotResult> run_single_shot(SingleShotRequest request);

  // Cancels the active run, if any. Thread-safe.
  void cancel() noexcept;

  const GraphRevision& revision() const noexcept;
  // Metrics of every edge, including graph input/output edges.
  std::vector<EdgeMetrics> edge_metrics() const;
  // Metrics of every Input Group of every node (FR-MATCH-024), in node order.
  std::vector<InputGroupMetrics> input_group_metrics() const;
  // Metrics of the private threads of DedicatedThread nodes.
  std::vector<DomainMetrics> dedicated_domain_metrics() const;

 private:
  friend class Engine;
  explicit GraphInstance(std::shared_ptr<detail::InstanceCore> core) noexcept;

  std::shared_ptr<detail::InstanceCore> core_;
};

// Owns execution domains and their persistent workers. Destroying the engine cancels the
// active runs of its graph instances and waits until their activations have drained
// before stopping the workers; graph instances that outlive it can no longer run. The
// engine must not be destroyed from a node callback or another engine-owned thread (it
// would wait for the calling activation itself).
class Engine {
 public:
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;
  Engine(Engine&&) = delete;
  Engine& operator=(Engine&&) = delete;
  ~Engine();

  // InvalidArgument for bad domain options or duplicate names, Unimplemented for a
  // placement other than Automatic, ResourceExhausted if the spill pool cannot be created.
  static Result<std::unique_ptr<Engine>> create(EngineOptions options = {});

  // Creates the graph's nodes and runs Configure, Prepare, InitializeState and Warmup.
  // NotFound for an unknown execution domain, FailedPrecondition for a blocking node on a
  // low-latency domain, ResourceExhausted when the graph's matcher demand does not fit the
  // engine's remaining MatcherBudget, or the first lifecycle failure (prefixed with the
  // node ID).
  Result<std::unique_ptr<GraphInstance>> instantiate(const GraphRevision& graph);

  // instantiate() + GraphInstance::run_single_shot() + destruction of the instance.
  Result<SingleShotResult> run_single_shot(const GraphRevision& graph, SingleShotRequest request);

  std::vector<DomainMetrics> domain_metrics() const;
  EngineCapabilities capabilities() const noexcept;
  const RuntimeHooks& hooks() const noexcept;

 private:
  explicit Engine(std::shared_ptr<detail::EngineCore> core) noexcept;

  std::shared_ptr<detail::EngineCore> core_;
};

}  // namespace fe
