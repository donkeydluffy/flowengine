// Shadow runs of the Control API (flowengine/control/control.h, docs/control-api.md "Shadow
// runs"): a published graph revision run beside a deployment through
// flowengine/recording/shadow.h. Without fe_recording every call is Unimplemented.
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "control/json_forms.h"

#ifdef FE_CONTROL_RECORDING
#include "flowengine/recording/compare.h"
#include "flowengine/recording/shadow.h"
#endif

namespace fe::control {

namespace {

using detail::Deployment;
using detail::ShadowEntry;
using text::JsonValue;

std::string shadow_target(std::uint64_t deployment) {
  return "deployment " + std::to_string(deployment);
}

std::string shadow_summary(const ShadowRequest& request) {
  return "graph " + request.graph.graph + "@" +
         (request.graph.revision == 0 ? "current" : std::to_string(request.graph.revision)) + "; " +
         std::to_string(request.injections.size()) + " injections; " +
         std::to_string(request.comparators.size()) + " comparators; pairing " + request.pairing;
}

#ifdef FE_CONTROL_RECORDING

JsonValue u64(std::uint64_t value) {
  return JsonValue::unsigned_integer(value);
}

std::string bounded(const ControlPlane& plane, const std::string& text) {
  std::string out = plane.redact(text);
  if (out.size() > kMaxCompareDetail) {
    out.resize(kMaxCompareDetail);
    out += "...";
  }
  return out;
}

Status check_request(const ShadowRequest& request) {
  if (request.injections.size() > kMaxShadowInjections) {
    return invalid_argument_error("at most " + std::to_string(kMaxShadowInjections) +
                                  " injections");
  }
  if (request.comparators.size() > kMaxCompareComparators) {
    return invalid_argument_error("at most " + std::to_string(kMaxCompareComparators) +
                                  " comparators");
  }
  if (request.queue_packets == 0 || request.queue_packets > kMaxShadowQueue ||
      request.max_pending == 0 || request.max_pending > kMaxShadowQueue) {
    return invalid_argument_error("queuePackets and maxPending must be 1.." +
                                  std::to_string(kMaxShadowQueue));
  }
  if (request.max_held_bytes == 0 || request.max_held_bytes > kMaxShadowHeldBytes) {
    return invalid_argument_error("maxHeldBytes must be 1.." + std::to_string(kMaxShadowHeldBytes));
  }
  if (request.workers == 0 || request.workers > kMaxShadowWorkers) {
    return invalid_argument_error("workers must be 1.." + std::to_string(kMaxShadowWorkers));
  }
  if (request.pairing != "frame" && request.pairing != "order") {
    return invalid_argument_error("pairing must be frame or order");
  }
  return {};
}

// The shadow's options: its own engine from ControlOptions::engine (no execution domains, so
// never the deployment's CPUs; its own state store and artifact directory), side effects
// stubbed.
Result<recording::ShadowOptions> shadow_options(detail::ControlCore& core,
                                                const ShadowRequest& request) {
  FE_RETURN_IF_ERROR(check_request(request));
  recording::ShadowOptions options;
  for (const ShadowInjectionSpec& spec : request.injections) {
    options.injections.push_back(
        recording::ShadowInjection{spec.from_node, spec.from_port, spec.node, spec.port});
  }
  for (const ComparatorSpec& spec : request.comparators) {
    FE_ASSIGN_OR_RETURN(recording::ComparatorRule rule, detail::comparator_rule(spec));
    options.comparators.push_back(std::move(rule));
  }
  options.pairing = request.pairing == "order" ? recording::PacketPairing::Order
                                               : recording::PacketPairing::StreamFrame;
  options.queue_packets = request.queue_packets;
  options.max_pending = request.max_pending;
  options.max_held_bytes = request.max_held_bytes;
  options.engine = core.options_.engine;
  options.engine.hooks.packet_tap = nullptr;
  options.engine.hooks.log_sink = &core.logs_;
  options.engine.domains.clear();
  options.engine.default_domain_workers = request.workers;
  options.engine.state_store = nullptr;
  options.engine.artifact_directory.clear();
  options.engine.persist_artifact_catalog = false;
  if (options.engine.secret_resolver) {
    options.engine.secret_resolver = [resolver = options.engine.secret_resolver,
                                      secrets = &core.secrets_](std::string_view name) {
      Result<std::string> value = resolver(name);
      if (value.ok()) {
        secrets->add(*value);
      }
      return value;
    };
  }
  return options;
}

JsonValue strings_json(const std::vector<std::string>& values) {
  JsonValue out = JsonValue::array();
  for (const std::string& value : values) {
    out.push_back(JsonValue::string(value));
  }
  return out;
}

JsonValue info_json(const recording::ShadowInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("sourceNode", JsonValue::string(info.source_node));
  JsonValue injections = JsonValue::array();
  for (const recording::ShadowInjectionInfo& injection : info.injections) {
    JsonValue item = JsonValue::object();
    item.set("fromNode", JsonValue::string(injection.from_node));
    item.set("fromPort", JsonValue::string(injection.from_port));
    item.set("port", JsonValue::string(injection.port));
    JsonValue targets = JsonValue::array();
    for (const InputPortRef& target : injection.targets) {
      targets.push_back(JsonValue::string(target.node + "." + target.port));
    }
    item.set("targets", std::move(targets));
    item.set("outputs", strings_json(injection.outputs));
    injections.push_back(std::move(item));
  }
  out.set("injections", std::move(injections));
  out.set("removedNodes", strings_json(info.removed_nodes));
  out.set("stubbedNodes", strings_json(info.stubbed_nodes));
  out.set("comparedOutputs", strings_json(info.compared_outputs));
  return out;
}

JsonValue output_json(const recording::ShadowOutputReport& output) {
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(output.name));
  out.set("inProduction", JsonValue::boolean(output.in_production));
  out.set("inShadow", JsonValue::boolean(output.in_shadow));
  out.set("comparator", JsonValue::string(output.comparator));
  out.set("productionPackets", u64(output.production_packets));
  out.set("shadowPackets", u64(output.shadow_packets));
  out.set("pairs", u64(output.pairs));
  out.set("differences", u64(output.differences));
  out.set("unpairedProduction", u64(output.unpaired_production));
  out.set("unpairedShadow", u64(output.unpaired_shadow));
  out.set("pendingProduction", u64(output.pending_production));
  out.set("pendingShadow", u64(output.pending_shadow));
  return out;
}

JsonValue difference_json(const ControlPlane& plane,
                          const recording::ShadowDifference& difference) {
  JsonValue out = JsonValue::object();
  out.set("id", u64(difference.id));
  out.set("output", JsonValue::string(difference.output));
  out.set("timeNs", JsonValue::integer(difference.time_ns));
  out.set("streamKey", u64(difference.stream_key));
  out.set("sequence", u64(difference.sequence));
  out.set("productionPacketId", u64(difference.production_packet_id));
  out.set("shadowPacketId", u64(difference.shadow_packet_id));
  out.set("comparator", JsonValue::string(difference.comparator));
  JsonValue metrics = JsonValue::object();
  for (const recording::ComparisonMetric& metric : difference.metrics) {
    metrics.set(metric.name, JsonValue::number(metric.value));
  }
  out.set("metrics", std::move(metrics));
  out.set("detail", JsonValue::string(bounded(plane, difference.detail)));
  return out;
}

void set_counters(JsonValue& out, const recording::ShadowReport& report) {
  out.set("offered", u64(report.offered));
  out.set("fed", u64(report.fed));
  out.set("dropped", u64(report.dropped));
  out.set("droppedBytes", u64(report.dropped_bytes));
  out.set("queued", u64(report.queued));
  out.set("queuePeak", u64(report.queue_peak));
  out.set("heldBytes", u64(report.held_bytes));
  out.set("heldPeakBytes", u64(report.held_peak_bytes));
  out.set("pairs", u64(report.pairs));
  out.set("differences", u64(report.differences));
}

JsonValue report_json(const ControlPlane& plane, std::uint64_t deployment, const ShadowEntry& entry,
                      const recording::ShadowRun& run, const recording::ShadowReport& report,
                      bool active) {
  JsonValue out = JsonValue::object();
  out.set("deployment", u64(deployment));
  out.set("active", JsonValue::boolean(active));
  out.set("graph", JsonValue::string(entry.graph));
  out.set("revision", u64(entry.revision));
  out.set("state", detail::string_json(recording::shadow_state_name(report.state)));
  out.set("status", report.status.ok()
                        ? JsonValue::null()
                        : detail::redact_json(plane, detail::status_json(report.status)));
  set_counters(out, report);
  JsonValue outputs = JsonValue::array();
  for (std::size_t i = 0; i < report.outputs.size() && i < kMaxCompareOutputs; ++i) {
    outputs.push_back(output_json(report.outputs[i]));
  }
  out.set("outputs", std::move(outputs));
  JsonValue differences = JsonValue::array();
  for (const recording::ShadowDifference& difference : report.recent_differences) {
    differences.push_back(difference_json(plane, difference));
  }
  out.set("recentDifferences", std::move(differences));
  out.set("run", detail::progress_json(report.run));
  out.set("shadow", info_json(run.info()));
  return out;
}

#else

Status not_built() {
  return {StatusCode::Unimplemented, "this build has no recording support (FE_WITH_RECORDING=OFF)"};
}

#endif

}  // namespace

