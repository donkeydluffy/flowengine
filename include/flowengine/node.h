// Node SDK: node descriptors, lifecycle and execution contexts, Thread Service (PRD §9,
// FR-NODE-001..023).
//
// Lifecycle driven by the engine for every node instance (FR-NODE-010..016):
//
//   Create            NodeFactory returns the object; it must not consume data yet.
//   Configure         configure(): receives the immutable instance configuration.
//   Prepare           prepare(): acquire private resources (pools, models).
//   InitializeState   initialize_state(): start from empty state, or restore the state
//                     records of a checkpoint (InitializeStateContext::restoring()).
//   Warmup            warmup(): optional work that produces no business output.
//   Start             start(): called at the beginning of every run.
//   Process           process(): one call per Activation; may complete asynchronously.
//   Flush             flush(): drain internal windows/aggregates once the node's input
//                     ended (every input edge delivered End-of-Stream, or a source called
//                     source_done()); the engine then sends End-of-Stream downstream.
//   Snapshot          snapshot(): write the node's state records when a checkpoint
//                     barrier aligned at the node (GraphInstance::checkpoint()).
//   Freeze            Main phases with PhaseOptions::freeze (flowengine/run_plan.h), once
//                     the graph run drained and before Stop, on the participants (the
//                     stateful nodes, see StateKind): prepare_freeze() on every participant;
//                     once all are ready, snapshot() writes the State Snapshot and
//                     export_artifact() publishes the participant's artifacts; if any of
//                     these fails (or the phase is canceled) abort_freeze() is called on the
//                     participants whose prepare_freeze() succeeded. A cancel during a
//                     freeze call reaches the node through on_cancel().
//   Stop              stop(): called at the end of every run that was started.
//   Destroy           the destructor, when the graph instance is destroyed.
//
// Create..Warmup run once per graph instance; Start..Stop once per run. A failure in any
// step before Start destroys every node created so far, in reverse creation order.
//
// Configuration (flowengine/config.h): configure() receives the resolved, schema-checked
// parameter values (NodeConfig::values). Runtime config transactions call
// prepare_update() (and abort_update() if the transaction aborts) and, for Warm changes,
// apply_update() then warmup() while the graph is paused. Hot changes involve no call:
// every activation runs with an immutable ConfigSnapshot (ProcessContext::config()), so a
// node reads Hot parameters from there (or compares ProcessContext::config_epoch()).
//
// Run modes (FR-MAIN-001): SingleShot, FiniteBatch and ContinuousStream runs drive nodes
// through exactly the same calls; a node never needs to know the mode it runs in.
//
// Timeouts (FR-NODE-017/018): NodeOptions::activation_timeout_ns and
// NodeOptions::lifecycle bound activations and lifecycle calls. Node code is never
// preempted: when a call overruns, the engine calls on_cancel() so the node can return
// early, and applies the configured policy (see LifecycleTimeouts and
// ActivationTimeoutPolicy in flowengine/graph.h). A deferred activation that times out is
// completed by the engine; its handle's later complete() has no effect.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/device_backend.h"
#include "flowengine/hooks.h"
#include "flowengine/input_group.h"
#include "flowengine/log.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/source.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

namespace fe {

// An immutable packet shared by reference. Edges carry PacketRefs, so fanning a packet out
// to N consumers shares one Packet (and its BufferHandles) and copies no payload bytes
// (FR-DATA-004). A consumer that needs to modify data copies the Packet and asks for a
// WritableLease on the payload (copy-on-write is then counted in CopyStats).
using PacketRef = std::shared_ptr<const Packet>;

// Semantic version (FR-NODE-003).
struct SemVer {
  std::uint32_t major = 0;
  std::uint32_t minor = 0;
  std::uint32_t patch = 0;

  // "major.minor.patch".
  std::string to_string() const;

  friend bool operator==(const SemVer& a, const SemVer& b) noexcept {
    return a.major == b.major && a.minor == b.minor && a.patch == b.patch;
  }
  friend bool operator!=(const SemVer& a, const SemVer& b) noexcept { return !(a == b); }
};

// Data type accepted by a port that takes any type. Two ports are type compatible when
// either side is kAnyDataType or both name the same data type.
inline constexpr std::string_view kAnyDataType = "*";

// What a port carries. It selects the edge queue defaults (FR-QUEUE-003, see
// EdgeOptions::defaults_for) and restricts the queue-full policies an edge may use.
enum class TrafficClass : std::uint8_t {
  // Core/raw data: defaults to Block; may use any policy.
  Data = 0,
  // Real-time preview: defaults to LatestOnly with one packet.
  Preview = 1,
  // Commands and control events: defaults to Block; dropping policies are rejected.
  Control = 2,
  // State updates: defaults to Block; dropping policies are rejected.
  State = 3,
};

// How an input port combines several upstream edges (FR-GRAPH-003).
enum class FanIn : std::uint8_t {
  // Exactly one upstream edge.
  Single = 0,
  // Any number of upstream edges; packets are consumed in arrival order across edges.
  Merge = 1,
};

// Typed port with a stable identifier (FR-GRAPH-002, FR-NODE-002).
struct PortDescriptor {
  // Stable ID, unique among the node's ports of the same direction. Graphs refer to ports
  // by this ID, never by display name.
  std::string id;
  std::string display_name;
  std::string data_type{kAnyDataType};
  // Schema identity; 0 means unspecified. When both ends of an edge specify a schema ID,
  // the IDs must match, and so must the versions when both are non-zero, unless the schema
  // is registered (flowengine/schema_registry.h): then the consumer also reads older
  // producer versions down to the schema's oldest readable one (FR-DATA-030).
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
  // Both ends of an edge must use the same memory domain (FR-DATA-011): conversions are
  // fe.transfer nodes, inserted by GraphBuilder when a converter is registered for the pair
  // (flowengine/memory_transfer.h).
  MemoryDomain memory_domain = MemoryDomain::HostHeap;
  TrafficClass traffic_class = TrafficClass::Data;
  // Inputs only: a required input must be connected. In the implicit Input Group of a node
  // type that declares no group (kDefaultInputGroup) it is also the port's role: Required
  // ports are waited for, optional ones contribute a packet when one is queued. Declared
  // groups set roles in InputGroupConfig::roles; a port whose role is Required must be
  // connected as well.
  bool required = true;
  // Inputs only: whether several upstream edges are allowed, and how they combine.
  FanIn fan_in = FanIn::Single;

