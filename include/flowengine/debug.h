// Debugging of graph instances and Run Plan Runs (PRD §16.3, FR-DEBUG-002..006;
// docs/debugging.md): breakpoints, single-stepping, data inspection, packet intervention
// (inject, replace, drop, duplicate) and the debug-tainted mark of a run.
//
// A DebugSession is opened at run time on a graph instance (GraphInstance::
// open_debug_session) or on a Run (Run::open_debug_session); there is no build switch.
// EngineOptions::debug decides whether sessions may be opened at all and, in production
// safe mode (FR-SEC-010), refuses every intrusive action (breakpoints, stepping, packet
// intervention) while read-only inspection of a live node may stay allowed.
//
// What pauses. A breakpoint hit or a completed step holds ONE node of the instance (a
// "stop"): the node starts no activation and takes no input until the stop is resumed or
// stepped. Activations already in flight (of that node or any other) run to completion and
// every other node keeps running. A held node's input edges fill up; their queue-full policy
// then applies as always (Block: the producers stop being activated, which is upstream
// backpressure; Drop*: packets are dropped), so memory stays bounded by the edges' limits.
// Input Group timers of a held node are suspended. A node holds at most one stop: hits that
// target a node already held only count. A Run Plan phase breakpoint holds the Run's driver
// before the phase's graph run starts (nothing of that phase runs).
//
// Stops never block a worker thread and never hang a run: a graceful stop() releases them,
// an Immediate / Abort stop() or cancel() ends the run (and its stops) at once, Run::cancel()
// and stop_phase() release Phase stops, no breakpoint hits once a run is stopping, and a
// run's stops end with the run. Closing the session (destroying it) removes its
// breakpoints and resumes every stop.
//
// Debug-tainted runs. A breakpoint hit or a step changes live behaviour (timing, queue
// contents, drops), so the first one in a graph run marks that run tainted: RunProgress::
// debug_tainted and RunStats::debug_tainted, PlanRunResult::debug_tainted for a Run, an
// EventKind::Debug event (DebugAction::Tainted), and, through that event, a Debug entry of
// an active recording (docs/recording-format.md).
//
// Cost without a session: one null-pointer test per activation dispatch, per finished
// activation and per pushed edge, made under the instance's scheduling lock.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe {

// Runtime switch and production safe mode (EngineOptions::debug).
struct DebugPolicy {
  // Debug sessions may be opened (FailedPrecondition otherwise).
  bool enabled = true;
  // Production safe mode (FR-DEBUG-006, FR-SEC-010): breakpoints and stepping are refused
  // with FailedPrecondition; a session can still list and inspect when allowed below.
  bool safe_mode = false;
  // In safe mode: DebugSession::inspect_node() (read-only, never pauses) stays allowed.
  bool inspect_in_safe_mode = true;
  // Metadata keys whose values inspection never shows ("[REDACTED]"): a key matches when it
  // contains one of these, ignoring case.
  std::vector<std::string> redact_metadata_keys = {
      "secret", "password", "passwd", "token", "credential", "apikey", "api_key", "private_key"};
};

enum class BreakpointKind : std::uint8_t {
  // Node `node` is about to start an activation (its input bundle formed, or a source
  // activation); the bundle stays queued at the node while it is held.
  BeforeActivation = 0,
  // An activation of node `node` finished; its inputs and (up to kMaxCapturedOutputs)
  // outputs are kept for inspection.
  AfterActivation = 1,
  // A data packet was pushed into edge `edge`; its consumer is held before it takes any
  // further input.
  Edge = 2,
  // A data packet with header packet_id `packet_id` was pushed into an edge (any edge, or
  // `edge` / the edges into `node` when given); the edge's consumer is held.
  PacketId = 3,
  // A Run Plan phase is about to start (`phase`, or every phase); Run sessions only.
  Phase = 4,
};

inline constexpr std::size_t kBreakpointKindCount = 5;

// "BeforeActivation", "AfterActivation", "Edge", "PacketId", "Phase".
std::string_view breakpoint_kind_name(BreakpointKind kind) noexcept;
// InvalidArgument for another name.
Result<BreakpointKind> parse_breakpoint_kind(std::string_view name);

struct BreakpointSpec {
  BreakpointKind kind = BreakpointKind::BeforeActivation;
  // Node ID (BeforeActivation, AfterActivation; optional filter for PacketId).
  std::string node;
  // Edge ID as in EdgeMetrics::id (Edge; optional filter for PacketId).
  std::string edge;
  // PacketId.
  std::uint64_t packet_id = 0;
  // Phase: the phase (none = every phase).
  std::optional<PhaseKind> phase;
  // Optional predicate (check_debug_condition()). Edge and PacketId breakpoints test the
  // pushed packet; node breakpoints hit when some input packet of the activation satisfies
  // it (a source activation has none, so a conditional breakpoint never hits it). Phase
  // breakpoints take none.
  std::string condition;
};

