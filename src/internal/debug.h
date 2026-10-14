// Debug sessions (flowengine/debug.h): the breakpoint conditions and the state a session
// shares with the graph instances it is attached to.
//
// Ownership and locking. A DebugCore belongs to its DebugSession; attached instances keep a
// shared_ptr to it (InstanceCore::debug_, under the instance lock) and it keeps weak_ptrs to
// them. The per-node hold state lives in NodeRuntime under the instance lock; the core keeps
// the breakpoints and a record of every open stop under its own mutex. Lock order: instance
// lock -> core mutex -> event bus. The core never calls into an instance while holding its
// mutex: session calls look the stop up, release the mutex, then call the instance.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/debug.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::detail {

class EventBus;
class InstanceCore;

// A parsed breakpoint condition (flowengine/debug.h check_debug_condition()).
class DebugCondition {
 public:
  // InvalidArgument naming the problem and its offset; an empty text is an empty condition.
  static Result<DebugCondition> parse(std::string_view text);

  bool empty() const noexcept { return nodes_.empty(); }
  // Whether `packet` satisfies the condition (an empty condition always does).
  bool matches(const Packet& packet) const;

  enum class Op : std::uint8_t { Eq, Ne, Lt, Le, Gt, Ge };
  enum class Field : std::uint8_t {
    PacketId,
    RunId,
    GraphRevision,
    PhaseId,
    ConfigEpoch,
    MembershipEpoch,
    StreamKey,
    Sequence,
    EventTime,
    IngestTime,
    SchemaId,
    SchemaVersion,
    Flags,
    PayloadCount,
    PayloadBytes,
    Metadata,
  };
  enum class LiteralKind : std::uint8_t { Integer, Number, String, Bool };
  struct Literal {
    LiteralKind kind = LiteralKind::Integer;
    // Integer literals: the value and whether it was written negative.
    std::uint64_t magnitude = 0;
    bool negative = false;
    double number = 0.0;
    std::string text;
    bool boolean = false;
  };
  enum class NodeKind : std::uint8_t { Compare, And, Or, Not };
  struct Node {
    NodeKind kind = NodeKind::Compare;
    // And / Or / Not operands (indices into nodes_; Not uses `left`).
    std::size_t left = 0;
    std::size_t right = 0;
    // Compare.
    Field field = Field::PacketId;
    std::string key;
    Op op = Op::Eq;
    Literal literal;
  };

 private:
  friend class ConditionParser;
  bool eval(std::size_t node, const Packet& packet) const;

  std::vector<Node> nodes_;
  std::size_t root_ = 0;
};

// Packets kept with a stop for inspection.
struct StopCapture {
  // EdgePush / PacketEmitted: the pushed packet.
  PacketRef packet;
  // AfterActivation: the finished activation's inputs per port, and its first outputs.
  std::vector<std::vector<PacketRef>> inputs;
  std::vector<PacketRef> outputs;
  std::string group;
  std::string reason;
  std::uint64_t key = 0;
};

// A packet intervention (DebugSession::inject, replace, drop, duplicate).
enum class Intervention : std::uint8_t { Inject, Replace, Drop, Duplicate };

// "inject", "replace", "drop", "duplicate".
std::string_view intervention_name(Intervention kind) noexcept;

// Per-activation debug state (ActivationState::debug), created only while a session is
// attached and the activation needs it.
struct ActivationDebug {
  // Hold the node once the activation finished (StepKind::Activation).
  bool stop_after = false;
  // Its first outputs (AfterActivation breakpoints, Activation steps).
  std::vector<PacketRef> outputs;
};

// The node part of an inspection, taken under the instance lock.
struct NodeSnapshot {
  std::string node;
  std::vector<std::vector<PacketRef>> bundle;
  std::string bundle_group;
  std::string bundle_reason;
  std::uint64_t bundle_key = 0;
  struct Candidate {
    std::string group;
    std::string port;
    bool used = false;
    PacketRef packet;
  };
  std::vector<Candidate> candidates;
  struct Input {
    std::string edge;
    std::size_t depth = 0;
    std::size_t bytes = 0;
    std::size_t staged = 0;
    std::vector<PacketRef> head;
  };
  std::vector<Input> inputs;
  std::size_t truncated = 0;
};

class DebugCore : public std::enable_shared_from_this<DebugCore> {
 public:
  // `nodes` / `edges`: the IDs breakpoints may name (every graph of a Run's plan for a Run
  // session). `run_session`: Phase breakpoints and steps apply.
  DebugCore(DebugPolicy policy, std::shared_ptr<EventBus> events, bool run_session,
            std::uint64_t plan_run_id, std::string graph, std::set<std::string> nodes,
            std::set<std::string> edges);

  const DebugPolicy& policy() const noexcept { return policy_; }
  bool intrusive_allowed() const noexcept { return !policy_.safe_mode; }
  bool run_session() const noexcept { return run_session_; }
  bool closed() const;

