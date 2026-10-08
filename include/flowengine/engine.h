// Engine, execution domains, graph instances and runs (PRD §7.3, §12.1, §12.3).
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
//
// Runs (FR-MAIN-001). A graph instance executes one run at a time, in one of three modes
// that drive nodes through exactly the same calls (the node SDK is mode-agnostic):
//   SingleShot        run_single_shot(): one input set in, collected outputs back; blocks.
//   FiniteBatch       start() / run_finite_batch(): sources read a finite dataset; the run
//                     completes once every source is done and all data drained; progress
//                     and source positions are reported; cancel() / stop() end it early.
//   ContinuousStream  start(): long-running; runs until stop() (or until every source is
//                     done); supports pause(), resume(), drain() and stop modes.
// Control calls (start, pause, resume, drain, stop, inject_barrier) only request a change
// and return at once; state(), wait_for_state(), wait() and wait_barrier() observe it.
// Each run is driven by a control thread of the instance (the caller's thread for
// SingleShot), which also serves timers: Input Group timeouts, activation timeouts and
// stop deadlines (no polling).
//
// End of a run. Sources end (source_done(), or a graceful stop); every node whose inputs
// all delivered End-of-Stream is flushed and sends End-of-Stream downstream; the run
// completes when every node finished. If the graph quiesces while some node never got
// End-of-Stream (its input waits in an edge behind a full Wait group), the engine ends the
// input of the remaining nodes one at a time in topological order (their groups resolve
// with MatchReason::EndOfInput, then they are flushed), as SingleShot did before.
//
// Barriers (FR-QUEUE-005, Flink-style aligned barriers): inject_barrier() inserts a
// barrier at every source between two activations. A node that received the barrier on an
// input edge stops reading that edge until every other connected input edge delivered it
// (or ended); it then processes everything it can form from the data before the barrier,
// lets in-flight activations finish, and forwards the barrier on all outputs. A barrier
// completes when it reached every sink (a node without connected outputs). Data a node
// cannot match yet (incomplete matches in its Input Group buffers) is not forced through:
// it is matcher state and may produce outputs after the barrier. Alignment holds back the
// edges that delivered the barrier, so a join whose group buffer cannot absorb the skew
// between its inputs may stall the run (reported as Aborted) while a barrier aligns.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/artifact.h"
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
  // Directory of file artifacts (flowengine/artifact.h): temporary files go to
  // "<dir>/.staging/", committed ones to "<dir>/run-<run id>/<phase>/<name>". Empty = a
  // per-engine directory under the system temporary directory. Created on first use;
  // committed files outlive the engine (remove them with ArtifactCatalog::remove()).
  std::string artifact_directory;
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
  // Current queue depth (data packets; control packets are not counted) and bytes, and
  // their high-water marks.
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
  // SpillToDisk: data packets written / restored, and the current spill store contents
  // (control packets keep their place in the store but are not counted here).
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
  // Data packets left in edge queues or Input Group buffers (never consumed) or discarded
  // by cancellation/failure. Control packets are not counted.
  std::uint64_t unconsumed_packets = 0;
  // Activations whose NodeOptions::activation_timeout_ns expired and that the engine
  // failed or dropped (an overrun of a running process() under Drop is only logged).
  std::uint64_t activation_timeouts = 0;
  std::int64_t duration_ns = 0;
};

struct SingleShotResult {
  // Packets per graph output name, in arrival order.
  std::map<std::string, std::vector<PacketRef>> outputs;
  RunStats stats;
};

enum class RunMode : std::uint8_t {
  SingleShot = 0,
  FiniteBatch = 1,
  ContinuousStream = 2,
};

std::string_view run_mode_name(RunMode mode) noexcept;

