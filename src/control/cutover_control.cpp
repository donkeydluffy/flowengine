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

std::string domain_summary(const ExecutionDomainOptions& options) {
  std::string text = "workers " + std::to_string(options.workers) + "; placement " +
                     std::string(placement_mode_name(options.placement));
  if (!options.cpus.logical_cpus.empty()) {
    text += " " + format_cpu_list(options.cpus.logical_cpus);
  }
  text += "; qos " + std::string(thread_qos_name(options.qos));
  return text;
}

bool valid_timeout(std::int64_t timeout_ns) {
  return timeout_ns > 0 && timeout_ns <= kMaxCutoverTimeoutNs;
}

// Claims the deployment for a cutover and returns the instance it replaces (`revision` = the
// repository revision it runs).
Result<std::shared_ptr<GraphInstance>> claim(Deployment& deployment, std::uint64_t& revision) {
  const std::scoped_lock lock(deployment.mutex);
  revision = deployment.graph_revision;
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

// The cutover options of a deployment: its profile, run config, inputs and output counting.
CutoverOptions cutover_options(Deployment& deployment, const GraphInstance& from,
                               const text::DeploymentDocument& profile,
                               const text::RunConfigDocument& run_config,
                               const CutoverRequest& request, std::uint64_t membership_epoch) {
  CutoverOptions options;
  options.instance.deployment = profile.profile;
  options.instance.run_config = run_config.params;
  options.instance.membership_epoch = membership_epoch;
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
  options.run.on_output = detail::output_counter(deployment);
  options.allow_stop_start = request.allow_stop_start;
  options.step_timeout_ns = request.timeout_ns;
  return options;
}

}  // namespace

namespace detail {

Result<CutoverReport> ControlCore::cutover_deployment(const ControlPlane& plane,
                                                      const Principal& caller,
                                                      std::string_view action,
                                                      const CutoverRequest& request,
                                                      std::uint64_t membership_epoch) {
  const std::string target = deployment_target(request.deployment);
  std::string detail = "revision " + (request.revision == 0 ? std::string("current")
                                                            : std::to_string(request.revision));
  detail += request.allow_stop_start ? "; stop/start allowed" : "";
  const auto fail = [&](const Status& status) {
    return audit(caller, AuditClass::Publish, action, target, status, detail);
  };
  if (!valid_timeout(request.timeout_ns)) {
    return fail(invalid_argument_error("cutover: the timeout must be in 1.." +
                                       std::to_string(kMaxCutoverTimeoutNs) + " ns"));
  }
  Result<std::shared_ptr<Deployment>> found = find_deployment(request.deployment);
  if (!found.ok()) {
    return fail(found.status());
  }
  Deployment& deployment = **found;
  std::uint64_t revision = 0;
  Result<std::string> json =
      repository_.get(text::DocumentKind::Graph, deployment.graph, request.revision, &revision);
  if (!json.ok()) {
    return fail(json.status());
  }
  Result<text::DeploymentDocument> profile = load_profile(deployment.profile);
  if (!profile.ok()) {
    return fail(profile.status());
  }
  const Status connected = connect_peers(&caller, action, *profile, detail);
  if (!connected.ok()) {
    return fail(connected);
  }
  Result<GraphRevision> graph = text::load_graph(*json, load_options());
  Result<text::RunConfigDocument> run_config = load_run_config(deployment.run_config);
  for (const Status* status : {&graph.status(), &run_config.status()}) {
    if (!status->ok()) {
      return fail(*status);
    }
  }
  std::uint64_t old_revision = 0;
  Result<std::shared_ptr<GraphInstance>> from = claim(deployment, old_revision);
  if (!from.ok()) {
    return fail(from.status());
  }
  CutoverResult result = engine_->cutover(
      **from, *graph,
      cutover_options(deployment, **from, *profile, *run_config, request, membership_epoch));
  // Repository revisions, not the engine's GraphRevision::revision() numbers.
  result.report.from_revision = old_revision;
  result.report.to_revision = revision;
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
  detail = cutover_summary(result.report);
  if (replaced != nullptr &&
      end_shadow(plane, request.deployment, replaced.get(),
                 "the deployment was cut over to revision " + std::to_string(revision))) {
    detail += "; shadow run ended";
  }
  replaced.reset();  // its run ended in the cutover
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
  return core_->cutover_deployment(*this, caller, kAction, request, 0);
}

Result<DomainUpdateReport> ControlPlane::update_domain(const Principal& caller,
                                                       const ExecutionDomainOptions& options,
                                                       std::int64_t timeout_ns) {
  constexpr std::string_view kAction = "domains.update";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Configure, kAction));
  const std::string target = "domain " + options.name;
  std::string detail = domain_summary(options);
  if (!valid_timeout(timeout_ns)) {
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