  // ---- Session side (no instance lock held) ----
  Result<std::uint64_t> add_breakpoint(const BreakpointSpec& spec);
  Status remove_breakpoint(std::uint64_t id);
  std::vector<BreakpointInfo> breakpoints() const;
  std::vector<DebugStop> stops() const;
  Result<DebugStop> wait_stop(std::int64_t timeout_ns);
  Status resume(std::uint64_t stop, std::optional<StepKind> step);
  Result<Inspection> inspect(std::uint64_t stop, const PreviewOptions& options);
  Result<Inspection> inspect_node(std::string_view node, const PreviewOptions& options);
  // Intervention `kind` at stop `stop` (0 = the oldest): `edge` for Inject, `packet` for
  // Inject and Replace (moved from).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, stop, then its arguments.
  Status intervene(Intervention kind, std::uint64_t stop, std::string_view edge, Packet* packet);
  bool tainted() const;
  // Removes the breakpoints and resumes every stop; detaches from the instances.
  void close();
  // Called by an instance that attaches the session.
  void add_instance(const std::shared_ptr<InstanceCore>& instance);

  // ---- Instance side (the instance lock held) ----
  // Breakpoints of `kind` on `node` that `inputs` satisfies (any packet; none for a source):
  // counts their hits and returns the first id, or 0.
  std::uint64_t match_node(BreakpointKind kind, std::string_view node,
                           const std::vector<std::vector<PacketRef>>* inputs);
  // Edge / PacketId breakpoints matching a data packet pushed into `edge` (consumer
  // `consumer`); counts the hits and returns the first id, or 0.
  std::uint64_t match_push(std::string_view edge, std::string_view consumer, const Packet& packet);
  // Some AfterActivation breakpoint names `node`.
  bool wants_after(std::string_view node) const;
  // Records a stop (assigning its id), marks the session tainted and wakes wait_stop(); the
  // caller publishes it.
  std::uint64_t open_stop(DebugStop stop, std::weak_ptr<InstanceCore> instance, std::size_t node,
                          StopCapture capture);
  // Forgets a stop (resumed or released by its instance).
  void close_stop(std::uint64_t id);
  void note_tainted();

  // ---- Run side (RunCore's driver thread, no lock held) ----
  // Holds the driver before phase `phase` starts when a Phase breakpoint or a Phase step
  // asks for it, until the stop is resumed, the session closes or interrupt() is called.
  // `event` carries the Run's context for the published events.
  // `stopping` (called without the session's mutex) tells whether stop_phase() was
  // requested.
  void phase_gate(PhaseKind phase, const Event& context, const std::function<bool()>& stopping);
  // The Run was canceled: phase stops end and no phase stop opens any more.
  void interrupt();
  // stop_phase() of the Run: releases a phase stop.
  void release_phase_stops();

  // Publishes a Debug event with the session's graph and Run.
  void publish(Event event) const;
  void publish_opened() const;

 private:
  struct Breakpoint {
    BreakpointInfo info;
    DebugCondition condition;
  };
  struct StopEntry {
    DebugStop stop;
    std::weak_ptr<InstanceCore> instance;
    std::size_t node = 0;
    StopCapture capture;
  };

  // InvalidArgument / NotFound for a breakpoint that does not fit the kind or the graph(s).
  Status check_spec(const BreakpointSpec& spec) const;
  // NotFound for a node (`node`) or edge name the graph(s) do not have; empty passes.
  Status check_name(bool node, const std::string& name) const;
  bool find_stop_locked(std::uint64_t id, StopEntry& out) const;
  // The stops resume(stop, step) acts on (phase stops among them are ended already).
  Result<std::vector<StopEntry>> take_targets(std::uint64_t stop, std::optional<StepKind> step,
                                              const std::string& what);
  Result<Inspection> build(const StopEntry* entry, const NodeSnapshot& snapshot,
                           const PreviewOptions& options) const;
  std::vector<std::shared_ptr<InstanceCore>> live_instances_locked();
  void publish_resumed(const StopEntry& entry) const;

  const DebugPolicy policy_;
  const std::shared_ptr<EventBus> events_;
  const bool run_session_;
  const std::uint64_t plan_run_id_;
  const std::string graph_;
  const std::set<std::string> nodes_;
  const std::set<std::string> edges_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::map<std::uint64_t, Breakpoint> breakpoints_;
  std::map<std::uint64_t, StopEntry> stops_;
  std::vector<std::weak_ptr<InstanceCore>> instances_;
  std::uint64_t next_breakpoint_ = 1;
  std::uint64_t next_stop_ = 1;
  bool closed_ = false;
  bool interrupted_ = false;
  // StepKind::Phase pending: the next phase gate stops.
  bool phase_step_ = false;
  bool tainted_ = false;
};

// InvalidArgument for preview options beyond their bounds.
Status check_preview_options(const PreviewOptions& options);

// The node and edge IDs of `graph` as its instances name them (graph inputs and outputs are
// nodes "input:<name>" / "output:<name>" with edges "input:<name>-><node>.<port>" and
// "<node>.<port>->output:<name>").
void debug_graph_ids(const GraphRevision& graph, std::set<std::string>& nodes,
                     std::set<std::string>& edges);

}  // namespace fe::detail