struct BreakpointInfo {
  std::uint64_t id = 0;
  BreakpointSpec spec;
  // Times it matched (including matches on a node that was already held).
  std::uint64_t hits = 0;
};

// Bound on a condition's length.
inline constexpr std::size_t kMaxConditionLength = 1024;

// Checks a breakpoint condition without installing it. The language is a boolean expression
// without loops, calls or assignments, evaluated against one packet:
//   expr  := term { ("||" | "or") term }      term := factor { ("&&" | "and") factor }
//   factor := ("!" | "not") factor | "(" expr ")" | field op literal
//   op    := "==" | "!=" | "<" | "<=" | ">" | ">="
//   field := packet_id | run_id | graph_revision | phase_id | config_epoch |
//            membership_epoch | stream_key | sequence | frame (= sequence) | event_time_ns |
//            ingest_time_ns | schema_id | schema_version | flags | payload_count |
//            payload_bytes | meta.<key>
//   literal := integer | number | "string" | true | false
// Header fields compare as integers. meta.<key> compares the metadata value of that key with
// a literal of its type (integer or number with int/double values, string, true/false with
// == and !=); a missing key or another type makes the comparison false. InvalidArgument
// naming the problem and its offset.
Status check_debug_condition(std::string_view condition);

enum class StepKind : std::uint8_t {
  // Run the held node until it pushes its next data packet into an edge; it is held again
  // there (StopPoint::PacketEmitted; the activation that emitted it still completes).
  Packet = 0,
  // Let the held node start its pending activation (if held before one) and hold it before
  // the next one (StopPoint::BeforeActivation): one MatchBundle further.
  Bundle = 1,
  // Run exactly one activation of the held node and hold it once that activation finished
  // (StopPoint::AfterActivation).
  Activation = 2,
  // Resume every stop of the Run and hold its driver before the next phase starts (Run
  // sessions only).
  Phase = 3,
};

inline constexpr std::size_t kStepKindCount = 4;

// "Packet", "Bundle", "Activation", "Phase".
std::string_view step_kind_name(StepKind kind) noexcept;
Result<StepKind> parse_step_kind(std::string_view name);

// Where a stop holds execution.
enum class StopPoint : std::uint8_t {
  BeforeActivation = 0,
  AfterActivation = 1,
  // A data packet was pushed into `edge` (Edge and PacketId breakpoints); `node` is the
  // edge's consumer.
  EdgePush = 2,
  // The stepped node pushed a data packet into `edge` (StepKind::Packet); `node` is the
  // emitting node.
  PacketEmitted = 3,
  // A Run Plan phase is about to start.
  PhaseStart = 4,
};

std::string_view stop_point_name(StopPoint point) noexcept;

// A held point of execution.
struct DebugStop {
  std::uint64_t id = 0;
  StopPoint point = StopPoint::BeforeActivation;
  // The breakpoint that hit (0 = reached by a step).
  std::uint64_t breakpoint = 0;
  std::optional<StepKind> step;
  std::string graph;
  // Graph run (0 for a PhaseStart stop) and Run Plan Run (0 outside of a Run).
  std::uint64_t run_id = 0;
  std::uint64_t plan_run_id = 0;
  std::optional<PhaseKind> phase;
  // Held node (empty for PhaseStart) and edge (EdgePush, PacketEmitted).
  std::string node;
  std::string edge;
  // The packet concerned: the pushed one, or the first input of the activation.
  std::optional<PacketHeader> packet;
  // Monotonic clock when it stopped, nanoseconds.
  std::int64_t time_ns = 0;
};

// ---- Inspection (FR-DEBUG-004) ----

// Bounds of what inspection returns. Payload bytes are read from host-accessible buffers
// only and never copied beyond `max_bytes` per payload.
struct PreviewOptions {
  // Packets listed per collection (bundle, outputs, each Input Group port, each input edge),
  // 0..kMaxInspectPackets.
  std::size_t max_packets = 16;
  // Payload bytes shown per payload, 0..kMaxPreviewBytes.
  std::size_t max_bytes = 64;
  // false: the first `max_bytes` bytes; true: `max_bytes` bytes sampled at an even stride
  // over the whole payload.
  bool sample = false;
};

inline constexpr std::size_t kMaxInspectPackets = 256;
inline constexpr std::size_t kMaxPreviewBytes = 4096;
// Outputs kept per AfterActivation / Activation-step stop.
inline constexpr std::size_t kMaxCapturedOutputs = 16;

