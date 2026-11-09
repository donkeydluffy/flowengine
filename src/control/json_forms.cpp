// JSON forms of Control API results.
#include "control/json_forms.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/cpu.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/transport_metrics.h"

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

// One connection of a transport (E5, FR-OBS-006). The means are per frame (zero without one).
JsonValue transport_channel_json(const TransportChannelMetrics& channel) {
  JsonValue rtt = JsonValue::object();
  rtt.set("known", JsonValue::boolean(channel.rtt.known));
  rtt.set("samples", u64(channel.rtt.samples));
  rtt.set("lastNs", i64(channel.rtt.last_ns));
  rtt.set("minNs", i64(channel.rtt.min_ns));
  rtt.set("avgNs", i64(channel.rtt.avg_ns));
  rtt.set("maxNs", i64(channel.rtt.max_ns));
  JsonValue out = JsonValue::object();
  out.set("rtt", std::move(rtt));
  out.set("bytesSent", u64(channel.bytes_sent));
  out.set("bytesReceived", u64(channel.bytes_received));
  out.set("framesSent", u64(channel.frames_sent));
  out.set("framesReceived", u64(channel.frames_received));
  out.set("sendBytesPerS", JsonValue::number(channel.send_bytes_per_s));
  out.set("receiveBytesPerS", JsonValue::number(channel.receive_bytes_per_s));
  out.set("bandwidthWindowNs", i64(channel.bandwidth_window_ns));
  out.set("serializeNs", u64(channel.serialize_ns));
  out.set("deserializeNs", u64(channel.deserialize_ns));
  out.set("serializeAvgNs",
          u64(channel.frames_sent != 0 ? channel.serialize_ns / channel.frames_sent : 0));
  out.set("deserializeAvgNs",
          u64(channel.frames_received != 0 ? channel.deserialize_ns / channel.frames_received : 0));
  return out;
}

