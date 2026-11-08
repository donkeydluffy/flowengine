// Engine, execution domains, graph instances and runs (PRD §7.3, §12.1, §12.3).
//
// Scheduling model (FR-SCHED-001): the unit of scheduling is an Activation = node instance
// + its consumed input packets + priority. An Activation is created only when the node is
// started, its inputs are ready, a concurrency slot is free and every Block edge it
// produces into has room (and, for an fe.transfer node, its pool has the converted buffers:
// flowengine/memory_transfer.h). A SpillToDisk edge likewise restores its next spilled
// packet only while EngineOptions::spill_pool has a free buffer for it, so a consumer waits
// for buffers held downstream instead of failing the run; when nothing else in the graph
// can run and such a wait lasts a second, the run fails as a stall (Aborted naming the edge
// or node and its pool; Drained under drain()). Activations are queued on the node's
// execution domain, whose persistent workers run them. Each domain has its own ready queue,
// worker count and per-node concurrency limit (FR-EXEC-001..003); it serves nodes
// round-robin within the highest pending priority so one busy source or long queue cannot
// monopolize it (FR-SCHED-004), earlier deadlines first within that priority (Deadline Hint,
// FR-QOS-003: DeadlineMissPolicy in flowengine/node.h). Cancelling or failing a run purges its
// queued activations, releases its queued packets and notifies its nodes (FR-SCHED-005).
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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/cpu.h"
#include "flowengine/debug.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/input_group.h"
#include "flowengine/metrics.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"
#include "flowengine/transport_metrics.h"

namespace fe {

inline constexpr std::string_view kDefaultDomain = "default";

// An execution domain of the deployment (FR-EXEC-001..003). Its worker count, CPU placement
// and QoS (flowengine/cpu.h) change only through Engine::update_domain(); its name and
// low_latency are fixed for the engine's lifetime.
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
  // CPUs for Prefer/Restrict; must be empty for Automatic.
  CpuSelector cpus;
  CpuFailurePolicy on_placement_failure = CpuFailurePolicy::Fail;
  ThreadQos qos = ThreadQos::Default;
  // Memory/NUMA hint (PRD §12.3) for the pools the engine creates for this domain's nodes
  // (fe.transfer, flowengine/memory_transfer.h) and that nodes may adopt in prepare()
  // (LifecycleContext::numa_placement()). FollowDomain (with no nodes; Prefer or Restrict
  // placement only) follows the NUMA nodes of the CPUs the domain resolved to; Node names one
  // node. Engine::create() applies `memory.on_failure` as BufferPool::create() does
  // (flowengine/buffer.h): Fail rejects a hint that cannot be honoured here (no placement API,
  // NUMA calls refused, no node to follow, a custom Allocator in `hooks`), the other policies
  // drop it with a logged reason (DomainMetrics::memory). Whether a named node is online is
  // learnt when the domain's pools place blocks (per BufferPool's failure policy). Plugin host
  // processes and pools a node creates with its own options do not follow it. Fixed for the
  // engine's lifetime: update_domain() rejects a change.
  NumaPlacement memory;
  // Phase activation (FR-EXEC-004): the Run phases the domain is active in, each at most once;
  // empty = always active (also outside Runs), as before. A domain with phases is active only
  // while some Run of the engine executes one of them (from entering the phase, before its
  // graph is instantiated, until the Run enters another phase or ends; concurrent Runs
  // activate the union of their phases); the
  // rest of the time it is parked: its workers stay alive but take no activation, enqueueing
  // fails, and its CPUs count as released. Only graph instances of a Run phase it is active
  // in may place nodes on it (Engine::instantiate() outside a Run refuses them, see
  // check_domain_phase()). Not on the "default" domain (graph inputs/outputs run there).
  // Fixed for the engine's lifetime: update_domain() rejects a change.
  std::vector<PhaseKind> active_phases;
  // Restrict domains only: while active, also bind the workers to the released CPUs, i.e.
  // the resolved CPUs of parked domains (Prefer or Restrict) that no active domain resolved
  // to; back to the resolved set alone when they are claimed again. Workers rebind
  // themselves between activations (persistent workers, FR-EXEC-002), so a domain that
  // becomes active again shares its CPUs with a borrower's busy workers until each finished
  // its current activation; Thread Service threads keep the binding they started with
  // (NodeThreadMetrics::predates_update). Where the workers are not bound (macOS/iOS, a
  // degraded placement) nothing is rebound and DomainMetrics::cpu.reasons says so. Fixed for
  // the engine's lifetime.
  bool use_released_cpus = false;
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
  // its CopyStats); shared by every edge of every instance of the engine. If invalid, the
  // engine creates one with lazily allocated size classes up to 256 MiB per payload (at most
  // 4096 payloads up to 64 KiB, 1024 up to 1 MiB, 256 up to 16 MiB, 64 up to 64 MiB and 16
  // up to 256 MiB alive at once). Restored payloads stay alive while anything downstream
  // holds them; while the pool has no free buffer for the next one, the edge keeps it
  // spilled and its consumer waits (see the scheduling model above). A payload larger than
  // the largest size class fails the run with a status naming the edge. The payloads of
  // Input Group buffers restored from a checkpoint are copied into it too, all at once: a
  // restore they do not fit fails with ResourceExhausted naming the node and the pool.
  BufferPool spill_pool;
  // Engine-wide bound on group buffers (FR-MATCH-023): instantiate() reserves each graph's
  // GraphRevision::matcher_demand() against it until the instance is destroyed.
  MatcherBudget matcher_budget;
  // Directory of file artifacts (flowengine/artifact.h): temporary files go to
  // "<dir>/.staging/", committed ones to "<dir>/run-<run id>/<phase>/<name>". Empty = a
  // per-engine directory under the system temporary directory. Created on first use;
  // committed files outlive the engine (remove them with ArtifactCatalog::remove()).
  std::string artifact_directory;
  // Keep the catalog of file artifacts in an index in artifact_directory and reload it when
  // an engine is created over the same directory (flowengine/artifact.h "Persistence"); the
  // engine then owns the directory: it also deletes the temporary files a crashed engine
  // left there. Off: the catalog lives in memory only and nothing is deleted at start.
  bool persist_artifact_catalog = false;
  // Names the engine in artifact handles ("artifact://<engine_id>/<id>", flowengine/
  // artifact.h): 1 to 64 letters, digits, '.', '_' and '-'; empty = kDefaultEngineId.
  // Engine::create() refuses another value with InvalidArgument.
  std::string engine_id;
  // Resolves the SecretRefs of sensitive parameters (flowengine/config.h). Without it a
  // sensitive parameter fails instantiation with FailedPrecondition. Called from the
  // threads that instantiate graphs and commit transactions; must be thread-safe.
  SecretResolver secret_resolver;
  // Default state store of graph instances (checkpoints); null = one in-memory store per
  // engine.
  std::shared_ptr<StateStore> state_store;
  // Events (other than Alerts) the engine keeps for SubscribeOptions::replay
  // (flowengine/event.h); 0 = none.
  std::size_t event_history = 256;
  // Per-node execution latency histograms (NodeMetrics::latency). On by default; turning
  // them off saves one clock read per activation.
  bool node_latency_metrics = true;
  // Debug sessions (flowengine/debug.h): runtime switch and production safe mode.
  DebugPolicy debug;
};