struct PayloadPreview {
  std::size_t index = 0;
  std::size_t length = 0;
  MemoryDomain domain = MemoryDomain::HostHeap;
  // NUMA node of the payload memory, -1 when unknown (BufferHandle::numa_node()).
  std::int32_t numa_node = -1;
  std::uint32_t plane = 0;
  // Element size and shape of the view's layout (rank 0 = plain bytes).
  std::size_t element_size = 0;
  std::vector<std::size_t> shape;
  // Bytes were read (a host-accessible domain).
  bool readable = false;
  // The shown bytes (raw; at most PreviewOptions::max_bytes) and the distance between them
  // in the payload (1 = contiguous from the start).
  std::string bytes;
  std::size_t stride = 1;
};

struct PacketView {
  PacketHeader header;
  ControlKind control = ControlKind::None;
  // Insertion order; values of keys matching DebugPolicy::redact_metadata_keys are the
  // string "[REDACTED]".
  std::vector<std::pair<std::string, MetadataValue>> metadata;
  std::size_t payload_bytes = 0;
  std::vector<PayloadPreview> payloads;
};

// A packet buffered in an Input Group (a matcher candidate).
struct MatcherCandidate {
  std::string group;
  std::string port;
  // Delivered in a bundle already (reused values, side inputs).
  bool used = false;
  PacketView packet;
};

// One input edge of the inspected node.
struct EdgeInspection {
  std::string edge;
  // Data packets queued and their payload bytes; packets held by backpressure (staged).
  std::size_t depth = 0;
  std::size_t bytes = 0;
  std::size_t staged = 0;
  // The first queued packets (control packets included).
  std::vector<PacketView> head;
};

struct Inspection {
  // The stop inspected (none for DebugSession::inspect_node()).
  std::optional<DebugStop> stop;
  std::string node;
  // The pushed packet (EdgePush, PacketEmitted).
  std::optional<PacketView> packet;
  // The activation's input bundle per input port: the pending bundle (BeforeActivation, or
  // any held node with one) or the finished activation's inputs (AfterActivation).
  std::vector<std::vector<PacketView>> bundle;
  // Group, reason and key of that bundle ("" when none).
  std::string bundle_group;
  std::string bundle_reason;
  std::uint64_t bundle_key = 0;
  // AfterActivation: the activation's first outputs.
  std::vector<PacketView> outputs;
  // Matcher candidates: the packets buffered in the node's Input Groups.
  std::vector<MatcherCandidate> candidates;
  std::vector<EdgeInspection> inputs;
  // Packets left out by PreviewOptions::max_packets.
  std::size_t truncated = 0;
};

// A packet view under `options` (metadata keys redacted per `policy`).
PacketView inspect_packet(const Packet& packet, const PreviewOptions& options,
                          const DebugPolicy& policy);

namespace detail {
class DebugCore;
}  // namespace detail

// A debug session (see the header comment). Thread-safe. Destroying it removes its
// breakpoints and resumes every stop. It may outlive its instance or Run (calls then fail
// with FailedPrecondition or find nothing).
class DebugSession {
 public:
  DebugSession(const DebugSession&) = delete;
  DebugSession& operator=(const DebugSession&) = delete;
  DebugSession(DebugSession&&) = delete;
  DebugSession& operator=(DebugSession&&) = delete;
  ~DebugSession();

  // Breakpoints and steps are allowed (not in safe mode).
  bool intrusive_allowed() const noexcept;
  const DebugPolicy& policy() const noexcept;

  // Installs a breakpoint; returns its id. FailedPrecondition in safe mode or once closed,
  // InvalidArgument for a bad condition or a kind that does not apply (Phase on a graph
  // instance), NotFound for a node or edge the graph(s) do not have.
  Result<std::uint64_t> add_breakpoint(const BreakpointSpec& spec);
  // NotFound for an unknown id. Stops it caused stay until resumed.
  Status remove_breakpoint(std::uint64_t id);
  std::vector<BreakpointInfo> breakpoints() const;

  // The open stops, oldest first.
  std::vector<DebugStop> stops() const;
  // The oldest open stop, waiting up to `timeout_ns` (0 = do not wait, kWaitForever = -1):
  // DeadlineExceeded when none appeared.
  Result<DebugStop> wait_stop(std::int64_t timeout_ns);
  // Resumes stop `stop` (0 = every stop). NotFound for an unknown stop; FailedPrecondition
  // in safe mode.
  Status resume(std::uint64_t stop = 0);
  // Steps from stop `stop` (0 = the oldest). FailedPrecondition in safe mode, without a
  // stop, or for StepKind::Phase on a graph instance; NotFound for an unknown stop.
  Status step(StepKind kind, std::uint64_t stop = 0);

