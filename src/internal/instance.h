// Graph instance runtime: node lifecycle, admission control, input matching, control
// packets (Watermark / End-of-Stream / Barrier) and runs in the three modes.
//
// Concurrency: one scheduling lock (`mutex_`) guards every edge queue, every Input Group
// buffer and all per-node scheduling and run state of the instance. Node code (process,
// flush, on_cancel, lifecycle) and user callbacks (outputs, progress, log sink) never run
// with it held; matcher code runs under it and never calls into the engine. Lock order:
// instance lock -> domain lock (domains never call back into an instance while holding
// their lock).
//
// Control thread and timers: every run is driven by one control thread (the
// run_single_shot caller, or the instance's controller thread for start()). It starts and
// stops the nodes, sleeps until the earliest timer (Input Group timeouts per node,
// activation timeouts, the graceful-stop deadline, the next progress report) or until a
// scheduling event wakes it, fires due timers, detects quiescence and stalls, and ends the
// run, without polling. (A lifecycle call with a timeout gets a short-lived watchdog
// thread, since it runs on the calling thread itself.) A node's group deadline is only armed while
// it can accept an activation: a busy or backpressured node re-evaluates its groups when
// it becomes schedulable again.
//
// Control packets: a node consumes the control packet at the head of an input edge
// before any data behind it. Watermarks advance the consuming port's group watermark; when
// the node's input watermark (minimum over its open input edges) rises, the node is
// fenced: it ingests nothing more until it settled (no bundle can be formed from what it
// buffers now, nothing parked, no activation in flight) and then forwards the watermark.
// Incomplete matches still buffered (waiting for a timeout or more input) are matcher
// state: they survive the fence and may produce outputs after it.
// End-of-Stream closes the edge, the port once all its edges ended, and ends the node's
// input once every edge ended; the node then settles, is flushed and sends End-of-Stream.
// A barrier blocks its edge until every open input edge delivered it; the node then
// settles, delivers the barrier to its BarrierAll groups (one activation each), settles
// again and forwards the barrier. Settling waits for in-flight activations, so a forwarded
// control packet always follows every output of the activations formed before it.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/device_backend.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet_tap.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/config_resolve.h"
#ifdef FE_HAVE_DEBUG
#include "internal/debug.h"
#endif
#include "internal/domain.h"
#include "internal/edge_queue.h"
#include "internal/event_bus.h"
#include "internal/input_group.h"
#include "internal/log_context.h"
#include "internal/node_threads.h"
#include "internal/state_services.h"
#include "internal/warmup.h"

namespace fe::detail {

class InstanceCore;
class PhaseServices;
struct GraphData;

// Process-unique id shared by graph runs and Run Plan Runs.
std::uint64_t next_run_id() noexcept;
// Makes next_run_id() return at least `next` from now on (ids never go back).
void advance_run_ids(std::uint64_t next) noexcept;

// Snapshot: Node::snapshot() for a checkpoint barrier (no inputs, emits nothing).
enum class ActivationKind : std::uint8_t { Process = 0, Flush = 1, Snapshot = 2 };

// One activation: node + consumed inputs. Shared by the ready queue, the executing worker
// and (for deferred activations) the AsyncCompletion handle.
class ActivationState : public std::enable_shared_from_this<ActivationState> {
 public:
  std::shared_ptr<InstanceCore> instance;
  std::size_t node = 0;
  ActivationKind kind = ActivationKind::Process;
  std::uint64_t run_id = 0;
  bool keyed = false;
  std::uint64_t key = 0;
  // Per input port; immutable from enqueue until the activation finishes.
  std::vector<std::vector<PacketRef>> inputs;
  // The bundle's group, trigger and reason (default for source/flush activations).
  MatchInfo match;
  // The node's configuration when the activation was dispatched.
  std::shared_ptr<const ConfigSnapshot> config;
  // Snapshot activations: the checkpoint being built.
  std::shared_ptr<CheckpointBuild> checkpoint;

  // Guarded by the instance lock.
  bool deferred = false;
  bool process_returned = false;
  bool completed = false;
  bool finished = false;
  Status completion_status;
  // Timeout deadline while registered with the instance (kNever otherwise).
  std::int64_t deadline = kNever;
  // Deadline Hint (FR-QOS-003): the deadline set at dispatch (kNever = none), and once a
  // worker started the activation, how late it started and whether it runs degraded.
  std::int64_t due_ns = kNever;
  std::int64_t lateness_ns = 0;
  bool degraded = false;
  // The engine finished a deferred activation (timeout, Abort) before its handle did.
  std::atomic<bool> engine_finished{false};
  // Its timeout expired while process() was running: a deferred part is completed by the
  // engine as soon as process() returns (counted then when `overdue_counts`).
  bool overdue = false;
  bool overdue_counts = false;
  // The node's error was counted (NodeMetrics::errors) when process() failed.
  bool error_counted = false;
#ifdef FE_HAVE_DEBUG
  // Debugging (instance lock): set at dispatch while a session needs it (internal/debug.h).
  std::unique_ptr<ActivationDebug> debug;
#endif
};

// Timeout of an activation of `kind` (0 = none).
std::int64_t activation_timeout(const NodeOptions& options, ActivationKind kind) noexcept;

// Runs a dequeued activation on the calling worker, which started it at `started_ns`
// (monotonic clock).
void execute_activation(const std::shared_ptr<ActivationState>& state, std::int64_t started_ns);

// Builds the private-constructor context objects.
struct ContextAccess {
  static ProcessContext process_context(ActivationState* state) noexcept {
    return ProcessContext(state);
  }
  static AsyncCompletion completion(std::shared_ptr<ActivationState> state) noexcept {
    return AsyncCompletion(std::move(state));
  }
  // Gives a lifecycle context the log context of the instance making the call.
  static void attach(LifecycleContext& ctx, const InstanceCore* instance) noexcept {
    ctx.instance_ = instance;
  }
};

// Engine-wide matcher budget (FR-MATCH-023): graph instances reserve their demand while
// they exist. Thread-safe.
class MatcherBudgetPool {
 public:
  explicit MatcherBudgetPool(MatcherBudget limit) noexcept : limit_(limit) {}

  // ResourceExhausted when `demand` does not fit what is left.
  Status reserve(const MatcherBudget& demand, const std::string& graph_name);
  void release(const MatcherBudget& demand) noexcept;

