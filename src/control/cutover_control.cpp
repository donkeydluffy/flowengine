// Revision cutover of deployments and execution domain updates of the Control API
// (flowengine/control/control.h; docs/control-api.md "Revision cutover", "Execution domains").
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

#include "flowengine/control/control.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"

#include "control/control_core.h"

namespace fe::control {

namespace {

using detail::Deployment;

std::string deployment_target(std::uint64_t id) {
  return "deployment " + std::to_string(id);
}

std::string domain_summary(const ExecutionDomainOptions& options) {
  std::string text = "workers " + std::to_string(options.workers) + "; placement " +
                     std::string(placement_mode_name(options.placement));
  if (!options.cpus.logical_cpus.empty()) {
    text += " " + format_cpu_list(options.cpus.logical_cpus);
  }
  text += "; qos " + std::string(thread_qos_name(options.qos));
  return text;
}

}  // namespace

namespace detail {

std::string cutover_summary(const CutoverReport& report) {
  std::string text = "graph " + report.graph + " revision " + std::to_string(report.from_revision) +
                     " -> " + std::to_string(report.to_revision) + "; " +
                     std::string(cutover_mode_name(report.mode)) + "; steps";
  for (const CutoverStepRecord& step : report.steps) {
    text += " ";
    text += cutover_step_name(step.step);
    text += step.status.ok() ? "" : "(failed)";
  }
  if (report.gap_ns > 0) {
    text += "; gap " + std::to_string(report.gap_ns) + " ns";
  }
  return text;
}

bool valid_cutover_timeout(std::int64_t timeout_ns) {
  return timeout_ns > 0 && timeout_ns <= kMaxCutoverTimeoutNs;
}

Result<std::shared_ptr<GraphInstance>> claim_cutover(Deployment& deployment,
                                                     std::uint64_t& revision) {
  const std::scoped_lock lock(deployment.mutex);
  revision = deployment.graph_revision;
  FE_RETURN_IF_ERROR(deployment.check_live_locked());
  if (deployment.debug != nullptr) {
    return failed_precondition_error("a debug session is open on deployment " +
                                     std::to_string(deployment.id) + " (close it first)");
  }
  if (deployment.cutting_over) {
    return failed_precondition_error("deployment " + std::to_string(deployment.id) +
                                     " is already being cut over");
  }
  deployment.cutting_over = true;
  return deployment.instance;
}

void release_cutover(Deployment& deployment) {
  const std::scoped_lock lock(deployment.mutex);
  deployment.cutting_over = false;
}

CutoverOptions cutover_options(Deployment& deployment, const GraphInstance& from,
                               const CutoverDocuments& documents, const CutoverRequest& request) {
  CutoverOptions options;
  options.instance.deployment = documents.profile.profile;
  options.instance.run_config = documents.run_config.params;
  options.run.mode = from.progress().mode == RunMode::FiniteBatch ? RunMode::FiniteBatch
                                                                  : RunMode::ContinuousStream;
  options.run.inputs = deployment.inputs;
  {
    // The packets earlier cutovers' runs consumed (the old run counts from its own first).
    const std::scoped_lock lock(deployment.mutex);
    for (const auto& [input, consumed] : deployment.consumed_inputs) {
      const auto it = options.run.inputs.find(input);
      if (it != options.run.inputs.end()) {
        std::vector<Packet>& packets = it->second;
        packets.erase(packets.begin(),
                      packets.begin() + static_cast<std::ptrdiff_t>(
                                            std::min<std::uint64_t>(consumed, packets.size())));
      }
    }
  }
  options.run.on_output = output_counter(deployment);
  options.allow_stop_start = request.allow_stop_start;
  options.step_timeout_ns = request.timeout_ns;
  return options;
}

Status ControlCore::load_cutover_documents(const Principal& caller, std::string_view action,
                                           const Deployment& deployment,
                                           CutoverDocuments& documents, std::string& detail) {
  Result<text::DeploymentDocument> profile = load_profile(deployment.profile);
  if (!profile.ok()) {
    return profile.status();
  }
  // Before any peer is connected: the plugin hosts and peers may have grown since the
  // deployment was created (D12).
  FE_RETURN_IF_ERROR(check_budget(*profile));
  FE_RETURN_IF_ERROR(connect_peers(&caller, action, *profile, detail));
  Result<text::RunConfigDocument> run_config = load_run_config(deployment.run_config);
  if (!run_config.ok()) {
    return run_config.status();
  }
  documents.profile = std::move(profile).value();
  documents.run_config = std::move(run_config).value();
  return {};
}

std::string ControlCore::finish_cutover(const ControlPlane& plane, Deployment& deployment,
                                        CutoverResult& result, std::uint64_t revision) {
  if (result.status.ok() && revision != 0) {
    note_revision(*result.instance, revision);  // before the deployment runs it
  }
  std::shared_ptr<GraphInstance> replaced;
  {
    const std::scoped_lock lock(deployment.mutex);
    deployment.cutting_over = false;
    deployment.last_cutover = result.report;
    if (result.status.ok()) {
      replaced = std::move(deployment.instance);
      deployment.instance = std::move(result.instance);
      deployment.graph_revision = revision;
      for (const auto& [input, skipped] : result.report.skipped_inputs) {
        deployment.consumed_inputs[input] += skipped;
      }
      deployment.has_result = false;
      deployment.result = {};
    }
  }
  std::string detail = cutover_summary(result.report);
  if (replaced != nullptr &&
      end_shadow(plane, deployment.id, replaced.get(),
                 "the deployment was cut over to revision " + std::to_string(revision))) {
    detail += "; shadow run ended";
  }
  return detail;  // `replaced` goes: its run ended in the cutover
}

Result<CutoverReport> ControlCore::cutover_deployment(const ControlPlane& plane,
                                                      const Principal& caller,
                                                      std::string_view action,
                                                      const CutoverRequest& request) {
  const std::string target = deployment_target(request.deployment);
  std::string detail = "revision " + (request.revision == 0 ? std::string("current")
                                                            : std::to_string(request.revision));
  detail += request.allow_stop_start ? "; stop/start allowed" : "";
  const auto fail = [&](const Status& status) {
    return audit(caller, AuditClass::Publish, action, target, status, detail);
  };
  if (!valid_cutover_timeout(request.timeout_ns)) {
    return fail(invalid_argument_error("cutover: the timeout must be in 1.." +
                                       std::to_string(kMaxCutoverTimeoutNs) + " ns"));
  }
  Result<std::shared_ptr<Deployment>> found =
      deployment_for(caller, Permission::Publish, action, request.deployment);
  if (!found.ok()) {
    return fail(found.status());
  }
  Deployment& deployment = **found;
  // It reads a revision of the deployment's graph.
  const Status readable =
      check_document(caller, Permission::Read, action, text::DocumentKind::Graph, deployment.graph);
  if (!readable.ok()) {
    return fail(readable);
  }
  std::uint64_t revision = 0;
  Result<std::string> json =
      repository_.get(text::DocumentKind::Graph, deployment.graph, request.revision, &revision);
  if (!json.ok()) {
    return fail(json.status());
  }
  CutoverDocuments documents;
  const Status loaded = load_cutover_documents(caller, action, deployment, documents, detail);
  if (!loaded.ok()) {
    return fail(loaded);
  }
  Result<GraphRevision> graph = text::load_graph(*json, load_options());
  if (!graph.ok()) {
    return fail(graph.status());
  }
  const Status subgraphs = check_subgraphs(caller, action, *graph);
  if (!subgraphs.ok()) {
    return fail(subgraphs);
  }
  std::uint64_t old_revision = 0;
  Result<std::shared_ptr<GraphInstance>> from = claim_cutover(deployment, old_revision);
  if (!from.ok()) {
    return fail(from.status());
  }
  CutoverOptions options = cutover_options(deployment, **from, documents, request);
  // The report and the Cutover event name repository revisions, not the engine's
  // GraphRevision::revision() numbers.
  options.from_revision = old_revision;
  options.to_revision = revision;
  CutoverResult result = engine_->cutover(**from, *graph, std::move(options));
  detail = finish_cutover(plane, deployment, result, revision);
  from->reset();
  (void)audit(caller, AuditClass::Publish, action, target, result.status, detail);
  if (!result.status.ok()) {
    return result.status;
  }
  return std::move(result.report);
}

}  // namespace detail

Result<CutoverReport> ControlPlane::cutover(const Principal& caller,
                                            const CutoverRequest& request) {
  constexpr std::string_view kAction = "deployments.cutover";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Publish, kAction));
  return core_->cutover_deployment(*this, caller, kAction, request);
}