// The device template items (FR-GRAPH-008/009) that left and joined a graph between a
// checkpoint and the graph restored from it (InstanceOptions::membership_change), as the flat
// node IDs of their expansions (text::InstanceExpansion::nodes). Only these nodes are exempt
// from the restore rules (docs/membership.md):
//   left    nodes of the checkpoint that the graph no longer has: their state records and
//           buffered Input Group packets are not restored (dropped);
//   joined  nodes of the graph that the checkpoint does not have: they start with fresh
//           state (InitializeStateContext::restoring() is false) and, as sources, from their
//           beginning.
// A node listed as left must be in the checkpoint and not in the graph; one listed as joined
// must be in the graph and not in the checkpoint (otherwise the restore is refused).
struct MembershipChange {
  std::vector<std::string> left;
  std::vector<std::string> joined;

  bool empty() const noexcept { return left.empty() && joined.empty(); }
};

// Per-instance options of Engine::instantiate().
struct InstanceOptions {
  // Deployment and Run Config layers of the override chain (flowengine/config.h). Every
  // node ID must name a node of the graph (NotFound otherwise). A graph instance keeps
  // the Run Config it was created with for all its runs.
  DeploymentProfile deployment;
  ConfigOverlay run_config;
  // Project component of the state namespace (flowengine/state.h).
  std::string project = "default";
  // Store for checkpoints and restores; null = EngineOptions::state_store.
  std::shared_ptr<StateStore> state_store;
  // Location (CheckpointInfo::location) of a checkpoint in `state_store` to restore:
  // nodes get its records in initialize_state(), Input Group buffers are refilled for the
  // instance's first run, and the Config Epoch and runtime config values continue from it.
  // Empty = fresh state.
  std::string restore_from;
  // Membership Epoch of the instance (PRD §6: the version of the device / partition members a
  // graph was expanded for, FR-GRAPH-008/009). Assigned when the instance is created and fixed
  // for its lifetime: a membership change instantiates a new instance. 0 = the restored
  // checkpoint's (restore_from; its epoch + 1 with a non-empty membership_change), else 1.
  // It stamps every packet the instance's nodes emit, and is written into checkpoints,
  // Finalize FreezePoints and recordings (FR-REC-006, FR-FINAL-001).
  std::uint64_t membership_epoch = 0;
  // With restore_from: the template items that left and joined since the checkpoint (see
  // MembershipChange); empty = every node must restore as InstanceOptions::restore_from
  // describes. A non-empty change needs a membership_epoch above the checkpoint's (0 picks
  // the next one; a lower or equal one is InvalidArgument).
  MembershipChange membership_change;
};

