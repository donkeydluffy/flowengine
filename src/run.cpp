// Runs of a Run Plan: the phase driver, Prepare commit/rollback, the Finalize freeze's
// audit and results, Cleanup and the audit trail (PRD §7, FR-RUN-002..005,
// FR-PREP-001..004, FR-FINAL-001..003, FR-CLEAN-001..003, FR-BIND-001).
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"
#include "internal/clock.h"
#include "internal/config_resolve.h"
#ifdef FE_HAVE_DEBUG
#include "internal/debug.h"
#endif
#include "internal/engine_core.h"
#include "internal/event_bus.h"
#include "internal/instance.h"
#include "internal/log_context.h"
#include "internal/phase_services.h"
#include "internal/run_core.h"

namespace fe {
namespace detail {
namespace {

constexpr std::array<PhaseKind, 3> kWorkPhases = {PhaseKind::Prepare, PhaseKind::Main,
                                                  PhaseKind::Finalize};

std::int64_t wall_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string trigger_of(CancelReason reason) {
  switch (reason) {
    case CancelReason::Timeout:
      return "timeout";
    case CancelReason::Shutdown:
      return "shutdown";
    case CancelReason::User:
    case CancelReason::None:
      break;
  }
  return "cancel";
}

std::string phase_name(PhaseKind kind) {
  return std::string(phase_kind_name(kind));
}

std::string binding_label(const PhaseBinding& binding) {
  return phase_name(binding.from) + "." + binding.source + " -> " + phase_name(binding.to) + "." +
         binding.target;
}

// Absolute deadline for a relative timeout (kWaitForever / negative = none).
std::int64_t deadline_after(std::int64_t timeout_ns) noexcept {
  return timeout_ns < 0 ? kNever : saturating_add(monotonic_ns(), timeout_ns);
}

template <typename Predicate>
bool wait_until(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
                std::int64_t deadline, Predicate predicate) {
  if (deadline == kNever) {
    cv.wait(lock, predicate);
    return true;
  }
  return cv.wait_until(
      lock, std::chrono::steady_clock::time_point{std::chrono::nanoseconds(deadline)}, predicate);
}

LogLevel level_of(const RunEvent& event) noexcept {
  switch (event.kind) {
    case RunEventKind::PhaseFailed:
    case RunEventKind::PhaseCanceled:
    case RunEventKind::PhaseRetry:
      return LogLevel::Warn;
    case RunEventKind::RolledBack:
      return event.error.ok() ? LogLevel::Info : LogLevel::Warn;
    default:
      return LogLevel::Info;
  }
}

std::string describe(const RunEvent& event) {
  std::string text = "run " + std::to_string(event.run_id) + ": ";
  if (event.phase.has_value()) {
    text += phase_name(*event.phase) + " ";
  }
  text += std::string(run_event_kind_name(event.kind));
  if (event.phase.has_value()) {
    text += " [" + std::string(phase_state_name(event.state)) + ", attempt " +
            std::to_string(event.attempt) + "]";
  }
  text += " trigger=" + event.trigger;
  if (!event.detail.empty()) {
    text += "; " + event.detail;
  }
  if (!event.inputs.empty()) {
    text += "; inputs:";
    for (const std::string& input : event.inputs) {
      text += " " + input;
    }
  }
  if (!event.artifacts.empty()) {
    text += "; artifacts:";
    for (const std::string& artifact : event.artifacts) {
      text += " " + artifact;
    }
  }
  if (!event.error.ok()) {
    text += "; error: " + event.error.to_string();
  }
  return text;
}

std::vector<std::string> artifact_labels(
    const std::map<std::string, Artifact, std::less<>>& artifacts) {
  std::vector<std::string> labels;
  labels.reserve(artifacts.size());
  for (const auto& entry : artifacts) {
    labels.push_back(entry.first + "#" + std::to_string(entry.second.info().id));
  }
  return labels;
}

}  // namespace

RunCore::RunCore(std::shared_ptr<EngineCore> engine, RunPlan plan, RunRequest request,
                 std::optional<RerunSeed> rerun)
    : engine_(std::move(engine)),
      plan_(std::move(plan)),
      request_(std::move(request)),
      id_(next_run_id()),
      rerun_(std::move(rerun)) {
  for (std::size_t i = 0; i < kPhaseCount; ++i) {
    results_[i].phase = static_cast<PhaseKind>(i);
  }
  if (!rerun_.has_value()) {
    return;
  }
  const RerunSeed& seed = *rerun_;
  // The phases before the rerun phase stand as the source ended them; the driver does not
  // execute them again.
  for (std::size_t i = 0; i < phase_index(seed.phase); ++i) {
    results_[i] = seed.results[i];
    std::string reused = "reused from run " + std::to_string(seed.source);
    if (!results_[i].detail.empty()) {
      reused += "; ";
      reused += results_[i].detail;
    }
    results_[i].detail = std::move(reused);
  }
  prepared_ = seed.prepared;
  if (seed.phase == PhaseKind::Cleanup) {
    // Cleanup compensates the failure the source ended with, and the rerun ends with it too.
    root_cause_ = seed.root_cause;
    failed_phase_ = seed.failed_phase;
    run_canceled_ = seed.canceled;
    stopped_ = seed.failed_phase.has_value() || seed.canceled;
  }
}

RunCore::~RunCore() {
  join();
}

InstanceOptions RunCore::instance_options(const GraphRevision& graph) const {
  InstanceOptions options;
  options.deployment.name = request_.deployment.name;
  for (const auto& entry : request_.deployment.params) {
    if (graph.find_node(entry.first) != nullptr) {
      options.deployment.params.insert(entry);
    }
  }
  for (const auto& entry : request_.run_config) {
    if (graph.find_node(entry.first) != nullptr) {
      options.run_config.insert(entry);
    }
  }
  return options;
}

Result<GraphRevision> RunCore::phase_graph(
    PhaseKind kind, const std::shared_ptr<const PreparedRunContext>& prepared) {
  const PhasePlan& phase = *plan_.phase(kind);
  const std::string& name = phase.options.device_template;
  if (name.empty() || prepared == nullptr || prepared->devices.empty()) {
    return phase.graph;
  }
  // Prepare's commit check expands it; retries of Main reuse that expansion.
  if (expanded_.has_value() && expanded_for_ == prepared) {
    return *expanded_;
  }
  Result<GraphRevision> graph =
      RunPlanAccess::data(plan_).device_template_expander(phase.graph, name, *prepared);
  if (!graph.ok()) {
    return Status(graph.status().code(), "Prepare device list for device template '" + name +
                                             "': " + graph.status().message());
  }
  expanded_ = *graph;
  expanded_for_ = prepared;
  return graph;
}

void RunCore::start() {
  driver_ = std::thread([this] { drive(); });
}

#ifdef FE_HAVE_DEBUG
Result<std::shared_ptr<DebugCore>> RunCore::open_debug() {
  const EngineEnvironment& environment = engine_->environment();
  if (!environment.debug.enabled) {
    return failed_precondition_error("run " + std::to_string(id_) +
                                     ": debugging is disabled (EngineOptions::debug.enabled)");
  }
  std::set<std::string> nodes;
  std::set<std::string> edges;
  for (const PhaseKind kind : plan_.phases()) {
    debug_graph_ids(plan_.phase(kind)->graph, nodes, edges);
  }
  std::shared_ptr<DebugCore> core;
  std::shared_ptr<InstanceCore> current;
  {
    const std::scoped_lock lock(mutex_);
    if (done_) {
      return failed_precondition_error("run " + std::to_string(id_) + " has ended");
    }
    if (debug_ != nullptr && !debug_->closed()) {
      return failed_precondition_error("run " + std::to_string(id_) +
                                       ": a debug session is already open on this Run");
    }
    if (debug_ != nullptr && debug_->tainted()) {
      debug_tainted_ = true;  // keep what the closed session saw
    }
    core = std::make_shared<DebugCore>(environment.debug, environment.events, true, id_,
                                       plan_.name(), std::move(nodes), std::move(edges));
    if (cancel_requested_) {
      core->interrupt();  // a canceled Run never holds before a phase (Cleanup included)
    }
    debug_ = core;
    if (current_instance_ != nullptr) {
      current = current_instance_->shared_from_this();
    }
  }
  if (current != nullptr) {
    (void)current->attach_debug(core);
  }
  return core;
}
#endif

void RunCore::join() noexcept {
  if (driver_.joinable()) {
    driver_.join();
  }
}

void RunCore::wait_finished() noexcept {
  std::unique_lock lock(mutex_);
  cv_.wait(lock, [this] { return done_; });
}

// ---- Control API ----

void RunCore::cancel(CancelReason reason) noexcept {
  const std::scoped_lock lock(mutex_);
  if (done_) {
    return;
  }
  ++cancel_count_;
  if (!cancel_requested_) {
    cancel_requested_ = true;
    cancel_reason_ = reason;
  }
  if (reason == CancelReason::Shutdown) {
    cancel_reason_ = reason;
  }
  if (current_services_ != nullptr) {
    current_services_->request_cancel(reason);
    if (current_instance_ != nullptr) {
      current_instance_->cancel();
    }
  }
#ifdef FE_HAVE_DEBUG
  if (debug_ != nullptr) {
    debug_->interrupt();  // a phase stop must not hold a canceled Run
  }
#endif
  cv_.notify_all();
}

Status RunCore::stop_phase(std::int64_t timeout_ns) {
  if (timeout_ns < 0) {
    return invalid_argument_error("stop_phase: timeout_ns must not be negative");
  }
  {
    const std::scoped_lock lock(mutex_);
    if (!current_.has_value() || current_services_ == nullptr ||
        current_services_->cancel_requested()) {
      return failed_precondition_error("stop_phase: no phase is running");
    }
    const PhaseKind kind = *current_;
    const PhaseState state = results_[phase_index(kind)].state;
    if (state != PhaseState::Preparing && state != PhaseState::Ready &&
        state != PhaseState::Running) {
      return failed_precondition_error("stop_phase: phase " + phase_name(kind) + " is " +
                                       std::string(phase_state_name(state)));
    }
    if (current_mode_ == RunMode::SingleShot) {
      return failed_precondition_error("stop_phase: phase " + phase_name(kind) +
                                       " runs SingleShot");
    }
    if (stop_requested_) {
      return {};
    }
    stop_requested_ = true;
    stop_timeout_ns_ = timeout_ns;
#ifdef FE_HAVE_DEBUG
    if (debug_ != nullptr) {
      debug_->release_phase_stops();  // the phase must be able to start and stop
    }
#endif
    cv_.notify_all();
    if (graph_running_ && current_instance_ != nullptr) {
      // FailedPrecondition when the graph run is already ending: nothing left to stop.
      (void)current_instance_->stop(StopRequest::graceful(timeout_ns));
      if (state == PhaseState::Running) {
        results_[phase_index(kind)].state = PhaseState::Draining;
        RunEvent event = make_event(RunEventKind::PhaseStateChanged, kind);
        event.state = PhaseState::Draining;
        event.attempt = results_[phase_index(kind)].attempts;
        event.trigger = "stop";
        events_.push_back(event);
        deferred_.push_back(std::move(event));
        cv_.notify_all();
      }
    }
  }
  return {};
}

PhaseState RunCore::phase_state(PhaseKind kind) const {
  const std::scoped_lock lock(mutex_);
  return results_[phase_index(kind)].state;
}

std::optional<PhaseKind> RunCore::current_phase() const {
  const std::scoped_lock lock(mutex_);
  return current_;
}

RunPhaseMetrics RunCore::phase_metrics() const {
  RunPhaseMetrics metrics;
  const std::scoped_lock lock(mutex_);
  if (current_instance_ == nullptr || !current_.has_value()) {
    return metrics;
  }
  metrics.phase = current_;
  metrics.attempt = results_[phase_index(*current_)].attempts;
  const GraphRevision& graph = current_instance_->revision();
  metrics.graph = graph.name();
  metrics.graph_revision = graph.revision();
  metrics.nodes = current_instance_->node_metrics();
  metrics.edges = current_instance_->edge_metrics();
  return metrics;
}

RunOutcome RunCore::outcome() const {
  const std::scoped_lock lock(mutex_);
  return done_ ? result_.outcome : RunOutcome::Running;
}

bool RunCore::done() const {
  const std::scoped_lock lock(mutex_);
  return done_;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, target state, timeout.
Result<PhaseState> RunCore::wait_for_phase_state(PhaseKind kind, PhaseState state,
                                                 std::int64_t timeout_ns) {
  if (plan_.phase(kind) == nullptr) {
    return not_found_error("the plan has no phase " + phase_name(kind));
  }
  std::unique_lock lock(mutex_);
  const PhaseResult& result = results_[phase_index(kind)];
  const bool reached = wait_until(cv_, lock, deadline_after(timeout_ns), [&] {
    return result.state == state || is_terminal(result.state) || done_;
  });
  if (!reached) {
    return Status(StatusCode::DeadlineExceeded, "phase " + phase_name(kind) + " is " +
                                                    std::string(phase_state_name(result.state)) +
                                                    " after waiting for " +
                                                    std::string(phase_state_name(state)));
  }
  if (result.state != state) {
    return failed_precondition_error("phase " + phase_name(kind) + " ended in state " +
                                     std::string(phase_state_name(result.state)));
  }
  return state;
}

Result<PlanRunResult> RunCore::wait(std::int64_t timeout_ns) {
  std::unique_lock lock(mutex_);
  if (!wait_until(cv_, lock, deadline_after(timeout_ns), [this] { return done_; })) {
    return Status(StatusCode::DeadlineExceeded, "run " + std::to_string(id_) + " has not finished");
  }
  return result_;
}

std::vector<RunEvent> RunCore::events() const {
  const std::scoped_lock lock(mutex_);
  return events_;
}

std::shared_ptr<const PreparedRunContext> RunCore::prepared() const {
  const std::scoped_lock lock(mutex_);
  return prepared_;
}

// ---- Events ----

RunEvent RunCore::make_event(RunEventKind kind, std::optional<PhaseKind> phase) const {
  RunEvent event;
  event.run_id = id_;
  event.kind = kind;
  event.phase = phase;
  event.time_ns = monotonic_ns();
  event.wall_time_ns = wall_ns();
  return event;
}

void RunCore::emit(RunEvent event) {
  {
    const std::scoped_lock lock(mutex_);
    events_.push_back(event);
    deferred_.push_back(std::move(event));
  }
  flush_deferred();
}

void RunCore::flush_deferred() {
  std::vector<RunEvent> pending;
  {
    const std::scoped_lock lock(mutex_);
    pending.swap(deferred_);
  }
  for (const RunEvent& event : pending) {
    const std::string message = describe(event);
    LogRecord record;
    record.level = level_of(event);
    record.component = "run";
    record.message = message;
    record.code = event.error.code();
    LogContext context;
    context.plan_run_id = event.run_id;
    context.phase = event.phase;
    if (event.phase.has_value()) {
      if (const PhasePlan* phase = plan_.phase(*event.phase)) {
        context.graph = phase->graph.name();
      }
    }
    Event published;
    published.kind = EventKind::RunPlan;
    published.component = "run";
    published.error = event.error;
    published.run_event = event;
    published.time_ns = event.time_ns;
    published.wall_time_ns = event.wall_time_ns;
    report(engine_->environment().hooks.log_sink_or_default(), engine_->environment().events.get(),
           record, context, &published);
    if (request_.on_event) {
      request_.on_event(event);
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, then state.
void RunCore::set_state(PhaseKind kind, PhaseState state, const std::string& trigger) {
  {
    const std::scoped_lock lock(mutex_);
    PhaseResult& result = results_[phase_index(kind)];
    if (result.state == state) {
      return;
    }
    result.state = state;
    RunEvent event = make_event(RunEventKind::PhaseStateChanged, kind);
    event.state = state;
    event.attempt = result.attempts;
    event.trigger = trigger;
    events_.push_back(event);
    deferred_.push_back(std::move(event));
    cv_.notify_all();
  }
  flush_deferred();
}

// ---- Driver ----

void RunCore::announce_start() {
  RunEvent event = make_event(RunEventKind::RunStarted, std::nullopt);
  event.trigger = "plan";
  event.inputs.push_back("plan " + plan_.name() + "@" + std::to_string(plan_.revision()));
  if (rerun_.has_value()) {
    event.trigger = "rerun";
    event.inputs.push_back("run " + std::to_string(rerun_->source));
    event.detail = "rerun of phase " + phase_name(rerun_->phase);
  }
  emit(std::move(event));
  if (!rerun_.has_value()) {
    return;
  }
  const PhaseKind target = rerun_->phase;
  for (const PhaseKind kind : kWorkPhases) {
    if (plan_.phase(kind) == nullptr || phase_index(kind) >= phase_index(target)) {
      continue;
    }
    RunEvent reused = make_event(RunEventKind::PhaseReused, kind);
    {
      const std::scoped_lock lock(mutex_);
      reused.state = results_[phase_index(kind)].state;
      reused.detail = results_[phase_index(kind)].detail;
    }
    reused.trigger = "rerun";
    emit(std::move(reused));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): reason, then trigger.
void RunCore::cleanup_skip_locked(std::string& why, std::string& trigger) const {
  const bool always =
      plan_.phase(PhaseKind::Cleanup)->options.cleanup_trigger == CleanupTrigger::Always;
  // A rerun of Cleanup runs it whatever the source's outcome; a rerun of Finalize does not.
  const bool rerun_cleanup = rerun_.has_value() && rerun_->phase == PhaseKind::Cleanup;
  if (rerun_.has_value() && !rerun_cleanup) {
    why = "only phase " + phase_name(rerun_->phase) + " is rerun";
    trigger = "rerun";
  } else if (!rerun_cleanup && !stopped_ && !always) {
    why = "no phase failed and the run was not canceled";
    trigger = "plan";
  } else if (cancel_reason_ == CancelReason::Shutdown) {
    why = "the engine is shutting down";
    trigger = "shutdown";
  } else if (skip_condition_locked(PhaseKind::Cleanup, nullptr, why)) {
    trigger = "condition";
  }
}

void RunCore::drive() {
  announce_start();
  for (const PhaseKind kind : kWorkPhases) {
    // A rerun executes its one phase; the ones before it are reused.
    if (plan_.phase(kind) == nullptr || (rerun_.has_value() && kind != rerun_->phase)) {
      continue;
    }
    std::string why;
    std::string trigger;
    {
      const std::scoped_lock lock(mutex_);
      if (cancel_requested_) {
        why = "the run was canceled";
        trigger = trigger_of(cancel_reason_);
        stopped_ = true;
        if (!failed_phase_.has_value() && root_cause_.ok()) {
          run_canceled_ = true;
          root_cause_ =
              Status(StatusCode::Cancelled,
                     "run " + std::to_string(id_) + " canceled before phase " + phase_name(kind));
        }
      } else if (stopped_) {
        why = failed_phase_.has_value() ? "phase " + phase_name(*failed_phase_) + " did not succeed"
                                        : std::string("an earlier phase did not succeed");
        trigger = "failure";
      } else if (skip_condition_locked(kind, nullptr, why)) {
        trigger = "condition";
      }
    }
    if (!trigger.empty()) {
      skip(kind, why, trigger);
      continue;
    }
    execute_phase(kind);
  }
  discard_deployed();
  if (plan_.phase(PhaseKind::Cleanup) != nullptr) {
    std::string why;
    std::string trigger;
    {
      const std::scoped_lock lock(mutex_);
      cleanup_skip_locked(why, trigger);
    }
    if (!trigger.empty()) {
      skip(PhaseKind::Cleanup, why, trigger);
    } else {
      execute_phase(PhaseKind::Cleanup);
    }
  }
  finish();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): phase, reason, trigger.
void RunCore::skip(PhaseKind kind, const std::string& why, const std::string& trigger) {
  if (deployed_.has_value() && deployed_->kind == kind) {
    discard_deployed();
  }
  {
    const std::scoped_lock lock(mutex_);
    PhaseResult& result = results_[phase_index(kind)];
    result.state = PhaseState::Skipped;
    result.detail = why;
    cv_.notify_all();
  }
  RunEvent event = make_event(RunEventKind::PhaseSkipped, kind);
  event.state = PhaseState::Skipped;
  event.trigger = trigger;
  event.detail = why;
  emit(std::move(event));
}

void RunCore::execute_phase(PhaseKind kind) {
  // Phase activation (FR-EXEC-004): domains inactive in `kind` park, before its graph is
  // instantiated; the previous phase's instance was destroyed when its attempt returned.
  engine_->domain_phases().move(held_phase_, kind);
  held_phase_ = kind;
  const PhasePlan& phase = *plan_.phase(kind);
  const std::uint32_t max_attempts = phase.repeatable ? phase.options.max_retries + 1 : 1;
  for (std::uint32_t attempt = 1;; ++attempt) {
    Attempt outcome = run_attempt(kind, attempt);
    if (!outcome.status.ok() && !outcome.canceled && canceled_since_entry()) {
      // A cancel reached the attempt after its token already held another reason (e.g.
      // a timeout), or after its graph run ended: it still ends the phase.
      outcome.canceled = true;
      outcome.trigger = "cancel";
      outcome.status = Status(StatusCode::Cancelled, "phase " + phase_name(kind) +
                                                         " canceled: " + outcome.status.message());
    }
    if (outcome.status.ok()) {
      std::vector<std::string> artifacts;
      {
        const std::scoped_lock lock(mutex_);
        PhaseResult& result = results_[phase_index(kind)];
        result.state = PhaseState::Succeeded;
        result.ended_ns = monotonic_ns();
        artifacts = artifact_labels(result.artifacts);
        cv_.notify_all();
      }
      RunEvent event = make_event(RunEventKind::PhaseSucceeded, kind);
      event.state = PhaseState::Succeeded;
      event.attempt = attempt;
      event.trigger = "plan";
      event.artifacts = std::move(artifacts);
      emit(std::move(event));
      return;
    }
    if (outcome.canceled) {
      end_phase(kind, PhaseState::Canceled, outcome.status, outcome.trigger, {});
      return;
    }
    const bool stopping = stop_requested();
    if (outcome.retryable && attempt < max_attempts && !stopping) {
      RunEvent event = make_event(RunEventKind::PhaseRetry, kind);
      event.state = phase_state(kind);
      event.attempt = attempt;
      event.trigger = outcome.trigger;
      event.error = outcome.status;
      event.detail = "attempt " + std::to_string(attempt + 1) + " of " +
                     std::to_string(max_attempts) + " follows";
      emit(std::move(event));
      if (sleep_unless_canceled(phase.options.retry_delay_ns)) {
        end_phase(kind, PhaseState::Canceled,
                  Status(StatusCode::Cancelled, "phase " + phase_name(kind) +
                                                    " canceled before attempt " +
                                                    std::to_string(attempt + 1)),
                  "cancel", {});
        return;
      }
      if (!stop_requested()) {
        continue;
      }
    }
    std::string detail;
    std::string trigger = outcome.trigger;
    if (outcome.retryable && attempt < max_attempts && stop_requested()) {
      // stop_phase() asked the phase to end: no further attempt.
      detail = "not retried: stop_phase() was requested";
      trigger = "stop";
    } else if (outcome.retryable && !phase.repeatable && phase.options.max_retries > 0) {
      detail = "not retried: the phase is not repeatable";
      trigger = "retry-policy";
    }
    end_phase(kind, PhaseState::Failed, outcome.status, trigger, detail);
    return;
  }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void RunCore::end_phase(PhaseKind kind, PhaseState state, const Status& status,
                        const std::string& trigger, const std::string& detail) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  std::uint32_t attempts = 0;
  {
    const std::scoped_lock lock(mutex_);
    PhaseResult& result = results_[phase_index(kind)];
    result.state = state;
    result.status = status;
    if (!detail.empty()) {
      result.detail = detail;
    }
    result.ended_ns = monotonic_ns();
    attempts = result.attempts;
    if (kind != PhaseKind::Cleanup) {
      stopped_ = true;
      if (!failed_phase_.has_value()) {
        failed_phase_ = kind;
        root_cause_ = status;
      }
    }
    cv_.notify_all();
  }
  RunEvent event = make_event(
      state == PhaseState::Canceled ? RunEventKind::PhaseCanceled : RunEventKind::PhaseFailed,
      kind);
  event.state = state;
  event.attempt = attempts;
  event.trigger = trigger;
  event.error = status;
  event.detail = detail;
  emit(std::move(event));
}

bool RunCore::sleep_unless_canceled(std::int64_t delay_ns) {
  std::unique_lock lock(mutex_);
  // Any cancel() since the attempt was entered cancels the phase (a cancel before Cleanup
  // was entered does not cancel Cleanup, so the run-level flag alone does not tell). A
  // stop_phase() ends the wait too: the caller then does not retry.
  const auto woken = [this] { return cancel_count_ != attempt_cancels_ || stop_requested_; };
  if (delay_ns > 0) {
    (void)wait_until(cv_, lock, saturating_add(monotonic_ns(), delay_ns), woken);
  }
  return cancel_count_ != attempt_cancels_;
}

bool RunCore::canceled_since_entry() const {
  const std::scoped_lock lock(mutex_);
  return cancel_count_ != attempt_cancels_;
}

RunCore::Attempt RunCore::classify(PhaseKind kind, const Status& status,
                                   const PhaseServices& services, bool stop_requested,
                                   const GraphRun& graph) const {
  Attempt attempt;
  attempt.status = status;
  switch (services.cancel_reason()) {
    case CancelReason::User:
    case CancelReason::Shutdown:
      attempt.canceled = true;
      attempt.retryable = false;
      attempt.trigger = trigger_of(services.cancel_reason());
      if (status.code() != StatusCode::Cancelled) {
        attempt.status = Status(StatusCode::Cancelled,
                                "phase " + phase_name(kind) + " canceled: " + status.message());
      }
      return attempt;
    case CancelReason::Timeout:
      attempt.trigger = "timeout";
      attempt.status =
          Status(StatusCode::DeadlineExceeded,
                 "phase " + phase_name(kind) + " exceeded its timeout of " +
                     std::to_string(plan_.phase(kind)->options.timeout_ns / 1'000'000) + " ms");
      return attempt;
    case CancelReason::None:
      break;
  }
  if (stop_requested && (graph.state == RunState::Cancelled || graph.state == RunState::Aborted)) {
    // stop_phase() escalated past its graceful timeout.
    attempt.canceled = true;
    attempt.retryable = false;
    attempt.trigger = "stop";
    return attempt;
  }
  attempt.trigger = "failure";
  return attempt;
}

RunCore::Entry RunCore::take_entry(PhaseKind kind, std::uint32_t attempt) {
  Entry entry;
  if (attempt == 1 && deployed_.has_value() && deployed_->kind == kind) {
    Deployed deployed = std::move(*deployed_);
    deployed_.reset();
    entry.services = std::move(deployed.services);
    entry.instance = std::move(deployed.instance);
    entry.graph = std::move(deployed.graph);
    entry.packets = std::move(deployed.inputs);
    entry.versions = std::move(deployed.versions);
    return entry;
  }
  std::shared_ptr<const PreparedRunContext> context = prepared();
  Result<Inputs> inputs = resolve_inputs(kind, attempt, nullptr, context);
  if (!inputs.ok()) {
    entry.error = inputs.status();
    return entry;
  }
  Result<GraphRevision> graph = phase_graph(kind, context);
  if (!graph.ok()) {
    entry.error = graph.status();
    return entry;
  }
  entry.graph = std::move(graph).value();
  entry.services = std::make_shared<PhaseServices>(std::move(inputs->setup));
  entry.packets = std::move(inputs->packets);
  entry.versions = std::move(inputs->versions);
  return entry;
}

void RunCore::enter(PhaseKind kind, std::uint32_t attempt, const Entry& entry) {
  const PhasePlan& phase = *plan_.phase(kind);
  {
    const std::scoped_lock lock(mutex_);
    current_ = kind;
    current_mode_ = phase.options.mode;
    current_services_ = entry.services;
    current_instance_ = nullptr;
    graph_running_ = false;
    attempt_cancels_ = cancel_count_;
    if (attempt == 1) {
      // A stop requested during an earlier attempt of this phase stays in force.
      stop_requested_ = false;
    }
    if (entry.services != nullptr && cancel_requested_ && kind != PhaseKind::Cleanup) {
      entry.services->request_cancel(cancel_reason_);
    }
    PhaseResult& result = results_[phase_index(kind)];
    result.state = PhaseState::Preparing;
    result.attempts = attempt;
    if (attempt == 1) {
      result.started_ns = monotonic_ns();
    }
    cv_.notify_all();
  }
  RunEvent event = make_event(RunEventKind::PhaseEntered, kind);
  event.state = PhaseState::Preparing;
  event.attempt = attempt;
  event.trigger = attempt == 1 ? "plan" : "retry";
  event.inputs.push_back("plan " + plan_.name() + "@" + std::to_string(plan_.revision()));
  const GraphRevision& graph = entry.graph.has_value() ? *entry.graph : phase.graph;
  event.inputs.push_back("graph " + graph.name() + "@" + std::to_string(graph.revision()));
  if (graph.revision() != phase.graph.revision()) {
    const std::shared_ptr<const PreparedRunContext> context = prepared();
    event.inputs.push_back("devices " + phase.options.device_template + " (" +
                           std::to_string(context != nullptr ? context->devices.size() : 0) +
                           " from Prepare)");
  }
  event.inputs.insert(event.inputs.end(), entry.versions.begin(), entry.versions.end());
  emit(std::move(event));
}

RunCore::Attempt RunCore::run_attempt(PhaseKind kind, std::uint32_t attempt) {
  const PhasePlan& phase = *plan_.phase(kind);
  Entry entry = take_entry(kind, attempt);
  enter(kind, attempt, entry);
  if (!entry.error.ok()) {
    // Bindings cannot change between attempts: not retried.
    Attempt failed;
    failed.status = entry.error;
    failed.retryable = false;
    return failed;
  }
  const std::shared_ptr<PhaseServices>& services = entry.services;
  std::shared_ptr<InstanceCore>& instance = entry.instance;
  // Set whenever entry.error is OK.
  const GraphRevision& revision = entry.graph.has_value() ? *entry.graph : phase.graph;
  if (instance == nullptr) {
    Result<std::shared_ptr<InstanceCore>> created =
        engine_->instantiate(revision, services, instance_options(revision));
    if (!created.ok()) {
      if (engine_->shutting_down()) {
        services->request_cancel(CancelReason::Shutdown);
      }
      services->close();
      rollback(kind, attempt, *services);
      return classify(kind, created.status(), *services, false, GraphRun{});
    }
    instance = std::move(created).value();
  }
  const auto destroy = [this, &instance] {
    {
      const std::scoped_lock lock(mutex_);
      current_instance_ = nullptr;
      graph_running_ = false;
    }
    instance->destroy_nodes();
    instance.reset();
  };
  if (services->cancel_requested()) {
    destroy();
    services->close();
    rollback(kind, attempt, *services);
    return classify(kind, Status(StatusCode::Cancelled, "canceled while preparing"), *services,
                    false, GraphRun{});
  }
  set_state(kind, PhaseState::Ready, "plan");
#ifdef FE_HAVE_DEBUG
  std::shared_ptr<DebugCore> debug;
  bool stopping = false;
#endif
  {
    const std::scoped_lock lock(mutex_);
    current_instance_ = instance.get();
    if (services->cancel_requested()) {
      instance->cancel();
    }
    // Read with current_instance_ set: a session opened after this attaches by itself.
#ifdef FE_HAVE_DEBUG
    debug = debug_ != nullptr && !debug_->closed() ? debug_ : nullptr;
    stopping = stop_requested_;
#endif
  }
#ifdef FE_HAVE_DEBUG
  if (debug != nullptr) {
    (void)instance->attach_debug(debug);  // a Run's instances are never debugged otherwise
  }
  if (debug != nullptr && !stopping) {
    // A Phase breakpoint or step holds the driver here, before the graph run starts.
    Event context;
    context.graph = phase.graph.name();
    context.plan_run_id = id_;
    context.phase = kind;
    debug->phase_gate(kind, context, [this] {
      const std::scoped_lock lock(mutex_);
      return stop_requested_;
    });
  }
#endif
  set_state(kind, PhaseState::Running, "plan");
  GraphRun graph = run_graph(kind, *instance, *services, std::move(entry.packets));
  bool stop_requested = false;
  {
    const std::scoped_lock lock(mutex_);
    current_instance_ = nullptr;
    graph_running_ = false;
    stop_requested = stop_requested_;
    PhaseResult& result = results_[phase_index(kind)];
    result.graph_state = graph.state;
    result.stop_mode = graph.stop_mode;
    result.stats = graph.stats;
  }
  report_freeze(kind, attempt, *services);
  Status status = graph.status;
  if (status.ok() && services->cancel_requested()) {
    status = Status(StatusCode::Cancelled, "canceled after the graph run");
  }
  if (status.ok()) {
    set_state(kind, PhaseState::Draining, "plan");
    status = commit(kind, *services, graph);
  } else {
    services->close();
  }
  destroy();
  if (status.ok()) {
    return {};
  }
  if (services->freeze_record().frozen) {
    // The freeze completed but the attempt did not commit: its exports and State Snapshot
    // are rolled back with it.
    RunEvent event = make_event(RunEventKind::FreezeAborted, kind);
    event.state = phase_state(kind);
    event.attempt = attempt;
    event.trigger =
        services->cancel_requested() ? trigger_of(services->cancel_reason()) : "failure";
    event.error = status;
    event.detail = "the phase did not commit the freeze";
    emit(std::move(event));
  }
  rollback(kind, attempt, *services);
  return classify(kind, status, *services, stop_requested, graph);
}

RunCore::GraphRun RunCore::run_single_shot(const PhaseOptions& options, InstanceCore& instance,
                                           PhaseServices& services,
                                           std::map<std::string, std::vector<Packet>> inputs) {
  GraphRun out;
  std::mutex watch_mutex;
  std::condition_variable watch_cv;
  bool finished = false;
  std::thread watchdog;
  if (options.timeout_ns > 0) {
    const std::int64_t deadline = saturating_add(monotonic_ns(), options.timeout_ns);
    watchdog = std::thread([&, deadline] {
      std::unique_lock lock(watch_mutex);
      if (!wait_until(watch_cv, lock, deadline, [&finished] { return finished; })) {
        services.request_cancel(CancelReason::Timeout);
        instance.cancel();
      }
    });
  }
  SingleShotRequest request;
  request.inputs = std::move(inputs);
  request.max_output_packets = options.max_output_packets;
  Result<SingleShotResult> result = instance.run_single_shot(std::move(request));
  if (watchdog.joinable()) {
    {
      const std::scoped_lock lock(watch_mutex);
      finished = true;
    }
    watch_cv.notify_all();
    watchdog.join();
  }
  if (result.ok()) {
    out.state = RunState::Completed;
    out.stats = result->stats;
    out.outputs = std::move(result->outputs);
  } else {
    out.status = result.status();
    const bool cancelled = out.status.code() == StatusCode::Cancelled;
    out.state = cancelled ? RunState::Cancelled : RunState::Failed;
    out.stop_mode = cancelled ? StopMode::Immediate : StopMode::Abort;
  }
  return out;
}

RunCore::GraphRun RunCore::run_graph(PhaseKind kind, InstanceCore& instance,
                                     PhaseServices& services,
                                     std::map<std::string, std::vector<Packet>> inputs) {
  const PhaseOptions& options = plan_.phase(kind)->options;
  GraphRun out;
  if (options.mode == RunMode::SingleShot) {
    return run_single_shot(options, instance, services, std::move(inputs));
  }
  RunOptions run;
  run.mode = options.mode;
  run.inputs = std::move(inputs);
  run.max_output_packets = options.max_output_packets;
  const Status started = instance.start(std::move(run));
  if (!started.ok()) {
    out.status = started;
    out.state = RunState::Failed;
    out.stop_mode = StopMode::Abort;
    return out;
  }
  {
    const std::scoped_lock lock(mutex_);
    graph_running_ = true;
    if (stop_requested_) {
      (void)instance.stop(StopRequest::graceful(stop_timeout_ns_));
    }
  }
  if (phase_state(kind) != PhaseState::Draining && stop_requested()) {
    set_state(kind, PhaseState::Draining, "stop");
  }
  const std::int64_t deadline =
      options.timeout_ns > 0 ? saturating_add(monotonic_ns(), options.timeout_ns) : kNever;
  Result<RunResult> result = instance.wait(
      deadline == kNever ? kWaitForever : std::max<std::int64_t>(0, deadline - monotonic_ns()));
  if (!result.ok() && result.status().code() == StatusCode::DeadlineExceeded) {
    services.request_cancel(CancelReason::Timeout);
    (void)instance.stop(StopRequest::abort());
    instance.cancel();  // reaches a Finalize freeze, which no stop can
    result = instance.wait(kWaitForever);
  }
  if (!result.ok()) {
    out.status = result.status();
    out.state = RunState::Failed;
    out.stop_mode = StopMode::Abort;
    return out;
  }
  out.status = result->status;
  out.state = result->state;
  out.stop_mode = result->stop_mode;
  out.stats = result->stats;
  out.outputs = std::move(result->outputs);
  return out;
}

bool RunCore::stop_requested() const {
  const std::scoped_lock lock(mutex_);
  return stop_requested_;
}

bool RunCore::bind_input(const PhaseBinding& binding, const PhaseResult& producer, Inputs& inputs) {
  if (producer.state != PhaseState::Succeeded) {
    return false;
  }
  switch (binding.kind) {
    case BindingKind::Value: {
      const auto it = producer.values.find(binding.source);
      if (it == producer.values.end()) {
        return false;
      }
      inputs.setup.input_values.insert_or_assign(binding.target, it->second);
      inputs.versions.push_back("value " + binding.target);
      return true;
    }
    case BindingKind::Artifact: {
      const auto it = producer.artifacts.find(binding.source);
      if (it == producer.artifacts.end()) {
        return false;
      }
      inputs.setup.input_artifacts.insert_or_assign(binding.target, it->second);
      inputs.versions.push_back("artifact " + binding.target + "#" +
                                std::to_string(it->second.info().id));
      return true;
    }
    case BindingKind::Packets: {
      std::vector<Packet>& packets = inputs.packets[binding.target];
      const auto it = producer.outputs.find(binding.source);
      if (it != producer.outputs.end()) {
        for (const PacketRef& packet : it->second) {
          packets.push_back(*packet);  // shares the payload buffers
        }
      }
      inputs.versions.push_back("packets " + binding.target + " (" +
                                std::to_string(packets.size()) + ")");
      return true;
    }
  }
  return false;
}

Status RunCore::bind_previous_run(const PhaseBinding& binding, Inputs& inputs,
                                  const Result<Artifact>* by_handle) {
  Result<Artifact> found =
      by_handle != nullptr
          ? *by_handle
          : engine_->catalog()->latest(binding.source, binding.from, binding.artifact_type,
                                       binding.schema_version, binding.storage, id_);
  // A binding by handle holds its reference already (CatalogCore::bind_handle()).
  const bool held =
      found.ok() && (by_handle != nullptr || engine_->catalog()->retain(found->info().id).ok());
  if (!held) {
    if (!binding.required) {
      return {};
    }
    return failed_precondition_error(
        "phase " + phase_name(binding.to) + ": required cross-Run binding " +
        binding_label(binding) + " is unavailable: " +
        (found.ok() ? "artifact #" + std::to_string(found->info().id) + " was removed meanwhile"
                    : found.status().message()));
  }
  if (by_handle == nullptr) {
    retained_.push_back(found->info().id);
  }
  const ArtifactInfo& info = found->info();
  inputs.versions.push_back("artifact " + binding.target + "#" + std::to_string(info.id) +
                            (info.origin.empty() ? " (run " + std::to_string(info.run_id) + ")"
                                                 : " (from " + info.origin + ")"));
  inputs.setup.input_artifacts.insert_or_assign(binding.target, *std::move(found));
  return {};
}

std::map<std::string, Result<Artifact>> RunCore::bind_handles(PhaseKind kind) {
  std::map<std::string, Result<Artifact>> out;
  for (const PhaseBinding& binding : plan_.bindings()) {
    if (binding.to == kind && binding.cross_run && !binding.handle.empty()) {
      Result<Artifact> bound = engine_->catalog()->bind_handle(binding);
      if (bound.ok()) {
        retained_.push_back(bound->info().id);
      }
      out.insert_or_assign(binding.target, std::move(bound));
    }
  }
  return out;
}

std::shared_ptr<const FreezePoint> RunCore::snapshot_locked(PhaseKind kind,
                                                            const Overrides* overrides) const {
  if (kind != PhaseKind::Finalize && kind != PhaseKind::Cleanup) {
    return nullptr;
  }
  const PhaseResult& main = result_locked(PhaseKind::Main, overrides);
  return main.freeze.has_value() ? std::make_shared<const FreezePoint>(*main.freeze) : nullptr;
}

Result<RunCore::Inputs> RunCore::resolve_inputs(
    PhaseKind kind, std::uint32_t attempt, const Overrides* overrides,
    std::shared_ptr<const PreparedRunContext> prepared) {
  Inputs inputs;
  PhaseSetup& setup = inputs.setup;
  setup.run_id = id_;
  setup.plan_revision = plan_.revision();
  setup.phase = kind;
  setup.attempt = attempt;
  setup.options = &plan_.phase(kind)->options;
  setup.artifact_directory = engine_->artifact_directory();
  if (kind != PhaseKind::Prepare) {
    setup.prepared = std::move(prepared);
  }
  const auto request = request_.inputs.find(kind);
  if (request != request_.inputs.end()) {
    inputs.packets = request->second;
  }
  // Resolved before mutex_ is taken: another engine's artifact may be fetched over the network.
  const std::map<std::string, Result<Artifact>> by_handle = bind_handles(kind);
  const std::scoped_lock lock(mutex_);
  if (kind == PhaseKind::Cleanup) {
    setup.failure = root_cause_;
  }
  setup.snapshot = snapshot_locked(kind, overrides);
  for (const PhaseBinding& binding : plan_.bindings()) {
    if (binding.to != kind) {
      continue;
    }
    if (binding.cross_run) {
      const auto bound = by_handle.find(binding.target);
      FE_RETURN_IF_ERROR(
          bind_previous_run(binding, inputs, bound != by_handle.end() ? &bound->second : nullptr));
      continue;
    }
    const PhaseResult& producer = result_locked(binding.from, overrides);
    const bool bound = bind_input(binding, producer, inputs);
    if (!bound && binding.required) {
      return failed_precondition_error("phase " + phase_name(kind) + ": required binding " +
                                       binding_label(binding) + " is unavailable (phase " +
                                       phase_name(binding.from) + " is " +
                                       std::string(phase_state_name(producer.state)) + ")");
    }
  }
  return inputs;
}

Status RunCore::commit(PhaseKind kind, PhaseServices& services, GraphRun& graph) {
  services.close();
  FE_RETURN_IF_ERROR(services.validate());
  FE_ASSIGN_OR_RETURN(StagedOutputs staged, services.stage(*engine_->catalog()));
  std::shared_ptr<const PreparedRunContext> prepared;
  if (kind == PhaseKind::Prepare) {
    PhaseResult candidate;
    candidate.phase = kind;
    candidate.state = PhaseState::Succeeded;
    candidate.values = staged.values;
    candidate.artifacts = staged.artifacts;
    candidate.outputs = graph.outputs;
    prepared = services.build_prepared(staged);
    std::optional<PhaseKind> next;
    {
      const std::scoped_lock lock(mutex_);
      next = next_phase_after_prepare_locked(candidate);
    }
    if (next.has_value()) {
      const Status deployed = deploy_next(*next, candidate, prepared);
      if (!deployed.ok()) {
        if (engine_->shutting_down()) {
          services.request_cancel(CancelReason::Shutdown);
        }
        return deployed;
      }
    }
  }
  // A cancel, or the catalog failing to register (and index) the artifacts, rolls the phase
  // back.
  Status registered = register_artifacts(kind, services, staged);
  if (!registered.ok()) {
    return registered;
  }
  // Commit point: from here on the phase succeeds.
  services.mark_committed();
  {
    const std::scoped_lock lock(mutex_);
    PhaseResult& result = results_[phase_index(kind)];
    result.values = staged.values;
    result.artifacts = staged.artifacts;
    result.outputs = std::move(graph.outputs);
    if (kind == PhaseKind::Prepare) {
      prepared_ = prepared;
    }
  }
  const FreezeRecord freeze = services.freeze_record();
  if (freeze.frozen) {
    {
      const std::scoped_lock lock(mutex_);
      results_[phase_index(kind)].freeze = freeze.point;
    }
    hold_snapshot(freeze.point.snapshot_location);
    RunEvent event = make_event(RunEventKind::FreezeCommitted, kind);
    event.state = PhaseState::Draining;
    event.attempt = services.attempt();
    event.trigger = "plan";
    for (const auto& entry : staged.artifacts) {
      if (entry.second.info().freeze.has_value()) {
        event.artifacts.push_back(entry.first + "#" + std::to_string(entry.second.info().id));
      }
    }
    event.detail = "State Snapshot at '" + freeze.point.snapshot_location + "'";
    emit(std::move(event));
  }
  if (kind == PhaseKind::Prepare) {
    RunEvent event = make_event(RunEventKind::PrepareCommitted, kind);
    event.state = PhaseState::Draining;
    event.attempt = services.attempt();
    event.trigger = "plan";
    event.artifacts = artifact_labels(staged.artifacts);
    event.detail = std::to_string(prepared->devices.size()) + " device(s), " +
                   std::to_string(prepared->values.size()) + " value(s)";
    if (deployed_.has_value()) {
      event.detail += "; phase " + phase_name(deployed_->kind) + " deployed";
    }
    emit(std::move(event));
  }
  return {};
}

void RunCore::report_freeze(PhaseKind kind, std::uint32_t attempt, const PhaseServices& services) {
  const FreezeRecord freeze = services.freeze_record();
  if (!freeze.attempted) {
    return;
  }
  const FreezePoint& point = freeze.point;
  std::string where = "barrier " + std::to_string(point.barrier_id) + " of graph " + point.graph +
                      "@" + std::to_string(point.graph_revision) + ", config epoch " +
                      std::to_string(point.config_epoch) + ", membership epoch " +
                      std::to_string(point.membership_epoch) + "; participants:";
  for (const std::string& participant : point.participants) {
    where += " " + participant;
  }
  if (freeze.prepared) {
    RunEvent event = make_event(RunEventKind::FreezePrepared, kind);
    event.state = phase_state(kind);
    event.attempt = attempt;
    event.trigger = "plan";
    event.detail = where;
    emit(std::move(event));
  }
  if (!freeze.frozen) {
    RunEvent event = make_event(RunEventKind::FreezeAborted, kind);
    event.state = phase_state(kind);
    event.attempt = attempt;
    event.trigger = services.cancel_requested() ? trigger_of(services.cancel_reason()) : "failure";
    event.error = freeze.error;
    event.detail = where;
    emit(std::move(event));
  }
}

Status RunCore::deploy_next(PhaseKind next, const PhaseResult& candidate,
                            const std::shared_ptr<const PreparedRunContext>& prepared) {
  const std::string what =
      "Prepare commit check: phase " + phase_name(next) + " is not deployable: ";
  Overrides overrides{};
  overrides[phase_index(PhaseKind::Prepare)] = &candidate;
  Result<Inputs> inputs = resolve_inputs(next, 1, &overrides, prepared);
  if (!inputs.ok()) {
    // A binding from a phase other than Prepare is unavailable: that phase fails on its
    // own when it is entered; it is not Prepare's failure.
    return {};
  }
  Result<GraphRevision> graph = phase_graph(next, prepared);
  if (!graph.ok()) {
    return {graph.status().code(), what + graph.status().message()};
  }
  auto services = std::make_shared<PhaseServices>(std::move(inputs->setup));
  Result<std::shared_ptr<InstanceCore>> created =
      engine_->instantiate(*graph, services, instance_options(*graph));
  if (!created.ok()) {
    services->close();
    rollback(next, 1, *services);
    return {created.status().code(), what + created.status().message()};
  }
  Deployed deployed;
  deployed.kind = next;
  deployed.services = std::move(services);
  deployed.instance = std::move(created).value();
  deployed.graph = std::move(graph).value();
  deployed.inputs = std::move(inputs->packets);
  deployed.versions = std::move(inputs->versions);
  deployed_ = std::move(deployed);
  return {};
}

void RunCore::discard_deployed() {
  if (!deployed_.has_value()) {
    return;
  }
  Deployed deployed = std::move(*deployed_);
  deployed_.reset();
  deployed.instance->destroy_nodes();
  deployed.instance.reset();
  deployed.services->close();
  const RollbackReport report = deployed.services->rollback();
  if (report.actions > 0 || !report.error.ok()) {
    RunEvent event = make_event(RunEventKind::RolledBack, deployed.kind);
    event.state = phase_state(deployed.kind);
    event.attempt = 1;
    event.trigger = "plan";
    event.detail = "discarded the instance deployed by Prepare; " + std::to_string(report.actions) +
                   " rollback action(s)";
    event.error = report.error;
    emit(std::move(event));
  }
}

void RunCore::rollback(PhaseKind kind, std::uint32_t attempt, PhaseServices& services) {
  const RollbackReport report = services.rollback();
  RunEvent event = make_event(RunEventKind::RolledBack, kind);
  event.state = phase_state(kind);
  event.attempt = attempt;
  event.trigger = services.cancel_requested() ? trigger_of(services.cancel_reason()) : "failure";
  event.artifacts = report.discarded;
  event.detail = std::to_string(report.actions) + " rollback action(s)";
  event.error = report.error;
  emit(std::move(event));
}

const PhaseResult& RunCore::result_locked(PhaseKind kind, const Overrides* overrides) const {
  const std::size_t index = phase_index(kind);
  return overrides != nullptr && (*overrides)[index] != nullptr ? *(*overrides)[index]
                                                                : results_[index];
}

bool RunCore::skip_condition_locked(PhaseKind kind, const Overrides* overrides,
                                    std::string& why) const {
  for (const PhaseCondition& condition : plan_.phase(kind)->options.skip_if) {
    const PhaseResult& producer = result_locked(condition.phase, overrides);
    const bool succeeded = producer.state == PhaseState::Succeeded;
    const auto value = producer.values.find(condition.key);
    const bool has_value = succeeded && value != producer.values.end();
    bool holds = false;
    switch (condition.kind) {
      case ConditionKind::PhaseStateIs:
        holds = producer.state == condition.state;
        why = "phase " + phase_name(condition.phase) + " is " +
              std::string(phase_state_name(condition.state));
        break;
      case ConditionKind::ValueEquals:
        holds = has_value && value->second == condition.value;
        why = "value " + phase_name(condition.phase) + "." + condition.key + " matches";
        break;
      case ConditionKind::ValueMissing:
        holds = !has_value;
        why = "value " + phase_name(condition.phase) + "." + condition.key + " is missing";
        break;
    }
    if (holds) {
      return true;
    }
  }
  why.clear();
  return false;
}

std::optional<PhaseKind> RunCore::next_phase_after_prepare_locked(
    const PhaseResult& candidate) const {
  Overrides overrides{};
  overrides[phase_index(PhaseKind::Prepare)] = &candidate;
  // A phase predicted skipped is seen as Skipped by the conditions of the next one.
  PhaseResult skipped;
  skipped.state = PhaseState::Skipped;
  for (const PhaseKind kind : {PhaseKind::Main, PhaseKind::Finalize}) {
    if (plan_.phase(kind) == nullptr) {
      continue;
    }
    std::string why;
    if (!skip_condition_locked(kind, &overrides, why)) {
      return kind;
    }
    skipped.phase = kind;
    overrides[phase_index(kind)] = &skipped;
  }
  return std::nullopt;
}

Status RunCore::register_artifacts(PhaseKind kind, const PhaseServices& services,
                                   const StagedOutputs& staged) {
  if (services.cancel_requested()) {
    discard_deployed();
    return {StatusCode::Cancelled, "phase " + phase_name(kind) + " canceled before its commit"};
  }
  // The Run's references on artifacts that bindings of this plan consume (and on Prepare's)
  // are taken with the registration, so no sweep sees them unreferenced.
  std::vector<std::uint64_t> retained;
  for (const auto& entry : staged.artifacts) {
    const bool bound = std::any_of(
        plan_.bindings().begin(), plan_.bindings().end(), [&](const PhaseBinding& binding) {
          return binding.kind == BindingKind::Artifact && !binding.cross_run &&
                 binding.from == kind && binding.source == entry.first;
        });
    if (bound || kind == PhaseKind::Prepare) {
      retained.push_back(entry.second.info().id);
    }
  }
  Status registered = engine_->catalog()->insert(staged.catalog_entries, retained);
  if (!registered.ok()) {
    discard_deployed();
    return registered;
  }
  retained_.insert(retained_.end(), retained.begin(), retained.end());
  if (!staged.catalog_entries.empty()) {
    (void)engine_->catalog()->sweep();
  }
  return registered;
}

RunOutcome RunCore::compute_outcome_locked() const {
  if (failed_phase_.has_value()) {
    if (results_[phase_index(*failed_phase_)].state == PhaseState::Canceled) {
      return RunOutcome::Canceled;
    }
    switch (*failed_phase_) {
      case PhaseKind::Prepare:
        return RunOutcome::PrepareFailed;
      case PhaseKind::Main:
        return RunOutcome::MainFailed;
      case PhaseKind::Finalize:
        return plan_.phase(PhaseKind::Main) != nullptr &&
                       results_[phase_index(PhaseKind::Main)].state == PhaseState::Succeeded
                   ? RunOutcome::MainSucceededFinalizeFailed
                   : RunOutcome::FinalizeFailed;
      case PhaseKind::Cleanup:
        break;
    }
  }
  return run_canceled_ ? RunOutcome::Canceled : RunOutcome::Succeeded;
}

void RunCore::hold_snapshot(const std::string& location) {
  // The snapshot was written moments ago, so a refusal means it was removed meanwhile: there is
  // nothing to hold then.
  if (engine_->snapshots().hold(location).ok()) {
    held_snapshots_.push_back(location);
  }
}

Status RunCore::retain_rerun_artifacts() {
  if (!rerun_.has_value()) {
    return {};
  }
  const RerunSeed& seed = *rerun_;
  CatalogCore& catalog = *engine_->catalog();
  Status status;
  for (const PhaseBinding& binding : plan_.bindings()) {
    if (binding.to != seed.phase || binding.kind != BindingKind::Artifact || binding.cross_run) {
      continue;
    }
    const PhaseResult& producer = seed.results[phase_index(binding.from)];
    const auto bound = producer.artifacts.find(binding.source);
    if (bound == producer.artifacts.end()) {
      continue;
    }
    const ArtifactInfo& info = bound->second.info();
    const std::string label = "artifact " + info.name + "#" + std::to_string(info.id);
    if (info.type != binding.artifact_type || info.schema_version != binding.schema_version ||
        info.storage != binding.storage) {
      status = failed_precondition_error(label + " does not have the contract of binding " +
                                         binding_label(binding));
    } else if (const Result<CatalogEntry> entry = catalog.entry(info.id); !entry.ok()) {
      status = failed_precondition_error(label + " was released or expired");
    } else if (entry->info.state != ArtifactState::Ok) {
      status = failed_precondition_error(
          label + " is " + std::string(artifact_state_name(entry->info.state)) +
          (entry->info.problem.empty() ? "" : ": " + entry->info.problem));
    } else if (!catalog.retain(info.id).ok()) {
      status = failed_precondition_error(label + " was released or expired meanwhile");
    } else {
      retained_.push_back(info.id);
    }
    if (!status.ok()) {
      break;
    }
  }
  return status;
}

Status RunCore::bind_rerun() {
  Status status = retain_rerun_artifacts();
  std::string snapshot;
  if (rerun_.has_value()) {
    const std::optional<FreezePoint>& freeze = rerun_->results[phase_index(PhaseKind::Main)].freeze;
    snapshot = freeze.has_value() ? freeze->snapshot_location : std::string();
  }
  if (status.ok() && !snapshot.empty()) {
    status = engine_->snapshots().hold(snapshot);
    if (status.ok()) {
      held_snapshots_.push_back(snapshot);
    }
  }
  if (!status.ok()) {
    // Nothing stays taken: a failed hold took no snapshot.
    for (const std::uint64_t id : retained_) {
      engine_->catalog()->release(id);
    }
    retained_.clear();
  }
  return status;
}

void RunCore::finish() {
  discard_deployed();
  engine_->domain_phases().move(held_phase_, std::nullopt);
  held_phase_.reset();
  for (const std::uint64_t id : retained_) {
    engine_->catalog()->release(id);
  }
  retained_.clear();
  // A pending Engine::release_snapshot() removes its records with the last hold.
  Status snapshot_release;
  for (const std::string& location : held_snapshots_) {
    const Status released = engine_->snapshots().unhold(location);
    if (!released.ok() && snapshot_release.ok()) {
      snapshot_release = released;
    }
  }
  held_snapshots_.clear();
  bool succeeded = false;
  {
    const std::scoped_lock lock(mutex_);
    succeeded = compute_outcome_locked() == RunOutcome::Succeeded;
  }
  if (succeeded) {
    engine_->catalog()->settle_run(id_);
  } else {
    engine_->catalog()->remove_for_failed_run(id_);
  }
  RunEvent event = make_event(RunEventKind::RunFinished, std::nullopt);
  {
    const std::scoped_lock lock(mutex_);
    result_.run_id = id_;
    result_.plan_revision = plan_.revision();
    result_.outcome = compute_outcome_locked();
    result_.status = root_cause_;
    result_.failed_phase = failed_phase_;
    result_.cleanup_status = results_[phase_index(PhaseKind::Cleanup)].status;
    result_.prepared = prepared_;
    if (rerun_.has_value()) {
      result_.rerun_of = rerun_->source;
      result_.rerun_phase = rerun_->phase;
    }
#ifdef FE_HAVE_DEBUG
    result_.debug_tainted = debug_tainted_ || (debug_ != nullptr && debug_->tainted());
#endif
    for (const PhaseKind kind : plan_.phases()) {
      result_.phases.push_back(results_[phase_index(kind)]);
      result_.debug_tainted =
          result_.debug_tainted || results_[phase_index(kind)].stats.debug_tainted;
    }
    current_.reset();
    current_services_.reset();
    event.trigger = "plan";
    event.detail = "outcome " + std::string(run_outcome_name(result_.outcome));
    if (!snapshot_release.ok()) {
      event.detail += "; releasing the State Snapshot failed: " + snapshot_release.message();
    }
    event.error = root_cause_;
  }
  emit(std::move(event));
  const std::scoped_lock lock(mutex_);
  result_.events = events_;
  done_ = true;
  cv_.notify_all();
}

}  // namespace detail

// ---- Run ----

Run::Run(std::shared_ptr<detail::RunCore> core) noexcept : core_(std::move(core)) {}

Run::~Run() {
  core_->cancel(detail::CancelReason::User);
  core_->join();
}

std::uint64_t Run::id() const noexcept {
  return core_->id();
}

const RunPlan& Run::plan() const noexcept {
  return core_->plan();
}

void Run::cancel() noexcept {
  core_->cancel(detail::CancelReason::User);
}

Result<std::unique_ptr<DebugSession>> Run::open_debug_session() {
#ifdef FE_HAVE_DEBUG
  FE_ASSIGN_OR_RETURN(std::shared_ptr<detail::DebugCore> core, core_->open_debug());
  core->publish_opened();
  return std::unique_ptr<DebugSession>(new DebugSession(std::move(core)));
#else
  return Status(StatusCode::Unimplemented, "this build has no debug support (FE_WITH_DEBUG=OFF)");
#endif
}

Status Run::stop_phase(std::int64_t timeout_ns) {
  return core_->stop_phase(timeout_ns);
}

PhaseState Run::phase_state(PhaseKind kind) const {
  return core_->phase_state(kind);
}

std::optional<PhaseKind> Run::current_phase() const {
  return core_->current_phase();
}

RunPhaseMetrics Run::phase_metrics() const {
  return core_->phase_metrics();
}

RunOutcome Run::outcome() const {
  return core_->outcome();
}

bool Run::done() const {
  return core_->done();
}

Result<PhaseState> Run::wait_for_phase_state(PhaseKind kind, PhaseState state,
                                             std::int64_t timeout_ns) {
  return core_->wait_for_phase_state(kind, state, timeout_ns);
}

Result<PlanRunResult> Run::wait(std::int64_t timeout_ns) {
  return core_->wait(timeout_ns);
}

std::vector<RunEvent> Run::events() const {
  return core_->events();
}

std::shared_ptr<const PreparedRunContext> Run::prepared() const {
  return core_->prepared();
}

// ---- Engine entry points ----

namespace {

// Deployment / run config entries name nodes of some phase graph and pass their schema
// (checked before any phase runs, so a typo cannot fail a phase after Prepare's effects).
Status check_run_overlays(const RunPlan& plan, const RunRequest& request) {
  for (const ConfigOverlay* overlay : {&request.deployment.params, &request.run_config}) {
    for (const auto& entry : *overlay) {
      bool found = false;
      for (const PhaseKind kind : plan.phases()) {
        const GraphNode* node = plan.phase(kind)->graph.find_node(entry.first);
        if (node == nullptr) {
          continue;
        }
        found = true;
        FE_RETURN_IF_ERROR(detail::check_layer(node->descriptor.params, entry.second,
                                               "run request: phase " +
                                                   std::string(phase_kind_name(kind)) + ": node '" +
                                                   entry.first + "'"));
      }
      if (!found) {
        return not_found_error("run request: no phase graph has a node '" + entry.first +
                               "' to configure");
      }
    }
  }
  return {};
}

}  // namespace

Result<std::unique_ptr<Run>> Engine::start_run(const RunPlan& plan, RunRequest request) {
  for (const auto& phase_inputs : request.inputs) {
    const PhasePlan* phase = plan.phase(phase_inputs.first);
    if (phase == nullptr) {
      return invalid_argument_error("run request: the plan has no phase " +
                                    std::string(phase_kind_name(phase_inputs.first)));
    }
    for (const auto& input : phase_inputs.second) {
      const auto& names = phase->graph.inputs();
      if (std::none_of(names.begin(), names.end(), [&](const GraphPortBinding& binding) {
            return binding.name == input.first;
          })) {
        return invalid_argument_error("run request: graph '" + phase->graph.name() +
                                      "' has no input named '" + input.first + "'");
      }
      const auto& bindings = plan.bindings();
      if (std::any_of(bindings.begin(), bindings.end(), [&](const PhaseBinding& binding) {
            return binding.kind == BindingKind::Packets && binding.to == phase_inputs.first &&
                   binding.target == input.first;
          })) {
        return invalid_argument_error("run request: input '" + input.first + "' of phase " +
                                      std::string(phase_kind_name(phase_inputs.first)) +
                                      " is fed by a packet binding");
      }
    }
  }
  FE_RETURN_IF_ERROR(check_run_overlays(plan, request));
  auto core = std::make_shared<detail::RunCore>(core_, plan, std::move(request));
  FE_RETURN_IF_ERROR(core_->register_run(core));
  core->start();
  return std::unique_ptr<Run>(new Run(std::move(core)));
}

namespace {

// What a rerun of `phase` of the finished Run that ended as `ended` starts from.
detail::RerunSeed make_rerun_seed(const PlanRunResult& ended, PhaseKind phase) {
  detail::RerunSeed seed;
  seed.source = ended.run_id;
  seed.phase = phase;
  seed.prepared = ended.prepared;
  seed.root_cause = ended.status;
  seed.failed_phase = ended.failed_phase;
  seed.canceled = !ended.failed_phase.has_value() && ended.outcome == RunOutcome::Canceled;
  for (const PhaseResult& result : ended.phases) {
    seed.results[detail::phase_index(result.phase)] = result;
  }
  return seed;
}

// Finalize consumes what Main left: Main, else (a plan without Main) Prepare, must have
// succeeded, or have been skipped by a condition in a Run that succeeded.
Status check_rerun_gate(const std::string& subject, const RunPlan& source_plan,
                        const detail::RerunSeed& seed, RunOutcome outcome) {
  if (seed.phase != PhaseKind::Finalize) {
    return {};
  }
  std::optional<PhaseKind> gate;
  for (const PhaseKind kind : {PhaseKind::Prepare, PhaseKind::Main}) {
    gate = source_plan.phase(kind) != nullptr ? std::optional<PhaseKind>(kind) : gate;
  }
  if (!gate.has_value()) {
    return {};
  }
  const PhaseState state = seed.results[detail::phase_index(*gate)].state;
  const bool skipped_by_condition =
      state == PhaseState::Skipped && outcome == RunOutcome::Succeeded;
  if (state == PhaseState::Succeeded || skipped_by_condition) {
    return {};
  }
  return failed_precondition_error(subject + ": phase " + std::string(phase_kind_name(*gate)) +
                                   " did not succeed (" + std::string(phase_state_name(state)) +
                                   ")");
}

std::string graph_label(const PhasePlan* phase) {
  return phase != nullptr ? "revision " + std::to_string(phase->graph.revision()) : "none";
}

// The phases before `phase` are reused, so `now` must run the graphs `was` ran.
Status check_rerun_graphs(const std::string& subject, const RunPlan& was, const RunPlan& now,
                          PhaseKind phase) {
  for (const PhaseKind kind : {PhaseKind::Prepare, PhaseKind::Main, PhaseKind::Finalize}) {
    if (detail::phase_index(kind) >= detail::phase_index(phase)) {
      break;
    }
    const PhasePlan* before = was.phase(kind);
    const PhasePlan* after = now.phase(kind);
    const bool same = before == nullptr
                          ? after == nullptr
                          : after != nullptr && before->graph.revision() == after->graph.revision();
    if (!same) {
      return failed_precondition_error(
          subject + ": the graph of phase " + std::string(phase_kind_name(kind)) +
          " no longer matches (" + graph_label(before) + " then, " + graph_label(after) + " now)");
    }
  }
  return {};
}

}  // namespace

Result<std::unique_ptr<Run>> Engine::rerun_phase(const Run& source, PhaseKind phase,
                                                 RerunOptions options) {
  if (phase != PhaseKind::Finalize && phase != PhaseKind::Cleanup) {
    return invalid_argument_error("phase " + std::string(phase_kind_name(phase)) +
                                  " cannot be rerun alone: only Finalize and Cleanup can");
  }
  if (source.core_->engine() != core_) {
    return invalid_argument_error("rerun: run " + std::to_string(source.id()) +
                                  " belongs to another engine");
  }
  const RunPlan plan = options.plan.has_value() ? *options.plan : source.plan();
  if (plan.phase(phase) == nullptr) {
    return not_found_error("rerun: plan '" + plan.name() + "' has no phase " +
                           std::string(phase_kind_name(phase)));
  }
  const std::string subject = "rerun of phase " + std::string(phase_kind_name(phase)) + " of run " +
                              std::to_string(source.id());
  if (!source.done()) {
    return failed_precondition_error(subject + ": the run has not finished");
  }
  FE_ASSIGN_OR_RETURN(const PlanRunResult ended, source.core_->wait(0));
  detail::RerunSeed seed = make_rerun_seed(ended, phase);
  FE_RETURN_IF_ERROR(check_rerun_gate(subject, source.plan(), seed, ended.outcome));
  FE_RETURN_IF_ERROR(check_rerun_graphs(subject, source.plan(), plan, phase));
  RunRequest request = source.core_->request();
  request.on_event = std::move(options.on_event);
  auto core = std::make_shared<detail::RunCore>(core_, plan, std::move(request), std::move(seed));
  FE_RETURN_IF_ERROR(core_->register_run(core));
  const Status bound = core->bind_rerun();
  if (!bound.ok()) {
    return Status(bound.code(), subject + ": " + bound.message());
  }
  core->start();
  return std::unique_ptr<Run>(new Run(std::move(core)));
}

Status Engine::release_snapshot(std::string_view location) {
  return core_->snapshots().release(location);
}

Result<PlanRunResult> Engine::run_plan(const RunPlan& plan, RunRequest request) {
  FE_ASSIGN_OR_RETURN(std::unique_ptr<Run> run, start_run(plan, std::move(request)));
  return run->wait(kWaitForever);
}

}  // namespace fe