namespace detail {

void ControlCore::drop_shadow(std::uint64_t id) {
#ifdef FE_CONTROL_RECORDING
  std::shared_ptr<recording::ShadowRun> run;
  {
    const std::scoped_lock lock(shadow_mutex_);
    const auto it = shadows_.find(id);
    if (it == shadows_.end()) {
      return;
    }
    run = std::move(it->second.run);
    shadows_.erase(it);
  }
  run.reset();  // detaches and cancels the shadow, unless a shadow_stop() still holds it
#else
  (void)id;
#endif
}

bool ControlCore::end_shadow(const ControlPlane& plane, std::uint64_t id,
                             const GraphInstance* production, const std::string& reason) {
#ifdef FE_CONTROL_RECORDING
  std::shared_ptr<recording::ShadowRun> run;
  ShadowEntry entry;
  {
    const std::scoped_lock lock(shadow_mutex_);
    const auto it = shadows_.find(id);
    if (it == shadows_.end() || it->second.run == nullptr || it->second.stopping ||
        it->second.production != production) {
      return false;
    }
    it->second.stopping = true;
    run = it->second.run;
    entry = it->second;
  }
  Result<recording::ShadowReport> report = run->stop();
  JsonValue out = JsonValue::object();
  if (report.ok()) {
    out = report_json(plane, id, entry, *run, *report, false);
  } else {
    out.set("deployment", u64(id));
    out.set("active", JsonValue::boolean(false));
    out.set("status", redact_json(plane, status_json(report.status())));
  }
  out.set("endReason", JsonValue::string(plane.redact(reason)));
  {
    const std::scoped_lock lock(shadow_mutex_);
    const auto it = shadows_.find(id);
    if (it != shadows_.end() && it->second.run == run) {
      it->second.run.reset();
      it->second.stopping = false;
      it->second.last = std::move(out);
    }
  }
  return true;
#else
  (void)plane;
  (void)id;
  (void)production;
  (void)reason;
  return false;
#endif
}

}  // namespace detail