// What this platform's engines support (PRD §12.5, §21). Restrict on Android is best effort:
// the OS may revoke a binding at run time, which is detected and reported as a degradation.
struct EngineCapabilities {
  bool placement_automatic = true;
  // Prefer hints: CPU-level on Linux/Android/Windows, core class only (via QoS) on
  // macOS/iOS.
  bool placement_prefer = false;
  // Exact binding with an effective-set query (Linux, Android, Windows).
  bool placement_restrict = false;
  // A NUMA memory placement API (Linux, Windows; NumaPolicy, flowengine/buffer.h). Whether
  // the OS accepts it (a container's seccomp profile, a kernel without NUMA) is only known on
  // the machine.
  bool numa_placement = false;
  // Bindings may be revoked by the OS at run time (Android).
  bool restrict_revocable = false;
  // Per-domain current CPU and migration metrics (CpuMetrics::supported).
  bool cpu_metrics = false;
  // cpu_topology() reports cores, SMT, caches (and NUMA, core classes where exposed) rather
  // than a bare CPU count.
  bool cpu_topology = false;
  // ThreadQos classes are applied to workers.
  bool thread_qos = false;
  // Dynamic library plugins can be loaded: the plugin loader (fe_plugins, FE_WITH_PLUGINS)
  // is linked into this program (flowengine/plugin_loader.h).
  bool dynamic_plugins = false;
  // Plugins can run in plugin host processes: the process plugin loader
  // (fe_process_plugins, FE_WITH_PROCESS_PLUGINS) is linked into this program
  // (flowengine/process_plugin.h).
  bool process_plugins = false;
  // Node types of remote hosts can be used: the remote node loader (fe_remote,
  // FE_WITH_REMOTE) is linked into this program (flowengine/remote_node.h).
  bool remote_nodes = false;
  // The debugger is built (FE_WITH_DEBUG): breakpoints, stepping, inspection and packet
  // intervention (flowengine/debug.h). Off, every debug entry point reports Unimplemented.
  bool debugger = false;
};

// What engines support on this platform (Engine::capabilities() of every engine), for
// checks made before an engine exists (PRD §21.1).
EngineCapabilities engine_capabilities() noexcept;

// Checks one execution domain without a topology: InvalidArgument for a bad name, a worker
// count outside [1, 256], a selector on an Automatic domain, a bad selector
// (validate_cpu_selector()), Restrict or active phases on the "default" domain, which is the
// shared domain graph inputs/outputs and unplaced nodes run on (NFR-PERF-005), a memory hint
// that breaks NumaPlacement's rules (FollowDomain with nodes or on an Automatic domain), a
// phase listed twice in active_phases, or use_released_cpus without Restrict. Whether the
// platform and the machine can honour the placement is checked by Engine::create().
Status validate_execution_domain(const ExecutionDomainOptions& options);

// Whether a node of a graph instance attached to Run phase `phase` (nullopt: an instance
// outside a Run) may run on `domain` (ExecutionDomainOptions::active_phases):
// FailedPrecondition naming the domain's phases otherwise. Always OK for a domain without
// phases.
Status check_domain_phase(const ExecutionDomainOptions& domain, std::optional<PhaseKind> phase);

// Workers of the built-in default domain for EngineOptions::default_domain_workers =
// `requested` (0 = hardware concurrency clamped to [2, 8]).
std::uint32_t default_domain_workers(std::uint32_t requested) noexcept;

// Checks where Engine::instantiate() can place a node instance. `domains` are the engine's
// execution domains (EngineOptions::domains plus the built-in "default"). NotFound for a
// domain that is not among them, FailedPrecondition for a node that may block on a
// low-latency domain without NodeOptions::allow_blocking_on_low_latency. A DedicatedThread
// node runs on its own thread: a domain it names must exist, nothing else applies.
Status check_node_placement(const NodeDescriptor& descriptor, const NodeOptions& options,
                            const std::vector<ExecutionDomainOptions>& domains);

// CPU placement of a domain (FR-CPU-005, FR-EXEC-005; see flowengine/cpu.h).
struct CpuMetrics {
  // `current_cpu` and `migrations` are measured (EngineCapabilities::cpu_metrics).
  bool supported = false;
  // CPU the last activation started on (-1 = unknown), and how often a worker started an
  // activation on another CPU than its previous one.
  std::int32_t current_cpu = -1;
  std::uint64_t migrations = 0;
  // Placement or QoS requests that could not be honoured (at creation or, for revoked
  // bindings, at run time), and worker bindings that failed or were revoked.
  std::uint64_t degradations = 0;
  std::uint64_t affinity_failures = 0;
  // The mode in effect after the failure policy (DomainMetrics::placement is the
  // requested one).
  PlacementMode effective_placement = PlacementMode::Automatic;
  // Requested / Resolved / Effective CPU sets, increasing IDs. Effective is empty when the
  // platform cannot query it (macOS/iOS) and for Automatic domains.
  std::vector<std::uint32_t> requested;
  std::vector<std::uint32_t> resolved;
  std::vector<std::uint32_t> effective;
  ThreadQos effective_qos = ThreadQos::Default;
  // Why the sets or the QoS differ from the request, and every degradation.
  std::vector<std::string> reasons;
};

// A domain in one Run phase (FR-EXEC-004): whether it is active, and the CPUs its workers
// are asked to use (Prefer: hinted), while one Run is in that phase and no other Run is in
// another phase (concurrent Runs activate the union of their phases). Empty `cpus` = any CPU
// (Automatic).
struct DomainPhasePlacement {
  PhaseKind phase = PhaseKind::Main;
  bool active = true;
  std::vector<std::uint32_t> cpus;
};