 private:
  std::mutex mutex_;
  MatcherBudget limit_;
  MatcherBudget used_;
};

// What a graph instance takes from its engine.
struct EngineEnvironment {
  RuntimeHooks hooks;
  std::map<std::string, std::shared_ptr<Domain>, std::less<>> domains;
  // Path prefix for spill files (directory + engine-unique stem).
  std::string spill_prefix;
  BufferPool spill_pool;
  std::shared_ptr<MatcherBudgetPool> matcher_budget;
  SecretResolver secret_resolver;
  std::shared_ptr<StateStore> state_store;
  // The event stream (never null in an engine).
  std::shared_ptr<EventBus> events;
  // EngineOptions::node_latency_metrics.
  bool node_latency = true;
  // EngineOptions::debug.
  DebugPolicy debug;
};

// A committed config transaction a node has not switched to yet.
struct PendingConfig {
  std::shared_ptr<const ConfigSnapshot> snapshot;
  EffectBoundary boundary = EffectBoundary::NextFrameBarrier;
  // NextFrameBarrier / NamedBarrier: the barrier to switch at (0 = a NamedBarrier not
  // injected yet).
  std::uint64_t barrier = 0;
  std::string barrier_name;
  std::int64_t timestamp_ns = 0;
};

// A validated config transaction (instance_config.cpp): per patched node its new runtime
// layer, the IDs set / reset and the update handed to the node.
struct ConfigPlanEntry {
  std::size_t node = 0;
  ParamSet runtime;
  std::vector<std::string> set;
  std::vector<std::string> reset;
  ConfigUpdate update;
};

struct ConfigPlan {
  // In graph order.
  std::vector<ConfigPlanEntry> entries;
  UpdateMode mode = UpdateMode::Hot;
  std::uint64_t epoch = 0;
};

// An operation invocation in progress (behind OperationContext).
class OperationCall {
 public:
  std::string instance_id;
  std::string operation;
  ParamSet args;
  std::shared_ptr<const ConfigSnapshot> config;
  const RuntimeHooks* hooks = nullptr;
  ParamSet result;
  // Log context: the invoking instance (which joins its operation threads before it is
  // destroyed), the node and the graph run active at the invocation (0 when none).
  const InstanceCore* instance = nullptr;
  std::size_t node = 0;
  std::uint64_t run_id = 0;
};

struct OperationAccess {
  static OperationContext context(OperationCall* call) noexcept { return OperationContext(call); }
};

class GraphInputNode;
class GraphOutputNode;

enum class NodeRole : std::uint8_t { User = 0, GraphInput = 1, GraphOutput = 2 };

// Progress of a node through a run.
enum class NodePhase : std::uint8_t {
  // Consuming input (or, for a source, producing).
  Active = 0,
  // Input ended; the flush activation is dispatched once the node settled.
  Finishing = 1,
  // The flush activation is in flight.
  Flushing = 2,
  // Flushed; End-of-Stream sent on every output edge.
  Finished = 3,
};

// Consumer-side control state of one edge.
struct EdgeControl {
  // End-of-Stream taken from the edge: nothing more is read from it.
  bool eos = false;
  // Id of the barrier taken from the edge while the consumer aligns it (0 = none); the
  // edge is not read until the barrier is forwarded.
  std::uint64_t barrier = 0;
  // Highest watermark taken from the edge.
  std::int64_t watermark = kNoWatermark;
};

// A group-local port of a node input port.
struct GroupPort {
  std::size_t group = 0;
  std::size_t local = 0;
};

// A barrier of the current run.
struct BarrierRecord {
  BarrierInfo info;
  PacketRef packet;
  // Per node: the sink reached (or finished before) the barrier.
  std::vector<bool> reached;
};

struct NodeRuntime {
  std::string id;
  NodeDescriptor descriptor;
  NodeOptions options;
  NodeRole role = NodeRole::User;
  NodeFactory factory;
  std::unique_ptr<Node> node;
  // Typed views of `node` for internal graph input/output nodes.
  GraphInputNode* graph_input = nullptr;
  GraphOutputNode* graph_output = nullptr;
  std::shared_ptr<Domain> domain;
  // GpuQueueBound nodes while a DeviceBackend is registered: the queue created for the node
  // before it and destroyed after it (LifecycleContext / ProcessContext::device_queue()).
  std::shared_ptr<DeviceBackend> device_backend;
  DeviceQueue device_queue;
  // User nodes: the Thread Service (LifecycleContext::start_thread()); null for graph
  // input/output nodes.
  std::unique_ptr<NodeThreads> threads;
  // What the node reported during warmup() (LifecycleContext::report_warmup_*).
  WarmupTracker warmup;
  bool dedicated = false;
  std::uint32_t slot_limit = 1;
  bool key_serial = false;
  bool external_async = false;
  bool is_source = false;
  // An fe.transfer node (flowengine/memory_transfer.h): dispatched only while its pool has
  // room for the parked bundle's converted buffers.
  bool transfer = false;
  // Edge indices per input / output port.
  std::vector<std::vector<std::size_t>> input_edges;
  std::vector<std::vector<std::size_t>> output_edges;
  // Input Groups (FR-MATCH-001), and the group polled first next time (round-robin).
  std::vector<std::unique_ptr<InputGroupRuntime>> groups;
  std::size_t next_group = 0;
  // Group ports of each node input port.
  std::vector<std::vector<GroupPort>> port_groups;
  // Any input port connected.
  bool has_inputs = false;
  // No connected output edge (barrier completion counts sinks).
  bool is_sink = false;
  std::size_t input_edge_count = 0;
  std::uint64_t arrival_counter = 0;

  // Scheduling state, guarded by the instance lock.
  std::uint32_t in_flight = 0;
  // Metrics (instance lock, NodeMetrics): process/flush activations ended and failed, data
  // packets consumed and emitted, synchronous execution latency.
  std::uint64_t activations = 0;
  std::uint64_t errors = 0;
  std::uint64_t inputs = 0;
  std::uint64_t outputs = 0;
  LatencyHistogram latency;
  std::vector<std::uint64_t> busy_keys;
  bool source_done = false;
  bool flush_pending = false;
  bool dirty = false;
  bool started = false;
  // A formed bundle waiting for its KeySerial key (or a free slot).
  std::unique_ptr<MatchBundle> parked;
  // Transfer nodes: the parked bundle waits for converted buffers to be released (set by
  // the last evaluation of the node).
  bool pool_wait = false;
  // Earliest Input Group timeout while the node is schedulable, else kNever.
  std::int64_t deadline = kNever;
  // Deadline Hint in effect (NodeOptions::deadline, else the type's) and its outcomes
  // (instance lock, NodeMetrics::deadline).
  DeadlineHint deadline_hint;
  DeadlineMetrics deadline_metrics;

  // Run phase and control-packet state, guarded by the instance lock.
  NodePhase phase = NodePhase::Active;
  // Debugging (instance lock; instance_debug.cpp), next to `phase` as schedule_locked()
  // reads both: the step the node runs (StepKind + 1, 0 = none), a one-shot pass of the
  // BeforeActivation check for the bundle it was held before, and the stop holding the node
  // (0 = none; a held node starts no activation and takes no input).
#ifdef FE_HAVE_DEBUG
  std::uint8_t debug_step = 0;
  bool debug_pass = false;
  std::uint64_t debug_stop = 0;
#endif
  // Input ended at quiescence (see InstanceCore::force_next_locked): the remaining input
  // is ignored and the flush ignores backpressure.
  bool forced_end = false;
  // Connected input edges that have not delivered End-of-Stream.
  std::size_t open_input_edges = 0;
  // Watermark to forward once settled (kNoWatermark = none: the node is not fenced).
  std::int64_t pending_watermark = kNoWatermark;
  std::int64_t forwarded_watermark = kNoWatermark;
  // Barrier being aligned (0 = none), its packet, the edges that delivered it, and the
  // next group considered for a BarrierAll barrier activation.
  std::uint64_t aligning_barrier = 0;
  PacketRef barrier_packet;
  std::size_t aligned_edges = 0;
  std::size_t barrier_group = 0;
  // Sources: barriers to insert after the activations in flight.
  std::deque<std::uint64_t> pending_barriers;
  // Sources: data packets emitted and the last reported position.
  std::uint64_t emitted = 0;
  bool has_position = false;
  SourcePosition position;