JsonValue transport_metrics_json(const TransportMetrics& transport) {
  JsonValue out = JsonValue::object();
  out.set("control", transport_channel_json(transport.control));
  if (transport.has_data) {
    out.set("data", transport_channel_json(transport.data));
  }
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

JsonValue numa_nodes_json(const std::vector<std::int32_t>& nodes) {
  JsonValue out = JsonValue::array();
  for (const std::int32_t node : nodes) {
    out.push_back(i64(node));
  }
  return out;
}

JsonValue numa_metrics_json(const NumaMetrics& numa) {
  JsonValue out = JsonValue::object();
  out.set("numa", string_json(numa_policy_name(numa.policy)));
  out.set("onFailure", string_json(numa_failure_policy_name(numa.on_failure)));
  out.set("requested", numa_nodes_json(numa.requested));
  out.set("effectiveBinding", string_json(numa_binding_name(numa.effective_binding)));
  out.set("effective", numa_nodes_json(numa.effective));
  out.set("mismatchedBlocks", u64(numa.mismatched_blocks));
  out.set("degradations", u64(numa.degradations));
  out.set("reasons", strings(numa.reasons));
  return out;
}

// The lowercase words of a key: split at '_', '-', '.', ' ' and camelCase boundaries
// ("maxTokens" -> max, tokens; "APIKey" -> api, key).
std::vector<std::string> key_words(std::string_view key) {
  std::vector<std::string> words;
  std::string word;
  const auto flush = [&] {
    if (!word.empty()) {
      words.push_back(std::move(word));
      word.clear();
    }
  };
  for (std::size_t i = 0; i < key.size(); ++i) {
    const auto c = static_cast<unsigned char>(key[i]);
    if (c == '_' || c == '-' || c == '.' || c == ' ') {
      flush();
      continue;
    }
    if (std::isupper(c) != 0 && i > 0) {
      const auto previous = static_cast<unsigned char>(key[i - 1]);
      const bool next_lower =
          i + 1 < key.size() && std::islower(static_cast<unsigned char>(key[i + 1])) != 0;
      if (std::islower(previous) != 0 || std::isdigit(previous) != 0 ||
          (std::isupper(previous) != 0 && next_lower)) {
        flush();
      }
    }
    word.push_back(static_cast<char>(std::tolower(c)));
  }
  flush();
  return words;
}

bool ends_with(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// A key naming a credential: a word containing "password" or "secret", a last word ending in
// "token" (token, access_token, authtoken; not max_tokens or tokenCount), or an API key
// (apiKey, api_key, x-api-key).
bool credential_key(std::string_view key) {
  const std::vector<std::string> words = key_words(key);
  if (words.empty() || (words.size() == 1 && words[0] == "secretref") ||
      (words.size() == 2 && words[0] == "secret" && words[1] == "ref")) {
    return false;  // a SecretRef member
  }
  for (std::size_t i = 0; i < words.size(); ++i) {
    const std::string& word = words[i];
    if (word.find("password") != std::string::npos || word.find("secret") != std::string::npos ||
        ends_with(word, "apikey") || (word == "key" && i > 0 && words[i - 1] == "api")) {
      return true;
    }
  }
  return ends_with(words.back(), "token");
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
  out.set("numaPlacement", JsonValue::boolean(capabilities.numa_placement));
  out.set("cpuMetrics", JsonValue::boolean(capabilities.cpu_metrics));
  out.set("cpuTopology", JsonValue::boolean(capabilities.cpu_topology));
  out.set("threadQos", JsonValue::boolean(capabilities.thread_qos));
  out.set("dynamicPlugins", JsonValue::boolean(capabilities.dynamic_plugins));
  out.set("processPlugins", JsonValue::boolean(capabilities.process_plugins));
  out.set("debugger", JsonValue::boolean(capabilities.debugger));
  return out;
}

JsonValue domain_metrics_json(const DomainMetrics& domain) {
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(domain.name));
  out.set("placement", string_json(placement_mode_name(domain.placement)));
  out.set("onPlacementFailure", string_json(cpu_failure_policy_name(domain.on_placement_failure)));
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
  out.set("memory", numa_metrics_json(domain.memory));
  // Phase activation (FR-EXEC-004).
  JsonValue phases = JsonValue::array();
  for (const PhaseKind phase : domain.active_phases) {
    phases.push_back(string_json(phase_kind_name(phase)));
  }
  out.set("activePhases", std::move(phases));
  out.set("active", JsonValue::boolean(domain.active));
  out.set("deactivations", u64(domain.deactivations));
  out.set("useReleasedCpus", JsonValue::boolean(domain.use_released_cpus));
  out.set("borrowedCpus", cpu_list(domain.borrowed_cpus));
  JsonValue table = JsonValue::array();
  for (const DomainPhasePlacement& entry : domain.phases) {
    JsonValue item = JsonValue::object();
    item.set("phase", string_json(phase_kind_name(entry.phase)));
    item.set("active", JsonValue::boolean(entry.active));
    item.set("cpus", cpu_list(entry.cpus));
    table.push_back(std::move(item));
  }
  out.set("phases", std::move(table));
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
  out.set("threadModel", string_json(thread_model_name(descriptor.thread_model)));
  out.set("placementGuarantee",
          string_json(placement_guarantee_name(placement_guarantee(descriptor.thread_model))));
  out.set("determinism", string_json(determinism_name(descriptor.determinism)));
  JsonValue tolerance = JsonValue::object();
  tolerance.set("abs", JsonValue::number(descriptor.tolerance.abs));
  tolerance.set("rel", JsonValue::number(descriptor.tolerance.rel));
  out.set("tolerance", std::move(tolerance));
  JsonValue deadline = JsonValue::object();
  deadline.set("budgetNs", JsonValue::integer(descriptor.deadline.budget_ns));
  deadline.set("onMiss", string_json(deadline_miss_policy_name(descriptor.deadline.on_miss)));
  out.set("deadline", std::move(deadline));
  return out;
}

JsonValue warmup_json(const WarmupInfo& warmup) {
  JsonValue out = JsonValue::object();
  out.set("state", string_json(warmup_state_name(warmup.state)));
  out.set("estimatedNs", i64(warmup.estimated_ns));
  out.set("done", u64(warmup.done));
  out.set("total", u64(warmup.total));
  out.set("fraction",
          warmup.fraction() >= 0.0 ? JsonValue::number(warmup.fraction()) : JsonValue::null());
  out.set("elapsedNs", i64(warmup.elapsed_ns));
  return out;
}

JsonValue deadline_metrics_json(const DeadlineMetrics& deadline) {
  JsonValue out = JsonValue::object();
  out.set("activations", u64(deadline.activations));
  out.set("misses", u64(deadline.misses));
  out.set("drops", u64(deadline.drops));
  out.set("degraded", u64(deadline.degraded));
  out.set("totalLatenessNs", u64(deadline.total_lateness_ns));
  out.set("maxLatenessNs", u64(deadline.max_lateness_ns));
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
  out.set("conversions", u64(node.conversions));
  out.set("conversionBytes", u64(node.conversion_bytes));
  JsonValue threads = JsonValue::array();
  for (const NodeThreadMetrics& thread : node.threads) {
    JsonValue item = JsonValue::object();
    item.set("name", JsonValue::string(thread.name));
    item.set("runScoped", JsonValue::boolean(thread.run_scoped));
    item.set("predatesUpdate", JsonValue::boolean(thread.predates_update));
    item.set("cpu", cpu_metrics_json(thread.cpu));
    threads.push_back(std::move(item));
  }
  out.set("threads", std::move(threads));
  out.set("threadsStarted", u64(node.threads_started));
  out.set("warmup", warmup_json(node.warmup));
  out.set("deadline", deadline_metrics_json(node.deadline));
  if (node.transport.has_value()) {
    out.set("transport", transport_metrics_json(*node.transport));
  }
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
  out.set("coalesced", u64(edge.coalesced));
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
  out.set("membershipEpoch", u64(progress.membership_epoch));
  out.set("debugTainted", JsonValue::boolean(progress.debug_tainted));
  out.set("debugStops", u64(progress.debug_stops));
  out.set("firstOutputNs", i64(progress.first_output_ns));
  out.set("lastOutputNs", i64(progress.last_output_ns));
  return out;
}

JsonValue membership_report_json(const MembershipReport& report) {
  JsonValue out = JsonValue::object();
  out.set("instance", JsonValue::string(report.instance));
  out.set("added", strings(report.added));
  out.set("removed", strings(report.removed));
  out.set("fromRevision", u64(report.from_revision));
  out.set("revision", u64(report.revision));
  out.set("previousMembershipEpoch", u64(report.previous_membership_epoch));
  out.set("membershipEpoch", u64(report.membership_epoch));
  out.set("cutover", cutover_report_json(report.cutover));
  return out;
}

JsonValue cutover_report_json(const CutoverReport& report) {
  JsonValue out = JsonValue::object();
  out.set("mode", string_json(cutover_mode_name(report.mode)));
  out.set("graph", JsonValue::string(report.graph));
  out.set("fromRevision", u64(report.from_revision));
  out.set("toRevision", u64(report.to_revision));
  out.set("membershipEpoch", u64(report.membership_epoch));
  JsonValue compatibility = JsonValue::object();
  compatibility.set("compatible", JsonValue::boolean(report.compatibility.compatible));
  JsonValue issues = JsonValue::array();
  for (const CutoverIssue& issue : report.compatibility.issues) {
    JsonValue item = JsonValue::object();
    item.set("node", JsonValue::string(issue.node));
    item.set("message", JsonValue::string(issue.message));
    issues.push_back(std::move(item));
  }
  compatibility.set("issues", std::move(issues));
  compatibility.set("carried", strings(report.compatibility.carried));
  compatibility.set("migrated", strings(report.compatibility.migrated));
  compatibility.set("dropped", strings(report.compatibility.dropped));
  compatibility.set("fresh", strings(report.compatibility.fresh));
  out.set("compatibility", std::move(compatibility));
  JsonValue steps = JsonValue::array();
  for (const CutoverStepRecord& step : report.steps) {
    JsonValue item = JsonValue::object();
    item.set("step", string_json(cutover_step_name(step.step)));
    item.set("status", status_to_json(step.status));
    item.set("startedNs", i64(step.started_ns));
    item.set("endedNs", i64(step.ended_ns));
    steps.push_back(std::move(item));
  }
  out.set("steps", std::move(steps));
  if (report.checkpoint.has_value()) {
    JsonValue checkpoint = JsonValue::object();
    checkpoint.set("id", u64(report.checkpoint->id));
    checkpoint.set("location", JsonValue::string(report.checkpoint->location));
    checkpoint.set("barrierId", u64(report.checkpoint->barrier_id));
    checkpoint.set("configEpoch", u64(report.checkpoint->config_epoch));
    checkpoint.set("exactlyOnce", JsonValue::boolean(report.checkpoint->exactly_once));
    out.set("checkpoint", std::move(checkpoint));
  } else {
    out.set("checkpoint", JsonValue::null());
  }
  out.set("oldHaltedNs", i64(report.old_halted_ns));
  out.set("newRunningNs", i64(report.new_running_ns));
  out.set("gapNs", i64(report.gap_ns));
  out.set("oldLastOutputNs", i64(report.old_last_output_ns));
  JsonValue skipped = JsonValue::object();
  for (const auto& [input, count] : report.skipped_inputs) {
    skipped.set(input, u64(count));
  }
  out.set("skippedInputs", std::move(skipped));
  out.set("oldState", string_json(run_state_name(report.old_state)));
  return out;
}

JsonValue domain_update_json(const DomainUpdateReport& report) {
  JsonValue out = JsonValue::object();
  out.set("before", domain_metrics_json(report.before));
  out.set("after", domain_metrics_json(report.after));
  out.set("instances", u64(report.instances));
  out.set("heldNs", i64(report.held_ns));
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
  out.set("lastCutover", info.last_cutover.has_value() ? cutover_report_json(*info.last_cutover)
                                                       : JsonValue::null());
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
  out.set("debugTainted", JsonValue::boolean(info.debug_tainted));
  out.set("rerunOf", info.rerun_of.has_value() ? u64(*info.rerun_of) : JsonValue::null());
  out.set("rerunPhase", info.rerun_phase.has_value()
                            ? string_json(phase_kind_name(*info.rerun_phase))
                            : JsonValue::null());
  JsonValue phases = JsonValue::array();
  for (const PlanRunPhase& phase : info.phases) {
    JsonValue item = JsonValue::object();
    item.set("phase", string_json(phase_kind_name(phase.phase)));
    item.set("graph", JsonValue::string(phase.graph));
    item.set("graphRevision", u64(phase.graph_revision));
    phases.push_back(std::move(item));
  }
  out.set("phases", std::move(phases));
  return out;
}

JsonValue plan_run_result_json(const PlanRunResult& result) {
  JsonValue out = JsonValue::object();
  out.set("runId", u64(result.run_id));
  out.set("outcome", string_json(run_outcome_name(result.outcome)));
  out.set("status", status_to_json(result.status));
  out.set("debugTainted", JsonValue::boolean(result.debug_tainted));
  out.set("rerunOf", result.rerun_of.has_value() ? u64(*result.rerun_of) : JsonValue::null());
  out.set("rerunPhase", result.rerun_phase.has_value()
                            ? string_json(phase_kind_name(*result.rerun_phase))
                            : JsonValue::null());
  JsonValue phases = JsonValue::array();
  for (const PhaseResult& phase : result.phases) {
    JsonValue item = JsonValue::object();
    item.set("phase", string_json(phase_kind_name(phase.phase)));
    item.set("state", string_json(phase_state_name(phase.state)));
    item.set("status", status_to_json(phase.status));
    item.set("attempts", u64(phase.attempts));
    item.set("detail", JsonValue::string(phase.detail));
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
  // The recording is written to <recording root>/<name> (just `name` without a root).
  out.set("directory", JsonValue::string(info.name));
  out.set("policy", info.policy);
  out.set("packetsRecorded", u64(info.packets_recorded));
  out.set("packetsDropped", u64(info.packets_dropped));
  out.set("timelineRecorded", u64(info.timeline_recorded));
  out.set("bytesWritten", u64(info.bytes_written));
  out.set("stopReason", status_to_json(name_path(info.stop_reason, info.directory, info.name)));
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
JsonValue redact_json(const JsonValue& value,
                      const std::function<std::string(std::string_view)>& redact) {
  const auto text = [&redact](const std::string& in) { return redact ? redact(in) : in; };
  switch (value.type()) {
    case text::JsonType::String:
      return JsonValue::string(text(value.as_string()));
    case text::JsonType::Array: {
      JsonValue out = JsonValue::array();
      for (const JsonValue& item : value.items()) {
        out.push_back(redact_json(item, redact));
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
        out.set(text(key), credential_key(key) && !secret_ref ? JsonValue::string("[REDACTED]")
                                                              : redact_json(member, redact));
      }
      return out;
    }
    default:
      return value;
  }
}

JsonValue redact_json(const ControlPlane& plane, const JsonValue& value) {
  return redact_json(value, [&plane](std::string_view text) { return plane.redact(text); });
}

// ---- Debugging ----

namespace {

JsonValue optional_phase(const std::optional<PhaseKind>& phase) {
  return phase.has_value() ? string_json(phase_kind_name(*phase)) : JsonValue::null();
}

JsonValue optional_step(const std::optional<StepKind>& step) {
  return step.has_value() ? string_json(step_kind_name(*step)) : JsonValue::null();
}

JsonValue header_json(const PacketHeader& header) {
  JsonValue out = JsonValue::object();
  out.set("packetId", u64(header.packet_id));
  out.set("runId", u64(header.run_id));
  out.set("graphRevision", u64(header.graph_revision));
  out.set("phaseId", u64(header.phase_id));
  out.set("configEpoch", u64(header.config_epoch));
  out.set("membershipEpoch", u64(header.membership_epoch));
  out.set("streamKey", u64(header.stream_key));
  out.set("frame", u64(header.sequence));
  out.set("eventTimeNs", i64(header.event_time_ns));
  out.set("ingestTimeNs", i64(header.ingest_time_ns));
  out.set("schemaId", u64(header.schema_id));
  out.set("schemaVersion", u64(header.schema_version));
  out.set("flags", u64(static_cast<std::uint32_t>(header.flags)));
  return out;
}

JsonValue metadata_json(const MetadataValue& value) {
  if (const bool* flag = std::get_if<bool>(&value)) {
    return JsonValue::boolean(*flag);
  }
  if (const std::int64_t* number = std::get_if<std::int64_t>(&value)) {
    return JsonValue::integer(*number);
  }
  if (const double* real = std::get_if<double>(&value)) {
    return std::isfinite(*real) ? JsonValue::number(*real)
                                : JsonValue::string(std::to_string(*real));
  }
  return JsonValue::string(std::get<std::string>(value));
}

std::string hex(const std::string& bytes) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char c : bytes) {
    const auto byte = static_cast<unsigned char>(c);
    out.push_back(kDigits[byte >> 4U]);
    out.push_back(kDigits[byte & 0x0FU]);
  }
  return out;
}

JsonValue views_json(const std::vector<PacketView>& views) {
  JsonValue out = JsonValue::array();
  for (const PacketView& view : views) {
    out.push_back(packet_view_json(view));
  }
  return out;
}

}  // namespace

JsonValue breakpoint_json(const BreakpointInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("id", u64(info.id));
  out.set("kind", string_json(breakpoint_kind_name(info.spec.kind)));
  out.set("node", JsonValue::string(info.spec.node));
  out.set("edge", JsonValue::string(info.spec.edge));
  out.set("packetId", u64(info.spec.packet_id));
  out.set("phase", optional_phase(info.spec.phase));
  out.set("condition", JsonValue::string(info.spec.condition));
  out.set("hits", u64(info.hits));
  return out;
}

JsonValue debug_stop_json(const DebugStop& stop) {
  JsonValue out = JsonValue::object();
  out.set("id", u64(stop.id));
  out.set("point", string_json(stop_point_name(stop.point)));
  out.set("breakpoint", u64(stop.breakpoint));
  out.set("step", optional_step(stop.step));
  out.set("graph", JsonValue::string(stop.graph));
  out.set("runId", u64(stop.run_id));
  out.set("planRunId", u64(stop.plan_run_id));
  out.set("phase", optional_phase(stop.phase));
  out.set("node", JsonValue::string(stop.node));
  out.set("edge", JsonValue::string(stop.edge));
  out.set("packet", stop.packet.has_value() ? header_json(*stop.packet) : JsonValue::null());
  out.set("timeNs", i64(stop.time_ns));
  return out;
}

JsonValue debug_session_json(const DebugSessionInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("deployment", u64(info.target.deployment));
  out.set("run", u64(info.target.run));
  out.set("open", JsonValue::boolean(info.open));
  out.set("intrusive", JsonValue::boolean(info.intrusive));
  out.set("tainted", JsonValue::boolean(info.tainted));
  JsonValue breakpoints = JsonValue::array();
  for (const BreakpointInfo& breakpoint : info.breakpoints) {
    breakpoints.push_back(breakpoint_json(breakpoint));
  }
  out.set("breakpoints", std::move(breakpoints));
  JsonValue stops = JsonValue::array();
  for (const DebugStop& stop : info.stops) {
    stops.push_back(debug_stop_json(stop));
  }
  out.set("stops", std::move(stops));
  return out;
}

JsonValue debug_event_json(const DebugEvent& event) {
  JsonValue out = JsonValue::object();
  out.set("action", string_json(debug_action_name(event.action)));
  out.set("stop", u64(event.stop));
  out.set("breakpoint", u64(event.breakpoint));
  out.set("point", string_json(stop_point_name(event.point)));
  out.set("step", optional_step(event.step));
  out.set("edge", JsonValue::string(event.edge));
  return out;
}

JsonValue packet_view_json(const PacketView& view) {
  JsonValue out = header_json(view.header);
  out.set("control", string_json(control_kind_name(view.control)));
  JsonValue metadata = JsonValue::object();
  for (const auto& [key, value] : view.metadata) {
    metadata.set(key, metadata_json(value));
  }
  out.set("metadata", std::move(metadata));
  out.set("payloadBytes", u64(view.payload_bytes));
  JsonValue payloads = JsonValue::array();
  for (const PayloadPreview& payload : view.payloads) {
    JsonValue item = JsonValue::object();
    item.set("index", u64(payload.index));
    item.set("length", u64(payload.length));
    item.set("domain", string_json(memory_domain_name(payload.domain)));
    item.set("numaNode", i64(payload.numa_node));
    item.set("plane", u64(payload.plane));
    item.set("elementSize", u64(payload.element_size));
    JsonValue shape = JsonValue::array();
    for (const std::size_t dim : payload.shape) {
      shape.push_back(u64(dim));
    }
    item.set("shape", std::move(shape));
    item.set("readable", JsonValue::boolean(payload.readable));
    item.set("stride", u64(payload.stride));
    item.set("hex", JsonValue::string(hex(payload.bytes)));
    payloads.push_back(std::move(item));
  }
  out.set("payloads", std::move(payloads));
  return out;
}

JsonValue inspection_json(const Inspection& inspection) {
  JsonValue out = JsonValue::object();
  out.set("stop",
          inspection.stop.has_value() ? debug_stop_json(*inspection.stop) : JsonValue::null());
  out.set("node", JsonValue::string(inspection.node));
  out.set("packet",
          inspection.packet.has_value() ? packet_view_json(*inspection.packet) : JsonValue::null());
  JsonValue bundle = JsonValue::array();
  for (const std::vector<PacketView>& port : inspection.bundle) {
    bundle.push_back(views_json(port));
  }
  out.set("bundle", std::move(bundle));
  out.set("bundleGroup", JsonValue::string(inspection.bundle_group));
  out.set("bundleReason", JsonValue::string(inspection.bundle_reason));
  out.set("bundleKey", u64(inspection.bundle_key));
  out.set("outputs", views_json(inspection.outputs));
  JsonValue candidates = JsonValue::array();
  for (const MatcherCandidate& candidate : inspection.candidates) {
    JsonValue item = JsonValue::object();
    item.set("group", JsonValue::string(candidate.group));
    item.set("port", JsonValue::string(candidate.port));
    item.set("used", JsonValue::boolean(candidate.used));
    item.set("packet", packet_view_json(candidate.packet));
    candidates.push_back(std::move(item));
  }
  out.set("candidates", std::move(candidates));
  JsonValue inputs = JsonValue::array();
  for (const EdgeInspection& edge : inspection.inputs) {
    JsonValue item = JsonValue::object();
    item.set("edge", JsonValue::string(edge.edge));
    item.set("depth", u64(edge.depth));
    item.set("bytes", u64(edge.bytes));
    item.set("staged", u64(edge.staged));
    item.set("head", views_json(edge.head));
    inputs.push_back(std::move(item));
  }
  out.set("inputs", std::move(inputs));
  out.set("truncated", u64(inspection.truncated));
  return out;
}

JsonValue status_json(const Status& status) {
  JsonValue out = JsonValue::object();
  out.set("code", string_json(status_code_name(status.code())));
  out.set("message", JsonValue::string(status.message()));
  return out;
}

JsonValue repro_bundle_json(const ReproBundleInfo& info) {
  JsonValue out = JsonValue::object();
  out.set("directory", JsonValue::string(info.directory));
  out.set("node", JsonValue::string(info.node));
  out.set("type", JsonValue::string(info.type_id));
  out.set("packet", header_json(info.packet));
  out.set("port", JsonValue::string(info.port));
  out.set("entrySequence", u64(info.entry_sequence));
  JsonValue inputs = JsonValue::object();
  for (const auto& [port, count] : info.inputs) {
    inputs.set(port, u64(count));
  }
  out.set("inputs", std::move(inputs));
  out.set("expected", status_json(info.expected));
  return out;
}

// ---- Packets of debug interventions ----

namespace {

Status packet_error(const std::string& where, const std::string& problem) {
  return invalid_argument_error("packet." + where + ": " + problem);
}

Result<std::uint64_t> header_u64(const JsonValue& member, const std::string& key) {
  const bool non_negative = member.type() == text::JsonType::UInt ||
                            (member.type() == text::JsonType::Int && member.as_int() >= 0);
  if (!non_negative) {
    return packet_error("header." + key, "must be a non-negative integer");
  }
  return member.as_uint();
}

std::uint64_t* u64_field(PacketHeader& header, const std::string& key) {
  if (key == "packetId") {
    return &header.packet_id;
  }
  if (key == "streamKey") {
    return &header.stream_key;
  }
  if (key == "sequence" || key == "frame") {
    return &header.sequence;
  }
  return key == "configEpoch" ? &header.config_epoch : nullptr;
}

std::uint32_t* u32_field(PacketHeader& header, const std::string& key) {
  if (key == "schemaId") {
    return &header.schema_id;
  }
  return key == "schemaVersion" ? &header.schema_version : nullptr;
}

Status header_from_json(const JsonValue& value, PacketHeader& header) {
  if (!value.is_object()) {
    return packet_error("header", "must be an object");
  }
  for (const auto& [key, member] : value.members()) {
    if (key == "eventTimeNs" || key == "ingestTimeNs") {
      if (member.type() != text::JsonType::Int) {
        return packet_error("header." + key, "must be an integer");
      }
      (key == "eventTimeNs" ? header.event_time_ns : header.ingest_time_ns) = member.as_int();
      continue;
    }
    std::uint64_t* wide = u64_field(header, key);
    std::uint32_t* narrow = u32_field(header, key);
    if (wide == nullptr && narrow == nullptr) {
      return packet_error("header", "unknown member \"" + key + "\"");
    }
    FE_ASSIGN_OR_RETURN(const std::uint64_t number, header_u64(member, key));
    if (wide != nullptr) {
      *wide = number;
    } else if (number <= std::numeric_limits<std::uint32_t>::max()) {
      *narrow = static_cast<std::uint32_t>(number);
    } else {
      return packet_error("header." + key, "is out of range");
    }
  }
  return {};
}

Status metadata_from_json(const JsonValue& value, Metadata& metadata) {
  if (!value.is_object()) {
    return packet_error("metadata", "must be an object");
  }
  for (const auto& [key, member] : value.members()) {
    Status status;
    switch (member.type()) {
      case text::JsonType::Bool:
        status = metadata.set_bool(key, member.as_bool());
        break;
      case text::JsonType::Int:
        status = metadata.set_int(key, member.as_int());
        break;
      case text::JsonType::Double:
        status = metadata.set_double(key, member.as_double());
        break;
      case text::JsonType::String:
        status = metadata.set_string(key, member.as_string());
        break;
      default:
        return packet_error("metadata." + key, "must be a boolean, integer, number or string");
    }
    if (!status.ok()) {
      return packet_error("metadata." + key, status.message());
    }
  }
  return {};
}

int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

Result<std::vector<std::string>> payload_bytes_from_json(const JsonValue& value) {
  if (!value.is_array() || value.size() > Packet::kMaxPayloads) {
    return packet_error("payloads", "must be an array of at most " +
                                        std::to_string(Packet::kMaxPayloads) + " objects");
  }
  std::vector<std::string> payloads;
  std::size_t total = 0;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const std::string where = "payloads[" + std::to_string(i) + "]";
    const JsonValue& item = value.items()[i];
    const JsonValue* hex = item.is_object() ? item.find("hex") : nullptr;
    if (hex == nullptr || !hex->is_string() || item.size() != 1) {
      return packet_error(where, R"(must be {"hex": "<hex digits>"})");
    }
    const std::string& digits = hex->as_string();
    total += digits.size() / 2;
    if (digits.empty() || digits.size() % 2 != 0 || total > kMaxDebugPacketBytes) {
      return packet_error(where, "needs a non-empty, even number of hex digits (at most " +
                                     std::to_string(kMaxDebugPacketBytes) +
                                     " payload bytes per packet)");
    }
    std::string bytes(digits.size() / 2, '\0');
    for (std::size_t b = 0; b < bytes.size(); ++b) {
      const int high = hex_digit(digits[2 * b]);
      const int low = hex_digit(digits[(2 * b) + 1]);
      if (high < 0 || low < 0) {
        return packet_error(where, "holds a character that is not a hex digit");
      }
      bytes[b] = static_cast<char>((high << 4) | low);
    }
    payloads.push_back(std::move(bytes));
  }
  return payloads;
}

Status add_payloads(const std::vector<std::string>& payloads, Packet& packet) {
  if (payloads.empty()) {
    return {};
  }
  std::size_t largest = 0;
  for (const std::string& bytes : payloads) {
    largest = std::max(largest, bytes.size());
  }
  BufferPoolOptions options;
  options.name = "debug_packet";
  options.size_classes.push_back({largest, static_cast<std::uint32_t>(payloads.size()), 0});
  FE_ASSIGN_OR_RETURN(const BufferPool pool, BufferPool::create(std::move(options)));
  for (const std::string& bytes : payloads) {
    FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(bytes.size()));
    std::memcpy(lease.data(), bytes.data(), bytes.size());
    FE_RETURN_IF_ERROR(packet.add_payload(BufferView(std::move(lease).publish())));
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the member, then the outputs.
Status packet_member(const std::string& key, const JsonValue& member, Packet& packet,
                     std::vector<std::string>& payloads) {
  if (key == "header") {
    return header_from_json(member, packet.header());
  }
  if (key == "metadata") {
    return metadata_from_json(member, packet.metadata());
  }
  if (key == "payloads") {
    FE_ASSIGN_OR_RETURN(payloads, payload_bytes_from_json(member));
    return {};
  }
  return invalid_argument_error("packet: unknown member \"" + key + "\"");
}

}  // namespace

Result<Packet> packet_from_json(const JsonValue& value) {
  if (!value.is_object()) {
    return invalid_argument_error("packet: must be an object");
  }
  Packet packet;
  std::vector<std::string> payloads;
  for (const auto& [key, member] : value.members()) {
    FE_RETURN_IF_ERROR(packet_member(key, member, packet, payloads));
  }
  FE_RETURN_IF_ERROR(add_payloads(payloads, packet));
  return packet;
}

std::string name_path(std::string text, const std::string& path, const std::string& name) {
  if (path.empty() || path == name) {
    return text;
  }
  for (std::size_t at = text.find(path); at != std::string::npos;
       at = text.find(path, at + name.size())) {
    text.replace(at, path.size(), name);
  }
  return text;
}

Status name_path(const Status& status, const std::string& path, const std::string& name) {
  if (status.ok()) {
    return status;
  }
  return {status.code(), name_path(status.message(), path, name)};
}

}  // namespace fe::control::detail