#ifdef FE_CONTROL_RECORDING

namespace {

// Loads the published revision `ref` of a repository graph; `revision` gets its number.
Result<GraphRevision> load_published(detail::ControlCore& core, const RevisionRef& ref,
                                     std::uint64_t& revision) {
  if (ref.revision == kDraft) {
    return invalid_argument_error("graph '" + ref.graph + "': shadow a published revision");
  }
  FE_ASSIGN_OR_RETURN(
      const std::string json,
      core.repository_.get(text::DocumentKind::Graph, ref.graph, ref.revision, &revision));
  return text::load_graph(json, core.load_options());
}

// Reserves the deployment's entry (FailedPrecondition when it has an active shadow,
// ResourceExhausted beyond kMaxShadows).
Status reserve(detail::ControlCore& core, std::uint64_t deployment) {
  const std::scoped_lock lock(core.shadow_mutex_);
  std::size_t active = 0;
  for (const auto& [id, entry] : core.shadows_) {
    if (entry.run != nullptr || entry.stopping) {
      if (id == deployment) {
        return failed_precondition_error("deployment " + std::to_string(deployment) +
                                         " already has a shadow run");
      }
      ++active;
    }
  }
  if (active >= kMaxShadows) {
    return resource_exhausted_error("at most " + std::to_string(kMaxShadows) +
                                    " shadow runs at once");
  }
  ShadowEntry& entry = core.shadows_[deployment];
  entry = ShadowEntry{};
  entry.stopping = true;  // starting: counted, not yet usable
  return {};
}

}  // namespace

