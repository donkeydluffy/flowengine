// Diagnostic bundle export (FR-OBS-014): version, system, configuration, topology,
// metrics, logs and events, redacted (FR-SEC-004).
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/version.h"

#include "control/control_core.h"
#include "control/json_forms.h"
#include "control/redaction.h"
#include "platform/build_info.h"

namespace fe::control {

namespace {

using text::JsonValue;

JsonValue version_json() {
  JsonValue out = JsonValue::object();
  out.set("api", JsonValue::string(std::to_string(kApiVersionMajor) + "." +
                                   std::to_string(kApiVersionMinor) + "." +
                                   std::to_string(kApiVersionPatch)));
  out.set("documentSchemaVersion", JsonValue::integer(text::kSchemaVersion));
  out.set("compiler", JsonValue::string(platform::compiler_name()));
  return out;
}

JsonValue system_json(const EngineCapabilities& capabilities) {
  JsonValue out = JsonValue::object();
  out.set("os", JsonValue::string(platform::os_name()));
  out.set("arch", JsonValue::string(platform::arch_name()));
  out.set("hardwareConcurrency", JsonValue::unsigned_integer(std::thread::hardware_concurrency()));
  out.set("capabilities", detail::capabilities_json(capabilities));
  const CpuTopology topology = cpu_topology();
  JsonValue cpus = JsonValue::object();
  cpus.set("source", JsonValue::string(topology.source));
  cpus.set("logicalCpus", JsonValue::unsigned_integer(topology.cpus.size()));
  cpus.set("allowedCpus", JsonValue::unsigned_integer(topology.allowed().size()));
  cpus.set("physicalCores", JsonValue::unsigned_integer(topology.physical_cores()));
  cpus.set("smt", JsonValue::boolean(topology.has_smt()));
  cpus.set("numa", JsonValue::boolean(topology.has_numa()));
  cpus.set("coreClasses", JsonValue::boolean(topology.has_core_classes()));
  JsonValue notes = JsonValue::array();
  for (const std::string& note : topology.notes) {
    notes.push_back(JsonValue::string(note));
  }
  cpus.set("notes", std::move(notes));
  out.set("cpuTopology", std::move(cpus));
  return out;
}

JsonValue log_json(const detail::LoggedRecord& record) {
  JsonValue out = JsonValue::object();
  out.set("wallTimeNs", JsonValue::integer(record.wall_time_ns));
  out.set("level", detail::string_json(log_level_name(record.level)));
  out.set("component", JsonValue::string(record.component));
  out.set("message", JsonValue::string(record.message));
  out.set("code", detail::string_json(status_code_name(record.code)));
  out.set("runId", JsonValue::unsigned_integer(record.run_id));
  out.set("planRunId", JsonValue::unsigned_integer(record.plan_run_id));
  out.set("graph", JsonValue::string(record.graph));
  out.set("node", JsonValue::string(record.node));
  return out;
}

// The retained events (EngineOptions::event_history), without waiting for new ones.
JsonValue retained_events(ControlPlane& plane, const Principal& caller) {
  JsonValue out = JsonValue::array();
  SubscribeOptions options;
  options.replay = true;
  Result<std::unique_ptr<EventSubscription>> subscription = plane.subscribe(caller, options);
  if (!subscription.ok()) {
    return out;
  }
  for (Result<Event> event = (*subscription)->poll(0); event.ok();
       event = (*subscription)->poll(0)) {
    out.push_back(event_to_json(plane, *event));
  }
  return out;
}

// Execution domains and every document with its current revision. The caller may read every
// resource (export_diagnostics), so the filter and redaction below only keep this in step with
// documents.list and documents.get.
JsonValue config_json(detail::ControlCore& core, const Principal& caller,
                      const DiagnosticOptions& options) {
  JsonValue config = JsonValue::object();
  JsonValue domains = JsonValue::array();
  for (const DomainMetrics& domain : core.engine_->domain_metrics()) {
    domains.push_back(detail::domain_metrics_json(domain));
  }
  config.set("domains", std::move(domains));
  JsonValue documents = JsonValue::array();
  for (const DocumentInfo& info : core.repository_.list()) {
    if (!principal_allows(caller, Permission::Read, ResourceKind::Graph, info.name)) {
      continue;
    }
    JsonValue item = detail::document_info_json(info);
    Result<std::string> current = options.include_documents && info.current != 0
                                      ? core.repository_.get(info.kind, info.name, 0)
                                      : Result<std::string>(not_found_error("not included"));
    if (current.ok()) {
      current = detail::redact_document(caller, info.kind, std::move(current).value());
    }
    Result<JsonValue> parsed =
        current.ok() ? text::parse_json(*current) : Result<JsonValue>(current.status());
    if (parsed.ok()) {
      item.set("document", std::move(parsed).value());
    }
    documents.push_back(std::move(item));
  }
  config.set("documents", std::move(documents));
  return config;
}

// Each deployment's status with its node and edge metrics.
Result<JsonValue> deployments_json(ControlPlane& plane, const Principal& caller) {
  FE_ASSIGN_OR_RETURN(const std::vector<DeploymentInfo> infos, plane.deployments(caller));
  JsonValue deployments = JsonValue::array();
  for (const DeploymentInfo& info : infos) {
    JsonValue item = detail::deployment_json(info);
    Result<DeploymentMetrics> metrics = plane.deployment_metrics(caller, info.id);
    if (metrics.ok()) {
      JsonValue nodes = JsonValue::array();
      for (const NodeMetrics& node : metrics->nodes) {
        nodes.push_back(detail::node_metrics_json(node));
      }
      JsonValue edges = JsonValue::array();
      for (const EdgeMetrics& edge : metrics->edges) {
        edges.push_back(detail::edge_metrics_json(edge));
      }
      item.set("nodes", std::move(nodes));
      item.set("edges", std::move(edges));
    }
    deployments.push_back(std::move(item));
  }
  return deployments;
}

}  // namespace

Result<text::JsonValue> ControlPlane::export_diagnostics(const Principal& caller,
                                                         const DiagnosticOptions& options) {
  constexpr std::string_view kAction = "diagnostics.export";
  // Every document, deployment and log record: no single resource. Read on every resource as
  // well, as for a recording's contents: the logs and events below are not filtered per
  // resource (their messages are free text), and Debug on every resource is not read on it.
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Debug, kAction));
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Read, kAction));
  JsonValue bundle = JsonValue::object();
  bundle.set("kind", JsonValue::string("flowengine.diagnostics"));
  bundle.set("createdNs", JsonValue::integer(detail::wall_ns()));
  bundle.set("version", version_json());
  bundle.set("system", system_json(core_->engine_->capabilities()));
  bundle.set("config", config_json(*core_, caller, options));
  FE_ASSIGN_OR_RETURN(JsonValue deployments, deployments_json(*this, caller));
  bundle.set("deployments", std::move(deployments));
  JsonValue runs = JsonValue::array();
  FE_ASSIGN_OR_RETURN(const std::vector<PlanRunInfo> run_infos, this->runs(caller));
  for (const PlanRunInfo& info : run_infos) {
    runs.push_back(detail::plan_run_json(info));
  }
  bundle.set("runs", std::move(runs));
  bundle.set("recording", detail::recording_json(core_->recording_info()));
  if (options.include_logs) {
    JsonValue logs = JsonValue::array();
    for (const detail::LoggedRecord& record : core_->logs_.records()) {
      logs.push_back(log_json(record));
    }
    bundle.set("logs", std::move(logs));
    bundle.set("events", retained_events(*this, caller));
  }
  JsonValue redaction = JsonValue::object();
  redaction.set("policy",
                JsonValue::string("resolved secrets and tokens replaced by [REDACTED]; string "
                                  "values of credential-named members replaced; documents hold "
                                  "SecretRef names only"));
  bundle.set("redaction", std::move(redaction));
  JsonValue redacted = detail::redact_json(*this, bundle);
  (void)core_->audit(caller, AuditClass::Export, kAction, "diagnostics", {},
                     options.include_logs ? "with logs" : "without logs");
  return redacted;
}

}  // namespace fe::control
