// Revision cutover (FR-GRAPH-013) and execution domain updates (FR-CPU-007). See
// flowengine/engine.h "Revision cutover" and docs/cutover.md.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/allocator.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/cpu_placement.h"
#include "internal/domain.h"
#include "internal/engine_core.h"
#include "internal/event_bus.h"
#include "internal/instance.h"
#include "internal/log_context.h"
#include "internal/pool_core.h"
#include "internal/state_services.h"
#include "platform/cpu.h"

namespace fe {
namespace detail {
namespace {

constexpr std::string_view kCutoverBarrier = "fe.cutover";
constexpr std::string_view kGraphInputPrefix = "input:";

// Writes a Cutover or DomainUpdated event with its log line.
void publish_event(const EngineEnvironment& environment, Event event, const std::string& graph) {
  LogRecord record;
  record.level = event.severity;
  record.component = event.component;
  record.message = event.message;
  record.code = event.error.code();
  LogContext context;
  context.graph = graph;
  report(environment.hooks.log_sink_or_default(), environment.events.get(), record, context,
         &event);
}

std::string issues_text(const std::vector<CutoverIssue>& issues) {
  std::string text;
  for (const CutoverIssue& issue : issues) {
    text += text.empty() ? "" : "; ";
    text += issue.message;
  }
  return text;
}

std::string cpu_text(const DomainMetrics& metrics) {
  std::string text = std::to_string(metrics.workers) + " workers, " +
                     std::string(placement_mode_name(metrics.placement));
  if (!metrics.cpu.requested.empty()) {
    text += " " + format_cpu_list(metrics.cpu.requested);
  }
  text += ", effective " + (metrics.cpu.effective.empty() ? std::string("(not queried)")
                                                          : format_cpu_list(metrics.cpu.effective));
  return text;
}

// Drops the packets of `run.inputs` that the old run's graph inputs emitted (a Warm cutover:
// they were processed before the barrier), counting them in `skipped`.
void skip_consumed_inputs(const RunProgress& old_run, RunOptions& run,
                          std::map<std::string, std::uint64_t>& skipped) {
  for (const SourceProgress& source : old_run.sources) {
    if (source.node.compare(0, kGraphInputPrefix.size(), kGraphInputPrefix) != 0) {
      continue;
    }
    const auto it = run.inputs.find(source.node.substr(kGraphInputPrefix.size()));
    if (it == run.inputs.end()) {
      continue;
    }
    std::vector<Packet>& packets = it->second;
    const auto skip =
        static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(source.emitted, packets.size()));
    packets.erase(packets.begin(), packets.begin() + skip);
    skipped[it->first] = static_cast<std::uint64_t>(skip);
  }
}

// The run was asked to stop (or ended) while the cutover held it.
bool stop_requested(const GraphInstance& instance) {
  const RunState state = instance.state();
  return state == RunState::Stopping || is_terminal(state);
}

// Waits until a run that was just started left Starting (or ended Completed).
Status wait_running(GraphInstance& instance, std::int64_t timeout_ns) {
  const Result<RunState> reached = instance.wait_for_state(RunState::Running, timeout_ns);
  if (reached.ok()) {
    return {};
  }
  const RunState state = instance.state();
  if (state == RunState::Completed || (!is_terminal(state) && state != RunState::Starting)) {
    return {};
  }
  if (is_terminal(state)) {
    Result<RunResult> result = instance.wait(0);
    if (result.ok() && !result->status.ok()) {
      return result->status;
    }
  }
  return reached.status();
}

// Requests `request` on a run and waits until it ended.
Status stop_run(GraphInstance& instance, const StopRequest& request, std::int64_t timeout_ns) {
  Status stopped = instance.stop(request);
  if (!stopped.ok() && !is_terminal(instance.state())) {
    return stopped;
  }
  const Result<RunState> ended = instance.wait_for_state(RunState::Cancelled, timeout_ns);
  return ended.ok() || is_terminal(instance.state()) ? Status() : ended.status();
}

class Cutover {
 public:
  Cutover(Engine& engine, const EngineEnvironment& environment, GraphInstance& from,
          InstanceCore& old_core, const GraphRevision& to, CutoverOptions& options,
          CutoverResult& result)
      : engine_(&engine),
        environment_(&environment),
        from_(&from),
        old_(&old_core),
        to_(&to),
        options_(&options),
        result_(&result),
        report_(&result.report) {}

