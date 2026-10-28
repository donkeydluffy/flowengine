// Run Plans and Runs (PRD §7, FR-RUN-001..005, FR-PREP-001..004/006, FR-MAIN-002,
// FR-FINAL-001..003/006/007, FR-CLEAN-001..003, FR-BIND-001/002).
//
// A RunPlan is a versioned, immutable set of up to four phases, executed in this order:
//   Prepare   preparation graph; its outputs are validated and committed as an immutable
//             PreparedRunContext before anything else runs.
//   Main      the main processing graph.
//   Finalize  a separate graph run after Main, consuming Main's artifacts / outputs.
//   Cleanup   compensation graph; runs when a phase failed or the Run was canceled (or
//             always, CleanupTrigger::Always). Its failure is recorded separately and never
//             replaces the root cause (FR-CLEAN-002).
// Every phase is optional (FR-RUN-002): Main-only, Prepare->Main, Main->Finalize,
// Prepare->Finalize, ... Each phase references a GraphRevision and runs it in one of the
// three run modes with the same scheduling semantics as a directly run graph
// (FR-SCHED-002); phases may place their nodes on different execution domains. A domain may
// be active in some phases only (ExecutionDomainOptions::active_phases, FR-EXEC-004): it is
// active while some Run of the engine executes one of them, from entering the phase (before
// its graph is instantiated) until the Run enters another phase or ends; a phase graph with a
// node on a domain inactive in that phase fails to instantiate (FailedPrecondition).
//
// Control flow (FR-RUN-003) is finite: the sequence above, conditional skips
// (PhaseOptions::skip_if, declarative conditions on an earlier phase's state or values),
// the failure branch (once a phase failed or the Run was canceled, the remaining phases
// other than Cleanup are Skipped and Cleanup runs), retries (max_retries; never for a
// non-repeatable phase), a per-attempt timeout and cancel. There are no loops or scripts.
//
// Phase state machine (FR-RUN-004), per phase of a Run:
//   Created -> Preparing -> Ready -> Running -> Draining -> Succeeded
//   Preparing: bindings are resolved and the graph is instantiated (Configure..Warmup;
//              not interruptible: cancel and timeout take effect once it returned, use
//              NodeOptions::lifecycle timeouts to bound it). A retry re-enters Preparing
//              with a fresh graph instance.
//   Ready:     instantiated, about to run.
//   Running:   the graph run executes (timeout_ns bounds it).
//   Draining:  Run::stop_phase() asked the graph run to end gracefully, or the graph run
//              ended and the phase validates and commits its outputs.
//   Terminal:  Succeeded, Failed (after the last attempt), Canceled (Run::cancel(),
//              non-graceful end of stop_phase(), engine shutdown), Skipped (never entered).
//
// Phase Binding (FR-BIND-001/002): phases do not share edges; a later phase receives an
// earlier phase's results only through explicit bindings, checked when the plan is built:
//   Value     a Run Context value the producer declares (PhaseOptions::values);
//   Artifact  an artifact handle the producer declares (PhaseOptions::artifacts);
//   Packets   the packets the producer collected on a graph output, fed (in order, then
//             End-of-Stream) to a graph input of the consumer (initial packets).
//
// Prepare (FR-PREP-003/004/006): after Prepare's graph run completes, the phase validates
// that every required output is present, moves its file artifacts to their final paths,
// builds the PreparedRunContext and instantiates the next phase (Main, else Finalize) with
// it to prove that phase deployable; only then is everything committed (artifacts
// registered in the catalog, the PreparedRunContext published). Any failure or cancel
// rolls the attempt back: uncommitted artifacts are dropped, temporary and staged files
// deleted and registered rollback actions run (reverse order). Prepare is an ordinary
// graph: its nodes get the normal lifecycle and no nested Prepare is started.
//
// Device lists (FR-PREP-005): a Main phase whose graph has a device template (a subgraph
// instance with "items", flowengine/text/documents.h) may name it in
// PhaseOptions::device_template. When Prepare committed a non-empty device inventory
// (PhaseContext::add_device), Main runs the published graph with that template expanded once
// per listed device instead of its own items: each device is an item key, with the
// parameters given with it; nothing else of the graph changes, so Prepare never adds node
// types, edges or other executable content. The list is expanded and validated as loading the
// graph would (item keys, duplicates, undeclared or mistyped parameters, edges naming an item
// that is no longer listed) during Prepare's commit check: an invalid list fails the Prepare
// attempt, which is rolled back. Without devices (or without Prepare) Main runs its graph's own
// items. The expanded graph is a fresh instance (Membership Epoch 1, as every phase instance);
// deployment and run config entries apply to the nodes it has (a node of a device the list
// leaves out is not configured; one of a device only Prepare lists cannot be named, as start_run
// checks entries against the published graphs).
//
// Finalize freeze (FR-FINAL-001/002/003, PhaseOptions::freeze on Main): once Main's graph
// run drained (sources ended or stop_phase(), every node flushed) and before its nodes
// are stopped, the engine establishes the Finalize Barrier and freezes the participants
// (the stateful nodes: Checkpointable, Persistent, Keyed, FinalizeCache) at one
// FreezePoint (barrier, graph revision, Config Epoch, Source Range):
//   1. PrepareFreeze  Node::prepare_freeze() on every participant, in graph order.
//   2. Freeze/Commit  once all are Ready: Node::snapshot() on every participant writes the
//                     State Snapshot (a checkpoint of the participants in the instance's
//                     state store, restorable with InstanceOptions::restore_from), then
//                     Node::export_artifact() publishes the participants' typed artifacts.
// Any failure, a cancel or the phase timeout aborts the freeze: Node::abort_freeze() runs
// on the participants that were Ready, the State Snapshot is removed, and the Main attempt
// fails (outcome MainFailed, or Canceled) so its artifacts are discarded: nothing is
// exported. The exported artifacts commit with Main and reach Finalize only through
// explicit Artifact bindings; nodes never access each other's objects. Commits publish
// atomically for every phase (FR-FINAL-007): outputs are candidates in a temporary area,
// validated, then registered in the catalog in one step, so readers of the catalog or the
// Run's results never see a partial result.
//
// Asynchronous Finalize (FR-RUN-007). Phases run on the Run's driver thread: start_run()
// returns at once and Finalize runs in the background. A Main attempt ends in this order,
// before Main is recorded Succeeded and before Finalize is entered:
//   1. the graph run drains; with PhaseOptions::freeze the participants freeze (State
//      Snapshot written, exports staged) while every node is still started;
//   2. the attempt commits (the exports are registered in the catalog);
//   3. every node of Main's graph is stopped (Node::stop()), its Thread Service threads are
//      stopped and joined, and the nodes are destroyed: the devices, real-time resources and
//      pools a node owns are released by its stop() and destructor;
//   4. Main is recorded Succeeded (wait_for_phase_state(Main, Succeeded) returns from here);
//   5. Finalize is entered: domains active only in Main are parked and their CPUs released
//      (ExecutionDomainOptions::active_phases, FR-EXEC-004), then Finalize's graph is
//      instantiated.
// A failed or canceled attempt runs step 3 too, before it is rolled back. So no node of Main
// exists while Finalize runs, and another Run's Main may acquire the same devices meanwhile.
// Finalize reaches Main's results only through its bindings: committed artifacts (a freeze's
// exports carry the FreezePoint; its snapshot_location names the State Snapshot in the
// instance's state store, readable with read_checkpoint() and restorable while the store
// keeps it), values and collected packets, valid while the Run holds them (until it ends)
// and, for artifacts, in the catalog per their ArtifactPolicy. Not covered: resources a node
// hands to something that outlives it (a thread or process it creates itself).
//
// Rerunning a phase (FR-RUN-008, Engine::rerun_phase): a finished Run's Finalize or Cleanup can
// run again without executing Main. The rerun is a new Run (own ID, own artifacts, audit trail
// and result; PlanRunResult::rerun_of names the source) of the same plan. It executes the one
// phase; the phases before it are reused from the source (state and results as the source
// ended them, one PhaseReused record each, so bindings, conditions and PhaseContext::
// input_snapshot() see what the source's phases produced) and the phases after it are Skipped:
// a Finalize rerun does not start Cleanup, and a failure of the rerun never runs a phase
// again. It is refused with the source untouched (see Engine::rerun_phase) unless its inputs
// are still valid: the source finished, Main succeeded (Finalize), the graphs of the reused
// phases are the plan's, every artifact a binding into the phase consumes is still in the
// catalog (Ok, and then referenced by the rerun like a cross-Run binding until it ends) and
// the State Snapshot of Main's freeze was not released (Engine::release_snapshot; every Run
// that binds it holds it, so a release during a Run takes effect when the Run ends).
//
// Isolation (FR-MAIN-002): every Run instantiates its own graph instances, so node state,
// collected outputs, context values, artifacts (file paths embed the Run ID) and
// statistics are never shared between Runs, even of the same plan.
#pragma once