  static PortDescriptor of(std::string id, std::string data_type = std::string(kAnyDataType));
};

// Concurrency model (FR-NODE-021). Activations of a node never exceed its model's limit.
enum class ConcurrencyModel : std::uint8_t {
  // Any number of concurrent activations, capped by the domain's max_inflight_per_node.
  Reentrant = 0,
  // At most one activation at a time.
  InstanceSerial = 1,
  // Activations with the same key never overlap; different keys may run concurrently (up
  // to max_inflight_per_node). The key is the MatchBundle key (MatchInfo::key: a hash of
  // the key fields for ExactKey groups, otherwise the stream_key header field of the first
  // packet in port order), and source activations use key 0 (so a KeySerial source runs
  // serially). A bundle whose key is busy waits, and holds back the node's other bundles.
  KeySerial = 2,
  // At most `limit` concurrent activations.
  MaxConcurrency = 3,
  // Runs on its own engine-managed thread, one activation at a time. The node's
  // execution-domain reference is not used for placement (but must name a domain if set).
  DedicatedThread = 4,
  // process() may defer completion to an external runtime (ProcessContext::defer()); at
  // most `limit` activations are in flight, counting deferred ones.
  ExternalAsync = 5,
  // Submits work to a device queue: one activation at a time (scheduled like
  // InstanceSerial). While a DeviceBackend is registered each instance of the node gets a queue
  // of its own (LifecycleContext / ProcessContext::device_queue(), flowengine/device_backend.h);
  // without one it runs with no queue.
  GpuQueueBound = 6,
};

std::string_view concurrency_model_name(ConcurrencyModel model) noexcept;

struct Concurrency {
  ConcurrencyModel model = ConcurrencyModel::InstanceSerial;
  // MaxConcurrency: the cap N. ExternalAsync: maximum activations in flight. Ignored by
  // the other models.
  std::uint32_t limit = 1;