#endif

namespace detail {
namespace {

// The shadow run of deployment `id` is the deployment's resource: refused (as
// ControlCore::check_resource()) when the deployment exists and `caller` lacks `permission`
// on it; `missing` is what a deployment without a shadow run answers.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, then the id.
Status check_shadow_access(ControlCore& core, const Principal& caller, Permission permission,
                           std::string_view action, std::uint64_t id, const Status& missing) {
  const Result<std::shared_ptr<Deployment>> deployment = core.find_deployment(id);
  if (!deployment.ok()) {
    return {};  // Gone: the call answers as for any deployment without a shadow run.
  }
  return core.check_resource(caller, permission, action, shadow_target(id),
                             ResourceKind::Deployment, (*deployment)->graph, missing);
}

}  // namespace
}  // namespace detail

Result<JsonValue> ControlPlane::shadow_start(const Principal& caller,
                                             const ShadowRequest& request) {
  constexpr std::string_view kAction = "shadow.start";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  const std::string target = shadow_target(request.deployment);
  std::string detail = shadow_summary(request);
#ifdef FE_CONTROL_RECORDING
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::Debug, kAction, target, status, detail);
  };
  // The resources first: a caller outside them learns nothing from argument errors.
  Result<std::shared_ptr<Deployment>> deployment =
      core_->deployment_for(caller, Permission::Debug, kAction, request.deployment);
  if (!deployment.ok()) {
    return fail(deployment.status());
  }
  const Status readable = core_->check_document(caller, Permission::Read, kAction,
                                                text::DocumentKind::Graph, request.graph.graph);
  if (!readable.ok()) {
    return fail(readable);
  }
  Result<recording::ShadowOptions> options = shadow_options(*core_, request);
  if (!options.ok()) {
    return fail(options.status());
  }
  std::uint64_t revision = 0;
  Result<GraphRevision> graph = load_published(*core_, request.graph, revision);
  if (!graph.ok()) {
    return fail(graph.status());
  }
  const Status subgraphs = core_->check_subgraphs(caller, kAction, *graph);
  if (!subgraphs.ok()) {
    return fail(subgraphs);
  }
  std::shared_ptr<GraphInstance> production;
  {
    const std::scoped_lock lock((*deployment)->mutex);
    if ((*deployment)->cutting_over) {
      return fail(failed_precondition_error("deployment " + std::to_string(request.deployment) +
                                            " is being cut over"));
    }
    production = (*deployment)->instance;
  }
  const Status reserved = reserve(*core_, request.deployment);
  if (!reserved.ok()) {
    return fail(reserved);
  }
  Result<std::unique_ptr<recording::ShadowRun>> run =
      recording::ShadowRun::start(*production, *graph, std::move(options).value());
  Status status = run.status();
  std::shared_ptr<recording::ShadowRun> started;
  ShadowEntry entry;
  {
    const std::scoped_lock lock(core_->shadow_mutex_);
    auto slot = core_->shadows_.find(request.deployment);
    if (slot != core_->shadows_.end() && !core_->find_deployment(request.deployment).ok()) {
      // Undeployed before the reservation (drop_shadow() found nothing to remove).
      core_->shadows_.erase(slot);
      slot = core_->shadows_.end();
    }
    if (slot == core_->shadows_.end()) {
      // Undeployed meanwhile (drop_shadow() removed the reservation): `run` ends below.
      status = status.ok() ? not_found_error("no deployment " + std::to_string(request.deployment))
                           : status;
    } else if (!run.ok()) {
      core_->shadows_.erase(slot);
    } else {
      started = std::move(run).value();
      slot->second.graph = request.graph.graph;
      slot->second.revision = revision;
      slot->second.production = production.get();
      slot->second.run = started;
      slot->second.stopping = false;
      entry = slot->second;
    }
  }
  if (started == nullptr) {
    return fail(status);
  }
  if ((*deployment)->current() != production) {
    // A cutover replaced the instance meanwhile: the shadow ends here, or the cutover ended it.
    (void)core_->end_shadow(*this, request.deployment, production.get(),
                            "the deployment was cut over");
    return fail(failed_precondition_error("deployment " + std::to_string(request.deployment) +
                                          " was cut over meanwhile"));
  }
  detail += "; revision " + std::to_string(revision);
  (void)core_->audit(caller, AuditClass::Debug, kAction, target, {}, detail);
  return report_json(*this, request.deployment, entry, *started, started->report(), true);