  // Configuration (instance lock): override layers, the epoch each runtime value was set
  // in, the applied snapshot, and committed transactions not applied yet (oldest first).
  ParamLayers layers;
  std::map<std::string, std::uint64_t, std::less<>> runtime_epochs;
  std::shared_ptr<const ConfigSnapshot> config;
  std::deque<PendingConfig> pending_config;
  // Captured for a checkpoint whose barrier it has not forwarded yet: no bundle is formed.
  bool checkpoint_hold = false;
  // Restore: the records for initialize_state() and the Input Group state of the first run.
  RestoreView restore;
  std::vector<GroupSnapshot> restore_groups;
};

class InstanceCore : public std::enable_shared_from_this<InstanceCore> {
 public:
  // Creates the nodes and runs Configure..Warmup. On failure every created node has been
  // destroyed (reverse creation order).
  // `services` attaches the instance to a Run Plan phase attempt (may be null).
  static Result<std::shared_ptr<InstanceCore>> create(const GraphRevision& graph,
                                                      EngineEnvironment environment,
                                                      std::shared_ptr<PhaseServices> services,
                                                      InstanceOptions options = {});

  InstanceCore(const InstanceCore&) = delete;
  InstanceCore& operator=(const InstanceCore&) = delete;
  InstanceCore(InstanceCore&&) = delete;
  InstanceCore& operator=(InstanceCore&&) = delete;
  // May run on any thread (including a domain worker). The control thread has been joined
  // by destroy_nodes() (GraphInstance's destructor) before.
  ~InstanceCore();

  Result<SingleShotResult> run_single_shot(SingleShotRequest request);
  Status start(RunOptions options);
  Status pause();
  Status resume();
  Status drain();
  Status stop(const StopRequest& request);
  void cancel() noexcept;
  RunState state() const;
  Result<RunState> wait_for_state(RunState target, std::int64_t timeout_ns);
  Result<RunResult> wait(std::int64_t timeout_ns);
  RunProgress progress() const;
  Result<std::uint64_t> inject_barrier(const std::string& name);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): id, then timeout.
  Result<BarrierInfo> wait_barrier(std::uint64_t id, std::int64_t timeout_ns);
  // Engine destruction: no new runs; cancels the active run and waits until no activation
  // of this instance is queued or running.
  void shutdown_for_engine() noexcept;
  // Stops an active start() run (Immediate) and joins its control thread, stops dedicated
  // threads and destroys the nodes. No run_single_shot() call may be executing.
  void destroy_nodes() noexcept;

  // Configuration (instance_config.cpp).
  std::uint64_t config_epoch() const;
  std::uint64_t membership_epoch() const noexcept { return membership_epoch_; }
  Result<ConfigCommit> commit_config(const ConfigTransaction& transaction);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): epoch, then timeout.
  Status wait_config(std::uint64_t epoch, std::int64_t timeout_ns);
  Result<std::vector<ParamProvenance>> config_provenance(std::string_view node) const;
  // Operations (instance_operation.cpp).
  Result<OperationRecord> invoke_operation(const OperationRequest& request);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): id, then timeout.
  Result<OperationRecord> watch_operation(std::uint64_t id, std::int64_t timeout_ns);
  std::vector<OperationRecord> operation_audit() const;
  // Checkpoints (instance_state.cpp).
  Result<CheckpointInfo> checkpoint(const CheckpointRequest& request);
  const std::shared_ptr<StateStore>& state_store() const noexcept { return store_; }

  // Revision cutover (instance_state.cpp; Engine::cutover()). cutover_refusal(): why the run
  // cannot be cut over (OK when it can). cutover_checkpoint() holds the run like a Warm update
  // (reconfiguring_; Hot transactions are refused too), drains it at a checkpoint barrier so
  // that every source emits nothing after the barrier, pauses it once the barrier reached every
  // sink (`halted_ns` = then) and writes the checkpoint; on failure the hold is released and
  // the run continues as it was. cutover_release() ends the hold: the run resumes as it was
  // (`resume`, the cutover failed), or stays as the cutover left it (it was stopped).
  Status cutover_refusal() const;
  // A stop/start cutover: holds the run as cutover_checkpoint() does, without draining it.
  Status cutover_hold();
  Result<CheckpointInfo> cutover_checkpoint(const std::string& name, std::int64_t timeout_ns,
                                            std::int64_t& halted_ns);
  void cutover_release(bool resume);

  // Domain updates (instance_config.cpp; Engine::update_domain()). hold_for_domain() holds and
  // quiesces the run as a Warm transaction does (FailedPrecondition / DeadlineExceeded as
  // commit_warm(); nothing held on failure); release_domain() recomputes the concurrency slots
  // of the nodes on `domain` and resumes the run as it was.
  enum class WarmResume : std::uint8_t { Running, Paused, Drained };
  Status hold_for_domain(std::int64_t deadline, WarmResume& resume);
  void release_domain(const Domain& domain, WarmResume resume);
  // The concurrency slots of the nodes on `domain` (an instance created during the update).
  void refresh_domain(const Domain& domain);
  bool uses_domain(const Domain* domain) const;

#ifdef FE_HAVE_DEBUG
  // Debugging (instance_debug.cpp; flowengine/debug.h). attach_debug(): FailedPrecondition
  // when another open session is attached. detach_debug() resumes the session's stops.
  Status attach_debug(const std::shared_ptr<DebugCore>& core);
  void detach_debug(const DebugCore* core) noexcept;
  // Resumes stop `stop` of `core` held at `point`, then runs `step`; NotFound when no node is
  // held by it (it ended meanwhile).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): core, stop, point, step.
  Status debug_resume(const DebugCore* core, std::uint64_t stop, StopPoint point,
                      std::optional<StepKind> step);
  // Node `node` as it is now, bounded by `max_packets` per collection.
  Result<NodeSnapshot> debug_snapshot(std::string_view node, std::size_t max_packets) const;
  // Intervention `kind` at `stop` (DebugCore::intervene()) on the packet `held` it holds
  // (Replace, Drop, Duplicate) or into edge `edge` (Inject); returns what the stop holds
  // afterwards (the replacement, null once dropped). NotFound once the stop ended.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the stop, then the intervention.
  Result<PacketRef> debug_intervene(const DebugCore* core, const DebugStop& stop,
                                    const PacketRef& held, Intervention kind, std::string_view edge,
                                    Packet* packet);
