// JSON forms of Control API results.
#include "control/json_forms.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/run_plan.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"

namespace fe::control::detail {

using text::JsonValue;

namespace {

JsonValue u64(std::uint64_t value) {
  return JsonValue::unsigned_integer(value);
}

JsonValue i64(std::int64_t value) {
  return JsonValue::integer(value);
}

JsonValue cpu_list(const std::vector<std::uint32_t>& cpus) {
  JsonValue out = JsonValue::array();
  for (const std::uint32_t cpu : cpus) {
    out.push_back(u64(cpu));
  }
  return out;
}

JsonValue strings(const std::vector<std::string>& items) {
  JsonValue out = JsonValue::array();
  for (const std::string& item : items) {
    out.push_back(JsonValue::string(item));
  }
  return out;
}

JsonValue latency_json(const LatencySummary& latency) {
  JsonValue out = JsonValue::object();
  out.set("count", u64(latency.count));
  out.set("totalNs", u64(latency.total_ns));
  out.set("maxNs", u64(latency.max_ns));
  out.set("p50Ns", u64(latency.p50_ns));
  out.set("p95Ns", u64(latency.p95_ns));
  out.set("p99Ns", u64(latency.p99_ns));
  return out;
}

JsonValue cpu_metrics_json(const CpuMetrics& cpu) {
  JsonValue out = JsonValue::object();
  out.set("supported", JsonValue::boolean(cpu.supported));
  out.set("currentCpu", i64(cpu.current_cpu));
  out.set("migrations", u64(cpu.migrations));
  out.set("degradations", u64(cpu.degradations));
  out.set("affinityFailures", u64(cpu.affinity_failures));
  out.set("effectivePlacement", string_json(placement_mode_name(cpu.effective_placement)));
  out.set("requested", cpu_list(cpu.requested));
  out.set("resolved", cpu_list(cpu.resolved));
  out.set("effective", cpu_list(cpu.effective));
  out.set("effectiveQos", string_json(thread_qos_name(cpu.effective_qos)));
  out.set("reasons", strings(cpu.reasons));
  return out;
}

bool credential_key(std::string_view key) {
  std::string lower(key);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower == "secretref") {
    return false;
  }
  return lower.find("token") != std::string::npos || lower.find("password") != std::string::npos ||
         lower.find("secret") != std::string::npos || lower == "apikey" || lower == "api_key";
}

}  // namespace

JsonValue string_json(std::string_view text) {
  return JsonValue::string(std::string(text));
}

JsonValue capabilities_json(const EngineCapabilities& capabilities) {
  JsonValue out = JsonValue::object();
  out.set("placementAutomatic", JsonValue::boolean(capabilities.placement_automatic));
  out.set("placementPrefer", JsonValue::boolean(capabilities.placement_prefer));
  out.set("placementRestrict", JsonValue::boolean(capabilities.placement_restrict));
  out.set("restrictRevocable", JsonValue::boolean(capabilities.restrict_revocable));
  out.set("cpuMetrics", JsonValue::boolean(capabilities.cpu_metrics));
  out.set("cpuTopology", JsonValue::boolean(capabilities.cpu_topology));
  out.set("threadQos", JsonValue::boolean(capabilities.thread_qos));
  out.set("dynamicPlugins", JsonValue::boolean(capabilities.dynamic_plugins));
  out.set("processPlugins", JsonValue::boolean(capabilities.process_plugins));
  return out;
}

JsonValue domain_metrics_json(const DomainMetrics& domain) {
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(domain.name));
  out.set("placement", string_json(placement_mode_name(domain.placement)));
  out.set("qos", string_json(thread_qos_name(domain.qos)));
  out.set("workers", u64(domain.workers));
  out.set("lowLatency", JsonValue::boolean(domain.low_latency));
  out.set("dedicated", JsonValue::boolean(domain.dedicated));
  out.set("activations", u64(domain.activations));
  out.set("queued", u64(domain.queued));
  out.set("running", u64(domain.running));
  out.set("utilization", JsonValue::number(domain.utilization));
  out.set("busyNs", u64(domain.busy_ns));
  out.set("maxQueueLatencyNs", u64(domain.max_queue_latency_ns));
  out.set("maxExecLatencyNs", u64(domain.max_exec_latency_ns));
  out.set("cpu", cpu_metrics_json(domain.cpu));
  return out;
}