// Execution domain metrics (FR-EXEC-005).
struct DomainMetrics {
  std::string name;
  // Requested placement, its failure policy and QoS (CpuMetrics holds what is in effect).
  PlacementMode placement = PlacementMode::Automatic;
  CpuFailurePolicy on_placement_failure = CpuFailurePolicy::Fail;
  ThreadQos qos = ThreadQos::Default;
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
  // The memory hint (ExecutionDomainOptions::memory): its requested nodes (for FollowDomain,
  // the nodes followed) and how the domain's pools will place blocks; per-pool Effective nodes
  // are in BufferPoolStats::numa.
  NumaMetrics memory;
  // Phase activation (FR-EXEC-004, ExecutionDomainOptions::active_phases; empty = always
  // active). `active`: the workers take activations now. `deactivations`: times the domain
  // went from active to parked (a domain with phases starts parked).
  std::vector<PhaseKind> active_phases;
  bool active = true;
  std::uint64_t deactivations = 0;
  // ExecutionDomainOptions::use_released_cpus, and the released CPUs the workers are asked to
  // use now on top of `cpu.resolved` (empty while parked or when none are released);
  // `cpu.effective` is what the OS gave them.
  bool use_released_cpus = false;
  std::vector<std::uint32_t> borrowed_cpus;
  // Per Run phase, in phase order (DomainPhasePlacement).
  std::vector<DomainPhasePlacement> phases;
};

// A Thread Service thread of a node (LifecycleContext::start_thread(), flowengine/node.h).
struct NodeThreadMetrics {
  std::string name;
  // Started during a run (stopped at its end) rather than outside one (stopped when the node
  // is destroyed).
  bool run_scoped = false;
  // The placement the thread applied, from the node's execution domain (FR-CPU-005):
  // Requested / Resolved CPU Sets of the domain's plan, the thread's Effective set (empty on
  // macOS/iOS and for Automatic), the mode and QoS in effect, degradations, failed bindings
  // and their reasons. `supported`, `current_cpu` and `migrations` are not measured for these
  // threads.
  CpuMetrics cpu;
  // The domain's placement changed since the thread applied it (Engine::update_domain(); a
  // placement restored after a failed update counts too): `cpu` describes the placement the
  // thread keeps, not the domain's current one.
  bool predates_update = false;
};

// Deadline Hint outcomes of a node instance (FR-QOS-003, flowengine/node.h). Cumulative over
// the instance lifetime.
struct DeadlineMetrics {
  // Process activations that started with a deadline, and those that started after it.
  std::uint64_t activations = 0;
  std::uint64_t misses = 0;
  // Misses skipped (DeadlineMissPolicy::Drop) and run degraded (Degrade).
  std::uint64_t drops = 0;
  std::uint64_t degraded = 0;
  // How late the missed activations started, summed and at most, nanoseconds.
  std::uint64_t total_lateness_ns = 0;
  std::uint64_t max_lateness_ns = 0;
};

