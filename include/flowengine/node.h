// Node SDK: node descriptors, lifecycle and execution contexts (PRD §9, FR-NODE-001..022).
//
// Lifecycle driven by the engine for every node instance (FR-NODE-010..016):
//
//   Create            NodeFactory returns the object; it must not consume data yet.
//   Configure         configure(): receives the immutable instance configuration.
//   Prepare           prepare(): acquire private resources (pools, models).
//   InitializeState   initialize_state(): start from empty state (A6 adds restore).
//   Warmup            warmup(): optional work that produces no business output.
//   Start             start(): called at the beginning of every run.
//   Process           process(): one call per Activation; may complete asynchronously.
//   Flush             flush(): drain internal windows/aggregates at the end of a run.
//   Snapshot/Export   snapshot()/export_artifact(): declared here, driven from A6.
//   Stop              stop(): called at the end of every run that was started.
//   Destroy           the destructor, when the graph instance is destroyed.
//
// Create..Warmup run once per graph instance; Start..Stop once per run. A failure in any
// step before Start destroys every node created so far, in reverse creation order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/hooks.h"
#include "flowengine/input_group.h"
#include "flowengine/log.h"
#include "flowengine/packet.h"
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
  // the IDs must match, and so must the versions when both are non-zero.
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
  // Both ends of an edge must use the same memory domain (FR-DATA-011: conversions are
  // explicit Transfer nodes).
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
  // Declared for GPU-queue nodes. Milestone A has no GPU queues and schedules it exactly
  // like InstanceSerial.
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

// Who owns the threads a node's work runs on (FR-NODE-022). For NodeManaged and
// ExternalRuntime nodes the engine's placement guarantees cover only the entry thread
// that calls process(), not threads the node or its runtime create.
enum class ThreadModel : std::uint8_t {
  EngineManaged = 0,
  NodeManaged = 1,
  ExternalRuntime = 2,
};

// State classification (FR-NODE-020). Declarative in this release; A6 adds state stores.
enum class StateKind : std::uint8_t {
  Stateless = 0,
  RunScoped = 1,
  Checkpointable = 2,
  Persistent = 3,
  Keyed = 4,
  FinalizeCache = 5,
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

  // Index of the port with `id`, or kNoPort.
  std::size_t input_index(std::string_view id) const noexcept;
  std::size_t output_index(std::string_view id) const noexcept;
};

// Checks a descriptor for registration: well-formed type ID, well-formed port IDs unique
// per direction, non-empty data types, FanIn::Single on outputs, concurrency limits >= 1
// where they apply, and Input Groups (unique IDs, every input port in exactly one group,
// default configurations valid and within the declared limits). Port and group IDs use
// letters, digits, '_' and '-'.
Status validate_descriptor(const NodeDescriptor& descriptor);

// Immutable configuration snapshot handed to Node::configure (FR-NODE-011). A6 adds
// typed, schema-checked parameters alongside this flat parameter set.
struct NodeConfig {
  std::string instance_id;
  Metadata params;
};

// Context for lifecycle calls other than process/flush.
class LifecycleContext {
 public:
  LifecycleContext(std::string_view instance_id, const RuntimeHooks& hooks) noexcept
      : instance_id_(instance_id), hooks_(&hooks) {}

  std::string_view instance_id() const noexcept { return instance_id_; }
  // Engine services; use hooks().allocator etc. when creating pools in prepare().
  const RuntimeHooks& hooks() const noexcept { return *hooks_; }
  // Writes to the engine's log sink with the instance ID as component.
  void log(LogLevel level, std::string_view message) const noexcept;

 private:
  std::string_view instance_id_;
  const RuntimeHooks* hooks_;
};

// Passed to initialize_state; A6 adds state restore sources.
class InitializeStateContext : public LifecycleContext {
 public:
  using LifecycleContext::LifecycleContext;
};

// Passed to snapshot (driven from A6).
class SnapshotContext : public LifecycleContext {
 public:
  using LifecycleContext::LifecycleContext;
};

// Passed to export_artifact (driven from A6).
class ArtifactContext : public LifecycleContext {
 public:
  using LifecycleContext::LifecycleContext;
};

namespace detail {
class ActivationState;
struct ContextAccess;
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
  std::uint64_t run_id() const noexcept;
  void log(LogLevel level, std::string_view message) const noexcept;

  // True for a flush() call, which carries no inputs.
  bool is_flush() const noexcept;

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
  // bad port or an empty PacketRef; FailedPrecondition after the activation completed. A
  // packet emitted on an unconnected port is discarded.
  Status emit(std::size_t port, Packet packet);
  Status emit(std::size_t port, const PacketRef& packet);

  // True once the run is cancelled or has failed; long-running work should return early.
  bool cancelled() const noexcept;

  // Sources only: no further activations in this run.
  void source_done() noexcept;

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
// alive until the handle completes. Destroying a pending handle completes the activation
// with Aborted ("abandoned"), which fails a run that is still active. The handle must complete for
// a run to finish (timeouts arrive with A4).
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

  bool cancelled() const noexcept;

  // Finishes the activation; a non-OK status fails the run (unless it already ended).
  // Leaves the handle empty. No-op on an empty handle.
  void complete(Status status = {}) noexcept;

 private:
  friend struct detail::ContextAccess;
  explicit AsyncCompletion(std::shared_ptr<detail::ActivationState> state) noexcept;
  void abandon() noexcept;

  std::shared_ptr<detail::ActivationState> state_;
};

// How a run ends for its nodes.
enum class StopMode : std::uint8_t {
  // The run completed normally.
  Graceful = 0,
  // The run was cancelled (GraphInstance::cancel() or engine shutdown).
  Immediate = 1,
  // The run failed, whatever the failing status code.
  Abort = 2,
};

// Base class of node implementations. The engine never calls two lifecycle methods of one
// node concurrently, and process()/flush() calls follow the declared concurrency model.
// on_cancel() is the exception: it may run concurrently with process() or with an
// outstanding asynchronous activation.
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
  virtual Status warmup(LifecycleContext& /*ctx*/) { return {}; }
  virtual Status start(LifecycleContext& /*ctx*/) { return {}; }
  // A non-OK status fails the run; the engine prefixes the message with the instance ID.
  virtual Status process(ProcessContext& ctx) = 0;
  // Emits buffered results at the end of a run; called once per node, in topological
  // order, after all upstream work has finished. Not called when the run was cancelled or
  // failed before the flush phase.
  virtual Status flush(ProcessContext& /*ctx*/) { return {}; }
  virtual Status snapshot(SnapshotContext& /*ctx*/) { return {}; }
  virtual Status export_artifact(ArtifactContext& /*ctx*/) { return {}; }
  // The run was cancelled or failed: abandon outstanding asynchronous work quickly (still
  // completing its handles). Called without engine locks held; must be thread-safe.
  virtual void on_cancel() noexcept {}
  virtual Status stop(LifecycleContext& /*ctx*/, StopMode /*mode*/) { return {}; }
};

}  // namespace fe