  static Concurrency reentrant() noexcept { return {ConcurrencyModel::Reentrant, 1}; }
  static Concurrency instance_serial() noexcept { return {ConcurrencyModel::InstanceSerial, 1}; }
  static Concurrency key_serial() noexcept { return {ConcurrencyModel::KeySerial, 1}; }
  static Concurrency max_concurrency(std::uint32_t n) noexcept {
    return {ConcurrencyModel::MaxConcurrency, n};
  }
  static Concurrency dedicated_thread() noexcept { return {ConcurrencyModel::DedicatedThread, 1}; }
  static Concurrency external_async(std::uint32_t max_in_flight = 1) noexcept {
    return {ConcurrencyModel::ExternalAsync, max_in_flight};
  }
  static Concurrency gpu_queue_bound() noexcept { return {ConcurrencyModel::GpuQueueBound, 1}; }
};

// Who owns the threads a node's work runs on (FR-NODE-022, FR-CPU-008). An EngineManaged
// node runs only on engine threads: its execution domain's workers (or its DedicatedThread)
// and the threads it gets from the Thread Service (LifecycleContext::start_thread()), which
// inherit the domain's CPU placement and QoS. For NodeManaged and ExternalRuntime nodes the
// engine's placement guarantees cover only the entry thread that calls process(), not
// threads the node or its runtime create, even if some of them come from the Thread Service.
enum class ThreadModel : std::uint8_t {
  EngineManaged = 0,
  NodeManaged = 1,
  ExternalRuntime = 2,
};

std::string_view thread_model_name(ThreadModel model) noexcept;

// What the CPU placement of a node's execution domain covers (FR-CPU-008), shown by the
// Control API and Studio next to the thread model.
enum class PlacementGuarantee : std::uint8_t {
  // Only the engine thread that calls process()/flush() (NodeManaged, ExternalRuntime).
  EntryThread = 0,
  // Every thread of the node: the entry thread and its Thread Service threads
  // (EngineManaged).
  AllThreads = 1,
};

PlacementGuarantee placement_guarantee(ThreadModel model) noexcept;
std::string_view placement_guarantee_name(PlacementGuarantee guarantee) noexcept;

// State classification (FR-NODE-020). Checkpoints call snapshot() on Checkpointable,
// Persistent, Keyed and FinalizeCache nodes; Stateless and RunScoped nodes keep nothing
// across a restore (RunScoped state is discarded when a run ends). The same four kinds
// are the participants of a Finalize freeze.
enum class StateKind : std::uint8_t {
  Stateless = 0,
  RunScoped = 1,
  Checkpointable = 2,
  Persistent = 3,
  Keyed = 4,
  FinalizeCache = 5,
};

// External effects of a node type's work (FR-REPLAY-005). Replay
// (flowengine/recording/replay.h) replaces nodes that declare one with inert stubs unless it
// is explicitly authorized; nothing else in the engine treats them differently.
enum class SideEffect : std::uint8_t {
  // Effects stay inside the graph (outputs, state, artifacts).
  None = 0,
  // Writes to or commands a real device (actuators, cameras, PLCs).
  DeviceWrite = 1,
  // Delivers results to production systems (databases, message buses, files others read).
  ProductionSink = 2,
  // Performs actions that cannot be undone (including through its operations).
  Irreversible = 3,
};

std::string_view side_effect_name(SideEffect effect) noexcept;

// How the output of a node type may differ between two runs on the same inputs (NFR-DET-002).
// A node that runs concurrently or uses threads, floating-point reductions or randomness can
// make a replay of a recording differ from the original without being wrong; it declares so,
// and the version comparison (flowengine/recording/compare.h) then compares the outputs it
// produces with the matching comparator unless the caller names one. Nothing else in the
// engine treats the declaration differently. Appended to the plugin ABI and the plugin
// protocol; a type from an older peer is read as Deterministic.
enum class Determinism : std::uint8_t {
  // The same inputs give the same output bytes (the default).
  Deterministic = 0,
  // The same packets, in any order (concurrent producers): compared as a multiset.
  OrderOnly = 1,
  // Packet payloads are arrays of floats that agree within NodeDescriptor::tolerance.
  Numeric = 2,
  // Payload bytes are not reproducible: only the number of packets, their header content and
  // metadata are compared.
  Arbitrary = 3,
};

std::string_view determinism_name(Determinism determinism) noexcept;

// The default tolerance of a Determinism::Numeric type, as the float comparator reads it
// (FloatToleranceOptions): an element is within it when |a - b| <= abs or
// |a - b| <= rel * max(|a|, |b|).
struct ComparisonTolerance {
  double abs = 0.0;
  double rel = 0.0;
};

// "abs=<abs> rel=<rel>", 6 significant digits, locale independent.
std::string tolerance_text(const ComparisonTolerance& tolerance);

// Deadline Hint (FR-QOS-003): a soft real-time scheduling hint, never a guarantee (node code
// is not preempted; see FR-CPU-010). A process activation gets a deadline from the budgets
// that apply to it, the earliest of:
//   - for each data packet it receives for the first time from an input edge with a budget
//     (EdgeOptions::latency_budget_ns, else the node's DeadlineHint::budget_ns): the time the
//     packet entered that edge's queue plus the budget;
//   - for a source activation, or one that received no such packet: the time it was
//     dispatched plus the node's budget.
// Without a budget it has none; flush and snapshot activations never have one. A packet
// staged by backpressure or spilled to disk counts from when it moves into the in-memory queue;
// packets of an Input Group restored from a checkpoint have no deadline. Time the run spends
// paused (pause(), a Warm update, a cutover, a domain update) counts too: activations queued
// across it may start late.
//
// Scheduling: within one execution domain, among the node instances of the highest pending
// priority (NodeOptions::priority stays the first key), the one whose next activation has the
// earliest deadline runs first; node instances without a deadline keep their round-robin
// order among themselves. A node's own activations keep their dispatch order, and a deadline
// reorders only activations already dispatched: admission, serialization, input matching and
// backpressure decide as without it. After 8 consecutive activations ran out of round-robin
// order, the round-robin turn is served, so a node instance without a deadline waits at most
// 8 extra activations per turn ahead of it. A domain parked outside its Run phases
// (ExecutionDomainOptions::active_phases) runs nothing, deadline or not; its queue order and
// the overtake count are kept across the park.
//
// Misses: an activation that starts after its deadline missed it (NodeMetrics::deadline); the
// node's DeadlineMissPolicy decides what happens. In a debug-tainted run (flowengine/debug.h)
// a breakpoint makes everything late: misses are counted but Drop and Fail act as Continue.
enum class DeadlineMissPolicy : std::uint8_t {
  // Run it anyway (the default).
  Continue = 0,
  // Skip it: process() is not called and its inputs are released; DeadlineMetrics::drops
  // counts it. Needs input ports (a skipped source activation would only be dispatched again).
  Drop = 1,
  // Run it and tell the node it is late (ProcessContext::degraded()), so it can take a cheaper
  // path (lower resolution, a skipped refinement, a cached result).
  Degrade = 2,
  // Fail the run with DeadlineExceeded naming the node; process() is not called.
  Fail = 3,
};

std::string_view deadline_miss_policy_name(DeadlineMissPolicy policy) noexcept;

// A node's expected latency (FR-QOS-003): its budget in nanoseconds, >= 0 (0 = none of its
// own; its input edges may still set one, EdgeOptions::latency_budget_ns), and what happens to
// an activation that misses its deadline, whichever budget gave it. A policy other than
// Continue needs a budget: the node's, or (checked by GraphBuilder) one of its input edges'.
struct DeadlineHint {
  std::int64_t budget_ns = 0;
  DeadlineMissPolicy on_miss = DeadlineMissPolicy::Continue;
};

// Static description of a node type (FR-NODE-001).
struct NodeDescriptor {
  static constexpr std::size_t kNoPort = static_cast<std::size_t>(-1);