// Node instance metrics (FR-OBS-002). Counters are cumulative over the instance lifetime;
// rates are the differences between two snapshots divided by their timestamps' difference.
struct NodeMetrics {
  std::string id;
  std::string type_id;
  // Execution domain (empty for a DedicatedThread node).
  std::string domain;
  // Process and flush activations that ended, and those that failed through the node (its
  // process()/flush() or its completion returned an error; activations the engine ended on
  // a cancel, Abort or timeout are not counted).
  std::uint64_t activations = 0;
  std::uint64_t errors = 0;
  // Packets delivered to the node's activations (a reused or default packet counts once per
  // activation), and data packets it emitted.
  std::uint64_t inputs = 0;
  std::uint64_t outputs = 0;
  // Activations queued or running now.
  std::uint32_t in_flight = 0;
  // Execution latency: from a worker starting the activation until process()/flush()
  // returned (a deferred activation's asynchronous part is not included). Empty when
  // EngineOptions::node_latency_metrics is off.
  LatencySummary latency;
  // Monotonic clock when the snapshot was taken, nanoseconds.
  std::int64_t timestamp_ns = 0;
  // fe.transfer nodes (flowengine/memory_transfer.h): payload buffers converted into the
  // target memory domain and their bytes; 0 for other nodes.
  std::uint64_t conversions = 0;
  std::uint64_t conversion_bytes = 0;
  // Thread Service threads whose body has not returned, in start order, and the threads
  // started over the instance lifetime (refused ones not counted).
  std::vector<NodeThreadMetrics> threads;
  std::uint64_t threads_started = 0;
  // What the node reported about its warmup (FR-NODE-014); Unknown when it reported nothing.
  WarmupInfo warmup;
  // Nodes that run out of process (process plugins, remote nodes; FR-OBS-006): the transport
  // of their connection, shared by every node of the same plugin or peer. Unset for other
  // nodes.
  std::optional<TransportMetrics> transport;
  // Deadline Hint misses and their outcome (all zero for a node without deadlines).
  DeadlineMetrics deadline;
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
  // Packets discarded by DropOldest/DropNewest/LatestOnly/Sample, and by Coalesce when it
  // evicts the oldest queued packets to stay within max_bytes.
  std::uint64_t dropped = 0;
  // Coalesce: arriving packets merged into the newest queued packet (not in `dropped`).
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
  // A debug breakpoint hit or step happened in this run (flowengine/debug.h): its timing and
  // queue contents are not those of an undisturbed run.
  bool debug_tainted = false;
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
  // The instance's Config Epoch (last committed transaction).
  std::uint64_t config_epoch = 0;
  // The run is debug-tainted (RunStats::debug_tainted), and the nodes debug stops hold now.
  bool debug_tainted = false;
  std::size_t debug_stops = 0;
  // The instance's Membership Epoch (InstanceOptions::membership_epoch).
  std::uint64_t membership_epoch = 0;
  // Monotonic clock when the run first and last handed a packet to a graph output, in
  // nanoseconds (0 = none yet): with CutoverReport::old_last_output_ns, the output gap of a
  // revision cutover.
  std::int64_t first_output_ns = 0;
  std::int64_t last_output_ns = 0;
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

// State of one node in a checkpoint (FR-STATE-003).
struct NodeCheckpoint {
  std::string node;
  std::string type_id;
  SemVer version;
  std::string implementation_version;
  StateKind state = StateKind::Stateless;
  std::uint32_t state_schema_version = 1;
  RecoveryCapability recovery = RecoveryCapability::None;
  // The Config Epoch the node had switched to at the barrier.
  std::uint64_t config_epoch = 0;
  // State records the node wrote, and packets buffered in its Input Groups (matcher
  // state, FR-MATCH-025).
  std::size_t records = 0;
  std::size_t buffered_packets = 0;
};

// Metadata of a consistent checkpoint (FR-STATE-003/010).
struct CheckpointInfo {
  // Instance-unique id and the requested name.
  std::uint64_t id = 0;
  std::string name;
  // Key prefix in the state store; pass it as InstanceOptions::restore_from.
  std::string location;
  std::string graph;
  std::uint64_t graph_revision = 0;
  std::uint64_t run_id = 0;
  // The instance's Config Epoch when the barrier was injected.
  std::uint64_t config_epoch = 0;
  // The barrier that delimits the checkpoint, and the Source Offsets / Frame Ranges
  // recorded as it was inserted after each source.
  std::uint64_t barrier_id = 0;
  std::string barrier_name;
  std::vector<SourceCheckpoint> sources;
  // User nodes in graph order.
  std::vector<NodeCheckpoint> nodes;
  // Wall clock (system_clock since the epoch) when it completed, nanoseconds.
  std::int64_t completed_ns = 0;
  // The weakest RecoveryCapability of the nodes, and whether the whole graph is
  // Exactly-Once (every node TransactionalIdempotent and every source able to resume,
  // FR-STATE-012).
  RecoveryCapability guarantee = RecoveryCapability::None;
  bool exactly_once = false;
  // The instance's Membership Epoch (0 in checkpoints written before it was recorded).
  std::uint64_t membership_epoch = 0;
};

struct CheckpointRequest {
  // Barrier name (letters, digits, '_', '-', '.'; empty = "checkpoint").
  std::string name;
  // Bound on the whole checkpoint, nanoseconds (kWaitForever = none). On expiry the
  // checkpoint is abandoned (DeadlineExceeded) and its records removed.
  std::int64_t timeout_ns = kWaitForever;
};

// Reads the metadata of the checkpoint at `location` (NotFound when absent, DataLoss when
// corrupt).
Result<CheckpointInfo> read_checkpoint(const StateStore& store, std::string_view location);

namespace detail {
class EngineCore;
class InstanceCore;
struct EngineAccess;
}  // namespace detail

// Run Plans (flowengine/run_plan.h).
class RunPlan;
class Run;
struct RunRequest;
struct RerunOptions;
struct PlanRunResult;
// Event stream (flowengine/event.h).
class EventSubscription;
struct SubscribeOptions;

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
  // SingleShot run, when the run is stopping, or for pause/resume/drain while a Warm config
  // transaction holds the run paused; a request already in effect is a no-op).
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
  // Metrics of every user node, in graph order.
  std::vector<NodeMetrics> node_metrics() const;

  // ---- Configuration (flowengine/config.h) ----

  // The current Config Epoch (last committed transaction).
  std::uint64_t config_epoch() const;
  // The Membership Epoch assigned when the instance was created (InstanceOptions::
  // membership_epoch); it never changes.
  std::uint64_t membership_epoch() const;
  // Validates, prepares and commits a runtime config transaction (see flowengine/config.h).
  // EpochConflict for a stale expected epoch, NotFound for an unknown node or parameter,
  // InvalidArgument / OutOfRange for bad values or boundary options,
  // RequiresNewGraphRevision when a Cold parameter changes, the refusing node's status
  // (prefixed with its ID) when prepare_update() fails, FailedPrecondition when the run
  // is stopping (Warm) or a secret cannot be resolved, ResourceExhausted when no barrier
  // slot is free (NextFrameBarrier), DeadlineExceeded when a Warm drain overruns.
  Result<ConfigCommit> commit_config(const ConfigTransaction& transaction);
  // Waits until every node switched to `epoch` or later (OK), `timeout_ns` passed
  // (DeadlineExceeded); InvalidArgument for an epoch not committed yet.
  Status wait_config(std::uint64_t epoch, std::int64_t timeout_ns = kWaitForever);
  // Value, layers and epochs of every declared parameter of node `node` (FR-CONFIG-024),
  // in declaration order. NotFound for an unknown node.
  Result<std::vector<ParamProvenance>> config_provenance(std::string_view node) const;

  // ---- Operations (flowengine/operation.h) ----

  // Invokes an operation: NotFound for an unknown node or operation, PermissionDenied when
  // the caller lacks its permission, InvalidArgument / OutOfRange for bad arguments,
  // AlreadyExists for a reused idempotency key with other arguments.
  // Otherwise the invocation is recorded and its record returned: completed (Succeeded or
  // Failed with the node's status) for Sync operations, Running for Async ones.
  Result<OperationRecord> invoke_operation(const OperationRequest& request);
  // Waits until invocation `id` ended (or `timeout_ns` passed: DeadlineExceeded) and returns
  // its record; NotFound for an unknown id.
  Result<OperationRecord> watch_operation(std::uint64_t id, std::int64_t timeout_ns = kWaitForever);
  // Audit records of every invocation, by id (FR-OP-003).
  std::vector<OperationRecord> operation_audit() const;