  void run() {
    report_->graph = from_->revision().name();
    report_->from_revision = options_->from_revision.value_or(from_->revision().revision());
    report_->to_revision = options_->to_revision.value_or(to_->revision());
    result_->status = check();
    if (result_->status.ok()) {
      if (report_->mode == CutoverMode::Warm) {
        warm();
      } else {
        stop_start();
      }
    }
    report_->old_state = from_->state();
    if (result_->status.ok()) {
      report_->membership_epoch = result_->instance->membership_epoch();
      report_->gap_ns = std::max<std::int64_t>(0, report_->new_running_ns - report_->old_halted_ns);
    }
    publish_outcome();
  }

 private:
  template <typename Body>
  Status step(CutoverStep kind, const Body& body) {
    CutoverStepRecord record;
    record.step = kind;
    record.started_ns = monotonic_ns();
    record.status = body();
    record.ended_ns = monotonic_ns();
    report_->steps.push_back(record);
    return record.status;
  }

  Status check_request() const {
    if (old_->environment().events != environment_->events) {
      return invalid_argument_error("cutover: the graph instance belongs to another engine");
    }
    if (!options_->instance.restore_from.empty()) {
      return invalid_argument_error("cutover: restore_from is set by the cutover itself");
    }
    if (options_->run.mode == RunMode::SingleShot) {
      return invalid_argument_error("cutover: the new run must be FiniteBatch or ContinuousStream");
    }
    if (options_->step_timeout_ns <= 0) {
      return invalid_argument_error("cutover: step_timeout_ns must be positive");
    }
    const std::uint64_t epoch = options_->instance.membership_epoch;
    if (!options_->instance.membership_change.empty() && epoch != 0 &&
        epoch <= from_->membership_epoch()) {
      return invalid_argument_error(
          "cutover: a membership change needs a Membership Epoch above the old instance's (" +
          std::to_string(from_->membership_epoch()) + "), not " + std::to_string(epoch));
    }
    return old_->cutover_refusal();
  }

  Status check() {
    return step(CutoverStep::Check, [this]() -> Status {
      FE_RETURN_IF_ERROR(check_request());
      report_->compatibility =
          check_cutover(from_->revision(), *to_, options_->instance.membership_change);
      if (report_->compatibility.compatible) {
        return {};
      }
      const std::string issues = issues_text(report_->compatibility.issues);
      if (!options_->allow_stop_start) {
        return failed_precondition_error(
            "graph '" + report_->graph +
            "': the new revision cannot restore the state of the running one: " + issues +
            " (allow a stop/start cutover to switch anyway)");
      }
      report_->mode = CutoverMode::StopStart;
      Event event;
      event.kind = EventKind::Cutover;
      event.severity = LogLevel::Warn;
      event.component = "cutover";
      event.graph = report_->graph;
      event.message = "graph '" + report_->graph +
                      "': the new revision cannot restore the state "
                      "of the running one (" +
                      issues + "): downgraded to a stop/start cutover, state is not carried over";
      publish_event(*environment_, std::move(event), report_->graph);
      return {};
    });
  }

  Status instantiate(InstanceOptions instance) {
    return step(CutoverStep::Instantiate, [&]() -> Status {
      Result<std::unique_ptr<GraphInstance>> created =
          engine_->instantiate(*to_, std::move(instance));
      if (!created.ok()) {
        return created.status();
      }
      result_->instance = std::move(created).value();
      return {};
    });
  }