#include <array>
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
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/status.h"

namespace fe {

// FR-RUN-004.
enum class PhaseState : std::uint8_t {
  Created = 0,
  Preparing = 1,
  Ready = 2,
  Running = 3,
  Draining = 4,
  Succeeded = 5,
  Failed = 6,
  Canceled = 7,
  Skipped = 8,
};

std::string_view phase_state_name(PhaseState state) noexcept;
// Succeeded, Failed, Canceled or Skipped.
bool is_terminal(PhaseState state) noexcept;

// A Run Context value a phase produces.
struct ValueDecl {
  // Letters, digits, '_', '-' and '.'.
  std::string key;
  ValueType type = ValueType::String;
  // A required value must be set before the phase commits.
  bool required = true;
};

// An artifact a phase produces.
struct ArtifactDecl {
  // Letters, digits, '_' and '-'.
  std::string name;
  // Non-empty type name, e.g. "acme.calibration".
  std::string type;
  // >= 1.
  std::uint32_t schema_version = 1;
  StorageDomain storage = StorageDomain::Memory;
  // A required artifact must be published before the phase commits.
  bool required = true;
};

enum class ConditionKind : std::uint8_t {
  // The earlier phase ended in `state` (a terminal state).
  PhaseStateIs = 0,
  // The earlier phase committed value `key` equal to `value` (same type).
  ValueEquals = 1,
  // The earlier phase did not commit value `key` (also when it did not succeed).
  ValueMissing = 2,
};

// Declarative skip condition (FR-RUN-003) on an earlier phase of the plan.
struct PhaseCondition {
  ConditionKind kind = ConditionKind::PhaseStateIs;
  PhaseKind phase = PhaseKind::Prepare;
  PhaseState state = PhaseState::Succeeded;
  // ValueEquals / ValueMissing: a key `phase` declares.
  std::string key;
  MetadataValue value;