#endif

  // A tap attached at run time (the shadow run of fe_recording; internal/engine_access.h),
  // beside the engine's: wants() is asked for every edge now, under the instance lock, and
  // the packets of the edges it wants are handed to it as to the engine's tap. One at a time
  // (FailedPrecondition otherwise). Once detach_tap() returns it is no longer called.
  Status attach_tap(std::shared_ptr<PacketTap> tap);
  void detach_tap(const PacketTap* tap) noexcept;

  const GraphRevision& revision() const noexcept { return graph_; }
  std::vector<EdgeMetrics> edge_metrics() const;
  std::vector<InputGroupMetrics> input_group_metrics() const;
  std::vector<DomainMetrics> dedicated_domain_metrics() const;
  std::vector<NodeMetrics> node_metrics() const;

  // Activation callbacks (from contexts and workers).
  void execute(const std::shared_ptr<ActivationState>& state, std::int64_t started_ns);
  Status emit(ActivationState& state, std::size_t port, const PacketRef& packet);
  // A fresh packet: its epoch is stamped before it becomes shared (no copy).
  Status emit(ActivationState& state, std::size_t port, Packet packet);
  AsyncCompletion defer(ActivationState& state);
  // Returns whether this call finished the activation.
  bool complete(ActivationState& state, Status status);
  // Completion of a handle destroyed or overwritten while pending.
  void abandon(ActivationState& state);
  void source_done(const ActivationState& state) noexcept;
  Status report_position(const ActivationState& state, const SourcePosition& position);
  bool cancelled() const noexcept { return terminated_.load(std::memory_order_acquire); }
  // The run is ending and deferred activations are completed by the engine instead of
  // being waited for (Abort stop, escalation to Abort, instance destruction).
  bool aborting_locked() const noexcept { return cancelled() && abort_deferred_; }
  const RuntimeHooks& hooks() const noexcept { return environment_.hooks; }
  const EngineEnvironment& environment() const noexcept { return environment_; }
  PhaseServices* phase_services() const noexcept { return services_.get(); }
  // The instance's log context (graph, and Run Plan Run and phase when it executes one),
  // plus node `node` (kNoIndex = none) and graph run `run_id`.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then run id.
  LogContext log_context(std::size_t node, std::uint64_t run_id) const noexcept;
  // The memory hint of the domain node `id` runs on (LifecycleContext::numa_placement()).
  NumaPlacement numa_placement(std::string_view id) const;
  // Node `id` (nullptr when none has it) / `node`, for the contexts' device queue accessors.
  const NodeRuntime* node_runtime(std::string_view id) const noexcept;
  const NodeRuntime& node_runtime(std::size_t node) const noexcept { return *nodes_[node]; }
  // LifecycleContext::report_warmup_estimate() / _progress() for node `id`: records the report
  // and publishes it as a WarmupProgress event unless one was published recently. It reports
  // the progress when `has_progress`, else the estimate.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): estimate, flag, then progress.
  Status report_warmup(std::string_view id, std::int64_t estimated_ns, bool has_progress,
                       std::uint64_t done, std::uint64_t total) const;
  // Warmup of node `n` returned `status`: publishes the final WarmupProgress event when the
  // node reported.
  void finish_warmup(std::size_t n, const Status& status) const;
  // Writes `record` with `context` to the engine's log sink and publishes it: as `typed`
  // when given, else as an Alert when it is Warn or above (internal/event_bus.h report()).
  void report(const LogRecord& record, const LogContext& context,
              Event* typed = nullptr) const noexcept;
  // Publishes an event that has no log line, with `context`.
  void publish(Event event, const LogContext& context) const;
  std::string_view instance_id(std::size_t node) const noexcept { return nodes_[node]->id; }

 private:
  InstanceCore(GraphRevision graph, EngineEnvironment environment,
               std::shared_ptr<PhaseServices> services, InstanceOptions options);

  // Configuration setup: checks the overlays and builds every user node's configuration
  // (before Configure); `manifest` restores the runtime layer and epoch.
  Status read_restore_manifest(std::unique_ptr<Manifest>& manifest) const;
  // Sets membership_epoch_ from InstanceOptions::membership_epoch, the restored checkpoint
  // (null = none) and InstanceOptions::membership_change.
  Status resolve_membership_epoch(const Manifest* manifest);
  // Creates the runtime of every node and edge (no node object yet) and the lifecycle order.
  Status build_nodes(const GraphData& data);
  void start_dedicated_domains();
  Status setup_config(const Manifest* manifest);
  Status setup_node_config(NodeRuntime& node, const Manifest* manifest);
  // Restore: validates the checkpoint against the graph, loads and migrates the records
  // and the Input Group snapshots.
  Status load_restore(const Manifest& manifest);
  Status restore_groups();
  // The node's applied configuration (takes the lock).
  std::shared_ptr<const ConfigSnapshot> config_of(std::size_t node) const;
  // Switches node `n` to every pending configuration up to `epoch`.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then epoch.
  void apply_config_locked(std::size_t node, std::uint64_t epoch);
  void apply_all_config_locked();
  // Effect boundaries (see flowengine/config.h).
  void config_at_source_dispatch_locked(std::size_t node);
  // NOLINTBEGIN(bugprone-easily-swappable-parameters): node index, then a value.
  void config_at_barrier_locked(std::size_t node, std::uint64_t barrier);
  void config_at_data_locked(std::size_t node, std::uint64_t epoch);
  // NOLINTEND(bugprone-easily-swappable-parameters)
  // Sources: watermark / timestamp boundaries around an emitted packet.
  void config_before_emit_locked(std::size_t node, const Packet& packet);
  void config_after_emit_locked(std::size_t node, const Packet& packet);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): state, port, packet forms.
  Status emit_checked_locked(ActivationState& state, std::size_t port, const PacketRef& shared,
                             Packet* owned);
  // Stamps the emitting activation's Config Epoch and the instance's Membership Epoch on a
  // data packet whose epochs are unset (a graph input's packets always).
  void stamp_owned_locked(const ActivationState& state, Packet& packet);
  PacketRef stamp_locked(const ActivationState& state, const PacketRef& packet);
  std::uint64_t emit_epoch_locked(const ActivationState& state) const;
  // Validates, prepares and commits a transaction (commit_config() without its event).
  Result<ConfigCommit> commit_transaction(const ConfigTransaction& transaction);
  // Commit steps of a transaction (instance_config.cpp).
  Result<ConfigPlan> plan_config(const ConfigTransaction& transaction);
  // Plan steps: the patched nodes and their layers (lock held), one node's new values, and
  // the Immediate restriction.
  Status collect_plan_locked(const ConfigTransaction& transaction, ConfigPlan& plan,
                             std::vector<ParamLayers>& layers) const;
  Status plan_entry(const ConfigTransaction& transaction, ConfigPlan& plan, ConfigPlanEntry& entry,
                    ParamLayers& layers) const;
  Status check_immediate(const ConfigPlan& plan) const;
  // Warm steps: drain then pause the run (false on timeout), apply + warm up the patched
  // nodes, resume.
  bool quiesce_locked(std::unique_lock<std::mutex>& lock, std::int64_t deadline);
  Status apply_warm(const ConfigPlan& plan);
  void resume_after_warm_locked(WarmResume resume);
  // The concurrency slots of the user nodes on `domain` after its worker count changed.
  void refresh_slot_limits_locked(const Domain& domain);
  Result<ConfigCommit> commit_hot(const ConfigTransaction& transaction, ConfigPlan& plan);
  Result<ConfigCommit> commit_warm(const ConfigTransaction& transaction, ConfigPlan& plan);
  void abort_prepared(const ConfigPlan& plan, std::size_t prepared);
  // Records the plan's layers and the new epoch; schedules or applies the snapshots.
  ConfigCommit commit_locked(const ConfigTransaction& transaction, const ConfigPlan& plan,
                             std::uint64_t barrier, bool immediate);
  bool run_dispatching_locked() const;

  // Checkpoints (instance_state.cpp).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then run id.
  StateNamespace state_namespace(std::size_t node, std::uint64_t run_id) const;
  // At a checkpoint barrier (or a node finishing before it): captures the node's Input
  // Groups and dispatches its snapshot activation; returns whether one was dispatched.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then barrier id.
  bool capture_checkpoint_locked(std::size_t node, std::uint64_t barrier);
  void capture_finished_locked(std::size_t node);
  // checkpoint() steps: register the build and inject its barrier; wait until the barrier
  // and the snapshot activations settled; write the Input Group records and the manifest.
  // `cutover`: the run pauses once the barrier completed (cutover_checkpoint()).
  Result<std::shared_ptr<CheckpointBuild>> begin_checkpoint_locked(const std::string& name,
                                                                   bool cutover = false);
  // After await_checkpoint(): removes the records of a failed checkpoint, or writes the
  // committed one; publishes the event.
  Result<CheckpointInfo> commit_checkpoint(CheckpointBuild& build, const BarrierInfo& barrier,
                                           const Status& settled, std::uint64_t run_id);
  // A cutover's checkpoint barrier completed: dispatch stops (as pause()).
  void halt_for_cutover_locked();
  Status cutover_refusal_locked() const;
  Status await_checkpoint(std::unique_lock<std::mutex>& lock, CheckpointBuild& build,
                          std::int64_t timeout_ns, BarrierInfo& barrier);
  Status write_checkpoint(CheckpointBuild& build, const BarrierInfo& barrier, CheckpointInfo& info,
                          std::vector<std::string>& written);
  NodeCheckpoint node_checkpoint(std::size_t node, const CheckpointBuild& build) const;
  // State-store key prefix of the checkpoint named by `token`.
  Result<std::string> checkpoint_location(const std::string& token) const;
  // Finalize freeze (instance_state.cpp, PhaseOptions::freeze): whether the drained graph
  // run is frozen, and the protocol itself, run by end_run() before the nodes are stopped
  // (no lock held).
  bool freeze_requested() const noexcept;
  Status freeze();
  // The Finalize Barrier, the participants and the State Snapshot build (lock held).
  Status begin_freeze_locked(FreezeBuild& pending);
  // One freeze call of a participant (Cancelled once the phase is canceled).
  Status freeze_call(std::size_t node, std::string_view step, const std::function<Status()>& call);
  // Phase 1: prepare_freeze() on every participant. Phase 2: snapshot() on every one and
  // the manifest; then export_artifact() on every one.
  Status prepare_freeze_members(FreezeBuild& pending);
  Status write_freeze_snapshot(FreezeBuild& pending);
  Status export_freeze_members(FreezeBuild& pending);
  // Records a completed barrier `name` once the run drained (every node finished), with
  // the sources' final positions.
  const BarrierInfo& record_drained_barrier_locked(const std::string& name);
  // Restore steps.
  Status validate_restore(const Manifest& manifest,
                          std::vector<std::vector<const StateMigrator*>>& paths) const;
  Status load_node_restore(NodeRuntime& node, const ManifestNode& saved,
                           const std::vector<const StateMigrator*>& path);
  // A restored group's data packets without a Membership Epoch (format-1 checkpoints) take
  // the instance's.
  void adopt_membership(GroupSnapshot& group, EpochRule rule) const;
  void join_operations() noexcept;
  void reap_operations_locked();
  // The node index of an invocable operation: NotFound, PermissionDenied otherwise.
  Result<std::size_t> find_invocable(const OperationRequest& request,
                                     const OperationDescriptor*& spec) const;
  // Construction.
  Status add_user_node(const GraphNode& node, NodeFactory factory);
  void add_internal_node(NodeRole role, const std::string& name);
  static Status create_groups(NodeRuntime& node, const std::vector<InputGroupSpec>& specs);
  Status reserve_matcher_budget();
  // Creates the queues of the graph's edges and of its input/output bindings.
  void wire_edges(const GraphData& data);
  // Asks the engine's packet tap (if any) which edges it observes.
  void setup_taps();
  // Edge `e` as offered to PacketTap::wants().
  TapPoint tap_point(std::size_t e) const;
  // Source flags, Input Groups and domains of every node, once edges are wired.
  Status finish_nodes(const GraphData& data);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, called with named indices.
  void add_edge(std::string id, std::size_t from, std::size_t from_port, std::size_t to,
                std::size_t to_port, const EdgeOptions& options);
  Status run_lifecycle_setup();
  Status lifecycle_error(std::size_t node, std::string_view step, const Status& status) const;
  // Runs lifecycle call `call` of node `node` (no lock held). With a timeout, a watchdog
  // calls on_cancel() at the deadline; an overrun then fails with DeadlineExceeded
  // (TimeoutAction::Fail) or logs a warning (Warn) once the call returned.
  Status call_node(std::size_t node, std::string_view step, std::int64_t timeout_ns,
                   const std::function<Status()>& call);
  void destroy_nodes_reverse() noexcept;
  void log(LogLevel level, std::string_view component, std::string_view message,
           const LogContext& context, Event* typed = nullptr) const noexcept;

  // Run control.
  // Validates graph input names and reserves the instance for a run (lock held).
  Status begin_run_locked(RunMode mode, std::map<std::string, std::vector<Packet>>& inputs,
                          std::size_t max_output_packets);
  // Executes the reserved run on the calling thread: starts the nodes, drives the run,
  // stops the nodes, and releases the reservation.
  RunResult run_body();
  void run_controller();
  // Drives the started run until it ended (lock held; released for user code).
  void control_loop(std::unique_lock<std::mutex>& lock);
  enum class LoopStep : std::uint8_t { Again, Wait, Exit };
  // The first transfer node and the first SpillToDisk edge still waiting for a pool buffer.
  struct PoolWaits {
    const NodeRuntime* transfer = nullptr;
    const EdgeQueue* edge = nullptr;
  };
  // Applies due activation timeouts (notifying nodes unlocked); true when it did anything.
  bool apply_timeouts(std::unique_lock<std::mutex>& lock, std::int64_t now);
  // One control step of a run that is ending (cancelled, stopped or failed).
  LoopStep step_ending(std::unique_lock<std::mutex>& lock);
  // One control step of a running run; lowers `wake` to the next timer it serves.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): lock, time, then output.
  LoopStep step_running(std::unique_lock<std::mutex>& lock, std::int64_t now, std::int64_t& wake);
  // Wind-down after control_loop: discards leftovers, stops the nodes, builds the result.
  RunResult end_run(std::unique_lock<std::mutex>& lock, std::int64_t started_ns);
  // Releases the reservation; a start() run's result is published for wait() (and an empty
  // result returned), a SingleShot result is returned.
  RunResult release_run_locked(RunResult result);
  Status start_nodes();
  Status stop_nodes(StopMode mode);
  // Also publishes RunStateChanged; `error` is why a run ended (terminal states).
  void set_state_locked(RunState state, const Status& error = {});
  // Wakes the control thread.
  void notify_controller_locked();
  // Earliest Input Group deadline of any node.
  std::int64_t earliest_deadline_locked() const;
  void fire_timers_locked(std::int64_t now);
  // Applies due activation timeouts; returns the nodes to notify (on_cancel) and the
  // warnings to log once the lock is released.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): time, then two outputs.
  void fire_activation_timeouts_locked(std::int64_t now, std::vector<std::size_t>& cancel,
                                       std::vector<std::string>& warnings);
  // Abort stop: completes every pending deferred activation.
  void abort_deferred_locked();
  void escalate_stop_locked();
  // Ends the input of the first unfinished node in lifecycle order (quiescence fallback).
  void force_next_locked();
  void detect_stall_locked();
  // Re-evaluates the pool waits (transfer nodes waiting for converted buffers, SpillToDisk
  // edges waiting to restore a packet): true when one went on (the nodes concerned are then
  // drained); `waits` gets the first of each kind still waiting.
  bool poll_pool_waits_locked(std::int64_t now, PoolWaits& waits);
  // At quiescence, with the pool waits left by poll_pool_waits_locked(): a holder outside the
  // graph (a recorder, an output callback, another instance sharing the spill pool) may still
  // release a buffer, so while one waits its pool is checked again every millisecond
  // (lowering `wake`), and only after a second of quiescence does the run fail as a stall
  // (under drain() it stays Drained). Returns whether it decided the step (`step`).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): time, then outputs.
  bool pool_stall_locked(std::int64_t now, const PoolWaits& waits, std::int64_t& wake,
                         LoopStep& step);
  // Retries every waiting spill restore (setting `changed` when one changed something);
  // returns the first edge still waiting, or null.
  const EdgeQueue* retry_restores_locked(std::int64_t now, bool& changed);
  // The stall error of a transfer node (`waiting`), else of a spill restore (`starved`).
  static Status pool_stall_error(const NodeRuntime* waiting, const EdgeQueue* starved);
  // Whether the group owning `edge`'s consumer port resolves incomplete matches at the end
  // of input (missing policy other than Wait), so the forced end of input drains the edge.
  bool resolves_at_end_locked(std::size_t edge) const;
  // After the forced end of input: fails the run if an exempted edge is still staged.
  void report_unresolved_stall_locked();
  // Discards every Input Group buffer and parked bundle; returns the packets discarded.
  std::size_t clear_groups_locked();
  void notify_cancel() noexcept;
  RunProgress progress_locked(std::int64_t now) const;
  bool control_api_ready_locked(Status& error, std::string_view what) const;

  // Control packets and node phases (instance lock held).
  // Consumes control packets at the heads of the node's readable input edges; returns
  // whether any was consumed.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  Result<bool> take_control_heads_locked(std::size_t node, std::int64_t now);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, edge, packet.
  Status handle_control_locked(std::size_t node, std::size_t edge, const PacketRef& packet);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, then port.
  void update_port_watermark_locked(std::size_t node, std::size_t port);
  // Fences the node when its input watermark rose above what it forwarded.
  void maybe_fence_watermark_locked(std::size_t node);
  // No data may be ingested: watermark fence, forced end, or a fully aligned barrier.
  static bool ingest_blocked(const NodeRuntime& node) noexcept;
  static bool barrier_aligned(const NodeRuntime& node) noexcept;
  // Ingestion stopped for a control step (fence, alignment, end of input).
  static bool control_phase(const NodeRuntime& node) noexcept;
  // Performs the node's next control step if it settled (nothing in flight or parked, and
  // the caller found no bundle to form); returns whether anything changed.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  bool try_settle_locked(std::size_t node, std::int64_t now);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  bool start_flush_locked(std::size_t node, std::int64_t now);
  // Records barrier `name` at the sources (marking them dirty); the caller runs
  // drain_locked() afterwards, once it set up what the barrier triggers.
  Result<std::uint64_t> inject_barrier_locked(const std::string& name);
  void finish_node_locked(std::size_t node);
  // Pushes a control packet to every output edge of the node.
  void forward_control_locked(std::size_t node, const PacketRef& packet);
  // Unblocks the node's input edges after its barrier; `forward` sends it downstream (or
  // records a sink's arrival), otherwise it is dropped (aborted barrier).
  void forward_barrier_locked(std::size_t node, bool forward);
  bool park_barrier_bundle_locked(std::size_t node);
  void inject_source_barrier_locked(std::size_t node);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): barrier id, then node index.
  void barrier_reached_locked(std::uint64_t id, std::size_t node);
  void sink_finished_locked(std::size_t node);
  // Marks every pending barrier Aborted with `reason`.
  void abort_barriers_locked(const std::string& reason);

  // Scheduling (instance lock held).
  void mark_dirty_locked(std::size_t node);
  void mark_all_dirty_locked();
  void drain_locked();
  enum class Readiness : std::uint8_t { Source, Inputs, Flush, Snapshot };
  void schedule_locked(std::size_t node);
  // Steps of schedule_locked; each returns whether to evaluate the node again.
  // NOLINTBEGIN(bugprone-easily-swappable-parameters): node index, then time.
  bool settle_or_idle_locked(std::size_t node, std::int64_t now);
  bool schedule_source_locked(std::size_t node, std::int64_t now);
  bool schedule_inputs_locked(std::size_t node, std::int64_t now);
  // NOLINTEND(bugprone-easily-swappable-parameters)
  void init_node_topology(NodeRuntime& node, std::size_t index);
  bool dispatch_locked(std::size_t node, Readiness readiness, std::int64_t now,
                       std::shared_ptr<CheckpointBuild> checkpoint = nullptr);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  bool outputs_accept_locked(std::size_t node, std::int64_t now);
  // Whether every output edge accepts data, without recording backpressure.
  bool outputs_accept_quiet_locked(std::size_t node) const;
  bool has_pending_input_locked(std::size_t node) const;
  bool node_key_busy_locked(std::size_t node) const;
  // Transfer nodes: whether the pool has room for the parked bundle (true for other nodes).
  Result<bool> transfer_room_locked(std::size_t node) const;
  // Re-evaluates the pool waits (a buffer may have been released): marks the waiting
  // transfer nodes dirty and retries the waiting spill restores.
  void wake_pool_waits_locked();
  // Retries the waiting spill restore of SpillToDisk edge `edge`; true when it changed
  // something (the consumer and producer are then marked dirty) or failed the run.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): edge index, then time.
  bool retry_restore_locked(std::size_t edge, std::int64_t now);
  // Makes sure the node has a parked bundle (ingesting and polling its groups); false when
  // none can be formed now or the run failed.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  bool next_bundle_locked(std::size_t node, std::int64_t now);
  Status ingest_locked(std::size_t node, InputGroupRuntime& group, std::int64_t now);
  // Moves the oldest packet of group port `local` into the group; false when it took none.
  Result<bool> ingest_one_locked(const NodeRuntime& node, InputGroupRuntime& group,
                                 std::size_t local, std::int64_t now);
  // Emits the late packets collected by admission (LatePolicy::SideOutput).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  Status emit_late_locked(std::size_t node, std::int64_t now);
  // Edge of input `port` whose head arrived first, or kNoIndex when all are empty.
  std::size_t oldest_edge_locked(const NodeRuntime& node, std::size_t port) const;
  // Pushes `packet` to the edges of output `port` (shared by emit and late side outputs).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, port, time.
  Status emit_locked(std::size_t node, std::size_t port, const PacketRef& packet, std::int64_t now);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  void set_deadline_locked(std::size_t node, std::int64_t deadline);
  void finalize_locked(ActivationState& state, const Status& status);
  // Node execution latency: from the worker starting `state` until process()/flush()
  // returned (`returned_ns` 0 = not measured; snapshot activations are not counted).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): start, then end time.
  void record_latency_locked(const ActivationState& state, std::int64_t started_ns,
                             std::int64_t returned_ns);
  void fail_locked(Status status);
  void release_slot_locked(const ActivationState& state);
  // An activation that never ran (purged or dequeued after cancellation).
  void drop_unrun_locked(ActivationState& state);
  // Before a worker runs `state`, which it started at `started_ns`: drops it once the run was
  // cancelled, applies its deadline and arms its timeout; false when it does not run.
  bool begin_locked(ActivationState& state, std::int64_t started_ns);
  // Deadline Hint (FR-QOS-003): the deadline of an activation dispatched at `now`
  // (kNever = none).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  std::int64_t activation_due_locked(std::size_t node, Readiness readiness, std::int64_t now) const;
  // Counts an activation with a deadline that a worker started at `started_ns` and applies
  // the node's policy to a miss; false when the activation does not run (Drop, Fail).
  bool start_deadline_locked(ActivationState& state, std::int64_t started_ns);
  // DeadlineMissPolicy::Drop: ends an activation that never ran and reschedules its node.
  void skip_late_locked(ActivationState& state);
  Status annotate(std::size_t node, std::string_view what, const Status& status) const;