  // Globally unique, stable type ID, e.g. "acme.vision.undistort". Allowed characters:
  // letters, digits, '.', '_', '-', '/'.
  std::string type_id;
  std::string display_name;
  // Semantic (interface) version and an opaque implementation version (build ID).
  SemVer version;
  std::string implementation_version;
  std::vector<PortDescriptor> inputs;
  std::vector<PortDescriptor> outputs;
  Concurrency concurrency;
  ThreadModel thread_model = ThreadModel::EngineManaged;
  StateKind state = StateKind::Stateless;
  // Whether process() may block (I/O, waits). Blocking nodes are rejected on low-latency
  // execution domains unless the instance overrides it (FR-SCHED-006).
  bool may_block = false;
  // Input Groups (PRD §10). Empty: one implicit group over all inputs (kDefaultInputGroup).
  std::vector<InputGroupDescriptor> input_groups;
  // Sources (no input ports): whether the source can resume from a reported position
  // (FR-MAIN-003). Ignored for other nodes.
  SourceRecovery source_recovery = SourceRecovery::NotRecoverable;
  // Whether running the node's work again after a failed attempt is safe (idempotent).
  // A Run Plan phase whose graph contains a non-repeatable node is never retried
  // (FR-CLEAN-003, PhaseOptions::max_retries).
  bool repeatable = true;
  // Parameter schema (FR-CONFIG-002) and the semantic validator run on the complete
  // resolved values (FR-CONFIG-003, optional).
  std::vector<ParamSpec> params;
  ParamValidator validate_params;
  // One-shot commands (FR-OP-001/002).
  std::vector<OperationDescriptor> operations;
  // Version of the state records snapshot() writes (>= 1), and the migrators from older
  // versions (FR-STATE-013).
  std::uint32_t state_schema_version = 1;
  std::vector<StateMigrator> state_migrators;
  // Delivery guarantee after a restore (FR-STATE-011).
  RecoveryCapability recovery = RecoveryCapability::None;
  // External effects of process(), flush() and the operations (FR-REPLAY-005). After
  // `recovery`, so aggregate initializers of the fields above keep their meaning.
  SideEffect side_effect = SideEffect::None;
  // Whether the node's outputs are reproducible (NFR-DET-002), and for Numeric the default
  // tolerance of replay comparison. After `side_effect`, so aggregate initializers of the
  // fields above keep their meaning. `tolerance` is zero unless `determinism` is Numeric.
  Determinism determinism = Determinism::Deterministic;
  ComparisonTolerance tolerance;
  // The type's default Deadline Hint (FR-QOS-003; NodeOptions::deadline overrides it per
  // graph). After `tolerance`, so aggregate initializers of the fields above keep their
  // meaning. Appended to the plugin ABI; not carried by the plugin protocol (a process plugin
  // or remote type has none unless the graph sets one).
  DeadlineHint deadline;

  // Index of the port with `id`, or kNoPort.
  std::size_t input_index(std::string_view id) const noexcept;
  std::size_t output_index(std::string_view id) const noexcept;
};

// Checks a descriptor for registration: well-formed type ID, well-formed port IDs unique
// per direction, non-empty data types, FanIn::Single on outputs, concurrency limits >= 1
// where they apply, and Input Groups (unique IDs, every input port in exactly one group,
// default configurations valid and within the declared limits, custom matchers with
// unique IDs and a factory), the parameter schema
// (validate_param_specs) and operation IDs, a state schema version >= 1 and migrators that
// step forward (from < to <= state_schema_version), a tolerance that is finite, >= 0 and
// zero unless the type declares Determinism::Numeric, and a Deadline Hint with a budget >= 0,
// a known policy, no Drop on a type without input ports and, on such a type, Continue without
// a budget. Port and group IDs use letters, digits, '_' and '-'.
Status validate_descriptor(const NodeDescriptor& descriptor);

// Immutable configuration snapshot handed to Node::configure (FR-NODE-011).
struct NodeConfig {
  std::string instance_id;
  // Free-form parameters (NodeOptions::params), passed through unchecked.
  Metadata params;
  // The declared parameters resolved along the override chain, schema-checked and
  // semantically validated, secrets resolved (flowengine/config.h).
  ParamSet values;
  // The Config Epoch of `values`.
  std::uint64_t config_epoch = 0;
};

namespace detail {
class InstanceCore;
class RestoreView;
class SnapshotWriter;
class ServiceThread;
struct ContextAccess;
}  // namespace detail

// ---- Thread Service (FR-NODE-023, FR-CPU-008) ----
//
// A node that needs threads of its own asks the engine for them
// (LifecycleContext::start_thread()) instead of creating std::threads. Each thread:
//   - applies the CPU placement and QoS of the node's execution domain when it starts, as
//     the domain's workers do (flowengine/cpu.h; a DedicatedThread node's private thread is
//     Automatic), with the same failure policy: under CpuFailurePolicy::Fail a binding that
//     fails refuses the thread, the other policies degrade it and say why. Its Requested,
//     Resolved and Effective CPU Sets are in NodeMetrics::threads (flowengine/engine.h);
//     Effective is empty where the platform cannot query it (macOS/iOS, best effort). Unlike
//     a worker, the thread is not checked for a binding the OS revokes later (Android);
//   - keeps the placement it started with when Engine::update_domain() changes the domain:
//     the update replaces the domain's workers with new threads, but the engine cannot
//     restart node code, and the platform calls only place the calling thread and cannot
//     return every QoS class to Default. Its metrics then say that its placement predates the
//     update (NodeThreadMetrics::predates_update); threads started afterwards (a run-scoped
//     thread, at the next run) apply the new placement;
//   - is named (`NodeThreadOptions::name`, also given to the OS where it supports thread
//     names) and counted in NodeMetrics;
//   - is stopped and joined by the engine. A thread started during a run (from start(),
//     apply_update(), snapshot(), a freeze call or stop()) belongs to that run: a cancel or
//     failure of the run, or a stop that is not Graceful, asks it to stop before the node's
//     stop() is called (a thread started after that is asked at once), and the engine joins
//     it after the node's stop() returned (a Graceful end asks it only then). A thread started
//     outside a run (prepare(), initialize_state(), warmup(), a Warm update applied between runs)
//     lives until the node is destroyed: the engine asks it to stop and joins it before the node's
//     destructor runs.
// Asking a thread to stop sets stop_requested(), wakes wait_for_stop() and calls
// NodeThreadOptions::on_stop. Joining waits for the body to return: like on_cancel(), the
// body must notice the request and return promptly, or the stop (or destruction) waits for it.
// A thread body must not destroy the graph instance or the engine, nor wait for its run to end
// (the engine joins the thread before the run ends): no GraphInstance::wait(), and no Warm
// config transaction on its own instance, which waits for the run to quiesce.
// A new thread starts with the affinity and priority of the thread that created it (the
// lifecycle call's), as the domain's workers do; on an Automatic domain with Default QoS
// nothing is applied over that.

// Passed to a Thread Service thread's body; used only by that thread.
class ThreadContext {
 public:
  ThreadContext(const ThreadContext&) = delete;
  ThreadContext& operator=(const ThreadContext&) = delete;
  ThreadContext(ThreadContext&&) = delete;
  ThreadContext& operator=(ThreadContext&&) = delete;
  ~ThreadContext() = default;

