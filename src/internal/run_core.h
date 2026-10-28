// Run Plan storage and the Run driver (PRD §7).
//
// A RunCore executes one Run on its driver thread: phases in order, each attempt with a
// fresh graph instance attached to fresh PhaseServices. Concurrency: `mutex_` guards the
// Run's observable state (phase results, events, current attempt); the driver never holds
// it while calling into a graph instance, node code or user callbacks. Run::cancel(),
// stop_phase() and phase_metrics() call into the current graph instance with `mutex_` held
// (thread-safe instance calls that never call back into the Run); the driver clears the
// instance pointer under `mutex_` before destroying the instance.
#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "internal/instance.h"
#include "internal/phase_services.h"

namespace fe::detail {

class EngineCore;

struct RunPlanData {
  std::string name;
  std::uint64_t revision = 0;
  std::array<std::optional<PhasePlan>, kPhaseCount> phases;
  std::vector<PhaseBinding> bindings;
  DeviceTemplateExpander device_template_expander;
};

struct RunPlanAccess {
  static RunPlan make(std::shared_ptr<const RunPlanData> data) noexcept {
    return RunPlan(std::move(data));
  }
  static const RunPlanData& data(const RunPlan& plan) noexcept { return *plan.data_; }
};

inline std::size_t phase_index(PhaseKind kind) noexcept {
  return static_cast<std::size_t>(kind);
}

// What a rerun of one phase starts from (Engine::rerun_phase): the source Run's results.
struct RerunSeed {
  std::uint64_t source = 0;
  // Finalize or Cleanup: the one phase the rerun executes.
  PhaseKind phase = PhaseKind::Finalize;
  // The source's results by phase; those before `phase` are reused.
  std::array<PhaseResult, kPhaseCount> results;
  std::shared_ptr<const PreparedRunContext> prepared;
  // Cleanup: the failure it compensates (the source's root cause, failed phase, cancel).
  Status root_cause;
  std::optional<PhaseKind> failed_phase;
  bool canceled = false;
};

class RunCore {
 public:
  RunCore(std::shared_ptr<EngineCore> engine, RunPlan plan, RunRequest request,
          std::optional<RerunSeed> rerun = std::nullopt);
  RunCore(const RunCore&) = delete;
  RunCore& operator=(const RunCore&) = delete;
  RunCore(RunCore&&) = delete;
  RunCore& operator=(RunCore&&) = delete;
  ~RunCore();

  // Rerun only, before start(): takes the references the rerun needs until it ends, on the
  // artifacts its bindings consume and on the State Snapshot of Main's freeze. On an error
  // nothing stays taken (FailedPrecondition naming what was released or changed).
  Status bind_rerun();
  // Launches the driver thread.
  void start();

  const std::shared_ptr<EngineCore>& engine() const noexcept { return engine_; }
  const RunRequest& request() const noexcept { return request_; }

  std::uint64_t id() const noexcept { return id_; }
  const RunPlan& plan() const noexcept { return plan_; }
  void cancel(CancelReason reason) noexcept;
  Status stop_phase(std::int64_t timeout_ns);
  PhaseState phase_state(PhaseKind kind) const;
  std::optional<PhaseKind> current_phase() const;
  RunOutcome outcome() const;
  bool done() const;
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, target state, timeout.
  Result<PhaseState> wait_for_phase_state(PhaseKind kind, PhaseState state,
                                          std::int64_t timeout_ns);
  Result<PlanRunResult> wait(std::int64_t timeout_ns);
  std::vector<RunEvent> events() const;
  std::shared_ptr<const PreparedRunContext> prepared() const;
  // Run::phase_metrics(): reads the current instance with `mutex_` held, because the driver
  // destroys an instance's nodes (InstanceCore::destroy_nodes(), without the instance lock)
  // right after clearing `current_instance_` under `mutex_`.
  RunPhaseMetrics phase_metrics() const;
  // Waits until the driver finished (engine shutdown).
  void wait_finished() noexcept;
  // Joins the driver thread (Run destruction).
  void join() noexcept;
#ifdef FE_HAVE_DEBUG
  // Opens a debug session on the Run (Run::open_debug_session): attached to the current
  // phase's instance and to every later one.
  Result<std::shared_ptr<DebugCore>> open_debug();
#endif