  Status start_new(RunOptions run) {
    return step(CutoverStep::Start, [&]() -> Status {
      Status status = result_->instance->start(std::move(run));
      if (status.ok()) {
        status = wait_running(*result_->instance, options_->step_timeout_ns);
      }
      report_->new_running_ns = monotonic_ns();
      return status;
    });
  }

  void warm() {
    std::int64_t halted = 0;
    const std::string name(kCutoverBarrier);
    std::string location;
    Status status = step(CutoverStep::Checkpoint, [&]() -> Status {
      Result<CheckpointInfo> info =
          old_->cutover_checkpoint(name, options_->step_timeout_ns, halted);
      if (!info.ok()) {
        return info.status();
      }
      location = info->location;
      report_->checkpoint = std::move(info).value();
      return {};
    });
    if (!status.ok()) {
      // cutover_checkpoint() already let the old run continue.
      (void)step(CutoverStep::ResumeOld, [] { return Status(); });
      result_->status = status;
      return;
    }
    report_->old_halted_ns = halted;
    const RunProgress old_run = from_->progress();
    report_->old_last_output_ns = old_run.last_output_ns;
    InstanceOptions instance = options_->instance;
    instance.restore_from = location;
    if (instance.state_store == nullptr) {
      instance.state_store = old_->state_store();
    }
    RunOptions run = options_->run;
    skip_consumed_inputs(old_run, run, report_->skipped_inputs);
    status = instantiate(std::move(instance));
    if (status.ok()) {
      status = start_new(std::move(run));
    }
    // A stop requested meanwhile wins: the deployment's run was asked to end.
    if (status.ok() && stop_requested(*from_)) {
      status = failed_precondition_error("graph '" + report_->graph +
                                         "': cutover: the old run was stopped meanwhile");
    }
    if (!status.ok()) {
      result_->instance.reset();
      report_->skipped_inputs.clear();
      (void)step(CutoverStep::ResumeOld, [this] {
        old_->cutover_release(true);
        return Status();
      });
      result_->status = status;
      return;
    }
    // The old run stops while still held, so nothing resumes it in between.
    (void)step(CutoverStep::StopOld, [this] {
      const Status stopped = stop_run(*from_, StopRequest::immediate(), options_->step_timeout_ns);
      old_->cutover_release(false);
      return stopped;
    });
  }

  // The old run is held (no new run, pause, resume, drain or config transaction) until it
  // stopped; `resume` releases it as it was.
  void stop_start_failed(const Status& status, bool resume) {
    result_->instance.reset();
    result_->status = status;
    old_->cutover_release(resume);
  }

  void stop_start() {
    InstanceOptions instance = options_->instance;
    if (instance.membership_epoch == 0) {
      // Nothing is restored: the next epoch for a membership change is set here.
      instance.membership_epoch =
          from_->membership_epoch() + (instance.membership_change.empty() ? 0 : 1);
    }
    Status status = old_->cutover_hold();
    if (status.ok()) {
      status = instantiate(std::move(instance));
    }
    if (!status.ok()) {
      stop_start_failed(status, true);
      return;
    }
    status = step(CutoverStep::StopOld, [this] {
      return stop_run(*from_, options_->stop_old, options_->step_timeout_ns);
    });
    report_->old_halted_ns = monotonic_ns();
    report_->old_last_output_ns = from_->progress().last_output_ns;
    if (!status.ok()) {
      stop_start_failed(status, false);
      if (is_terminal(from_->state())) {
        restart_old();  // the stop ended the old run, but past its bound
      }
      return;
    }
    status = start_new(options_->run);
    if (!status.ok()) {
      stop_start_failed(status, false);
      restart_old();
      return;
    }
    old_->cutover_release(false);
  }

  void restart_old() {
    (void)step(CutoverStep::RestartOld, [this] {
      Status status = from_->start(options_->run);
      return status.ok() ? wait_running(*from_, options_->step_timeout_ns) : status;
    });
  }