#ifdef FE_HAVE_DEBUG
  // Debugging hooks (instance_debug.cpp), called only while debug_ is set. Hits are
  // suppressed while the run is not dispatching or is stopping.
  bool debug_hits_locked() const noexcept;
  // Before a Source / Inputs dispatch: true when the node is now held (no dispatch).
  bool debug_hold_before_locked(std::size_t node);
  // After a dispatch: arms the activation's capture / stop-after.
  void debug_arm_locked(ActivationState& state);
  // A finished Process activation (its inputs not yet released).
  void debug_finished_locked(ActivationState& state);
  // A packet the activation emitted on `port` (after it was pushed).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): state, port, packet.
  void debug_emitted_locked(ActivationState& state, std::size_t port, const PacketRef& packet);
#endif
  // Hands `packet`, pushed into edge `e`, to the taps that want the edge.
  void tap_locked(std::size_t e, const PacketRef& packet) noexcept {
    if (tap_ != nullptr && edge_tap_[e] != kNoTap) {
      tap_->on_packet(edge_tap_[e], packet);
    }
    if (runtime_tap_ != nullptr && runtime_edge_tap_[e] != kNoTap) {
      runtime_tap_->on_packet(runtime_edge_tap_[e], packet);
    }
  }
#ifdef FE_HAVE_DEBUG
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): state, port, packet.
  void debug_emit_hook_locked(ActivationState& state, std::size_t port, const PacketRef& packet) {
    if (debug_ != nullptr) {
      debug_emitted_locked(state, port, packet);
    }
  }
  // A graceful stop releases the stops so the run can drain.
  void debug_stop_hook_locked() {
    if (debug_ != nullptr) {
      debug_release_all_locked();
    }
  }
  // A data packet pushed into edge `edge`.
  void debug_pushed_locked(std::size_t edge, const PacketRef& packet);
  // Holds node `node` by a new stop.
  void debug_hold_locked(std::size_t node, DebugStop stop, StopCapture capture);
  // Resumes every stop of this instance (stop, end of run, session closed).
  void debug_release_all_locked();
  void debug_taint_locked();
  // Intervention helpers: the input edge `edge` of held node `node`, the edits, and the
  // Debug event of an intervention.
  Result<std::size_t> debug_input_edge_locked(std::size_t node, std::string_view edge) const;
  Status debug_check_packet_locked(std::size_t edge, const Packet& packet) const;
  Result<PacketRef> debug_inject_locked(std::size_t edge, Packet& packet, std::int64_t now);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, edge, then the packets.
  Result<PacketRef> debug_edit_locked(Intervention kind, std::size_t edge, const PacketRef& held,
                                      Packet* packet, std::int64_t now);
  void debug_intervened_locked(std::size_t node, const DebugStop& stop, Intervention kind,
                               std::size_t edge, const Packet& packet);