  std::string_view name() const noexcept;
  std::string_view instance_id() const noexcept;
  // True once the engine asked the thread to stop.
  bool stop_requested() const noexcept;
  // Waits until the engine asks the thread to stop or `timeout_ns` passes (negative: no
  // limit); returns stop_requested().
  bool wait_for_stop(std::int64_t timeout_ns) const noexcept;

 private:
  friend class detail::ServiceThread;
  explicit ThreadContext(detail::ServiceThread* thread) noexcept : thread_(thread) {}

  detail::ServiceThread* thread_;
};

struct NodeThreadOptions {
  // 1..32 letters, digits, '_', '-', '.'; shown in metrics and given to the OS (truncated
  // to 15 characters on Linux and Android).
  std::string name;
  // Called once, on the engine's thread, when the engine asks the thread to stop (before it
  // joins it), e.g. to wake a body that waits on the node's own condition variable. Must
  // not block; may be empty.
  std::function<void()> on_stop;
};

// What a node reported about its warmup (FR-NODE-014), as shown in NodeMetrics::warmup and
// in EventKind::WarmupProgress events.
enum class WarmupState : std::uint8_t {
  // The node reported neither an estimate nor progress (warmup() may not have run yet, or the
  // node does not report: plugin nodes of process hosts and remote nodes never do).
  Unknown = 0,
  // warmup() is running and the node reported.
  Running = 1,
  // warmup() returned OK after the node reported. `done` equals `total` when it is known.
  Done = 2,
  // warmup() failed after the node reported.
  Failed = 3,
};

std::string_view warmup_state_name(WarmupState state) noexcept;

struct WarmupInfo {
  WarmupState state = WarmupState::Unknown;
  // The node's estimate of the whole warmup() call (0 = none reported).
  std::int64_t estimated_ns = 0;
  // Work units done and in total (0 total = unknown).
  std::uint64_t done = 0;
  std::uint64_t total = 0;
  // From the start of warmup() until now, or until it returned (0 while Unknown).
  std::int64_t elapsed_ns = 0;

  // done / total in [0, 1]; negative when the total is unknown.
  double fraction() const noexcept;
};

// Context for lifecycle calls other than process/flush.
class LifecycleContext {
 public:
  // `phase` is set by the engine when the graph runs as a Run Plan phase; `config` is the
  // node's configuration in effect (an empty one when null).
  LifecycleContext(std::string_view instance_id, const RuntimeHooks& hooks,
                   detail::PhaseServices* phase = nullptr,
                   std::shared_ptr<const ConfigSnapshot> config = nullptr) noexcept
      : instance_id_(instance_id), hooks_(&hooks), phase_(phase), config_(std::move(config)) {}

  std::string_view instance_id() const noexcept { return instance_id_; }
  // Engine services; use hooks().allocator etc. when creating pools in prepare().
  const RuntimeHooks& hooks() const noexcept { return *hooks_; }
  // Writes to the engine's log sink with the instance ID as component, and the graph,
  // node, Run, phase and Config Epoch as context (LogRecord).
  void log(LogLevel level, std::string_view message) const noexcept;
  // The Run Plan phase this graph instance executes (invalid outside of a Run).
  PhaseContext phase() const noexcept;
  // The node's configuration in effect (values and Config Epoch).
  const ConfigSnapshot& config() const noexcept;
  // The memory hint of the execution domain the node runs on (ExecutionDomainOptions::memory,
  // flowengine/engine.h) for BufferPoolOptions::numa: FollowDomain with the nodes followed,
  // Node, or Any (no hint, a hint the engine dropped, a DedicatedThread node, a plugin host
  // process or a context built outside an engine).
  NumaPlacement numa_placement() const;
  // GpuQueueBound nodes while a DeviceBackend is registered: the backend and the queue the
  // engine created for this node instance on device 0 (flowengine/device_backend.h), from
  // before prepare() until after the node is destroyed. nullptr / an empty queue otherwise
  // (other nodes, no backend, a context built outside an engine).
  DeviceBackend* device_backend() const noexcept;
  DeviceQueue device_queue() const noexcept;
  // Thread Service (see above): starts a thread running `body`, placed like the node's
  // execution domain, and returns once it applied its placement (the body may already run).
  // InvalidArgument for a bad name or an empty body; the placement's FailedPrecondition when
  // a Restrict binding fails under CpuFailurePolicy::Fail (the body does not run);
  // FailedPrecondition once the node is being destroyed, or for a context constructed outside
  // an engine, which has no Thread Service (NodeTestHarness runs a real engine: it has one).
  // Call it from the lifecycle call that received the context, not from a thread body that
  // kept a copy (a thread started once its run ends lives until the node is destroyed).
  Status start_thread(NodeThreadOptions options, std::function<void(ThreadContext&)> body) const;