// State of a graph instance's current (or last) run.
enum class RunState : std::uint8_t {
  // No run was started yet.
  Idle = 0,
  // Nodes are being started.
  Starting = 1,
  Running = 2,
  // pause() requested: no new activations; in-flight ones are finishing.
  Pausing = 3,
  // No activation in flight and none dispatched until resume().
  Paused = 4,
  // drain() requested: sources are no longer activated; the rest of the graph processes
  // the data already emitted.
  Draining = 5,
  // Drained: no activation in flight and nothing more can happen without the sources
  // (resume() continues the run). Data a node cannot match stays queued.
  Drained = 6,
  // stop() requested; the run is ending.
  Stopping = 7,
  // Terminal states. Completed: ended gracefully (all data processed). Cancelled: ended
  // by an Immediate stop or cancel(). Aborted: ended by an Abort stop. Failed: ended by an
  // error.
  Completed = 8,
  Cancelled = 9,
  Aborted = 10,
  Failed = 11,
};

std::string_view run_state_name(RunState state) noexcept;
// Completed, Cancelled, Aborted or Failed.
bool is_terminal(RunState state) noexcept;

// Timeout value meaning "wait without limit".
inline constexpr std::int64_t kWaitForever = -1;

// How to end a run (FR-NODE-015, NFR-STAB-004).
struct StopRequest {
  // Graceful: stop the sources (no more source activations; each source is flushed and
  // sends End-of-Stream), drain the graph, flush every node, then stop the nodes.
  // Immediate: stop dispatching, discard queued data, notify nodes (on_cancel), wait for
  // in-flight activations, stop the nodes. Abort: as Immediate, but deferred activations
  // are completed by the engine instead of being waited for.
  StopMode mode = StopMode::Graceful;
  // Graceful only: time allowed for draining and flushing, in nanoseconds (0 = no limit).
  // When it expires the stop escalates to `escalate_to` (Immediate or Abort).
  std::int64_t timeout_ns = 0;
  StopMode escalate_to = StopMode::Immediate;

  static StopRequest graceful(std::int64_t timeout_ns = 0,
                              StopMode escalate_to = StopMode::Immediate) noexcept {
    return {StopMode::Graceful, timeout_ns, escalate_to};
  }
  static StopRequest immediate() noexcept { return {StopMode::Immediate, 0, StopMode::Immediate}; }
  static StopRequest abort() noexcept { return {StopMode::Abort, 0, StopMode::Abort}; }
};

// Progress of one source node (FR-MAIN-003).
struct SourceProgress {
  std::string node;
  SourceRecovery recovery = SourceRecovery::NotRecoverable;
  bool done = false;
  // Data packets the source emitted in this run.
  std::uint64_t emitted = 0;
  // The last ProcessContext::report_position(), if any.
  bool has_position = false;
  SourcePosition position;
};

struct RunProgress {
  std::uint64_t run_id = 0;
  RunMode mode = RunMode::SingleShot;
  RunState state = RunState::Idle;
  std::int64_t elapsed_ns = 0;
  // Process and flush activations completed so far.
  std::uint64_t activations = 0;
  // Data packets emitted by sources, and data packets consumed by sinks (nodes without
  // connected outputs, graph outputs included).
  std::uint64_t source_packets = 0;
  std::uint64_t sink_packets = 0;
  // Nodes that finished (flushed and sent End-of-Stream), of `nodes`.
  std::size_t finished_nodes = 0;
  std::size_t nodes = 0;
  // Sources in graph order (graph inputs, named "input:<name>", included).
  std::vector<SourceProgress> sources;
  // Fraction of the dataset consumed in [0, 1], from the sources that report a total
  // (done sources count as complete); -1 when no source reports a total.
  double fraction = -1.0;
};

// Called with every packet reaching a graph output, from an engine worker (calls for one
// output are serialized; different outputs may be called concurrently). Never called with
// engine locks held; must not destroy the graph instance.
using OutputCallback = std::function<void(std::string_view output, const PacketRef& packet)>;
// Called periodically by the run's control thread; must not call into the graph instance's
// blocking waits.
using ProgressCallback = std::function<void(const RunProgress& progress)>;