  std::string steps_text() const {
    std::string text;
    for (const CutoverStepRecord& record : report_->steps) {
      text += text.empty() ? "" : ", ";
      text += cutover_step_name(record.step);
      if (!record.status.ok()) {
        text += " (failed)";
      }
    }
    return text;
  }

  std::string membership_text() const {
    const MembershipChange& change = options_->instance.membership_change;
    return std::to_string(change.joined.size()) + " nodes joined, " +
           std::to_string(change.left.size()) + " left";
  }

  void publish_outcome() const {
    Event event;
    event.kind = EventKind::Cutover;
    event.component = "cutover";
    event.graph = report_->graph;
    event.error = result_->status;
    event.severity = result_->status.ok() ? LogLevel::Info : LogLevel::Warn;
    event.message = "graph '" + report_->graph + "' " +
                    std::string(cutover_mode_name(report_->mode)) + " cutover from revision " +
                    std::to_string(report_->from_revision) + " to " +
                    (report_->to_revision == 0 ? std::string("a new revision")
                                               : std::to_string(report_->to_revision));
    if (result_->status.ok()) {
      event.message +=
          ": switch gap " + std::to_string(report_->gap_ns) + " ns; steps " + steps_text();
      if (report_->membership_epoch != from_->membership_epoch()) {
        event.message += "; Membership Epoch " + std::to_string(from_->membership_epoch()) +
                         " -> " + std::to_string(report_->membership_epoch) + " (" +
                         membership_text() + ")";
      }
    } else {
      event.message += " failed: " + result_->status.to_string() + "; steps " + steps_text() +
                       "; the old run is " + std::string(run_state_name(report_->old_state));
    }
    publish_event(*environment_, std::move(event), report_->graph);
  }

  // Never null.
  Engine* engine_;
  const EngineEnvironment* environment_;
  GraphInstance* from_;
  InstanceCore* old_;
  const GraphRevision* to_;
  CutoverOptions* options_;
  CutoverResult* result_;
  CutoverReport* report_;
};

// Instances on `domain`, each held by hold_for_domain().
struct DomainHolds {
  std::vector<std::pair<std::shared_ptr<InstanceCore>, InstanceCore::WarmResume>> held;

  void release(const Domain& domain) {
    for (auto& [instance, resume] : held) {
      instance->release_domain(domain, resume);
    }
    held.clear();
  }
};

Status hold_instances(EngineCore& core, const Domain& domain, std::int64_t timeout_ns,
                      DomainHolds& holds) {
  const std::int64_t deadline = saturating_add(monotonic_ns(), timeout_ns);
  for (std::shared_ptr<InstanceCore>& instance : core.instances()) {
    if (!instance->uses_domain(&domain)) {
      continue;
    }
    InstanceCore::WarmResume resume = InstanceCore::WarmResume::Running;
    const Status held = instance->hold_for_domain(deadline, resume);
    if (!held.ok()) {
      holds.release(domain);
      return held;
    }
    holds.held.emplace_back(std::move(instance), resume);
  }
  return {};
}

Status check_domain_update(const EngineEnvironment& environment,
                           const ExecutionDomainOptions& options, std::int64_t timeout_ns) {
  FE_RETURN_IF_ERROR(validate_execution_domain(options));
  if (timeout_ns <= 0) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': the update timeout must be positive");
  }
  const auto it = environment.domains.find(options.name);
  if (it == environment.domains.end()) {
    return not_found_error("no execution domain '" + options.name + "'");
  }
  const ExecutionDomainOptions current = it->second->options();
  if (current.low_latency != options.low_latency) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': low_latency cannot change (it decides which nodes the "
                                  "domain admits); publish a new graph revision instead");
  }
  std::vector<PhaseKind> phases_before = current.active_phases;
  std::vector<PhaseKind> phases_after = options.active_phases;
  std::sort(phases_before.begin(), phases_before.end());
  std::sort(phases_after.begin(), phases_after.end());
  if (phases_before != phases_after || current.use_released_cpus != options.use_released_cpus) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': active_phases and use_released_cpus cannot change (they "
                                  "decide which phases may place nodes on the domain); create a "
                                  "new engine instead");
  }
  NumaPlacement before = current.memory;
  NumaPlacement after = options.memory;
  FE_RETURN_IF_ERROR(normalize_numa_placement(before, options.name));
  FE_RETURN_IF_ERROR(normalize_numa_placement(after, options.name));
  if (before.policy != after.policy || before.nodes != after.nodes ||
      before.on_failure != after.on_failure) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': the memory hint cannot change (pools already created keep "
                                  "their placement); create a new engine instead");
  }
  return {};
}