  // Warmup reporting (FR-NODE-014), meant for warmup(); both calls may come from any thread
  // (a Thread Service thread may keep a copy of the context). The engine publishes the latest
  // report as EventKind::WarmupProgress events, at most one per node every 250 ms (the first
  // report, and the end of warmup() are always published), and keeps it in
  // NodeMetrics::warmup. A node that reports nothing stays WarmupState::Unknown.
  // Reports the node's estimate of the whole warmup() call, in nanoseconds (>= 0, 0 = none).
  // InvalidArgument for a negative value; FailedPrecondition while warmup() is not running
  // (other lifecycle calls, after it returned) and for a context constructed outside an
  // engine.
  Status report_warmup_estimate(std::int64_t estimated_ns) const;
  // Reports `done` of `total` work units finished (`total` 0 = unknown). InvalidArgument for
  // done > total with a known total; FailedPrecondition as above.
  Status report_warmup_progress(std::uint64_t done, std::uint64_t total) const;

 private:
  friend struct detail::ContextAccess;

  std::string_view instance_id_;
  const RuntimeHooks* hooks_;
  detail::PhaseServices* phase_;
  std::shared_ptr<const ConfigSnapshot> config_;
  // The graph instance that made the call (set by the engine; null for a context built
  // elsewhere, e.g. by a node test harness).
  const detail::InstanceCore* instance_ = nullptr;
};

// Passed to initialize_state: an empty start, or the restore of a checkpoint
// (InstanceOptions::restore_from) whose records were migrated to the node type's
// state_schema_version.
class InitializeStateContext : public LifecycleContext {
 public:
  InitializeStateContext(std::string_view instance_id, const RuntimeHooks& hooks,
                         detail::PhaseServices* phase = nullptr,
                         std::shared_ptr<const ConfigSnapshot> config = nullptr,
                         const detail::RestoreView* restore = nullptr) noexcept
      : LifecycleContext(instance_id, hooks, phase, std::move(config)), restore_(restore) {}

  // True when the instance restores a checkpoint (even if this node saved no records).
  bool restoring() const noexcept;
  // The restored records (empty when not restoring).
  const StateRecords& records() const noexcept;
  // The record `name` of `stream_key`; nullptr when absent.
  const StateBlob* record(std::string_view name, std::uint64_t stream_key = 0) const noexcept;
  // Sources: the position recorded when the checkpoint barrier was inserted after the
  // source, from which it resumes; nullptr when not restoring or not a source.
  const SourceCheckpoint* source_position() const noexcept;
  // Id of the restored checkpoint (0 when not restoring).
  std::uint64_t checkpoint_id() const noexcept;

 private:
  const detail::RestoreView* restore_;
};

// Passed to snapshot when a checkpoint barrier aligned at the node: everything formed from
// data before the barrier has been processed and no activation of the node is in flight.
class SnapshotContext : public LifecycleContext {
 public:
  SnapshotContext(std::string_view instance_id, const RuntimeHooks& hooks,
                  detail::PhaseServices* phase = nullptr,
                  std::shared_ptr<const ConfigSnapshot> config = nullptr,
                  detail::SnapshotWriter* writer = nullptr) noexcept
      : LifecycleContext(instance_id, hooks, phase, std::move(config)), writer_(writer) {}

  // Writes state record `name` (letters, digits, '_', '-', '.') of `stream_key` (Keyed
  // state) into the checkpoint, in this node's namespace; writing it again replaces it.
  // FailedPrecondition outside of a checkpoint.
  Status write_state(std::string_view name, const StateBlob& data, std::uint64_t stream_key = 0);
  std::uint64_t checkpoint_id() const noexcept;
  std::uint64_t barrier_id() const noexcept;

 private:
  detail::SnapshotWriter* writer_;
};

// Passed to prepare_freeze and abort_freeze: the consistency point of the Finalize freeze
// (FR-FINAL-001), shared by every participant.
class FreezeContext : public LifecycleContext {
 public:
  FreezeContext(std::string_view instance_id, const RuntimeHooks& hooks,
                detail::PhaseServices* phase = nullptr,
                std::shared_ptr<const ConfigSnapshot> config = nullptr,
                const FreezePoint* point = nullptr) noexcept
      : LifecycleContext(instance_id, hooks, phase, std::move(config)), point_(point) {}

  // An empty point outside of a freeze.
  const FreezePoint& point() const noexcept;

 private:
  const FreezePoint* point_;
};

// Passed to export_artifact, the Freeze/Commit step of a Finalize freeze: publish the
// node's typed artifacts through phase() (PhaseContext::publish_artifact() or a file
// artifact); they are recorded with point() (ArtifactInfo::freeze) and committed with the
// phase. point().snapshot_location names the State Snapshot written just before.
class ArtifactContext : public FreezeContext {
 public:
  using FreezeContext::FreezeContext;
};

namespace detail {
class ActivationState;
}  // namespace detail

class AsyncCompletion;

// Execution context of one Activation, valid only during the process()/flush() call that
// received it. Inputs are kept alive by the engine for the whole activation, including an
// asynchronous one (FR-NODE-017).
//
// Inputs: every activation of a node with inputs is formed by one of its Input Groups
// (see flowengine/input_group.h) and carries that group's MatchBundle: packets on the
// group's ports (several per port for WindowJoin), described by match(). A node without
// input ports is a source: it is activated repeatedly until it calls source_done() (a node
// whose inputs are all unconnected only gets flush()).
class ProcessContext {
 public:
  ProcessContext(const ProcessContext&) = delete;
  ProcessContext& operator=(const ProcessContext&) = delete;
  ProcessContext(ProcessContext&&) = delete;
  ProcessContext& operator=(ProcessContext&&) = delete;
  ~ProcessContext() = default;