  // ---- State (flowengine/state.h) ----

  // Takes a consistent checkpoint of the active FiniteBatch or ContinuousStream run
  // (FR-STATE-010): injects a barrier; as it is inserted after each source the source's
  // position is recorded; where it aligns, the node's Input Group buffers are captured and
  // snapshot() writes its state; once it reached every sink the metadata is written (the
  // commit point) and returned. FailedPrecondition when no such run is active, the
  // barrier's errors (inject_barrier), Aborted when the barrier was aborted, a node's
  // snapshot() status, DeadlineExceeded on timeout; a failed checkpoint leaves no records.
  Result<CheckpointInfo> checkpoint(const CheckpointRequest& request = {});

  // ---- Debugging (flowengine/debug.h) ----

  // Opens a debug session on this instance (its breakpoints apply to every run until it is
  // destroyed). FailedPrecondition when EngineOptions::debug disables debugging or another
  // session is open on the instance.
  Result<std::unique_ptr<DebugSession>> open_debug_session();

 private:
  friend class Engine;
  friend struct detail::EngineAccess;
  explicit GraphInstance(std::shared_ptr<detail::InstanceCore> core) noexcept;

  std::shared_ptr<detail::InstanceCore> core_;
};

// ---- Revision cutover (FR-GRAPH-013) and Domain updates (FR-CPU-007) ----
//
// Engine::cutover() switches the run of a graph instance to another revision of its graph
// (docs/cutover.md). Warm (the state carries over):
//   Checkpoint   the old run drains at a checkpoint barrier: each source inserts the barrier
//                after its last activation and emits nothing more; once the barrier reached
//                every sink the old run pauses (no dispatch), and the checkpoint is written.
//   Instantiate  the new revision is instantiated with InstanceOptions::restore_from =
//                that checkpoint (preloaded: Configure..Warmup run while the old one waits).
//   Start        the new run starts and is waited for until Running.
//   StopOld      the old run stops (Immediate: what it still holds is in the checkpoint).
// Everything before the barrier is processed by the old instance, everything after it by the
// new one (sources resume from their checkpointed positions; Input Group buffers are
// restored), so outputs do not repeat or go missing as far as the sources can reposition
// (SourceRecovery) and the nodes' RecoveryCapability allow. The switch gap is the time from
// the barrier's completion to the new run being Running. If any step fails, the new
// instance is destroyed and the old run resumes as it was (ResumeOld): it continues after
// the barrier, so nothing is lost.
//
// Before the checkpoint, check_cutover() compares the revisions as InstanceOptions::
// restore_from would. An incompatible state is refused (FailedPrecondition listing the
// issues) unless CutoverOptions::allow_stop_start downgrades to StopStart: the new revision
// is instantiated fresh, the old run stops (CutoverOptions::stop_old), the new run starts;
// state is not carried over and sources start over. If the new run fails to start, the old
// instance restarts with CutoverOptions::run (RestartOld).
//
// A cutover holds the old run like a Warm config update: pause, resume, drain, Warm config
// transactions and new runs are refused on it meanwhile, and so are Hot transactions
// (they would not reach the checkpoint). A debug session open on it refuses the cutover.

// Why a checkpoint of one revision cannot be restored into another.
struct CutoverIssue {
  // The node concerned (flat ID; empty = the graph).
  std::string node;
  std::string message;
};

// Whether a Warm cutover can carry a graph instance's state to another revision.
struct CutoverCompatibility {
  // No issue.
  bool compatible = true;
  std::vector<CutoverIssue> issues;
  // Stateful nodes whose state is carried over, and those of them migrated to another state
  // schema version on the way (StateMigrator).
  std::vector<std::string> carried;
  std::vector<std::string> migrated;
  // A membership change (MembershipChange): the nodes of the items that left, whose state
  // and buffered packets are dropped, and the stateful nodes of the items that joined, which
  // start with fresh state.
  std::vector<std::string> dropped;
  std::vector<std::string> fresh;
};

// Checks what a checkpoint of `from` needs from `to` (the rules of InstanceOptions::
// restore_from): the same graph name; every node of `from` in `to` with the same type and
// Input Groups of the same IDs; every stateful node of `to` in `from`; a state migration
// path from each node's state schema version in `from` to its version in `to`. Node IDs
// are the flat IDs of the expanded graphs ("<instance>__<node>" for subgraph nodes).
CutoverCompatibility check_cutover(const GraphRevision& from, const GraphRevision& to);
// As above, for a membership change (FR-GRAPH-009): the nodes of `change` are exempt as
// InstanceOptions::membership_change describes (reported as `dropped` and `fresh`), every
// other node follows the rules above.
CutoverCompatibility check_cutover(const GraphRevision& from, const GraphRevision& to,
                                   const MembershipChange& change);

enum class CutoverMode : std::uint8_t {
  // The state carries over through a checkpoint.
  Warm = 0,
  // The old run stops, the new instance starts with fresh state.
  StopStart = 1,
};

std::string_view cutover_mode_name(CutoverMode mode) noexcept;