void publish_domain_update(const EngineEnvironment& environment, const std::string& name,
                           const Status& status, const DomainUpdateReport& report) {
  Event event;
  event.kind = EventKind::DomainUpdated;
  event.component = "domain";
  event.domain = name;
  event.error = status;
  event.severity = status.ok() ? LogLevel::Info : LogLevel::Warn;
  event.message = "execution domain '" + name + "' ";
  if (status.ok()) {
    event.message += "updated: " + cpu_text(report.before) + " -> " + cpu_text(report.after) +
                     "; " + std::to_string(report.instances) + " graph instances held for " +
                     std::to_string(report.held_ns) + " ns";
    for (const std::string& reason : report.after.cpu.reasons) {
      event.message += "; " + reason;
    }
  } else {
    event.message += "update failed: " + status.to_string();
  }
  publish_event(environment, std::move(event), {});
}

}  // namespace
}  // namespace detail

CutoverCompatibility check_cutover(const GraphRevision& from, const GraphRevision& to) {
  return check_cutover(from, to, MembershipChange{});
}

CutoverCompatibility check_cutover(const GraphRevision& from, const GraphRevision& to,
                                   const MembershipChange& change) {
  std::vector<NodeCheckpoint> saved;
  for (const GraphNode& node : from.nodes()) {
    NodeCheckpoint info;
    info.node = node.id;
    info.type_id = node.type_id;
    info.state = node.descriptor.state;
    info.state_schema_version = node.descriptor.state_schema_version;
    saved.push_back(std::move(info));
  }
  CutoverCompatibility out;
  for (detail::RestoreIssue& issue : detail::restore_issues(from.name(), saved, to, change)) {
    out.issues.push_back({std::move(issue.node), std::move(issue.message)});
  }
  for (const GraphNode& node : from.nodes()) {
    const GraphNode* next = to.find_node(node.id);
    if (next == nullptr || next->type_id != node.type_id) {
      continue;
    }
    for (const InputGroupSpec& group : node.input_groups) {
      const bool kept = std::any_of(
          next->input_groups.begin(), next->input_groups.end(),
          [&group](const InputGroupSpec& candidate) { return candidate.id == group.id; });
      if (!kept) {
        out.issues.push_back({node.id, "node '" + node.id + "': Input Group '" + group.id +
                                           "' is not in the new revision (its buffered "
                                           "packets cannot be restored)"});
      }
    }
    const bool issue =
        std::any_of(out.issues.begin(), out.issues.end(),
                    [&node](const CutoverIssue& item) { return item.node == node.id; });
    if (!issue && detail::snapshots_state(next->descriptor.state)) {
      out.carried.push_back(node.id);
      if (next->descriptor.state_schema_version != node.descriptor.state_schema_version) {
        out.migrated.push_back(node.id);
      }
    }
  }
  for (const std::string& node : change.left) {
    if (from.find_node(node) != nullptr && to.find_node(node) == nullptr) {
      out.dropped.push_back(node);
    }
  }
  for (const std::string& node : change.joined) {
    const GraphNode* joined = to.find_node(node);
    if (joined != nullptr && from.find_node(node) == nullptr &&
        detail::snapshots_state(joined->descriptor.state)) {
      out.fresh.push_back(node);
    }
  }
  out.compatible = out.issues.empty();
  return out;
}