JsonValue topology_json(const CpuTopology& topology) {
  JsonValue cpus = JsonValue::array();
  for (const LogicalCpu& cpu : topology.cpus) {
    JsonValue item = JsonValue::object();
    item.set("id", u64(cpu.id));
    item.set("core", u64(cpu.core));
    item.set("package", u64(cpu.package));
    item.set("numaNode", i64(cpu.numa_node));
    item.set("llc", i64(cpu.llc));
    item.set("coreClass", string_json(core_class_name(cpu.core_class)));
    item.set("allowed", JsonValue::boolean(cpu.allowed()));
    cpus.push_back(std::move(item));
  }
  JsonValue out = JsonValue::object();
  out.set("source", JsonValue::string(topology.source));
  out.set("cpus", std::move(cpus));
  out.set("notes", strings(topology.notes));
  return out;
}

JsonValue node_type_json(const NodeDescriptor& descriptor) {
  const auto ports = [](const std::vector<PortDescriptor>& list) {
    JsonValue out = JsonValue::array();
    for (const PortDescriptor& port : list) {
      JsonValue item = JsonValue::object();
      item.set("id", JsonValue::string(port.id));
      item.set("dataType", JsonValue::string(port.data_type));
      item.set("memoryDomain", string_json(memory_domain_name(port.memory_domain)));
      item.set("required", JsonValue::boolean(port.required));
      out.push_back(std::move(item));
    }
    return out;
  };
  JsonValue params = JsonValue::array();
  for (const ParamSpec& spec : descriptor.params) {
    JsonValue item = JsonValue::object();
    item.set("id", JsonValue::string(spec.id));
    item.set("type", string_json(param_type_name(spec.type)));
    item.set("default", spec.default_value.has_value() && !spec.sensitive
                            ? text::param_value_to_json(*spec.default_value)
                            : JsonValue());
    item.set("unit", JsonValue::string(spec.unit));
    item.set("updateMode", string_json(update_mode_name(spec.update_mode)));
    item.set("sensitive", JsonValue::boolean(spec.sensitive));
    item.set("enumValues", strings(spec.enum_values));
    params.push_back(std::move(item));
  }
  JsonValue groups = JsonValue::array();
  for (const InputGroupDescriptor& group : descriptor.input_groups) {
    JsonValue item = JsonValue::object();
    item.set("id", JsonValue::string(group.id));
    item.set("ports", strings(group.ports));
    JsonValue matchers = JsonValue::array();
    for (const MatcherKind kind : group.matchers) {
      matchers.push_back(string_json(matcher_kind_name(kind)));
    }
    item.set("matchers", std::move(matchers));
    item.set("matcher", string_json(matcher_kind_name(group.defaults.matcher)));
    groups.push_back(std::move(item));
  }
  JsonValue out = JsonValue::object();
  out.set("type", JsonValue::string(descriptor.type_id));
  out.set("displayName", JsonValue::string(descriptor.display_name));
  out.set("version", JsonValue::string(descriptor.version.to_string()));
  out.set("inputs", ports(descriptor.inputs));
  out.set("outputs", ports(descriptor.outputs));
  out.set("params", std::move(params));
  out.set("inputGroups", std::move(groups));
  return out;
}

JsonValue node_metrics_json(const NodeMetrics& node) {
  JsonValue out = JsonValue::object();
  out.set("id", JsonValue::string(node.id));
  out.set("typeId", JsonValue::string(node.type_id));
  out.set("domain", JsonValue::string(node.domain));
  out.set("activations", u64(node.activations));
  out.set("errors", u64(node.errors));
  out.set("inputs", u64(node.inputs));
  out.set("outputs", u64(node.outputs));
  out.set("inFlight", u64(node.in_flight));
  out.set("latency", latency_json(node.latency));
  out.set("timestampNs", i64(node.timestamp_ns));
  return out;
}

JsonValue edge_metrics_json(const EdgeMetrics& edge) {
  JsonValue out = JsonValue::object();
  out.set("id", JsonValue::string(edge.id));
  out.set("policy", string_json(queue_full_policy_name(edge.policy)));
  out.set("maxPackets", u64(edge.max_packets));
  out.set("depth", u64(edge.depth));
  out.set("bytes", u64(edge.bytes));
  out.set("peakDepth", u64(edge.peak_depth));
  out.set("pushed", u64(edge.pushed));
  out.set("popped", u64(edge.popped));
  out.set("dropped", u64(edge.dropped));
  out.set("spilled", u64(edge.spilled));
  out.set("maxWaitNs", u64(edge.max_wait_ns));
  out.set("backpressureNs", u64(edge.backpressure_ns));
  return out;
}