  static PhaseCondition phase_state_is(PhaseKind phase, PhaseState state);
  static PhaseCondition value_equals(PhaseKind phase, std::string key, MetadataValue value);
  static PhaseCondition value_missing(PhaseKind phase, std::string key);
};

// When the Cleanup phase runs.
enum class CleanupTrigger : std::uint8_t {
  // After a phase failed or the Run was canceled (FR-CLEAN-001).
  OnFailure = 0,
  // At the end of every Run.
  Always = 1,
};

struct PhaseOptions {
  RunMode mode = RunMode::SingleShot;
  // Bound on packets collected per graph output (>= 1).
  std::size_t max_output_packets = 4096;
  // Per attempt: time allowed for the graph run, in nanoseconds (0 = no limit). When it
  // expires the graph run is stopped (SingleShot: cancelled; other modes: Abort stop) and
  // the attempt fails with DeadlineExceeded.
  std::int64_t timeout_ns = 0;
  // Attempts after the first one that failed (not after a cancel). Ignored (no retry) when
  // the phase is not repeatable.
  std::uint32_t max_retries = 0;
  // Pause between attempts, in nanoseconds.
  std::int64_t retry_delay_ns = 0;
  // Idempotent phase (FR-CLEAN-003). A phase is repeatable only if this is true and every
  // node type of its graph is repeatable (NodeDescriptor::repeatable).
  bool repeatable = true;
  // Outputs the phase produces.
  std::vector<ValueDecl> values;
  std::vector<ArtifactDecl> artifacts;
  // Retention, cross-Run use, remote access, failure cleanup and encryption of declared
  // artifacts, by artifact name (FR-BIND-003; flowengine/artifact.h); an artifact without
  // an entry gets the default ArtifactPolicy (kept until removed).
  std::map<std::string, ArtifactPolicy, std::less<>> artifact_policies;
  // The phase is Skipped when any condition holds when it would be entered.
  std::vector<PhaseCondition> skip_if;
  // Cleanup phase only.
  CleanupTrigger cleanup_trigger = CleanupTrigger::OnFailure;
  // Main phase only: freeze the stateful nodes for Finalize once the graph run drained
  // (see "Finalize freeze" above). A graph run that did not complete is not frozen.
  bool freeze = false;
  // Main phase only: the device template (instance ID) of the graph that Prepare's device
  // list expands (see "Device lists" above); empty = the graph runs as published.
  std::string device_template;
};

enum class BindingKind : std::uint8_t {
  Value = 0,
  Artifact = 1,
  Packets = 2,
};

// Which artifact of an earlier Run a cross-Run binding binds (PhaseBinding::cross_run).
enum class ArtifactSelector : std::uint8_t {
  // The most recently committed one (highest catalog id).
  Latest = 0,
};

// Explicit cross-phase binding (FR-BIND-001). The producer phase must run before the
// consumer phase. The expected contract (value type; artifact type, schema version and
// storage) must equal the producer's declaration (FR-BIND-002).
struct PhaseBinding {
  BindingKind kind = BindingKind::Value;
  PhaseKind from = PhaseKind::Prepare;
  // Value key / artifact name declared by `from`, or a graph output of `from`'s graph.
  std::string source;
  PhaseKind to = PhaseKind::Main;
  // Name of the bound value / artifact in the consumer (PhaseContext::input_value /
  // input_artifact), or a graph input of `to`'s graph.
  std::string target;
  // Value.
  ValueType value_type = ValueType::String;
  // Artifact.
  std::string artifact_type;
  std::uint32_t schema_version = 1;
  StorageDomain storage = StorageDomain::Memory;
  // A required binding fails the consumer phase when the producer did not succeed (or,
  // for a value or artifact, the producer's declaration is required). Bindings into
  // Cleanup must be optional: Cleanup runs after failures.
  bool required = true;
  // Artifact only (FR-BIND-003): bind an artifact an earlier Run committed instead of one
  // of this Run. When the consumer phase is entered, the engine's catalog is searched for
  // artifacts named `source` that phase `from` of another Run committed, with the expected
  // type, schema version and storage, ArtifactState::Ok and
  // ArtifactPolicy::shareable_across_runs (with FailureCleanup::Delete: of a Run that
  // succeeded); `selector` picks one, and the Run holds a
  // reference on it until it ends. None found: a required binding fails the consumer phase
  // with FailedPrecondition. The plan need not have phase `from`.
  bool cross_run = false;
  ArtifactSelector selector = ArtifactSelector::Latest;
  // Cross-Run artifact bindings only: bind the artifact this handle names
  // ("artifact://<engine>/<id>", flowengine/artifact.h "Handles") instead of the selector's
  // pick. It must be named `source`, come from phase `from` and have the expected contract,
  // ArtifactState::Ok and ArtifactPolicy::shareable_across_runs; `storage` must be File. A
  // handle of another engine is fetched and cached through the catalog's fetcher
  // (flowengine/artifact.h "Artifacts of other engines"; the artifact must also be
  // remote_readable there), before the consumer phase is entered. Unavailable: a required
  // binding fails the consumer phase with FailedPrecondition naming the reason.
  std::string handle;