// Options of a FiniteBatch or ContinuousStream run (start()).
struct RunOptions {
  RunMode mode = RunMode::ContinuousStream;
  // Packets per graph input name, fed in order before the input ends (End-of-Stream).
  std::map<std::string, std::vector<Packet>> inputs;
  // Receives graph output packets. Without it they are collected into RunResult::outputs,
  // bounded by max_output_packets per output (exceeding it fails the run with
  // ResourceExhausted), which does not suit long streams.
  OutputCallback on_output;
  std::size_t max_output_packets = 4096;
  // Periodic progress report (optional), every progress_interval_ns (> 0).
  ProgressCallback on_progress;
  std::int64_t progress_interval_ns = 100'000'000;
  // Bound on barriers injected and not yet completed (>= 1).
  std::size_t max_pending_barriers = 16;
};

// Outcome of a FiniteBatch or ContinuousStream run. Retry-friendly: on failure or early
// stop, `progress.sources` holds the last reported position of every source, from which
// a recoverable source can resume.
struct RunResult {
  // OK when the run completed; otherwise why it ended (Cancelled for an Immediate stop or
  // cancel(), Aborted for an Abort stop or a stall, the first error otherwise).
  Status status;
  RunState state = RunState::Idle;
  RunMode mode = RunMode::ContinuousStream;
  // How the nodes were stopped.
  StopMode stop_mode = StopMode::Graceful;
  RunStats stats;
  RunProgress progress;
  // Packets per graph output name when RunOptions::on_output was not set.
  std::map<std::string, std::vector<PacketRef>> outputs;
};

enum class BarrierState : std::uint8_t {
  // Travelling through the graph.
  Pending = 0,
  // Reached every sink.
  Completed = 1,
  // The run ended before the barrier completed, or the engine ended a node's input at
  // quiescence (its remaining input, possibly ahead of the barrier, was dropped).
  Aborted = 2,
};

std::string_view barrier_state_name(BarrierState state) noexcept;

// Position of a source when a barrier was inserted after its output (the checkpointable
// Source Offset / Frame Range, FR-MAIN-003; A6 stores it with snapshots).
struct SourceCheckpoint {
  std::string node;
  SourceRecovery recovery = SourceRecovery::NotRecoverable;
  bool has_position = false;
  SourcePosition position;
};

struct BarrierInfo {
  std::uint64_t id = 0;
  std::string name;
  BarrierState state = BarrierState::Pending;
  std::uint64_t run_id = 0;
  // Monotonic clock, nanoseconds.
  std::int64_t injected_ns = 0;
  std::int64_t completed_ns = 0;
  // Sinks the barrier reached (or that finished before it could), of `sinks_total`.
  std::size_t sinks_reached = 0;
  std::size_t sinks_total = 0;
  // Sources in graph order, recorded as the barrier was inserted after each of them.
  std::vector<SourceCheckpoint> sources;
  // Why an Aborted barrier was aborted.
  std::string abort_reason;
};

namespace detail {
class EngineCore;
class InstanceCore;
}  // namespace detail

// Run Plans (flowengine/run_plan.h).
class RunPlan;
class Run;
struct RunRequest;
struct PlanRunResult;

// A graph revision instantiated on an engine: nodes created, configured, prepared, state
// initialized and warmed up. Runs execute one at a time: starting a run while another is
// still executing (including stopping its nodes) fails with FailedPrecondition. All
// methods are thread-safe. Destroying the instance stops an active start() run (Abort),
// waits for it to end and destroys the nodes. It must not be destroyed while a
// run_single_shot() call is executing, nor from a node, output or progress callback.
class GraphInstance {
 public:
  GraphInstance(const GraphInstance&) = delete;
  GraphInstance& operator=(const GraphInstance&) = delete;
  GraphInstance(GraphInstance&&) = delete;
  GraphInstance& operator=(GraphInstance&&) = delete;
  ~GraphInstance();

  // SingleShot mode, on the calling thread: starts the nodes, feeds the request's input
  // set (each graph input then ends with End-of-Stream), runs until every node finished
  // (see "End of a run" above), stops the nodes and returns the collected outputs. Fails
  // with the first error of the run (node failure, Fail policy, matcher policy, timeout,
  // ...), Cancelled after cancel(), Aborted when sources can no longer make progress (e.g.
  // backpressure from a node that never gets matching inputs), and FailedPrecondition
  // when another run is active or the engine was destroyed.
  Result<SingleShotResult> run_single_shot(SingleShotRequest request);