  // Inspects an open stop (0 = the oldest): FailedPrecondition without one, NotFound for
  // an unknown stop.
  Result<Inspection> inspect(std::uint64_t stop, const PreviewOptions& options = {});
  // Read-only view of node `node` as it is now (Input Group buffers, input edges, a pending
  // bundle) without pausing anything; allowed in safe mode when
  // DebugPolicy::inspect_in_safe_mode. NotFound for an unknown node, FailedPrecondition when
  // no instance is attached (a Run between phases).
  Result<Inspection> inspect_node(std::string_view node, const PreviewOptions& options = {});

  // ---- Packet intervention (FR-DEBUG-005; docs/debugging.md "Packet intervention") ----
  //
  // Each call acts on open stop `stop` (0 = the oldest) while it holds its node, and is
  // refused like a breakpoint in safe mode (FailedPrecondition). The stop already marked
  // the run debug-tainted; every intervention also publishes a Debug event (DebugAction::
  // Injected, Replaced, Dropped, Duplicated) that an active recording writes as an
  // Intervention entry. Packets an intervention puts into an edge reach the engine's packet
  // tap like pushed ones; they never hit breakpoints. Common errors: NotFound for an unknown
  // stop, FailedPrecondition without a stop, for a Phase stop, or once the session closed.

  // Appends data packet `packet` to input edge `edge` (EdgeMetrics::id) of the held node, as
  // its producer would have pushed it (ahead of an End-of-Stream already queued; a zero
  // config_epoch takes the producer's current epoch). No queue-full policy applies:
  // ResourceExhausted when the edge has no room, or packets wait behind it in the spill
  // store or staged by backpressure. NotFound for an edge the instance does not have;
  // InvalidArgument for an edge into another node, a control packet, a schema ID / version
  // the consuming port does not take (the rule of an edge into it, GraphRevision::schemas()),
  // or a payload outside the port's memory
  // domain; FailedPrecondition once the node took the edge's End-of-Stream.
  Status inject(std::uint64_t stop, std::string_view edge, Packet packet);
  // The packet an Edge or PacketId breakpoint holds in its edge (StopPoint::EdgePush; other
  // stop points are FailedPrecondition, as is a packet that left the edge's queue, was
  // dropped already, or waits staged or spilled):
  //   replace()   keeps its header and takes the metadata and payloads of `packet` (payload
  //               checks as for inject(); ResourceExhausted beyond the edge's max_bytes);
  //   drop()      removes it from the edge (EdgeMetrics::dropped counts it);
  //   duplicate() queues a copy (same header, shared payloads) right behind it
  //               (ResourceExhausted when the edge has no room).
  Status replace(std::uint64_t stop, Packet packet);
  Status drop(std::uint64_t stop);
  Status duplicate(std::uint64_t stop);

  // Some graph run (or the Run) was tainted since the session opened.
  bool tainted() const;

  // Closes the session now, as destroying it does: its breakpoints are removed, its stops
  // resumed, waiting wait_stop() calls return; later calls fail with FailedPrecondition.
  void close();

 private:
  friend class GraphInstance;
  friend class Run;
  explicit DebugSession(std::shared_ptr<detail::DebugCore> core) noexcept;

  std::shared_ptr<detail::DebugCore> core_;
};

// ---- Debug events (EventKind::Debug) ----

enum class DebugAction : std::uint8_t {
  SessionOpened = 0,
  SessionClosed = 1,
  BreakpointAdded = 2,
  BreakpointRemoved = 3,
  // A stop opened (a breakpoint hit or a step completed).
  Stopped = 4,
  // A stop was resumed or stepped from, or released by a stop/cancel/end of the run.
  Resumed = 5,
  // The graph run (run_id) or the Run (plan_run_id) became debug-tainted.
  Tainted = 6,
  // A packet intervention at `stop` (DebugSession::inject, replace, drop, duplicate) on
  // `edge`; the event's packet is the one injected or held.
  Injected = 7,
  Replaced = 8,
  Dropped = 9,
  Duplicated = 10,
};

std::string_view debug_action_name(DebugAction action) noexcept;

struct DebugEvent {
  DebugAction action = DebugAction::Stopped;
  // Stopped, Resumed: the stop; Stopped: its point, breakpoint and step.
  std::uint64_t stop = 0;
  std::uint64_t breakpoint = 0;
  StopPoint point = StopPoint::BeforeActivation;
  std::optional<StepKind> step;
  std::string edge;
};

}  // namespace fe