#endif

  GraphRevision graph_;
  // Kept after destroy_nodes() releases `graph_`, for weak_ptr callers (EngineCore, DebugCore).
  std::string graph_name_;
  EngineEnvironment environment_;
  InstanceOptions options_;
  std::shared_ptr<StateStore> store_;
  // Run Plan phase attempt this instance executes (null outside of a Run). Its cancel
  // token is checked when a run begins, so a cancel that precedes the run is not lost.
  std::shared_ptr<PhaseServices> services_;
  std::uint64_t serial_;

  std::vector<std::unique_ptr<NodeRuntime>> nodes_;
  std::vector<std::unique_ptr<EdgeQueue>> edges_;
  std::vector<std::size_t> edge_producer_;
  std::vector<std::size_t> edge_consumer_;
  // Staged edges the stall check deferred to the end-of-input closure (run controller).
  std::vector<std::size_t> exempt_edges_;
  // Consumer input port of each edge.
  std::vector<std::size_t> edge_consumer_port_;
  // Deadline Hint budget of each edge (EdgeOptions::latency_budget_ns, else the consumer
  // node's; 0 = none).
  std::vector<std::int64_t> edge_budget_;
  // The engine's packet tap and its token per edge (kNoTap = not observed); `tap_` is null
  // when the tap wants no edge of this instance.
  PacketTap* tap_ = nullptr;
  std::vector<TapToken> edge_tap_;
  // The tap attached at run time and its token per edge (instance lock; null = none: one
  // test of it per pushed edge).
  std::shared_ptr<PacketTap> runtime_tap_;
  std::vector<TapToken> runtime_edge_tap_;
  // The attached debug session (null = none: the hooks cost one test of it), the nodes it
  // holds and whether the current graph run was tainted (instance lock).