  // Starts a FiniteBatch or ContinuousStream run (InvalidArgument for SingleShot, unknown
  // graph inputs or bad options; FailedPrecondition while a run is active or after the
  // engine was destroyed). Returns once the run's control thread is launched (state
  // Starting); a node start() failure ends the run in state Failed.
  Status start(RunOptions options);
  // start() + wait() for a FiniteBatch run (options.mode is forced to FiniteBatch).
  Result<RunResult> run_finite_batch(RunOptions options);

  // Run control; each returns at once (FailedPrecondition when no run is active, for a
  // SingleShot run, or when the run is stopping; a request already in effect is a no-op).
  //   pause()   Running/Draining/Drained -> Pausing -> Paused: no new activations.
  //   resume()  Pausing/Paused/Draining/Drained -> Running.
  //   drain()   Running/Pausing/Paused -> Draining -> Drained: sources are no longer
  //             activated, the rest of the graph processes what was already emitted.
  //   stop()    -> Stopping -> Completed / Cancelled / Aborted (see StopRequest). A later
  //             stop() may escalate (Graceful -> Immediate -> Abort), never de-escalate.
  Status pause();
  Status resume();
  Status drain();
  Status stop(StopRequest request = {});
  // Stops the active run, if any, like stop(StopRequest::immediate()); also cancels a
  // SingleShot run, which then returns Cancelled.
  void cancel() noexcept;

  RunState state() const;
  // Waits until the run reaches `target` (OK with `target`), the run reaches a terminal
  // state that is not `target` (FailedPrecondition naming the state), or `timeout_ns`
  // passes (DeadlineExceeded). Returns at once if the state already is `target`.
  Result<RunState> wait_for_state(RunState target, std::int64_t timeout_ns = kWaitForever);
  // Waits for the run started by start() to end and hands over its result (once):
  // FailedPrecondition when there is none to collect (also when another wait() collected
  // it, or a new run discarded it uncollected), DeadlineExceeded on timeout.
  Result<RunResult> wait(std::int64_t timeout_ns = kWaitForever);
  // Snapshot of the current (or last) run's progress.
  RunProgress progress() const;

  // Inserts a barrier named `name` at every source that has not finished, between two of
  // its activations, and returns its id (increasing within a run). FailedPrecondition when
  // no run is active or it is ending; ResourceExhausted when
  // RunOptions::max_pending_barriers barriers are still pending.
  Result<std::uint64_t> inject_barrier(const std::string& name);
  // Waits until barrier `id` of the current (or last) run completed or was aborted, and
  // returns its record (NotFound for an unknown id, DeadlineExceeded on timeout).
  Result<BarrierInfo> wait_barrier(std::uint64_t id, std::int64_t timeout_ns = kWaitForever);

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

// Owns execution domains and their persistent workers, and the Artifact Catalog.
// Destroying the engine cancels its active Runs (their Cleanup phases are skipped) and the
// active runs of its graph instances, waits until the Runs ended and the activations have
// drained, then stops the workers; graph instances that outlive it can no longer run. The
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

  // Starts a Run of `plan` (flowengine/run_plan.h) on a driver thread and returns at
  // once. InvalidArgument for request inputs naming an omitted phase, an unknown graph
  // input or one fed by a Packets binding; FailedPrecondition once the engine is shutting
  // down.
  Result<std::unique_ptr<Run>> start_run(const RunPlan& plan, RunRequest request);
  // start_run() + Run::wait().
  Result<PlanRunResult> run_plan(const RunPlan& plan, RunRequest request);
  // The engine's Artifact Catalog (FR-ART-004).
  ArtifactCatalog artifacts() const;

  std::vector<DomainMetrics> domain_metrics() const;
  EngineCapabilities capabilities() const noexcept;
  const RuntimeHooks& hooks() const noexcept;

 private:
  explicit Engine(std::shared_ptr<detail::EngineCore> core) noexcept;

  std::shared_ptr<detail::EngineCore> core_;
};

}  // namespace fe