JsonValue progress_json(const RunProgress& progress) {
  JsonValue out = JsonValue::object();
  out.set("runId", u64(progress.run_id));
  out.set("mode", string_json(run_mode_name(progress.mode)));
  out.set("state", string_json(run_state_name(progress.state)));
  out.set("elapsedNs", i64(progress.elapsed_ns));
  out.set("activations", u64(progress.activations));
  out.set("sourcePackets", u64(progress.source_packets));
  out.set("sinkPackets", u64(progress.sink_packets));
  out.set("finishedNodes", u64(progress.finished_nodes));
  out.set("nodes", u64(progress.nodes));
  out.set("fraction", JsonValue::number(progress.fraction));
  out.set("configEpoch", u64(progress.config_epoch));
  return out;
}

JsonValue deployment_json(const DeploymentInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("id", u64(info.id));
  out.set("graph", JsonValue::string(info.graph));
  out.set("graphRevision", u64(info.graph_revision));
  out.set("profile", JsonValue::string(info.profile));
  out.set("runConfig", JsonValue::string(info.run_config));
  out.set("progress", progress_json(info.progress));
  out.set("result", info.has_result ? status_to_json(info.result) : JsonValue::null());
  JsonValue outputs = JsonValue::object();
  for (const auto& [name, count] : info.outputs) {
    outputs.set(name, u64(count));
  }
  out.set("outputs", std::move(outputs));
  return out;
}

JsonValue plan_run_json(const PlanRunInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("id", u64(info.id));
  out.set("plan", JsonValue::string(info.plan));
  out.set("planRevision", u64(info.plan_revision));
  out.set("outcome", string_json(run_outcome_name(info.outcome)));
  out.set("currentPhase", info.current_phase.has_value()
                              ? string_json(phase_kind_name(*info.current_phase))
                              : JsonValue::null());
  out.set("done", JsonValue::boolean(info.done));
  out.set("status", info.done ? status_to_json(info.status) : JsonValue::null());
  return out;
}

JsonValue plan_run_result_json(const PlanRunResult& result) {
  JsonValue out = JsonValue::object();
  out.set("runId", u64(result.run_id));
  out.set("outcome", string_json(run_outcome_name(result.outcome)));
  out.set("status", status_to_json(result.status));
  JsonValue phases = JsonValue::array();
  for (const PhaseResult& phase : result.phases) {
    JsonValue item = JsonValue::object();
    item.set("phase", string_json(phase_kind_name(phase.phase)));
    item.set("state", string_json(phase_state_name(phase.state)));
    item.set("status", status_to_json(phase.status));
    item.set("attempts", u64(phase.attempts));
    JsonValue outputs = JsonValue::object();
    for (const auto& [name, packets] : phase.outputs) {
      outputs.set(name, u64(packets.size()));
    }
    item.set("outputs", std::move(outputs));
    phases.push_back(std::move(item));
  }
  out.set("phases", std::move(phases));
  return out;
}

JsonValue recording_json(const RecordingInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("active", JsonValue::boolean(info.active));
  out.set("name", JsonValue::string(info.name));
  out.set("directory", JsonValue::string(info.directory));
  out.set("policy", info.policy);
  out.set("packetsRecorded", u64(info.packets_recorded));
  out.set("packetsDropped", u64(info.packets_dropped));
  out.set("timelineRecorded", u64(info.timeline_recorded));
  out.set("bytesWritten", u64(info.bytes_written));
  out.set("stopReason", status_to_json(info.stop_reason));
  return out;
}

JsonValue document_info_json(const DocumentInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("kind", string_json(kind_name(info.kind)));
  out.set("name", JsonValue::string(info.name));
  out.set("hasDraft", JsonValue::boolean(info.has_draft));
  out.set("current", u64(info.current));
  JsonValue revisions = JsonValue::array();
  for (const DocumentRevision& revision : info.revisions) {
    JsonValue item = JsonValue::object();
    item.set("revision", u64(revision.revision));
    item.set("publishedNs", i64(revision.published_ns));
    item.set("publisher", JsonValue::string(revision.publisher));
    revisions.push_back(std::move(item));
  }
  out.set("revisions", std::move(revisions));
  return out;
}