enum class CutoverStep : std::uint8_t {
  // check_cutover().
  Check = 0,
  // Warm: drain the old run at a checkpoint barrier, pause it, write the checkpoint.
  Checkpoint = 1,
  // The new revision (Warm: restored from the checkpoint).
  Instantiate = 2,
  // The new run, until Running.
  Start = 3,
  // The old run's stop (StopStart: before Start; Warm: after it).
  StopOld = 4,
  // After a failure: the old run continues (Warm).
  ResumeOld = 5,
  // After a failure once StopStart stopped the old run: it starts again with
  // CutoverOptions::run.
  RestartOld = 6,
};

std::string_view cutover_step_name(CutoverStep step) noexcept;

struct CutoverStepRecord {
  CutoverStep step = CutoverStep::Check;
  Status status;
  // Monotonic clock, nanoseconds.
  std::int64_t started_ns = 0;
  std::int64_t ended_ns = 0;
};

// Default bound on each step of a cutover and on a Domain update's drain.
inline constexpr std::int64_t kDefaultCutoverTimeoutNs = 30'000'000'000;

struct CutoverOptions {
  // Options of the new instance. restore_from must be empty (a Warm cutover sets it);
  // state_store null = the old instance's store; membership_epoch 0 = the old instance's.
  // A membership change (FR-GRAPH-009, docs/membership.md) names the template items' nodes
  // that left and joined in membership_change: check_cutover() exempts them, and
  // membership_epoch 0 then means the old instance's + 1 (a given one must be above it).
  InstanceOptions instance;
  // The new run: FiniteBatch or ContinuousStream. In a Warm cutover the packets of
  // `run.inputs` that the old run's graph inputs emitted before the barrier are skipped, so
  // the inputs the old run was started with can be passed again.
  RunOptions run;
  // Downgrade to StopStart when the state is incompatible (otherwise FailedPrecondition).
  bool allow_stop_start = false;
  // StopStart: how the old run ends.
  StopRequest stop_old = StopRequest::graceful(5'000'000'000, StopMode::Immediate);
  // Bound on each step that waits (checkpoint, start, stop), nanoseconds (> 0).
  std::int64_t step_timeout_ns = kDefaultCutoverTimeoutNs;
  // The revision numbers CutoverReport and the Cutover event name, for a caller that numbers
  // revisions itself (the Control API passes its repository's); unset = the graphs'
  // GraphRevision::revision(). A to_revision of 0 is one not numbered yet (a membership
  // change publishes its revision after the cutover): the event names "a new revision".
  std::optional<std::uint64_t> from_revision;
  std::optional<std::uint64_t> to_revision;
};

struct CutoverReport {
  CutoverMode mode = CutoverMode::Warm;
  CutoverCompatibility compatibility;
  // The steps that ran, in order.
  std::vector<CutoverStepRecord> steps;
  // Warm: the checkpoint the new instance was restored from.
  std::optional<CheckpointInfo> checkpoint;
  std::string graph;
  std::uint64_t from_revision = 0;
  std::uint64_t to_revision = 0;
  // The new instance's Membership Epoch.
  std::uint64_t membership_epoch = 0;
  // Monotonic clock, nanoseconds: when the old run stopped producing (Warm: its checkpoint
  // barrier completed; StopStart: its run ended), when the new run was Running, and the
  // difference: the switch gap (0 when the cutover failed).
  std::int64_t old_halted_ns = 0;
  std::int64_t new_running_ns = 0;
  std::int64_t gap_ns = 0;
  // The old run's last graph output (0 = none): the new run's RunProgress::first_output_ns
  // minus it is the output gap.
  std::int64_t old_last_output_ns = 0;
  // Warm: packets of CutoverOptions::run.inputs skipped per graph input (the old run had
  // emitted them before the barrier).
  std::map<std::string, std::uint64_t> skipped_inputs;
  // The old run's state when the cutover returned (Cancelled after a success).
  RunState old_state = RunState::Idle;
};

struct CutoverResult {
  // OK, or why the cutover failed; then `instance` is null and the old run continues
  // (Warm) or was restarted (StopStart; see the RestartOld step).
  Status status;
  std::unique_ptr<GraphInstance> instance;
  CutoverReport report;
};

struct DomainUpdateReport {
  // The domain before and after the update (DomainMetrics::cpu holds the Requested,
  // Resolved and Effective CPU Sets).
  DomainMetrics before;
  DomainMetrics after;
  // Graph instances whose runs were held for the update, and how long dispatch was held
  // (monotonic nanoseconds).
  std::size_t instances = 0;
  std::int64_t held_ns = 0;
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

  // InvalidArgument for bad domain options or duplicate names, ResourceExhausted if the
  // spill pool cannot be created; for a CPU placement that cannot be honoured under
  // CpuFailurePolicy::Fail, Unimplemented (the platform cannot express it) or
  // FailedPrecondition (the selector is not satisfied or binding failed).
  static Result<std::unique_ptr<Engine>> create(EngineOptions options = {});

  // Creates the graph's nodes and runs Configure, Prepare, InitializeState and Warmup.
  // NotFound for an unknown execution domain, FailedPrecondition for a blocking node on a
  // low-latency domain, ResourceExhausted when the graph's matcher demand does not fit the
  // engine's remaining MatcherBudget, or the first lifecycle failure (prefixed with the
  // node ID).
  Result<std::unique_ptr<GraphInstance>> instantiate(const GraphRevision& graph);
  // As above, with deployment / run config overrides and state options. Also NotFound for
  // an override naming an unknown node or parameter, InvalidArgument / OutOfRange for a
  // value the schema rejects (or a missing value without default), the semantic
  // validator's status, FailedPrecondition when a secret cannot be resolved, and for a
  // restore: NotFound (no checkpoint), DataLoss (corrupt), FailedPrecondition (the
  // checkpoint does not match the graph, or a node's state has no migration path).
  Result<std::unique_ptr<GraphInstance>> instantiate(const GraphRevision& graph,
                                                     InstanceOptions options);