 private:
  // Outcome of one attempt.
  struct Attempt {
    Status status;
    bool canceled = false;
    bool retryable = true;
    std::string trigger = "failure";
  };
  // Graph run outcome of an attempt.
  struct GraphRun {
    Status status;
    RunState state = RunState::Idle;
    StopMode stop_mode = StopMode::Graceful;
    RunStats stats;
    std::map<std::string, std::vector<PacketRef>> outputs;
  };
  // Instance deployed by Prepare's commit check, used by the next phase's first attempt.
  struct Deployed {
    PhaseKind kind = PhaseKind::Main;
    std::shared_ptr<PhaseServices> services;
    std::shared_ptr<InstanceCore> instance;
    std::optional<GraphRevision> graph;
    std::map<std::string, std::vector<Packet>> inputs;
    std::vector<std::string> versions;
  };
  // Resolved inputs of an attempt.
  struct Inputs {
    PhaseSetup setup;
    std::map<std::string, std::vector<Packet>> packets;
    // Input versions for the audit trail.
    std::vector<std::string> versions;
  };
  // Results that stand in for phases not decided yet, while Prepare's commit check
  // predicts which phase runs next (null entries read results_).
  using Overrides = std::array<const PhaseResult*, kPhaseCount>;

  // What an attempt starts from: its services and inputs, and the instance Prepare's
  // commit check deployed (first attempt only), or the binding error.
  struct Entry {
    std::shared_ptr<PhaseServices> services;
    std::shared_ptr<InstanceCore> instance;
    // The graph the attempt instantiates (phase_graph()); unset with an error.
    std::optional<GraphRevision> graph;
    std::map<std::string, std::vector<Packet>> packets;
    std::vector<std::string> versions;
    Status error;
  };

  void drive();
  // The request's deployment / run config entries for the nodes of `graph`.
  InstanceOptions instance_options(const GraphRevision& graph) const;
  // The graph phase `kind` instantiates: Main's graph with its device template expanded with
  // the devices of `prepared` (PhaseOptions::device_template, FR-PREP-005), else the plan's.
  Result<GraphRevision> phase_graph(PhaseKind kind,
                                    const std::shared_ptr<const PreparedRunContext>& prepared);
  Entry take_entry(PhaseKind kind, std::uint32_t attempt);
  // Enters Preparing (current attempt, audit record).
  void enter(PhaseKind kind, std::uint32_t attempt, const Entry& entry);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, reason, trigger.
  void skip(PhaseKind kind, const std::string& why, const std::string& trigger);
  void execute_phase(PhaseKind kind);
  // Records a Failed or Canceled phase (the root cause for phases other than Cleanup).
  void end_phase(PhaseKind kind, PhaseState state, const Status& status, const std::string& trigger,
                 const std::string& detail);
  Attempt run_attempt(PhaseKind kind, std::uint32_t attempt);
  // Failure or cancel of an attempt, from its cancel token and graph run.
  Attempt classify(PhaseKind kind, const Status& status, const PhaseServices& services,
                   bool stop_requested, const GraphRun& graph) const;
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, attempt, overrides.
  Result<Inputs> resolve_inputs(PhaseKind kind, std::uint32_t attempt, const Overrides* overrides,
                                std::shared_ptr<const PreparedRunContext> prepared);
  GraphRun run_graph(PhaseKind kind, InstanceCore& instance, PhaseServices& services,
                     std::map<std::string, std::vector<Packet>> inputs);
  // SingleShot blocks the driver: a watchdog thread enforces the phase timeout.
  static GraphRun run_single_shot(const PhaseOptions& options, InstanceCore& instance,
                                  PhaseServices& services,
                                  std::map<std::string, std::vector<Packet>> inputs);
  // Binds `binding` from `producer` into `inputs`; false when the source is unavailable.
  static bool bind_input(const PhaseBinding& binding, const PhaseResult& producer, Inputs& inputs);
  // Binds a cross-Run artifact binding from the catalog and holds a reference on it until
  // the Run ends; FailedPrecondition when a required one finds none. A binding by handle
  // passes what CatalogCore::bind_handle() resolved (its reference is held already).
  Status bind_previous_run(const PhaseBinding& binding, Inputs& inputs,
                           const Result<Artifact>* by_handle);
  // Resolves the cross-Run bindings by handle into phase `kind` (CatalogCore::bind_handle(),
  // which may fetch another engine's artifact: never with mutex_ held), by target; the
  // references of those resolved are held until the Run ends.
  std::map<std::string, Result<Artifact>> bind_handles(PhaseKind kind);
  bool stop_requested() const;
  // Validates, stages and commits the attempt's outputs (Prepare: also deploys the next
  // phase). `graph` holds the collected outputs.
  Status commit(PhaseKind kind, PhaseServices& services, GraphRun& graph);
  Status deploy_next(PhaseKind next, const PhaseResult& candidate,
                     const std::shared_ptr<const PreparedRunContext>& prepared);
  void rollback(PhaseKind kind, std::uint32_t attempt, PhaseServices& services);
  // Audit records of the attempt's Finalize freeze (prepared, aborted), if it froze.
  void report_freeze(PhaseKind kind, std::uint32_t attempt, const PhaseServices& services);
  void discard_deployed();
  // Whether a skip condition of `kind` holds; `why` describes it.
  bool skip_condition_locked(PhaseKind kind, const Overrides* overrides, std::string& why) const;
  const PhaseResult& result_locked(PhaseKind kind, const Overrides* overrides) const;
  std::optional<PhaseKind> next_phase_after_prepare_locked(const PhaseResult& candidate) const;
  // Registers a phase's staged artifacts in the catalog unless the phase was canceled,
  // holding the Run's references on those that bindings consume (and on Prepare's) until the
  // Run ends, then runs a retention sweep. On failure (Cancelled, or the catalog's error)
  // the deployed next phase is discarded and the error returned (the phase rolls back).
  Status register_artifacts(PhaseKind kind, const PhaseServices& services,
                            const StagedOutputs& staged);
  // Holds the State Snapshot of Main's committed freeze until the Run ends.
  void hold_snapshot(const std::string& location);
  // Rerun: references on the artifacts the phase's bindings consume (retained_).
  Status retain_rerun_artifacts();
  // RunStarted, and for a rerun one PhaseReused record per reused phase.
  void announce_start();
  // Whether, and why not, Cleanup runs (neither `why` nor `trigger` set: it runs).
  void cleanup_skip_locked(std::string& why, std::string& trigger) const;
  // Main's committed freeze for the Finalize and Cleanup phases (null = none).
  std::shared_ptr<const FreezePoint> snapshot_locked(PhaseKind kind,
                                                     const Overrides* overrides) const;
  void finish();
  RunOutcome compute_outcome_locked() const;

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, then state.
  void set_state(PhaseKind kind, PhaseState state, const std::string& trigger);
  RunEvent make_event(RunEventKind kind, std::optional<PhaseKind> phase) const;
  // Records `event` and delivers every pending event (log sink, callback); no lock held.
  void emit(RunEvent event);
  void flush_deferred();
  // Waits up to `delay_ns` unless the current attempt is canceled (returns true) or a
  // stop_phase() arrives.
  bool sleep_unless_canceled(std::int64_t delay_ns);
  // Whether cancel() was called since the current attempt was entered.
  bool canceled_since_entry() const;