  // NOLINTBEGIN(bugprone-easily-swappable-parameters): producer pair, then consumer pair.
  static PhaseBinding value(PhaseKind from, std::string key, PhaseKind to, std::string name,
                            ValueType type, bool required = true);
  static PhaseBinding artifact(PhaseKind from, std::string name, PhaseKind to, std::string target,
                               const ArtifactDecl& expected, bool required = true);
  static PhaseBinding packets(PhaseKind from, std::string output, PhaseKind to, std::string input,
                              bool required = true);
  // An Artifact binding with cross_run set.
  static PhaseBinding previous_run_artifact(PhaseKind from, std::string name, PhaseKind to,
                                            std::string target, const ArtifactDecl& expected,
                                            bool required = true);
  // NOLINTEND(bugprone-easily-swappable-parameters)
};

// One phase of a plan.
struct PhasePlan {
  PhaseKind kind = PhaseKind::Main;
  GraphRevision graph;
  PhaseOptions options;
  // Every node type of the graph is repeatable and options.repeatable is set.
  bool repeatable = true;
};

// Expands device template `instance` of `graph` with the devices of `prepared`
// (PreparedRunContext::devices as item keys, PreparedRunContext::device_params as their
// parameters) in place of the template's items, validated as loading the graph would.
// text::device_template_expander() implements it for graphs loaded from documents. Called on
// a Run's driver thread; must be thread-safe.
using DeviceTemplateExpander = std::function<Result<GraphRevision>(
    const GraphRevision& graph, const std::string& instance, const PreparedRunContext& prepared)>;

namespace detail {
struct RunPlanData;
struct RunPlanAccess;
}  // namespace detail

// Validated, immutable Run Plan revision (FR-RUN-001). Copies share the same data.
class RunPlan {
 public:
  const std::string& name() const noexcept;
  // Process-unique, increasing revision number.
  std::uint64_t revision() const noexcept;
  // nullptr when the plan omits the phase.
  const PhasePlan* phase(PhaseKind kind) const noexcept;
  // The phases of the plan, in execution order.
  std::vector<PhaseKind> phases() const;
  const std::vector<PhaseBinding>& bindings() const noexcept;