  // instantiate() + GraphInstance::run_single_shot() + destruction of the instance.
  Result<SingleShotResult> run_single_shot(const GraphRevision& graph, SingleShotRequest request);

  // Starts a Run of `plan` (flowengine/run_plan.h) on a driver thread and returns at
  // once. InvalidArgument for request inputs naming an omitted phase, an unknown graph
  // input or one fed by a Packets binding; NotFound for a deployment / run config entry
  // naming a node no phase graph has (or a parameter it does not declare), the schema's
  // status for a bad value; FailedPrecondition once the engine is shutting down. The
  // semantic validator and secrets run when each phase is instantiated.
  Result<std::unique_ptr<Run>> start_run(const RunPlan& plan, RunRequest request);
  // start_run() + Run::wait().
  Result<PlanRunResult> run_plan(const RunPlan& plan, RunRequest request);
  // Starts a Run that executes only phase `phase` (Finalize or Cleanup) of the finished Run
  // `source`, without re-executing Main (FR-RUN-008; flowengine/run_plan.h "Rerunning a
  // phase"). The new Run binds the artifacts and the State Snapshot of `source`, and records
  // it (PlanRunResult::rerun_of). Refused, with nothing started or held: InvalidArgument for a
  // phase other than Finalize or Cleanup or a Run of another engine; NotFound when the plan
  // omits the phase; FailedPrecondition when `source` has not finished, Main (else Prepare) did
  // not succeed (Finalize), a replacement plan changes the graph of a reused phase or the
  // contract of a bound artifact, an input artifact was removed or is not Ok, or the State
  // Snapshot of Main's freeze was released or removed; FailedPrecondition also once the engine
  // is shutting down.
  Result<std::unique_ptr<Run>> rerun_phase(const Run& source, PhaseKind phase,
                                           RerunOptions options);
  // Releases the State Snapshot at `location` (FreezePoint::snapshot_location of a Main
  // phase's freeze): its records are removed from the engine's state store, or, while a Run
  // holds it (the Run whose Main froze it, until it ends, and every rerun binding it), when
  // the last such Run ends; reruns started later are refused. NotFound when the store has no
  // snapshot there.
  Status release_snapshot(std::string_view location);
  // The engine's Artifact Catalog (FR-ART-004).
  ArtifactCatalog artifacts() const;

  // Subscribes to the engine's event stream (flowengine/event.h; all kinds, default
  // options). InvalidArgument for bad options, FailedPrecondition once the engine is
  // shutting down.
  Result<std::unique_ptr<EventSubscription>> subscribe();
  Result<std::unique_ptr<EventSubscription>> subscribe(SubscribeOptions options);

  // Switches the active FiniteBatch or ContinuousStream run of `from` (an instance of this
  // engine) to revision `to` of its graph (see "Revision cutover" above). Refused, with the
  // old run untouched: InvalidArgument for an instance of another engine, a restore_from
  // option, a SingleShot run mode or a bad timeout; FailedPrecondition when no such run is
  // active, it is paused, stopping, held by a Warm update or another cutover, a debug
  // session is open on `from`, or the state is incompatible and StopStart is not allowed.
  // Must not be called from a node, output or progress callback.
  CutoverResult cutover(GraphInstance& from, const GraphRevision& to, CutoverOptions options);

  // Changes the worker count, CPU placement, failure policy and QoS of execution domain
  // `options.name` (FR-CPU-007, PRD §23.3), on the Warm config update path: every graph
  // instance with nodes on the domain is drained and paused (as for a Warm transaction),
  // the domain's workers are stopped and started again with the new placement, the
  // Effective CPU Set is queried, and the runs resume as they were. Thread Service threads
  // of the domain's nodes keep running with the placement they started with
  // (NodeThreadMetrics::predates_update; see flowengine/node.h). The default domain
  // takes a worker count and QoS only (it cannot be Restricted). InvalidArgument for bad
  // options (validate_execution_domain()) or a change of low_latency, active_phases or
  // use_released_cpus; NotFound for an
  // unknown domain; the placement's error under CpuFailurePolicy::Fail (nothing changed);
  // FailedPrecondition when an instance on the domain runs SingleShot, is stopping or is
  // held by a Warm update or a cutover; DeadlineExceeded when the runs do not drain within
  // `timeout_ns` (nothing changed). When the new workers fail to bind (Fail policy) the
  // previous placement is restored and FailedPrecondition says so. Must not be called from
  // an engine thread (a node, output or progress callback).
  Result<DomainUpdateReport> update_domain(const ExecutionDomainOptions& options,
                                           std::int64_t timeout_ns = kDefaultCutoverTimeoutNs);

  std::vector<DomainMetrics> domain_metrics() const;
  EngineCapabilities capabilities() const noexcept;
  const RuntimeHooks& hooks() const noexcept;

 private:
  friend struct detail::EngineAccess;
  explicit Engine(std::shared_ptr<detail::EngineCore> core) noexcept;

  std::shared_ptr<detail::EngineCore> core_;
};

}  // namespace fe