  std::shared_ptr<EngineCore> engine_;
  RunPlan plan_;
  RunRequest request_;
  std::uint64_t id_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::array<PhaseResult, kPhaseCount> results_;
  std::optional<PhaseKind> current_;
  bool cancel_requested_ = false;
  CancelReason cancel_reason_ = CancelReason::None;
  // cancel() calls so far, and when the current attempt was entered.
  std::uint64_t cancel_count_ = 0;
  std::uint64_t attempt_cancels_ = 0;
  std::shared_ptr<PhaseServices> current_services_;
  InstanceCore* current_instance_ = nullptr;
  RunMode current_mode_ = RunMode::SingleShot;
  bool graph_running_ = false;
  bool stop_requested_ = false;
  std::int64_t stop_timeout_ns_ = 0;
  // A phase other than Cleanup failed, was canceled or skipped by a cancel: the plan stops.
  bool stopped_ = false;
  // A phase other than Cleanup was skipped because the Run was canceled.
  bool run_canceled_ = false;
  std::optional<PhaseKind> failed_phase_;
  Status root_cause_;
  std::shared_ptr<const PreparedRunContext> prepared_;
  std::vector<RunEvent> events_;
  // Events recorded but not delivered yet (delivered by the driver, in order).
  std::vector<RunEvent> deferred_;
  bool done_ = false;
  PlanRunResult result_;
  // The Run's debug session (flowengine/debug.h), and whether one tainted the Run.
#ifdef FE_HAVE_DEBUG
  std::shared_ptr<DebugCore> debug_;
  bool debug_tainted_ = false;
#endif

  // Driver-only state.
  // The phase this Run holds for phase activation (DomainPhases): moved when the driver
  // enters a phase (the previous phase's instance is destroyed by then), released when the
  // Run finishes.
  std::optional<PhaseKind> held_phase_;
  std::optional<Deployed> deployed_;
  // Main's graph expanded with the device list of `expanded_for_` (phase_graph()).
  std::optional<GraphRevision> expanded_;
  std::shared_ptr<const PreparedRunContext> expanded_for_;
  std::vector<std::uint64_t> retained_;
  // State Snapshots held until the Run ends (SnapshotLedger::hold()).
  std::vector<std::string> held_snapshots_;
  // Set for a rerun; read-only once the driver started.
  std::optional<RerunSeed> rerun_;
  std::thread driver_;
};

}  // namespace fe::detail