 private:
  friend struct detail::RunPlanAccess;
  explicit RunPlan(std::shared_ptr<const detail::RunPlanData> data) noexcept;

  std::shared_ptr<const detail::RunPlanData> data_;
};

// Builds a RunPlan. build() validates the plan as a whole and reports the first problem:
//   InvalidArgument  empty name, no phase other than Cleanup, bad options or declarations
//                    (e.g. freeze or device_template on a phase other than Main, an
//                    artifact policy with a negative keep_for_ns or an encryption other
//                    than "none", cross_run on a binding that is not an artifact one, a
//                    handle without cross_run, that does not parse or with a storage other
//                    than File),
//                    a device_template without an expander,
//                    a condition or binding whose producer does not run before the
//                    consumer, a contract that differs from the producer's declaration, a
//                    required binding to an optional declaration, a required binding into
//                    Cleanup, incompatible packet ports, or a packet binding from a
//                    ContinuousStream phase (use an artifact for stream results)
//   NotFound         a condition or binding names a phase the plan omits, an undeclared
//                    value / artifact (also in artifact_policies), an unknown graph
//                    output / input, or a
//                    device_template Main's graph does not have
//   AlreadyExists    a phase set twice, a duplicate declaration, or two bindings with the
//                    same consumer target
class RunPlanBuilder {
 public:
  explicit RunPlanBuilder(std::string name);