#ifdef FE_HAVE_DEBUG
  std::shared_ptr<DebugCore> debug_;
  std::size_t debug_holds_ = 0;
  bool debug_tainted_ = false;
#endif
  // Execution order for lifecycle calls and flush: graph inputs, graph topological
  // order, graph outputs.
  std::vector<std::size_t> order_;
  std::vector<std::size_t> input_nodes_;
  std::vector<std::size_t> output_nodes_;
  std::vector<std::size_t> transfer_nodes_;
  std::vector<std::size_t> spill_edges_;
  std::vector<std::shared_ptr<Domain>> domains_used_;
  // Number of nodes created by run_lifecycle_setup (destroyed in reverse order).
  std::vector<std::size_t> created_;

  // Consumer-side control state per edge, and the source nodes (graph order).
  std::vector<EdgeControl> edge_control_;
  std::vector<std::size_t> sources_;
  std::size_t sinks_ = 0;
  PacketRef end_of_stream_;

  mutable std::mutex mutex_;
  // Wakes the control thread (scheduling events) and shutdown_for_engine (in_flight_).
  std::condition_variable idle_;
  // Wakes API waiters (state changes, barriers, results).
  std::condition_variable state_cv_;
  std::deque<std::size_t> worklist_;
  MatchBundle bundle_;
  std::vector<SideOutput> side_outputs_;
  // The control thread sleeps until wake_at_ unless events_ changes.
  std::int64_t wake_at_ = kNever;
  std::uint64_t events_ = 0;
  // Matcher demand reserved against the engine budget.
  MatcherBudget reserved_;
  // Admissions are open (between the reservation and the wind-down of a run).
  bool run_active_ = false;
  // Activations may be dispatched (between the nodes' start and the wind-down).
  bool dispatching_ = false;
  // A run owns the instance, from reservation until its nodes stopped.
  bool busy_ = false;
  bool shutdown_ = false;
  // A Finalize freeze call is executing, and cancel() asked its watcher to call the
  // node's on_cancel().
  bool freezing_ = false;
  bool freeze_cancel_ = false;
  std::atomic<bool> terminated_{false};
  bool cancel_notified_ = false;
  // The run ended because of a stop request, cancel() or engine shutdown (not a failure).
  bool cancel_requested_ = false;
  Status run_status_;
  std::uint64_t run_id_ = 0;
  std::uint64_t in_flight_ = 0;
  std::uint64_t activations_ = 0;
  std::uint64_t unconsumed_ = 0;
  std::uint64_t activation_timeouts_ = 0;
  std::uint64_t source_packets_ = 0;
  std::uint64_t sink_packets_ = 0;
  // Graph output activations dispatched first and last in the run (RunProgress).
  std::int64_t first_output_ns_ = 0;
  std::int64_t last_output_ns_ = 0;

  // Run control state (instance lock).
  RunMode mode_ = RunMode::SingleShot;
  RunState state_ = RunState::Idle;
  std::int64_t run_started_ns_ = 0;
  bool paused_ = false;
  bool draining_ = false;
  // Graceful stop: sources are treated as done.
  bool stopping_ = false;
  std::int64_t stop_deadline_ = kNever;
  std::int64_t stop_timeout_ns_ = 0;
  StopMode escalate_to_ = StopMode::Immediate;
  // How the nodes stop when cancel_requested_.
  StopMode stop_mode_ = StopMode::Immediate;
  // Complete pending deferred activations instead of waiting for their handles.
  bool abort_deferred_ = false;
  // The quiescence fallback started (stall check done; ending inputs in order).
  bool forcing_ = false;
  // Start of the quiescence with a pool wait (pool_stall_locked(); kNever = none).
  std::int64_t pool_stall_since_ = kNever;
  std::size_t finished_nodes_ = 0;
  std::map<std::string, std::vector<Packet>> pending_inputs_;
  OutputCallback on_output_;
  ProgressCallback on_progress_;
  std::int64_t progress_interval_ns_ = 0;
  std::int64_t next_progress_ns_ = kNever;
  std::size_t max_pending_barriers_ = 16;
  std::uint64_t next_barrier_ = 0;
  std::map<std::uint64_t, BarrierRecord> barriers_;
  // Activation timeouts by deadline, and deferred activations waiting for their handle.
  std::set<std::pair<std::int64_t, ActivationState*>> timed_;
  std::set<ActivationState*> open_deferred_;
  // The control thread of a start() run, and its result until wait() collects it.
  std::thread controller_;
  bool result_ready_ = false;
  RunResult result_;

  // Configuration (instance lock unless noted). Transactions are serialized by
  // `txn_mutex_` (taken before the instance lock).
  std::mutex txn_mutex_;
  std::uint64_t config_epoch_ = 1;
  // InstanceOptions::membership_epoch as resolved by create(); constant afterwards.
  std::uint64_t membership_epoch_ = 1;
  // A Warm transaction owns the instance: no run may start; while nodes apply it, a run
  // that ends waits before stopping its nodes.
  bool reconfiguring_ = false;
  bool warm_applying_ = false;
  // A revision cutover holds the run (with reconfiguring_): config transactions are refused;
  // the run it had before (cutover_release()); the barrier that halts it (0 = none).
  bool cutover_active_ = false;
  WarmResume cutover_resume_ = WarmResume::Running;
  std::uint64_t cutover_barrier_ = 0;

  // Checkpoints in progress by barrier id, and the last checkpoint id.
  std::map<std::uint64_t, std::shared_ptr<CheckpointBuild>> checkpoints_;
  std::uint64_t next_checkpoint_ = 0;

  // Operations (guarded by `op_mutex_`, never held with the instance lock).
  mutable std::mutex op_mutex_;
  std::condition_variable op_cv_;
  std::map<std::uint64_t, OperationRecord> op_records_;
  std::map<std::string, std::uint64_t, std::less<>> op_keys_;
  // Async invocations by id, and the ids whose thread finished (joined on the next invoke).
  std::vector<std::pair<std::uint64_t, std::thread>> op_threads_;
  std::vector<std::uint64_t> op_finished_;
  std::uint64_t next_operation_ = 0;
  bool ops_closed_ = false;
};

}  // namespace fe::detail