Result<DomainUpdateReport> ControlPlane::update_domain(const Principal& caller,
                                                       const ExecutionDomainOptions& options,
                                                       std::int64_t timeout_ns) {
  constexpr std::string_view kAction = "domains.update";
  // The engine's domains serve every deployment: no single resource.
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Configure, kAction));
  const std::string target = "domain " + options.name;
  std::string detail = domain_summary(options);
  if (!detail::valid_cutover_timeout(timeout_ns)) {
    return core_->audit(caller, AuditClass::Config, kAction, target,
                        invalid_argument_error("domains.update: the timeout must be in 1.." +
                                               std::to_string(kMaxCutoverTimeoutNs) + " ns"),
                        detail);
  }
  Result<DomainUpdateReport> report = core_->engine_->update_domain(options, timeout_ns);
  if (report.ok()) {
    detail += "; effective " +
              (report->after.cpu.effective.empty() ? std::string("(not queried)")
                                                   : format_cpu_list(report->after.cpu.effective)) +
              "; " + std::to_string(report->instances) + " instances held " +
              std::to_string(report->held_ns) + " ns";
  }
  (void)core_->audit(caller, AuditClass::Config, kAction, target,
                     report.ok() ? Status() : report.status(), detail);
  return report;
}

}  // namespace fe::control