#else
  return core_->audit(caller, AuditClass::Debug, kAction, target, not_built(), detail);
#endif
}

Result<JsonValue> ControlPlane::shadow_stop(const Principal& caller, std::uint64_t deployment) {
  constexpr std::string_view kAction = "shadow.stop";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  const std::string target = shadow_target(deployment);
  FE_RETURN_IF_ERROR(detail::check_shadow_access(
      *core_, caller, Permission::Debug, kAction, deployment,
      failed_precondition_error("deployment " + std::to_string(deployment) +
                                " has no active shadow run")));
#ifdef FE_CONTROL_RECORDING
  std::shared_ptr<recording::ShadowRun> run;
  ShadowEntry entry;
  {
    const std::scoped_lock lock(core_->shadow_mutex_);
    const auto it = core_->shadows_.find(deployment);
    if (it != core_->shadows_.end() && it->second.run != nullptr && !it->second.stopping) {
      it->second.stopping = true;
      run = it->second.run;
      entry = it->second;
    }
  }
  if (run == nullptr) {
    return core_->audit(caller, AuditClass::Debug, kAction, target,
                        failed_precondition_error("deployment " + std::to_string(deployment) +
                                                  " has no active shadow run"));
  }
  Result<recording::ShadowReport> report = run->stop();
  JsonValue out =
      report.ok() ? report_json(*this, deployment, entry, *run, *report, false) : JsonValue::null();
  {
    const std::scoped_lock lock(core_->shadow_mutex_);
    const auto it = core_->shadows_.find(deployment);
    if (it != core_->shadows_.end() && it->second.run == run) {
      it->second.run.reset();
      it->second.stopping = false;
      it->second.last = out;
    }
  }
  run.reset();
  if (!report.ok()) {
    return core_->audit(caller, AuditClass::Debug, kAction, target, report.status());
  }
  const std::string detail = "pairs " + std::to_string(report->pairs) + "; differences " +
                             std::to_string(report->differences) + "; dropped " +
                             std::to_string(report->dropped);
  (void)core_->audit(caller, AuditClass::Debug, kAction, target, {}, detail);
  return out;
#else
  return core_->audit(caller, AuditClass::Debug, kAction, target, not_built());
#endif
}

Result<JsonValue> ControlPlane::shadow_status(const Principal& caller, std::uint64_t deployment) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "shadow.status"));
  FE_RETURN_IF_ERROR(detail::check_shadow_access(
      *core_, caller, Permission::Read, "shadow.status", deployment,
      not_found_error("deployment " + std::to_string(deployment) + " has no shadow run")));
#ifdef FE_CONTROL_RECORDING
  std::shared_ptr<recording::ShadowRun> run;
  ShadowEntry entry;
  {
    const std::scoped_lock lock(core_->shadow_mutex_);
    const auto it = core_->shadows_.find(deployment);
    if (it == core_->shadows_.end() || (it->second.run == nullptr && it->second.last.is_null())) {
      return not_found_error("deployment " + std::to_string(deployment) + " has no shadow run");
    }
    run = it->second.run;
    entry = it->second;
  }
  if (run == nullptr) {
    return entry.last;
  }
  return report_json(*this, deployment, entry, *run, run->report(), true);
#else
  (void)deployment;
  return not_built();
#endif
}

}  // namespace fe::control