  RunPlanBuilder& set_phase(PhaseKind kind, GraphRevision graph, PhaseOptions options = {});
  RunPlanBuilder& add_binding(PhaseBinding binding);
  // Required when Main names a device template (PhaseOptions::device_template);
  // text::load_run_plan() sets it.
  RunPlanBuilder& set_device_template_expander(DeviceTemplateExpander expander);

  Result<RunPlan> build() const;

 private:
  std::string name_;
  std::vector<PhasePlan> phases_;
  // A phase set more than once (reported by build()).
  std::optional<PhaseKind> duplicate_;
  std::vector<PhaseBinding> bindings_;
  DeviceTemplateExpander device_template_expander_;
};

// ---- Audit (FR-RUN-005) ----

enum class RunEventKind : std::uint8_t {
  RunStarted = 0,
  // A phase attempt starts (Preparing).
  PhaseEntered = 1,
  PhaseStateChanged = 2,
  // A failed attempt is followed by another one.
  PhaseRetry = 3,
  PhaseSkipped = 4,
  PhaseCanceled = 5,
  PhaseFailed = 6,
  PhaseSucceeded = 7,
  // Prepare committed its PreparedRunContext.
  PrepareCommitted = 8,
  // A failed or canceled attempt was rolled back (artifacts, files, rollback actions).
  RolledBack = 9,
  RunFinished = 10,
  // Every participant of the Finalize freeze is Ready (detail: barrier and participants).
  FreezePrepared = 11,
  // The freeze's exports committed with Main (artifacts: the exported ones).
  FreezeCommitted = 12,
  // The freeze was aborted, or completed but Main did not commit it (error: why); nothing
  // was exported.
  FreezeAborted = 13,
  // A rerun reuses a phase of its source Run instead of executing it (detail: the source).
  PhaseReused = 14,
};

std::string_view run_event_kind_name(RunEventKind kind) noexcept;

// One audit record. Every record is also written to the engine's log sink (component
// "run") and passed to RunRequest::on_event.
struct RunEvent {
  std::uint64_t run_id = 0;
  RunEventKind kind = RunEventKind::RunStarted;
  // The phase concerned (RunStarted / RunFinished: none).
  std::optional<PhaseKind> phase;
  PhaseState state = PhaseState::Created;
  std::uint32_t attempt = 0;
  // Monotonic clock and wall clock (system_clock since the epoch), nanoseconds.
  std::int64_t time_ns = 0;
  std::int64_t wall_time_ns = 0;
  // What caused the event: "plan", "retry", "cancel", "stop", "timeout", "failure",
  // "condition", "retry-policy", "shutdown", "rerun" (a rerun's RunStarted and PhaseReused
  // records, and the skip of the phases it does not rerun).
  std::string trigger;
  // Input versions: "plan <name>@<revision>", "graph <name>@<revision>",
  // "artifact <name>#<id>", "value <name>", "packets <input>".
  std::vector<std::string> inputs;
  // Artifacts committed ("<name>#<id>") or discarded ("<name>").
  std::vector<std::string> artifacts;
  // The error (failure, cancel, rollback action failure); OK otherwise.
  Status error;
  // Free-form detail, e.g. why a phase was skipped.
  std::string detail;
};

// Called on the Run's driver thread, with no engine lock held, in record order. The
// Draining record that Run::stop_phase() adds is delivered with the driver's next record
// (Run::events() has it at once). Must not destroy the Run or the engine, nor block on
// Run::wait().
using RunEventCallback = std::function<void(const RunEvent& event)>;

// Per-Run inputs of Engine::start_run().
struct RunRequest {
  // Packets per phase and graph input name, fed to every attempt of that phase. An input
  // fed by a Packets binding cannot be given here.
  std::map<PhaseKind, std::map<std::string, std::vector<Packet>>> inputs;
  RunEventCallback on_event;
  // Deployment and Run Config layers of the override chain (flowengine/config.h), applied
  // to every phase graph: entries for a node ID apply to the phases whose graph has that
  // node; a node ID no phase graph has fails start_run() with NotFound.
  DeploymentProfile deployment;
  ConfigOverlay run_config;
};

// Options of Engine::rerun_phase(). Deployment and Run Config layers and the request inputs
// are those of the source Run.
struct RerunOptions {
  // The plan to run the phase of; unset = the source Run's plan. A plan built apart (e.g. with a
  // new Finalize graph) must keep the graphs of every phase before the rerun phase: the same
  // GraphRevision (RunPlan::phase()->graph.revision()), else the rerun is refused.
  std::optional<RunPlan> plan;
  // Called as RunRequest::on_event is; the source's callback is not inherited.
  RunEventCallback on_event;
};

// Aggregate result of a Run (FR-RUN-004, FR-FINAL-006).
enum class RunOutcome : std::uint8_t {
  // Not finished.
  Running = 0,
  // Every phase other than Cleanup succeeded or was skipped by a condition.
  Succeeded = 1,
  PrepareFailed = 2,
  MainFailed = 3,
  MainSucceededFinalizeFailed = 4,
  // Finalize failed while the plan had no Main phase or Main was skipped.
  FinalizeFailed = 5,
  // Run::cancel() or engine shutdown before every phase other than Cleanup ended.
  Canceled = 6,
};

std::string_view run_outcome_name(RunOutcome outcome) noexcept;

struct PhaseResult {
  PhaseKind phase = PhaseKind::Main;
  PhaseState state = PhaseState::Created;
  // Why the phase failed or was canceled (OK otherwise).
  Status status;
  // Attempts made (0 when skipped).
  std::uint32_t attempts = 0;
  // Why it was skipped, or other detail.
  std::string detail;
  // The last attempt's graph run.
  RunState graph_state = RunState::Idle;
  StopMode stop_mode = StopMode::Graceful;
  RunStats stats;
  // Committed outputs.
  std::map<std::string, std::vector<PacketRef>> outputs;
  ContextValues values;
  std::map<std::string, Artifact, std::less<>> artifacts;
  // Main with PhaseOptions::freeze: the point its committed freeze froze the participants at.
  std::optional<FreezePoint> freeze;
  // Monotonic clock, nanoseconds (0 when not entered).
  std::int64_t started_ns = 0;
  std::int64_t ended_ns = 0;
};

struct PlanRunResult {
  std::uint64_t run_id = 0;
  std::uint64_t plan_revision = 0;
  RunOutcome outcome = RunOutcome::Running;
  // The root cause: the status of the first phase other than Cleanup that failed or was
  // canceled (Cancelled when the Run was canceled between phases); OK on success.
  Status status;
  std::optional<PhaseKind> failed_phase;
  // The Cleanup phase's own failure or cancel, recorded separately (FR-CLEAN-002).
  Status cleanup_status;
  // The planned phases, in execution order.
  std::vector<PhaseResult> phases;
  // The committed PreparedRunContext, if Prepare committed.
  std::shared_ptr<const PreparedRunContext> prepared;
  std::vector<RunEvent> events;
  // A debug breakpoint hit or step happened in the Run (a phase stop, or a tainted graph
  // run: PhaseResult::stats.debug_tainted); flowengine/debug.h.
  bool debug_tainted = false;
  // A rerun (Engine::rerun_phase): the Run it reran a phase of, and the phase.
  std::optional<std::uint64_t> rerun_of;
  std::optional<PhaseKind> rerun_phase;