JsonValue param_set_json(const ParamSet& params) {
  JsonValue out = JsonValue::object();
  for (const auto& [id, value] : params.entries()) {
    out.set(id, text::param_value_to_json(value));
  }
  return out;
}

JsonValue operation_record_json(const OperationRecord& record) {
  JsonValue out = JsonValue::object();
  out.set("id", u64(record.id));
  out.set("caller", JsonValue::string(record.caller));
  out.set("runId", u64(record.run_id));
  out.set("node", JsonValue::string(record.node));
  out.set("operation", JsonValue::string(record.operation));
  out.set("paramDigest", JsonValue::string(record.param_digest));
  out.set("paramSummary", JsonValue::string(record.param_summary));
  out.set("idempotencyKey", JsonValue::string(record.idempotency_key));
  out.set("startedNs", i64(record.started_ns));
  out.set("endedNs", i64(record.ended_ns));
  out.set("state", string_json(operation_state_name(record.state)));
  out.set("status", status_to_json(record.status));
  out.set("result", param_set_json(record.result));
  return out;
}

JsonValue config_commit_json(const ConfigCommit& commit) {
  JsonValue out = JsonValue::object();
  out.set("epoch", u64(commit.epoch));
  out.set("mode", string_json(update_mode_name(commit.mode)));
  out.set("boundary", string_json(effect_boundary_name(commit.boundary)));
  out.set("barrierId", u64(commit.barrier_id));
  out.set("applied", JsonValue::boolean(commit.applied));
  out.set("nodes", strings(commit.nodes));
  return out;
}

JsonValue provenance_json(const ParamProvenance& provenance) {
  const auto optional_value = [](const std::optional<ParamValue>& value) {
    return value.has_value() ? text::param_value_to_json(*value) : JsonValue::null();
  };
  JsonValue out = JsonValue::object();
  out.set("param", JsonValue::string(provenance.param));
  out.set("type", string_json(param_type_name(provenance.type)));
  out.set("updateMode", string_json(update_mode_name(provenance.update_mode)));
  out.set("category", string_json(param_category_name(provenance.category)));
  out.set("sensitive", JsonValue::boolean(provenance.sensitive));
  out.set("unit", JsonValue::string(provenance.unit));
  out.set("current", optional_value(provenance.current));
  out.set("source", string_json(param_layer_name(provenance.source)));
  out.set("defaultValue", optional_value(provenance.default_value));
  out.set("graphValue", optional_value(provenance.graph_value));
  out.set("deploymentValue", optional_value(provenance.deployment_value));
  out.set("runValue", optional_value(provenance.run_value));
  out.set("runtimeValue", optional_value(provenance.runtime_value));
  out.set("appliedEpoch", u64(provenance.applied_epoch));
  out.set("runtimeEpoch", u64(provenance.runtime_epoch));
  return out;
}

// NOLINTNEXTLINE(misc-no-recursion): bounded by the value's nesting.
JsonValue redact_json(const ControlPlane& plane, const JsonValue& value) {
  switch (value.type()) {
    case text::JsonType::String:
      return JsonValue::string(plane.redact(value.as_string()));
    case text::JsonType::Array: {
      JsonValue out = JsonValue::array();
      for (const JsonValue& item : value.items()) {
        out.push_back(redact_json(plane, item));
      }
      return out;
    }
    case text::JsonType::Object: {
      JsonValue out = JsonValue::object();
      for (const auto& [key, member] : value.members()) {
        // Any value under a credential key (a number, an object, null included) but a
        // SecretRef ({"secretRef": "<name>"} and nothing else), which names a secret without
        // holding it.
        const JsonValue* ref = member.is_object() ? member.find("secretRef") : nullptr;
        const bool secret_ref = ref != nullptr && ref->is_string() && member.size() == 1;
        out.set(plane.redact(key), credential_key(key) && !secret_ref
                                       ? JsonValue::string("[REDACTED]")
                                       : redact_json(plane, member));
      }
      return out;
    }
    default:
      return value;
  }
}

}  // namespace fe::control::detail