std::string_view cutover_mode_name(CutoverMode mode) noexcept {
  switch (mode) {
    case CutoverMode::Warm:
      return "Warm";
    case CutoverMode::StopStart:
      return "StopStart";
  }
  return "Unknown";
}

std::string_view cutover_step_name(CutoverStep step) noexcept {
  switch (step) {
    case CutoverStep::Check:
      return "Check";
    case CutoverStep::Checkpoint:
      return "Checkpoint";
    case CutoverStep::Instantiate:
      return "Instantiate";
    case CutoverStep::Start:
      return "Start";
    case CutoverStep::StopOld:
      return "StopOld";
    case CutoverStep::ResumeOld:
      return "ResumeOld";
    case CutoverStep::RestartOld:
      return "RestartOld";
  }
  return "Unknown";
}

CutoverResult Engine::cutover(GraphInstance& from, const GraphRevision& to,
                              CutoverOptions options) {
  CutoverResult result;
  detail::Cutover(*this, core_->environment(), from, *from.core_, to, options, result).run();
  return result;
}

Result<DomainUpdateReport> Engine::update_domain(const ExecutionDomainOptions& options,
                                                 std::int64_t timeout_ns) {
  const detail::EngineEnvironment& environment = core_->environment();
  FE_RETURN_IF_ERROR(detail::check_domain_update(environment, options, timeout_ns));
  detail::Domain& domain = *environment.domains.find(options.name)->second;
  const std::scoped_lock update_lock(core_->domain_update_mutex());
  const CpuTopology topology =
      options.placement != PlacementMode::Automatic ? cpu_topology() : CpuTopology{};
  Result<detail::PlacementPlan> plan =
      detail::plan_placement(options, topology, platform::cpu_support());
  if (plan.ok()) {
    // FollowDomain follows the new CPUs for pools created from now on.
    const bool custom_allocator = &environment.hooks.allocator_or_default() != &default_allocator();
    const Status memory = detail::plan_memory(options, topology, custom_allocator, *plan);
    const std::vector<std::string> dropped =
        memory.ok() ? plan->memory.metrics.reasons : std::vector<std::string>{};
    if (!memory.ok()) {
      plan = memory;
    }
    // A dropped hint is reported as Engine::create() reports it.
    for (const std::string& reason : dropped) {
      LogRecord record;
      record.level = LogLevel::Warn;
      record.component = "numa";
      record.message = reason;
      detail::report(environment.hooks.log_sink_or_default(), environment.events.get(), record, {},
                     nullptr);
    }
  }
  DomainUpdateReport report;
  report.before = domain.metrics();
  Status status = plan.status();
  detail::DomainHolds holds;
  if (status.ok()) {
    status = detail::hold_instances(*core_, domain, timeout_ns, holds);
  }
  if (status.ok()) {
    const ExecutionDomainOptions old_options = domain.options();
    detail::PlacementPlan old_plan = domain.plan();
    const std::int64_t held = detail::monotonic_ns();
    status = domain.rebind(options, std::move(plan).value());
    if (!status.ok()) {
      (void)domain.rebind(old_options, std::move(old_plan));
      status = Status(status.code(), status.message() + "; the previous placement was restored");
    }
    report.instances = holds.held.size();
    holds.release(domain);
    // Instances created meanwhile computed their slots from the previous options.
    for (const std::shared_ptr<detail::InstanceCore>& instance : core_->instances()) {
      if (instance->uses_domain(&domain)) {
        instance->refresh_domain(domain);
      }
    }
    report.held_ns = detail::monotonic_ns() - held;
    // The resolved set changed: the released CPUs of every domain follow (FR-EXEC-004).
    core_->domain_phases().refresh();
  }
  report.after = domain.metrics();
  detail::publish_domain_update(environment, options.name, status, report);
  if (!status.ok()) {
    return status;
  }
  return report;
}

}  // namespace fe