  // nullptr when the plan omits `kind`.
  const PhaseResult* phase(PhaseKind kind) const noexcept;
};

// Node and edge metrics of the graph instance a Run's current phase executes
// (Run::phase_metrics). Each phase runs its own graph instance inside the Run, so these exist
// only while that instance is live: the phase is Ready or Running (or Draining while a
// stop_phase() drains its graph run). Otherwise (before the first phase, while a phase
// prepares or commits, between phases, after the Run) `phase` is unset and the lists are empty.
struct RunPhaseMetrics {
  std::optional<PhaseKind> phase;
  std::uint32_t attempt = 0;
  // The graph the instance runs: for a Main phase with a device list, the expanded graph
  // (its revision differs from the plan's).
  std::string graph;
  std::uint64_t graph_revision = 0;
  std::vector<NodeMetrics> nodes;
  std::vector<EdgeMetrics> edges;
};

namespace detail {
class RunCore;
}  // namespace detail

// One execution of a RunPlan (Engine::start_run). Phases run on a driver thread owned by
// the Run. Thread-safe. Destroying the Run cancels it if it is still running and waits for
// it to end; it must not be destroyed from its event callback or from a node.
class Run {
 public:
  Run(const Run&) = delete;
  Run& operator=(const Run&) = delete;
  Run(Run&&) = delete;
  Run& operator=(Run&&) = delete;
  ~Run();