  std::string_view instance_id() const noexcept;
  const RuntimeHooks& hooks() const noexcept;
  // Id of the graph run (one run of the graph instance; one phase attempt of a Run).
  std::uint64_t run_id() const noexcept;
  void log(LogLevel level, std::string_view message) const noexcept;
  // The Run Plan phase this activation belongs to (invalid outside of a Run).
  PhaseContext phase() const noexcept;
  // The configuration this activation runs with, fixed when it was dispatched (see the
  // effect boundaries in flowengine/config.h), and its Config Epoch, which the engine
  // stamps on emitted packets whose epoch is unset.
  const ConfigSnapshot& config() const noexcept;
  std::uint64_t config_epoch() const noexcept;

  // As LifecycleContext::device_backend() and device_queue().
  DeviceBackend* device_backend() const noexcept;
  DeviceQueue device_queue() const noexcept;

  // True for a flush() call, which carries no inputs.
  bool is_flush() const noexcept;

  // Deadline Hint (FR-QOS-003): whether the activation has a deadline, how late it started
  // (nanoseconds, 0 when on time or without a deadline), and whether it runs degraded: it
  // missed its deadline under DeadlineMissPolicy::Degrade, so the node should take its
  // cheaper path.
  bool has_deadline() const noexcept;
  std::int64_t lateness_ns() const noexcept;
  bool degraded() const noexcept;

  // Group, trigger port and reason of this activation (group kNoInputGroup for sources
  // and flush).
  const MatchInfo& match() const noexcept;

  // Number of packets delivered on input port `port`.
  std::size_t input_count(std::size_t port) const noexcept;
  // nullptr when absent.
  const Packet* input(std::size_t port, std::size_t index = 0) const noexcept;
  // Shared reference for zero-copy forwarding with emit(); empty when absent.
  PacketRef input_ref(std::size_t port, std::size_t index = 0) const;

  // Sends a packet to every edge connected to output port `port` (fan-out shares one
  // immutable packet). Returns OK when the packet was queued, spilled, staged by
  // backpressure or dropped by the edge's queue-full policy; Cancelled once the run is
  // cancelled or failed; the run-failing Status for the Fail policy; InvalidArgument for a
  // bad port, an empty PacketRef, or an EndOfStream / Barrier packet (generated by the
  // engine only); FailedPrecondition after the activation completed. A packet emitted on
  // an unconnected port is discarded. Watermark packets (fe::make_watermark) are allowed.
  Status emit(std::size_t port, Packet packet);
  Status emit(std::size_t port, const PacketRef& packet);

  // True once the run is cancelled or has failed; long-running work should return early.
  bool cancelled() const noexcept;

  // Sources only: no further activations in this run. Once the activation completes the
  // source is flushed and End-of-Stream is sent on its outputs.
  void source_done() noexcept;

  // Sources only: records the source's position in its dataset (FR-MAIN-003), shown in
  // progress and run results and captured by barriers. FailedPrecondition for a node with
  // input ports.
  Status report_position(const SourcePosition& position);

  // ExternalAsync nodes only: keeps the activation open after process() returns; the
  // returned handle completes it. Any other node gets an empty handle and the activation
  // fails with FailedPrecondition.
  AsyncCompletion defer();

 private:
  friend struct detail::ContextAccess;
  explicit ProcessContext(detail::ActivationState* state) noexcept : state_(state) {}

  detail::ActivationState* state_;
};

// Completion handle of a deferred (ExternalAsync) activation. Move-only; may be passed to
// and used from any thread, but by one thread at a time. The activation's inputs stay
// alive until the handle completes (or, when the engine finished the activation first, until
// the handle is completed or destroyed). Destroying a pending handle completes the activation
// with Aborted ("abandoned"), which fails a run that is still active. The handle must
// complete for a run to finish, unless NodeOptions::activation_timeout_ns lets the engine
// complete it (timeout) or the run is stopped with StopMode::Abort. Exactly one outcome
// wins: whichever of complete(), abandonment, the timeout or an Abort stop happens first
// finishes the activation; the others have no effect.
class AsyncCompletion {
 public:
  AsyncCompletion() noexcept;
  AsyncCompletion(const AsyncCompletion&) = delete;
  AsyncCompletion& operator=(const AsyncCompletion&) = delete;
  AsyncCompletion(AsyncCompletion&& other) noexcept;
  AsyncCompletion& operator=(AsyncCompletion&& other) noexcept;
  ~AsyncCompletion();

  bool valid() const noexcept { return state_ != nullptr; }

  // As ProcessContext::match(); a default MatchInfo on an empty handle.
  const MatchInfo& match() const noexcept;
  std::size_t input_count(std::size_t port) const noexcept;
  const Packet* input(std::size_t port, std::size_t index = 0) const noexcept;
  PacketRef input_ref(std::size_t port, std::size_t index = 0) const;

  // As ProcessContext::emit. FailedPrecondition on an empty handle.
  Status emit(std::size_t port, Packet packet);
  Status emit(std::size_t port, const PacketRef& packet);

  // True once the run is cancelled or failed, or the engine already finished the
  // activation (timeout, Abort stop).
  bool cancelled() const noexcept;