  // Run ID (process-unique; never equal to a graph run id).
  std::uint64_t id() const noexcept;
  const RunPlan& plan() const noexcept;

  // Cancels the phase executing now (it ends Canceled, its attempt is rolled back) and
  // every later phase except Cleanup, which then runs. A cancel while Cleanup executes
  // cancels Cleanup. No effect once the Run finished.
  void cancel() noexcept;
  // Asks the graph run of the current phase (FiniteBatch or ContinuousStream) to end
  // gracefully: sources stop, data drains, the phase then commits normally (Draining ->
  // Succeeded). After `timeout_ns` (0 = no limit) the stop escalates to Immediate and the
  // phase ends Canceled. FailedPrecondition when no such phase is Ready or Running.
  Status stop_phase(std::int64_t timeout_ns = 0);

  PhaseState phase_state(PhaseKind kind) const;
  // The phase being executed, if any.
  std::optional<PhaseKind> current_phase() const;
  RunOutcome outcome() const;
  bool done() const;
  // Waits until phase `kind` reaches `state` (OK), reaches another terminal state or the
  // Run ends first (FailedPrecondition naming the state), or `timeout_ns` passes
  // (DeadlineExceeded). NotFound when the plan omits the phase.
  Result<PhaseState> wait_for_phase_state(PhaseKind kind, PhaseState state,
                                          std::int64_t timeout_ns = kWaitForever);
  // Waits for the Run to end and returns its result (may be called repeatedly);
  // DeadlineExceeded on timeout.
  Result<PlanRunResult> wait(std::int64_t timeout_ns = kWaitForever);
  // Audit records so far.
  std::vector<RunEvent> events() const;
  // The committed PreparedRunContext, once Prepare committed.
  std::shared_ptr<const PreparedRunContext> prepared() const;
  // Node and edge metrics of the current phase's graph instance (RunPhaseMetrics: `phase`
  // unset when no phase instance is live).
  RunPhaseMetrics phase_metrics() const;
  // Opens a debug session on the Run (flowengine/debug.h): it attaches to the graph instance
  // of the current phase and of every later phase, and Phase breakpoints and steps hold the
  // driver before a phase starts. FailedPrecondition when EngineOptions::debug disables
  // debugging, the Run ended or another session is open on it.
  Result<std::unique_ptr<DebugSession>> open_debug_session();

 private:
  friend class Engine;
  explicit Run(std::shared_ptr<detail::RunCore> core) noexcept;

  std::shared_ptr<detail::RunCore> core_;
};

}  // namespace fe