  // Finishes the activation; a non-OK status fails the run (unless it already ended).
  // Leaves the handle empty. Returns true when this call finished the activation, false
  // when the handle was empty or the engine had already finished it (timeout, Abort).
  bool complete(Status status = {}) noexcept;

 private:
  friend struct detail::ContextAccess;
  explicit AsyncCompletion(std::shared_ptr<detail::ActivationState> state) noexcept;
  void abandon() noexcept;

  std::shared_ptr<detail::ActivationState> state_;
};

// How a run ends for its nodes (FR-NODE-015, NFR-STAB-004).
enum class StopMode : std::uint8_t {
  // Every source ended, all data drained through the graph and every node was flushed.
  Graceful = 0,
  // Dispatch stopped and queued data was discarded (GraphInstance::stop(Immediate),
  // cancel(), engine shutdown, or a graceful stop that timed out); in-flight activations
  // were waited for.
  Immediate = 1,
  // The run was stopped with StopMode::Abort (as Immediate, but outstanding deferred
  // activations were completed by the engine without waiting for their handles), or it
  // failed, whatever the failing status code (deferred activations of a failed run are
  // waited for unless they time out or an Abort stop follows).
  Abort = 2,
};

std::string_view stop_mode_name(StopMode mode) noexcept;

// Base class of node implementations. The engine never calls two lifecycle methods of one
// node concurrently, and process()/flush() calls follow the declared concurrency model.
// on_cancel() is the exception: it may run concurrently with any other call of the node
// (process(), an outstanding asynchronous activation, or a lifecycle call that overran its
// timeout).
class Node {
 public:
  Node() = default;
  virtual ~Node() = default;
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;
  Node(Node&&) = delete;
  Node& operator=(Node&&) = delete;

  virtual Status configure(const NodeConfig& /*config*/) { return {}; }
  virtual Status prepare(LifecycleContext& /*ctx*/) { return {}; }
  virtual Status initialize_state(InitializeStateContext& /*ctx*/) { return {}; }
  // Warms up without business output; may report its estimated duration and progress
  // (LifecycleContext::report_warmup_estimate() / report_warmup_progress()).
  virtual Status warmup(LifecycleContext& /*ctx*/) { return {}; }
  virtual Status start(LifecycleContext& /*ctx*/) { return {}; }
  // A non-OK status fails the run; the engine prefixes the message with the instance ID.
  virtual Status process(ProcessContext& ctx) = 0;
  // Emits buffered results once the node's input ended: every connected input edge
  // delivered End-of-Stream (so every upstream node was flushed before), or a source
  // called source_done() / the run is stopping gracefully. Called once per run; not called
  // when the run was cancelled or failed first.
  virtual Status flush(ProcessContext& /*ctx*/) { return {}; }
  // Writes the node's state into a checkpoint (Checkpointable, Persistent, Keyed and
  // FinalizeCache nodes). A failure fails the checkpoint, not the run.
  virtual Status snapshot(SnapshotContext& /*ctx*/) { return {}; }
  // Finalize freeze, phase 1 (FR-FINAL-002): check that the node's state is complete and
  // stage what the export needs, without visible effects; OK means Ready. A failure aborts
  // the freeze for every participant.
  virtual Status prepare_freeze(FreezeContext& /*ctx*/) { return {}; }
  // Finalize freeze, phase 2 (after every participant is Ready and snapshot() ran):
  // publishes the node's artifacts (FR-FINAL-003). A failure aborts the freeze.
  virtual Status export_artifact(ArtifactContext& /*ctx*/) { return {}; }
  // The freeze aborted (a freeze call failed, or the phase was canceled or timed out
  // during the freeze) after this node's prepare_freeze() succeeded: drop what was staged.
  // Artifacts it published are discarded by the engine. Once the freeze completed, a later
  // failure of the phase (e.g. its commit) is undone by the phase's rollback actions only
  // (PhaseContext::register_rollback()).
  virtual void abort_freeze(FreezeContext& /*ctx*/) noexcept {}
  // A config transaction patches this node: check the new values against resources and
  // stage what apply needs; a non-OK status aborts the whole transaction. Called on the
  // committing thread, possibly concurrently with process() (must be thread-safe).
  virtual Status prepare_update(const ConfigUpdate& /*update*/) { return {}; }
  // The transaction aborted after prepare_update() succeeded: drop what was staged. Same
  // threading as prepare_update().
  virtual void abort_update(const ConfigUpdate& /*update*/) noexcept {}
  // Warm transactions: apply the update while the graph is paused (no activation of any
  // node in flight); warmup() follows. A failure fails the active run.
  virtual Status apply_update(LifecycleContext& /*ctx*/, const ConfigUpdate& /*update*/) {
    return {};
  }
  // Runs a declared operation (flowengine/operation.h). Called on the invoking thread
  // (Sync) or an engine thread (Async), possibly concurrently with any other call of the
  // node (process(), apply_update(), snapshot(), start()/stop(), other invocations) and
  // also between runs: must be thread-safe. A non-OK status fails the invocation only.
  virtual Status invoke(OperationContext& ctx);
  // The run was cancelled or failed, one of this node's calls or deferred activations
  // overran its timeout, or the phase was canceled (or timed out) during one of its
  // Finalize freeze calls: abandon outstanding work quickly (still completing its handles).
  // Called without engine locks held, possibly concurrently with any other call of this
  // node; must be thread-safe.
  virtual void on_cancel() noexcept {}
  virtual Status stop(LifecycleContext& /*ctx*/, StopMode /*mode*/) { return {}; }
};

}  // namespace fe
