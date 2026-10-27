#include "flowengine/text/documents.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "internal/graph_data.h"
#include "text/codec.h"
#include "text/model.h"
#include "text/tables.h"
#include "text/values.h"

namespace fe::text {
namespace detail {
namespace {

constexpr EnumTable<DocumentKind, 5> kDocumentKinds{{
    {DocumentKind::Graph, kGraphKind},
    {DocumentKind::RunPlan, kRunPlanKind},
    {DocumentKind::Deployment, kDeploymentKind},
    {DocumentKind::RunConfig, kRunConfigKind},
    {DocumentKind::Subgraph, kSubgraphKind},
}};

template <typename E, std::size_t N>
JsonValue name_of(const EnumTable<E, N>& table, E value) {
  return JsonValue::string(std::string(enum_name(table, value)));
}

JsonValue header(DocumentKind kind) {
  JsonValue out = JsonValue::object();
  out.set("schemaVersion", JsonValue::integer(kSchemaVersion));
  out.set("kind", name_of(kDocumentKinds, kind));
  return out;
}

void expect_kind(Decoder& decoder, ObjectReader& in, DocumentKind expected) {
  DocumentKind kind = expected;
  if (decode_header(decoder, in, kind) && kind != expected) {
    decoder.fail_header(in.path_of("kind"),
                        "expected \"" + std::string(enum_name(kDocumentKinds, expected)) +
                            "\", found \"" + std::string(enum_name(kDocumentKinds, kind)) + "\"");
  }
}

// Calls `each(item, path)` for every item of the array member `key` (absent = none).
template <typename F>
void for_each_item(ObjectReader& in, std::string_view key, F each) {
  const JsonValue* array = in.get(key);
  if (array == nullptr) {
    return;
  }
  const std::string path = in.path_of(key);
  if (!array->is_array()) {
    in.decoder().fail(path, "expected an array, found " + describe(*array));
    return;
  }
  for (std::size_t i = 0; i < array->size() && in.decoder().ok(); ++i) {
    each(array->items()[i], index_path(path, i));
  }
}

// "<node>.<port>".
std::pair<std::string, std::string> decode_port(ObjectReader& in, std::string_view key) {
  const std::string text = in.required_string(key);
  const std::size_t dot = text.find('.');
  if (dot == std::string::npos || dot == 0 || dot + 1 == text.size()) {
    if (in.decoder().ok()) {
      in.decoder().fail(in.path_of(key), R"(expected "<node>.<port>", found ")" + text + "\"");
    }
    return {};
  }
  return {text.substr(0, dot), text.substr(dot + 1)};
}

// ---- nodes ----

LifecycleTimeouts decode_lifecycle(Decoder& decoder, const JsonValue* value,
                                   const std::string& path) {
  LifecycleTimeouts t;
  ObjectReader in(decoder, value, path);
  t.configure_ns = in.int64("configureNs", 0);
  t.prepare_ns = in.int64("prepareNs", 0);
  t.initialize_state_ns = in.int64("initializeStateNs", 0);
  t.warmup_ns = in.int64("warmupNs", 0);
  t.start_ns = in.int64("startNs", 0);
  t.flush_ns = in.int64("flushNs", 0);
  t.stop_ns = in.int64("stopNs", 0);
  t.freeze_ns = in.int64("freezeNs", 0);
  t.action = in.enumeration("action", TimeoutAction::Fail, kTimeoutActions);
  in.finish();
  return t;
}

JsonValue encode_lifecycle(const LifecycleTimeouts& t, bool all) {
  ObjectWriter out(all);
  out.put_if("configureNs", JsonValue::integer(t.configure_ns), t.configure_ns != 0);
  out.put_if("prepareNs", JsonValue::integer(t.prepare_ns), t.prepare_ns != 0);
  out.put_if("initializeStateNs", JsonValue::integer(t.initialize_state_ns),
             t.initialize_state_ns != 0);
  out.put_if("warmupNs", JsonValue::integer(t.warmup_ns), t.warmup_ns != 0);
  out.put_if("startNs", JsonValue::integer(t.start_ns), t.start_ns != 0);
  out.put_if("flushNs", JsonValue::integer(t.flush_ns), t.flush_ns != 0);
  out.put_if("stopNs", JsonValue::integer(t.stop_ns), t.stop_ns != 0);
  out.put_if("freezeNs", JsonValue::integer(t.freeze_ns), t.freeze_ns != 0);
  out.put_if("action", name_of(kTimeoutActions, t.action), t.action != TimeoutAction::Fail);
  return out.take();
}

std::optional<DeadlineHint> decode_deadline(Decoder& decoder, const JsonValue* value,
                                            const std::string& path) {
  if (value == nullptr) {
    return std::nullopt;
  }
  DeadlineHint hint;
  ObjectReader in(decoder, value, path);
  hint.budget_ns = in.int64("budgetNs", 0);
  hint.on_miss = in.enumeration("onMiss", DeadlineMissPolicy::Continue, kDeadlineMissPolicies);
  in.finish();
  return hint;
}

JsonValue encode_deadline(const DeadlineHint& hint, bool all) {
  ObjectWriter out(all);
  out.put("budgetNs", JsonValue::integer(hint.budget_ns));
  out.put_if("onMiss", name_of(kDeadlineMissPolicies, hint.on_miss),
             hint.on_miss != DeadlineMissPolicy::Continue);
  return out.take();
}

void decode_input_groups(Decoder& decoder, const JsonValue* value, const std::string& path,
                         NodeOptions& options) {
  if (value == nullptr) {
    return;
  }
  if (!value->is_object()) {
    decoder.fail(path, "expected an object of input group IDs to configurations");
    return;
  }
  for (const JsonValue::Member& member : value->members()) {
    options.input_groups[member.first] =
        decode_group_config(decoder, member.second, member_path(path, member.first));
  }
}

NodeSpec decode_node(Decoder& decoder, const JsonValue& value, const std::string& path,
                     const NodeRegistry* registry) {
  NodeSpec node;
  node.path = path;
  ObjectReader in(decoder, &value, path);
  node.id = in.required_string("id");
  node.type = in.required_string("type");
  std::optional<NodeDescriptor> descriptor;
  if (registry != nullptr && !node.type.empty()) {
    Result<NodeDescriptor> found = registry->descriptor(node.type);
    if (found.ok()) {
      descriptor = std::move(found).value();
    }
  }
  NodeOptions& options = node.options;
  options.domain = in.string("domain");
  decode_metadata(decoder, in.get("params"), in.path_of("params"), options.params);
  options.config = decode_params(decoder, in.get("config"), in.path_of("config"),
                                 descriptor.has_value() ? &descriptor->params : nullptr);
  options.priority =
      static_cast<std::int32_t>(in.int64("priority", 0, std::numeric_limits<std::int32_t>::min(),
                                         std::numeric_limits<std::int32_t>::max()));
  options.allow_blocking_on_low_latency = in.boolean("allowBlockingOnLowLatency", false);
  decode_input_groups(decoder, in.get("inputGroups"), in.path_of("inputGroups"), options);
  options.matcher_budget =
      decode_budget(decoder, in.get("matcherBudget"), in.path_of("matcherBudget"));
  options.activation_timeout_ns = in.int64("activationTimeoutNs", 0);
  options.activation_timeout_policy = in.enumeration(
      "activationTimeoutPolicy", ActivationTimeoutPolicy::FailRun, kActivationTimeoutPolicies);
  options.lifecycle = decode_lifecycle(decoder, in.get("lifecycle"), in.path_of("lifecycle"));
  options.deadline = decode_deadline(decoder, in.get("deadline"), in.path_of("deadline"));
  in.finish();
  return node;
}

JsonValue encode_node(const NodeSpec& node, bool all, Decoder& errors) {
  const NodeOptions& o = node.options;
  ObjectWriter out(all);
  out.put("id", JsonValue::string(node.id));
  out.put("type", JsonValue::string(node.type));
  out.put_if("domain", JsonValue::string(o.domain), !o.domain.empty());
  out.put_if("config", encode_params(o.config), !o.config.empty());
  out.put_if("params", encode_metadata(o.params), !o.params.empty());
  out.put_if("priority", JsonValue::integer(o.priority), o.priority != 0);
  out.put_if("allowBlockingOnLowLatency", JsonValue::boolean(o.allow_blocking_on_low_latency),
             o.allow_blocking_on_low_latency);
  if (all || !o.input_groups.empty()) {
    JsonValue groups = JsonValue::object();
    for (const auto& [id, config] : o.input_groups) {
      groups.set(id, encode_group_config(config, all, errors,
                                         member_path(member_path(node.path, "inputGroups"), id)));
    }
    out.put("inputGroups", std::move(groups));
  }
  out.put_if("matcherBudget", encode_budget(o.matcher_budget, all),
             o.matcher_budget.max_packets != 0 || o.matcher_budget.max_bytes != 0);
  out.put_if("activationTimeoutNs", JsonValue::integer(o.activation_timeout_ns),
             o.activation_timeout_ns != 0);
  out.put_if("activationTimeoutPolicy",
             name_of(kActivationTimeoutPolicies, o.activation_timeout_policy),
             o.activation_timeout_policy != ActivationTimeoutPolicy::FailRun);
  JsonValue lifecycle = encode_lifecycle(o.lifecycle, all);
  const bool has_lifecycle = lifecycle.size() > 0;
  out.put_if("lifecycle", std::move(lifecycle), has_lifecycle);
  if (o.deadline.has_value()) {
    out.put("deadline", encode_deadline(*o.deadline, all));
  }
  return out.take();
}

std::optional<EdgeOptions> decode_optional_edge_options(ObjectReader& in) {
  const JsonValue* options = in.get("options");
  if (options == nullptr) {
    return std::nullopt;
  }
  return decode_edge_options(in.decoder(), *options, in.path_of("options"));
}

PortBindingSpec decode_port_binding(Decoder& decoder, const JsonValue& value,
                                    const std::string& path, std::string_view port_key) {
  PortBindingSpec binding;
  binding.path = path;
  ObjectReader in(decoder, &value, path);
  binding.name = in.required_string("name");
  std::tie(binding.node, binding.port) = decode_port(in, port_key);
  binding.options = decode_optional_edge_options(in);
  in.finish();
  return binding;
}

JsonValue encode_port_binding(const PortBindingSpec& binding, std::string_view port_key, bool all,
                              Decoder& errors) {
  ObjectWriter out(all);
  out.put("name", JsonValue::string(binding.name));
  out.put(std::string(port_key), JsonValue::string(port_text(binding.node, binding.port)));
  if (binding.options.has_value()) {
    out.put("options", encode_edge_options(*binding.options, all, errors,
                                           member_path(binding.path, "options")));
  }
  return out.take();
}

// `options` unless they are `defaults`, those of the edge connected without options.
std::optional<EdgeOptions> explicit_options(const EdgeOptions& options,
                                            const EdgeOptions& defaults) {
  if (same_edge_options(options, defaults)) {
    return std::nullopt;
  }
  return options;
}

// ---- Run Plans ----

JsonValue encode_values(const std::vector<ValueDecl>& values, bool all) {
  JsonValue array = JsonValue::array();
  for (const ValueDecl& decl : values) {
    ObjectWriter out(all);
    out.put("key", JsonValue::string(decl.key));
    out.put("type", name_of(kValueTypes, decl.type));
    out.put_if("required", JsonValue::boolean(decl.required), !decl.required);
    array.push_back(out.take());
  }
  return array;
}

JsonValue encode_artifacts(const PhaseOptions& o, bool all) {
  JsonValue array = JsonValue::array();
  for (const ArtifactDecl& decl : o.artifacts) {
    ObjectWriter out(all);
    out.put("name", JsonValue::string(decl.name));
    out.put("type", JsonValue::string(decl.type));
    out.put_if("schemaVersion", JsonValue::unsigned_integer(decl.schema_version),
               decl.schema_version != 1);
    out.put_if("storage", name_of(kStorageDomains, decl.storage),
               decl.storage != StorageDomain::Memory);
    out.put_if("required", JsonValue::boolean(decl.required), !decl.required);
    const ArtifactPolicy base;
    const auto found = o.artifact_policies.find(decl.name);
    const ArtifactPolicy& p = found != o.artifact_policies.end() ? found->second : base;
    ObjectWriter policy(all);
    policy.put_if("keepForNs", JsonValue::integer(p.keep_for_ns),
                  p.keep_for_ns != base.keep_for_ns);
    policy.put_if("keepLast", JsonValue::unsigned_integer(p.keep_last),
                  p.keep_last != base.keep_last);
    policy.put_if("shareableAcrossRuns", JsonValue::boolean(p.shareable_across_runs),
                  p.shareable_across_runs != base.shareable_across_runs);
    policy.put_if("remoteReadable", JsonValue::boolean(p.remote_readable),
                  p.remote_readable != base.remote_readable);
    policy.put_if("failureCleanup", name_of(kFailureCleanups, p.failure_cleanup),
                  p.failure_cleanup != base.failure_cleanup);
    policy.put_if("encryption", JsonValue::string(p.encryption), p.encryption != base.encryption);
    JsonValue encoded = policy.take();
    const bool custom = !encoded.members().empty();
    out.put_if("policy", std::move(encoded), custom);
    array.push_back(out.take());
  }
  return array;
}

JsonValue encode_conditions(const std::vector<PhaseCondition>& conditions, bool all) {
  JsonValue array = JsonValue::array();
  for (const PhaseCondition& condition : conditions) {
    ObjectWriter out(all);
    out.put("kind", name_of(kConditionKinds, condition.kind));
    out.put("phase", name_of(kPhaseKinds, condition.phase));
    out.put_if("state", name_of(kPhaseStates, condition.state),
               condition.kind == ConditionKind::PhaseStateIs);
    out.put_if("key", JsonValue::string(condition.key),
               condition.kind != ConditionKind::PhaseStateIs);
    out.put_if("value", encode_metadata_value(condition.value),
               condition.kind == ConditionKind::ValueEquals);
    array.push_back(out.take());
  }
  return array;
}

JsonValue encode_phase_options(const PhaseOptions& o, bool all) {
  const PhaseOptions base;
  ObjectWriter out(all);
  out.put_if("mode", name_of(kRunModes, o.mode), o.mode != base.mode);
  out.put_if("maxOutputPackets", JsonValue::unsigned_integer(o.max_output_packets),
             o.max_output_packets != base.max_output_packets);
  out.put_if("timeoutNs", JsonValue::integer(o.timeout_ns), o.timeout_ns != base.timeout_ns);
  out.put_if("maxRetries", JsonValue::unsigned_integer(o.max_retries),
             o.max_retries != base.max_retries);
  out.put_if("retryDelayNs", JsonValue::integer(o.retry_delay_ns),
             o.retry_delay_ns != base.retry_delay_ns);
  out.put_if("repeatable", JsonValue::boolean(o.repeatable), o.repeatable != base.repeatable);
  out.put_if("values", encode_values(o.values, all), !o.values.empty());
  out.put_if("artifacts", encode_artifacts(o, all), !o.artifacts.empty());
  out.put_if("skipIf", encode_conditions(o.skip_if, all), !o.skip_if.empty());
  out.put_if("cleanupTrigger", name_of(kCleanupTriggers, o.cleanup_trigger),
             o.cleanup_trigger != base.cleanup_trigger);
  out.put_if("freeze", JsonValue::boolean(o.freeze), o.freeze != base.freeze);
  out.put_if("deviceTemplate", JsonValue::string(o.device_template), !o.device_template.empty());
  return out.take();
}

void decode_declarations(ObjectReader& in, PhaseOptions& o) {
  Decoder& decoder = in.decoder();
  for_each_item(in, "values", [&](const JsonValue& item, const std::string& path) {
    ObjectReader v(decoder, &item, path);
    ValueDecl decl;
    decl.key = v.required_string("key");
    decl.type = v.enumeration("type", ValueType::String, kValueTypes);
    decl.required = v.boolean("required", true);
    v.finish();
    o.values.push_back(std::move(decl));
  });
  for_each_item(in, "artifacts", [&](const JsonValue& item, const std::string& path) {
    ObjectReader a(decoder, &item, path);
    ArtifactDecl decl;
    decl.name = a.required_string("name");
    decl.type = a.required_string("type");
    decl.schema_version = a.unsigned_value<std::uint32_t>("schemaVersion", 1);
    decl.storage = a.enumeration("storage", StorageDomain::Memory, kStorageDomains);
    decl.required = a.boolean("required", true);
    ObjectReader p(decoder, a.get("policy"), a.path_of("policy"));
    ArtifactPolicy policy;
    policy.keep_for_ns = p.int64("keepForNs", policy.keep_for_ns);
    policy.keep_last = p.unsigned_value<std::uint32_t>("keepLast", policy.keep_last);
    policy.shareable_across_runs = p.boolean("shareableAcrossRuns", policy.shareable_across_runs);
    policy.remote_readable = p.boolean("remoteReadable", policy.remote_readable);
    policy.failure_cleanup =
        p.enumeration("failureCleanup", policy.failure_cleanup, kFailureCleanups);
    policy.encryption = p.string("encryption", policy.encryption);
    p.finish();
    a.finish();
    if (p.present()) {
      o.artifact_policies.insert_or_assign(decl.name, std::move(policy));
    }
    o.artifacts.push_back(std::move(decl));
  });
  for_each_item(in, "skipIf", [&](const JsonValue& item, const std::string& path) {
    ObjectReader c(decoder, &item, path);
    PhaseCondition condition;
    condition.kind = c.enumeration("kind", ConditionKind::PhaseStateIs, kConditionKinds);
    condition.phase = c.enumeration("phase", PhaseKind::Prepare, kPhaseKinds);
    condition.state = c.enumeration("state", PhaseState::Succeeded, kPhaseStates);
    condition.key = c.string("key");
    if (const JsonValue* value = c.get("value")) {
      if (std::optional<MetadataValue> parsed =
              decode_metadata_value(decoder, *value, c.path_of("value"))) {
        condition.value = std::move(*parsed);
      }
    }
    c.finish();
    o.skip_if.push_back(std::move(condition));
  });
}

PhaseOptions decode_phase_options(Decoder& decoder, const JsonValue* value,
                                  const std::string& path) {
  PhaseOptions o;
  ObjectReader in(decoder, value, path);
  o.mode = in.enumeration("mode", o.mode, kRunModes);
  o.max_output_packets = in.unsigned_value<std::size_t>("maxOutputPackets", o.max_output_packets);
  o.timeout_ns = in.int64("timeoutNs", o.timeout_ns);
  o.max_retries = in.unsigned_value<std::uint32_t>("maxRetries", o.max_retries);
  o.retry_delay_ns = in.int64("retryDelayNs", o.retry_delay_ns);
  o.repeatable = in.boolean("repeatable", o.repeatable);
  decode_declarations(in, o);
  o.cleanup_trigger = in.enumeration("cleanupTrigger", o.cleanup_trigger, kCleanupTriggers);
  o.freeze = in.boolean("freeze", o.freeze);
  o.device_template = in.string("deviceTemplate");
  in.finish();
  return o;
}

JsonValue encode_binding(const PhaseBinding& b, bool all) {
  ObjectWriter out(all);
  out.put("kind", name_of(kBindingKinds, b.kind));
  out.put("from", name_of(kPhaseKinds, b.from));
  out.put("source", JsonValue::string(b.source));
  out.put("to", name_of(kPhaseKinds, b.to));
  out.put("target", JsonValue::string(b.target));
  out.put_if("valueType", name_of(kValueTypes, b.value_type), b.kind == BindingKind::Value);
  const bool artifact = b.kind == BindingKind::Artifact;
  out.put_if("artifactType", JsonValue::string(b.artifact_type), artifact);
  out.put_if("schemaVersion", JsonValue::unsigned_integer(b.schema_version), artifact);
  out.put_if("storage", name_of(kStorageDomains, b.storage), artifact);
  out.put_if("required", JsonValue::boolean(b.required), !b.required);
  out.put_if("crossRun", JsonValue::boolean(b.cross_run), b.cross_run);
  out.put_if("selector", name_of(kArtifactSelectors, b.selector), b.cross_run);
  out.put_if("handle", JsonValue::string(b.handle), !b.handle.empty());
  return out.take();
}

PhaseBinding decode_binding(Decoder& decoder, const JsonValue& value, const std::string& path) {
  PhaseBinding b;
  ObjectReader in(decoder, &value, path);
  b.kind = in.enumeration("kind", b.kind, kBindingKinds);
  b.from = in.enumeration("from", b.from, kPhaseKinds);
  b.source = in.required_string("source");
  b.to = in.enumeration("to", b.to, kPhaseKinds);
  b.target = in.required_string("target");
  b.value_type = in.enumeration("valueType", b.value_type, kValueTypes);
  b.artifact_type = in.string("artifactType");
  b.schema_version = in.unsigned_value<std::uint32_t>("schemaVersion", b.schema_version);
  b.storage = in.enumeration("storage", b.storage, kStorageDomains);
  b.required = in.boolean("required", b.required);
  b.cross_run = in.boolean("crossRun", b.cross_run);
  b.selector = in.enumeration("selector", b.selector, kArtifactSelectors);
  b.handle = in.string("handle");
  in.finish();
  return b;
}

void decode_plan_graph(Decoder& decoder, const JsonValue& item, const std::string& path,
                       const NodeRegistry* registry, const FileReader& read_file,
                       const JsonParseOptions& json, GraphEntry& entry) {
  const JsonValue* file = item.find("file");
  if (file == nullptr) {
    decode_graph(decoder, item, path, registry, entry.spec);
    return;
  }
  ObjectReader ref(decoder, &item, path);
  entry.file = ref.required_string("file");
  ref.finish();
  if (!decoder.ok()) {
    return;
  }
  if (!read_file) {
    decoder.fail(ref.path_of("file"), "graph file references need a file reader");
    return;
  }
  Result<std::string> text = read_file(entry.file);
  if (!text.ok()) {
    decoder.fail(ref.path_of("file"), text.status().message(), text.status().code());
    return;
  }
  JsonError error;
  Result<JsonValue> parsed = parse_json(*text, json, &error);
  if (!parsed.ok()) {
    decoder.fail(entry.file, parsed.status().message());
    return;
  }
  decode_graph(decoder, *parsed, entry.file + ":$", registry, entry.spec);
}

// ---- deployment ----

JsonValue encode_cpu_ids(const std::vector<std::uint32_t>& ids) {
  JsonValue array = JsonValue::array();
  for (const std::uint32_t id : ids) {
    array.push_back(JsonValue::unsigned_integer(id));
  }
  return array;
}

JsonValue encode_selector(const CpuSelector& s, bool all) {
  ObjectWriter out(all);
  out.put_if("logicalCpus", encode_cpu_ids(s.logical_cpus), !s.logical_cpus.empty());
  out.put_if("physicalCores", JsonValue::unsigned_integer(s.physical_cores), s.physical_cores != 0);
  out.put_if("coreClass", name_of(kCoreClasses, s.core_class), s.core_class != CoreClass::Any);
  out.put_if("numaNode", JsonValue::integer(s.numa_node), s.numa_node != -1);
  out.put_if("avoidSmtSiblings", JsonValue::boolean(s.avoid_smt_siblings), s.avoid_smt_siblings);
  out.put_if("preferSameLlc", JsonValue::boolean(s.prefer_same_llc), s.prefer_same_llc);
  out.put_if("include", encode_cpu_ids(s.include), !s.include.empty());
  out.put_if("exclude", encode_cpu_ids(s.exclude), !s.exclude.empty());
  return out.take();
}

// {"numa": "Node", "node": 1, "onFailure": "DegradeToPrefer"}.
JsonValue encode_memory(const NumaPlacement& m, bool all) {
  ObjectWriter out(all);
  out.put("numa", name_of(kNumaPolicies, m.policy));
  out.put_if("node", JsonValue::integer(m.nodes.empty() ? -1 : m.nodes.front()),
             m.policy == NumaPolicy::Node && !m.nodes.empty());
  out.put_if("onFailure", name_of(kNumaFailurePolicies, m.on_failure),
             m.on_failure != NumaFailurePolicy::Fail);
  return out.take();
}

JsonValue encode_domains(const std::vector<ExecutionDomainOptions>& domains, bool all) {
  const ExecutionDomainOptions base;
  JsonValue array = JsonValue::array();
  for (const ExecutionDomainOptions& d : domains) {
    ObjectWriter out(all);
    out.put("name", JsonValue::string(d.name));
    out.put_if("workers", JsonValue::unsigned_integer(d.workers), d.workers != base.workers);
    out.put_if("lowLatency", JsonValue::boolean(d.low_latency), d.low_latency);
    out.put_if("maxInflightPerNode", JsonValue::unsigned_integer(d.max_inflight_per_node),
               d.max_inflight_per_node != 0);
    out.put_if("placement", name_of(kPlacementModes, d.placement),
               d.placement != PlacementMode::Automatic);
    out.put_if("cpus", encode_selector(d.cpus, all), !d.cpus.empty());
    out.put_if("onPlacementFailure", name_of(kCpuFailurePolicies, d.on_placement_failure),
               d.on_placement_failure != CpuFailurePolicy::Fail);
    out.put_if("qos", name_of(kThreadQos, d.qos), d.qos != ThreadQos::Default);
    out.put_if("memory", encode_memory(d.memory, all), d.memory.policy != NumaPolicy::Any);
    JsonValue phases = JsonValue::array();
    for (const PhaseKind phase : d.active_phases) {
      phases.push_back(name_of(kPhaseKinds, phase));
    }
    out.put_if("activePhases", std::move(phases), !d.active_phases.empty());
    out.put_if("useReleasedCpus", JsonValue::boolean(d.use_released_cpus), d.use_released_cpus);
    array.push_back(out.take());
  }
  return array;
}

std::string phase_name(PhaseKind kind) {
  return std::string(enum_name(kPhaseKinds, kind));
}

// ---- graph bodies, subgraphs and instances ----

void decode_edge(Decoder& decoder, const JsonValue& item, const std::string& at, GraphBody& out) {
  EdgeSpec edge;
  edge.path = at;
  ObjectReader e(decoder, &item, at);
  std::tie(edge.from.node, edge.from.port) = decode_port(e, "from");
  std::tie(edge.to.node, edge.to.port) = decode_port(e, "to");
  edge.options = decode_optional_edge_options(e);
  e.finish();
  out.edges.push_back(std::move(edge));
}

// Nodes, edges and port bindings of a graph, or of a subgraph (`binding_options` false: its
// external ports take no edge options).
void decode_graph_body(ObjectReader& in, const NodeRegistry* registry, bool binding_options,
                       GraphBody& out) {
  Decoder& decoder = in.decoder();
  for_each_item(in, "nodes", [&](const JsonValue& item, const std::string& at) {
    out.nodes.push_back(decode_node(decoder, item, at, registry));
  });
  for_each_item(in, "edges", [&](const JsonValue& item, const std::string& at) {
    decode_edge(decoder, item, at, out);
  });
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): member, then the port member.
  const auto bindings = [&](std::string_view key, std::string_view port_key,
                            std::vector<PortBindingSpec>& list) {
    for_each_item(in, key, [&](const JsonValue& item, const std::string& at) {
      if (!binding_options && item.find("options") != nullptr) {
        decoder.fail(member_path(at, "options"),
                     "external ports of a subgraph take no edge options");
        return;
      }
      list.push_back(decode_port_binding(decoder, item, at, port_key));
    });
  };
  bindings("inputs", "to", out.inputs);
  bindings("outputs", "from", out.outputs);
}

void encode_graph_body(const GraphBody& graph, bool all, Decoder& errors, JsonValue& out) {
  JsonValue nodes = JsonValue::array();
  for (const NodeSpec& node : graph.nodes) {
    nodes.push_back(encode_node(node, all, errors));
  }
  out.set("nodes", std::move(nodes));
  if (all || !graph.edges.empty()) {
    JsonValue edges = JsonValue::array();
    for (const EdgeSpec& edge : graph.edges) {
      ObjectWriter e(all);
      e.put("from", JsonValue::string(port_text(edge.from.node, edge.from.port)));
      e.put("to", JsonValue::string(port_text(edge.to.node, edge.to.port)));
      if (edge.options.has_value()) {
        e.put("options",
              encode_edge_options(*edge.options, all, errors, member_path(edge.path, "options")));
      }
      edges.push_back(e.take());
    }
    out.set("edges", std::move(edges));
  }
  const auto bindings = [&](const std::vector<PortBindingSpec>& list, std::string_view port_key) {
    JsonValue array = JsonValue::array();
    for (const PortBindingSpec& binding : list) {
      array.push_back(encode_port_binding(binding, port_key, all, errors));
    }
    return array;
  };
  if (all || !graph.inputs.empty()) {
    out.set("inputs", bindings(graph.inputs, "to"));
  }
  if (all || !graph.outputs.empty()) {
    out.set("outputs", bindings(graph.outputs, "from"));
  }
}

// {"<name>": <value>, ...}, kept as written: values are converted to the declared types of
// their targets when an instance expands.
ValueMap decode_value_map(Decoder& decoder, const JsonValue* value, const std::string& path) {
  ValueMap out;
  if (value == nullptr) {
    return out;
  }
  if (!value->is_object()) {
    decoder.fail(path, "expected an object of parameter names to values");
    return out;
  }
  for (const JsonValue::Member& member : value->members()) {
    // Checked here, so that a malformed value fails where it is written.
    (void)decode_param_value(decoder, member.second, member_path(path, member.first), nullptr);
    out.emplace(member.first, member.second);
  }
  return out;
}

JsonValue encode_value_map(const ValueMap& values) {
  JsonValue out = JsonValue::object();
  for (const auto& [name, value] : values) {
    out.set(name, value);
  }
  return out;
}

void decode_param_targets(Decoder& decoder, const JsonValue* targets, const std::string& path,
                          SubgraphParamSpec& param) {
  if (targets == nullptr) {
    return;
  }
  if (!targets->is_array() || targets->size() == 0) {
    decoder.fail(path, R"(expected a non-empty array of "<node>.<param>")");
    return;
  }
  for (std::size_t i = 0; i < targets->size(); ++i) {
    const JsonValue& target = targets->items()[i];
    const std::string text = target.is_string() ? target.as_string() : std::string();
    const std::size_t dot = text.find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 == text.size()) {
      decoder.fail(index_path(path, i), R"(expected "<node>.<param>")");
      return;
    }
    param.targets.emplace_back(text.substr(0, dot), text.substr(dot + 1));
  }
}

SubgraphParamSpec decode_subgraph_param(Decoder& decoder, const JsonValue& value,
                                        const std::string& path) {
  SubgraphParamSpec param;
  param.path = path;
  ObjectReader in(decoder, &value, path);
  param.name = in.required_string("name");
  decode_param_targets(decoder, in.require("targets"), in.path_of("targets"), param);
  if (const JsonValue* fallback = in.get("default")) {
    (void)decode_param_value(decoder, *fallback, in.path_of("default"), nullptr);
    param.default_value = *fallback;
  }
  param.required = in.boolean("required", false);
  if (decoder.ok() && param.required && param.default_value.has_value()) {
    decoder.fail(in.path_of("default"), "a required parameter has no default");
  }
  in.finish();
  return param;
}

JsonValue encode_subgraph_param(const SubgraphParamSpec& param, bool all) {
  ObjectWriter out(all);
  out.put("name", JsonValue::string(param.name));
  JsonValue targets = JsonValue::array();
  for (const auto& [node, name] : param.targets) {
    targets.push_back(JsonValue::string(port_text(node, name)));
  }
  out.put("targets", std::move(targets));
  if (param.default_value.has_value()) {
    out.put("default", *param.default_value);
  }
  out.put_if("required", JsonValue::boolean(param.required), param.required);
  return out.take();
}

SubgraphOperationSpec decode_subgraph_operation(Decoder& decoder, const JsonValue& value,
                                                const std::string& path) {
  SubgraphOperationSpec operation;
  operation.path = path;
  ObjectReader in(decoder, &value, path);
  operation.name = in.required_string("name");
  operation.node = in.required_string("node");
  operation.operation = in.required_string("operation");
  in.finish();
  return operation;
}

// "resources": {"domains": [...], "matcherBudget": {...}}.
void decode_resources(Decoder& decoder, const JsonValue* value, const std::string& path,
                      SubgraphSpec& out) {
  ObjectReader in(decoder, value, path);
  out.graph.matcher_budget =
      decode_budget(decoder, in.get("matcherBudget"), in.path_of("matcherBudget"));
  for_each_item(in, "domains", [&](const JsonValue& item, const std::string& at) {
    SubgraphDomainSpec domain;
    domain.path = at;
    ObjectReader d(decoder, &item, at);
    domain.name = d.required_string("name");
    domain.min_workers = d.unsigned_value<std::uint32_t>("minWorkers", 1);
    d.finish();
    out.domains.push_back(std::move(domain));
  });
  in.finish();
}

JsonValue encode_resources(const SubgraphSpec& subgraph, bool all) {
  ObjectWriter out(all);
  if (all || !subgraph.domains.empty()) {
    JsonValue domains = JsonValue::array();
    for (const SubgraphDomainSpec& domain : subgraph.domains) {
      ObjectWriter d(all);
      d.put("name", JsonValue::string(domain.name));
      d.put_if("minWorkers", JsonValue::unsigned_integer(domain.min_workers),
               domain.min_workers != 1);
      domains.push_back(d.take());
    }
    out.put("domains", std::move(domains));
  }
  const MatcherBudget& budget = subgraph.graph.matcher_budget;
  out.put_if("matcherBudget", encode_budget(budget, all),
             budget.max_packets != 0 || budget.max_bytes != 0);
  return out.take();
}

InstanceSpec decode_instance(Decoder& decoder, const JsonValue& value, const std::string& path) {
  InstanceSpec instance;
  instance.path = path;
  ObjectReader in(decoder, &value, path);
  instance.id = in.required_string("id");
  instance.subgraph = in.required_string("subgraph");
  if (in.require("version") != nullptr) {
    instance.version = in.uint64("version", 0);
    if (decoder.ok() && instance.version == 0) {
      decoder.fail(in.path_of("version"), "a subgraph version is at least 1");
    }
  }
  instance.params = decode_value_map(decoder, in.get("params"), in.path_of("params"));
  instance.templated = in.get("items") != nullptr;
  for_each_item(in, "items", [&](const JsonValue& item, const std::string& at) {
    ItemSpec spec;
    spec.path = at;
    ObjectReader i(decoder, &item, at);
    spec.key = i.required_string("key");
    spec.params = decode_value_map(decoder, i.get("params"), i.path_of("params"));
    i.finish();
    instance.items.push_back(std::move(spec));
  });
  in.finish();
  return instance;
}

JsonValue encode_instance(const InstanceSpec& instance, bool all) {
  ObjectWriter out(all);
  out.put("id", JsonValue::string(instance.id));
  out.put("subgraph", JsonValue::string(instance.subgraph));
  out.put("version", JsonValue::unsigned_integer(instance.version));
  out.put_if("params", encode_value_map(instance.params), !instance.params.empty());
  if (instance.templated) {
    JsonValue items = JsonValue::array();
    for (const ItemSpec& item : instance.items) {
      ObjectWriter i(all);
      i.put("key", JsonValue::string(item.key));
      i.put_if("params", encode_value_map(item.params), !item.params.empty());
      items.push_back(i.take());
    }
    out.put("items", std::move(items));
  }
  return out.take();
}

}  // namespace

bool decode_header(Decoder& decoder, ObjectReader& in, DocumentKind& kind) {
  const JsonValue* version = in.require("schemaVersion");
  const JsonValue* name = in.require("kind");
  if (version == nullptr || name == nullptr) {
    return false;
  }
  if (version->type() != JsonType::Int) {
    decoder.fail_header(in.path_of("schemaVersion"),
                        "expected an integer, found " + describe(*version));
    return false;
  }
  if (version->as_int() != kSchemaVersion) {
    decoder.fail_header(in.path_of("schemaVersion"),
                        "unsupported schemaVersion " + std::to_string(version->as_int()) +
                            " (this release reads " + std::to_string(kSchemaVersion) + ")",
                        StatusCode::FailedPrecondition);
    return false;
  }
  if (!name->is_string() || !enum_value(kDocumentKinds, name->as_string(), kind)) {
    decoder.fail_header(in.path_of("kind"), "expected one of " + enum_choices(kDocumentKinds));
    return false;
  }
  return true;
}

void decode_graph(Decoder& decoder, const JsonValue& document, const std::string& path,
                  const NodeRegistry* registry, GraphSpec& out) {
  out.path = path;
  ObjectReader in(decoder, &document, path);
  expect_kind(decoder, in, DocumentKind::Graph);
  out.name = in.required_string("name");
  out.matcher_budget = decode_budget(decoder, in.get("matcherBudget"), in.path_of("matcherBudget"));
  decode_graph_body(in, registry, true, out);
  for_each_item(in, "subgraphs", [&](const JsonValue& item, const std::string& at) {
    SubgraphSpec subgraph;
    decode_subgraph(decoder, item, at, registry, subgraph);
    if (decoder.ok() && subgraph.version == 0) {
      decoder.fail(member_path(at, "version"), "a subgraph defined in a graph needs a version");
    }
    out.subgraphs.push_back(std::move(subgraph));
  });
  for_each_item(in, "instances", [&](const JsonValue& item, const std::string& at) {
    out.instances.push_back(decode_instance(decoder, item, at));
  });
  in.finish();
}

void decode_subgraph(Decoder& decoder, const JsonValue& document, const std::string& path,
                     const NodeRegistry* registry, SubgraphSpec& out) {
  out.path = path;
  out.graph.path = path;
  ObjectReader in(decoder, &document, path);
  expect_kind(decoder, in, DocumentKind::Subgraph);
  out.name = in.required_string("name");
  out.graph.name = out.name;
  if (in.get("version") != nullptr) {
    out.version = in.uint64("version", 0);
    if (decoder.ok() && out.version == 0) {
      decoder.fail(in.path_of("version"), "a subgraph version is at least 1");
    }
  }
  decode_graph_body(in, registry, false, out.graph);
  for_each_item(in, "params", [&](const JsonValue& item, const std::string& at) {
    out.params.push_back(decode_subgraph_param(decoder, item, at));
  });
  for_each_item(in, "operations", [&](const JsonValue& item, const std::string& at) {
    out.operations.push_back(decode_subgraph_operation(decoder, item, at));
  });
  decode_resources(decoder, in.get("resources"), in.path_of("resources"), out);
  in.finish();
}

JsonValue encode_graph(const GraphSpec& graph, bool all, Decoder& errors) {
  JsonValue out = header(DocumentKind::Graph);
  out.set("name", JsonValue::string(graph.name));
  if (all || graph.matcher_budget.max_packets != 0 || graph.matcher_budget.max_bytes != 0) {
    out.set("matcherBudget", encode_budget(graph.matcher_budget, all));
  }
  encode_graph_body(graph, all, errors, out);
  if (!graph.subgraphs.empty()) {
    JsonValue subgraphs = JsonValue::array();
    for (const SubgraphSpec& subgraph : graph.subgraphs) {
      subgraphs.push_back(encode_subgraph(subgraph, all, errors));
    }
    out.set("subgraphs", std::move(subgraphs));
  }
  if (!graph.instances.empty()) {
    JsonValue instances = JsonValue::array();
    for (const InstanceSpec& instance : graph.instances) {
      instances.push_back(encode_instance(instance, all));
    }
    out.set("instances", std::move(instances));
  }
  return out;
}

JsonValue encode_subgraph(const SubgraphSpec& subgraph, bool all, Decoder& errors) {
  JsonValue out = header(DocumentKind::Subgraph);
  out.set("name", JsonValue::string(subgraph.name));
  if (subgraph.version != 0) {
    out.set("version", JsonValue::unsigned_integer(subgraph.version));
  }
  encode_graph_body(subgraph.graph, all, errors, out);
  if (all || !subgraph.params.empty()) {
    JsonValue params = JsonValue::array();
    for (const SubgraphParamSpec& param : subgraph.params) {
      params.push_back(encode_subgraph_param(param, all));
    }
    out.set("params", std::move(params));
  }
  if (all || !subgraph.operations.empty()) {
    JsonValue operations = JsonValue::array();
    for (const SubgraphOperationSpec& operation : subgraph.operations) {
      ObjectWriter o(all);
      o.put("name", JsonValue::string(operation.name));
      o.put("node", JsonValue::string(operation.node));
      o.put("operation", JsonValue::string(operation.operation));
      operations.push_back(o.take());
    }
    out.set("operations", std::move(operations));
  }
  JsonValue resources = encode_resources(subgraph, all);
  if (resources.size() > 0) {
    out.set("resources", std::move(resources));
  }
  return out;
}

void decode_plan(Decoder& decoder, const JsonValue& document, const NodeRegistry* registry,
                 const FileReader& read_file, const JsonParseOptions& json, PlanSpec& out) {
  ObjectReader in(decoder, &document, "$");
  expect_kind(decoder, in, DocumentKind::RunPlan);
  out.name = in.required_string("name");
  for_each_item(in, "graphs", [&](const JsonValue& item, const std::string& at) {
    GraphEntry entry;
    decode_plan_graph(decoder, item, at, registry, read_file, json, entry);
    out.graphs.push_back(std::move(entry));
  });
  for_each_item(in, "phases", [&](const JsonValue& item, const std::string& at) {
    PhaseSpec phase;
    phase.path = at;
    ObjectReader p(decoder, &item, at);
    phase.kind = p.enumeration("kind", PhaseKind::Main, kPhaseKinds);
    phase.graph = p.required_string("graph");
    phase.options = decode_phase_options(decoder, p.get("options"), p.path_of("options"));
    p.finish();
    out.phases.push_back(std::move(phase));
  });
  for_each_item(in, "bindings", [&](const JsonValue& item, const std::string& at) {
    out.bindings.push_back(BindingSpec{decode_binding(decoder, item, at), at});
  });
  in.finish();
}

JsonValue encode_plan(const PlanSpec& plan, bool all, Decoder& errors) {
  JsonValue out = header(DocumentKind::RunPlan);
  out.set("name", JsonValue::string(plan.name));
  JsonValue graphs = JsonValue::array();
  for (const GraphEntry& entry : plan.graphs) {
    graphs.push_back(encode_graph(entry.spec, all, errors));
  }
  out.set("graphs", std::move(graphs));
  JsonValue phases = JsonValue::array();
  for (const PhaseSpec& phase : plan.phases) {
    ObjectWriter p(all);
    p.put("kind", JsonValue::string(phase_name(phase.kind)));
    p.put("graph", JsonValue::string(phase.graph));
    JsonValue options = encode_phase_options(phase.options, all);
    const bool has_options = options.size() > 0;
    p.put_if("options", std::move(options), has_options);
    phases.push_back(p.take());
  }
  out.set("phases", std::move(phases));
  if (all || !plan.bindings.empty()) {
    JsonValue bindings = JsonValue::array();
    for (const BindingSpec& binding : plan.bindings) {
      bindings.push_back(encode_binding(binding.binding, all));
    }
    out.set("bindings", std::move(bindings));
  }
  return out;
}

namespace {

std::vector<std::uint32_t> decode_cpu_ids(ObjectReader& in, std::string_view key) {
  std::vector<std::uint32_t> ids;
  for_each_item(in, key, [&](const JsonValue& item, const std::string& at) {
    if (!item.is_integer() || (item.type() == JsonType::Int && item.as_int() < 0) ||
        item.as_uint() >= kMaxCpuId) {
      in.decoder().fail(at,
                        "expected a CPU ID in [0, " + std::to_string(kMaxCpuId) + "), found " +
                            (item.is_integer() ? std::to_string(item.as_int()) : describe(item)));
      return;
    }
    ids.push_back(static_cast<std::uint32_t>(item.as_uint()));
  });
  return ids;
}

CpuSelector decode_selector(Decoder& decoder, const JsonValue* value, const std::string& path) {
  ObjectReader in(decoder, value, path);
  CpuSelector s;
  s.logical_cpus = decode_cpu_ids(in, "logicalCpus");
  s.physical_cores = in.unsigned_value<std::uint32_t>("physicalCores", 0);
  s.core_class = in.enumeration("coreClass", CoreClass::Any, kCoreClasses);
  s.numa_node = static_cast<std::int32_t>(
      in.int64("numaNode", -1, -1, std::numeric_limits<std::int32_t>::max()));
  s.avoid_smt_siblings = in.boolean("avoidSmtSiblings", false);
  s.prefer_same_llc = in.boolean("preferSameLlc", false);
  s.include = decode_cpu_ids(in, "include");
  s.exclude = decode_cpu_ids(in, "exclude");
  in.finish();
  return s;
}

// A node given with another policy than Node is kept, for validate_execution_domain() to
// reject.
NumaPlacement decode_memory(Decoder& decoder, const JsonValue* value, const std::string& path) {
  ObjectReader in(decoder, value, path);
  NumaPlacement m;
  m.policy = in.enumeration("numa", NumaPolicy::Any, kNumaPolicies);
  const std::int64_t node = in.int64("node", -1, -1, kMaxNumaNode);
  if (node >= 0) {
    m.nodes.push_back(static_cast<std::int32_t>(node));
  }
  m.on_failure = in.enumeration("onFailure", NumaFailurePolicy::Fail, kNumaFailurePolicies);
  in.finish();
  return m;
}

}  // namespace

void decode_deployment(Decoder& decoder, const JsonValue& document, DeploymentDocument& out) {
  ObjectReader in(decoder, &document, "$");
  expect_kind(decoder, in, DocumentKind::Deployment);
  out.profile.name = in.string("name");
  out.profile.params = decode_overlay(decoder, in.get("params"), in.path_of("params"));
  for_each_item(in, "executionDomains", [&](const JsonValue& item, const std::string& at) {
    ObjectReader d(decoder, &item, at);
    ExecutionDomainOptions domain;
    domain.name = d.required_string("name");
    domain.workers = d.unsigned_value<std::uint32_t>("workers", domain.workers);
    domain.low_latency = d.boolean("lowLatency", false);
    domain.max_inflight_per_node = d.unsigned_value<std::uint32_t>("maxInflightPerNode", 0);
    domain.placement = d.enumeration("placement", PlacementMode::Automatic, kPlacementModes);
    domain.cpus = decode_selector(decoder, d.get("cpus"), d.path_of("cpus"));
    domain.on_placement_failure =
        d.enumeration("onPlacementFailure", CpuFailurePolicy::Fail, kCpuFailurePolicies);
    domain.qos = d.enumeration("qos", ThreadQos::Default, kThreadQos);
    domain.memory = decode_memory(decoder, d.get("memory"), d.path_of("memory"));
    for_each_item(d, "activePhases", [&](const JsonValue& phase, const std::string& path) {
      PhaseKind kind = PhaseKind::Main;
      if (!phase.is_string() || !enum_value(kPhaseKinds, phase.as_string(), kind)) {
        decoder.fail(path, "expected one of " + enum_choices(kPhaseKinds));
        return;
      }
      domain.active_phases.push_back(kind);
    });
    domain.use_released_cpus = d.boolean("useReleasedCpus", false);
    d.finish();
    out.domains.push_back(std::move(domain));
  });
  out.default_domain_workers = in.unsigned_value<std::uint32_t>("defaultDomainWorkers", 0);
  for_each_item(in, "remotePeers", [&](const JsonValue& item, const std::string& at) {
    ObjectReader r(decoder, &item, at);
    RemotePeerSpec peer;
    peer.endpoint = r.required_string("endpoint");
    peer.trusted_network = r.boolean("trustedNetwork", false);
    peer.call_timeout_ns = r.int64("callTimeoutNs", 0, 0);
    peer.max_inflight_bytes = r.unsigned_value<std::uint64_t>("maxInflightBytes", 0);
    peer.max_bandwidth_bytes_per_s = r.unsigned_value<std::uint64_t>("maxBandwidthBytesPerS", 0);
    r.finish();
    out.remote_peers.push_back(std::move(peer));
  });
  ObjectReader budget(decoder, in.get("resourceBudget"), in.path_of("resourceBudget"));
  out.budget.memory_bytes = budget.unsigned_value<std::uint64_t>("memoryBytes", 0);
  out.budget.cpu_millicores = budget.unsigned_value<std::uint64_t>("cpuMillicores", 0);
  out.budget.processes = budget.unsigned_value<std::uint64_t>("processes", 0);
  out.budget.bandwidth_bytes_per_s = budget.unsigned_value<std::uint64_t>("bandwidthBytesPerS", 0);
  budget.finish();
  in.finish();
}

JsonValue encode_deployment(const DeploymentDocument& deployment, bool all) {
  JsonValue out = header(DocumentKind::Deployment);
  if (all || !deployment.profile.name.empty()) {
    out.set("name", JsonValue::string(deployment.profile.name));
  }
  if (all || !deployment.profile.params.empty()) {
    out.set("params", encode_overlay(deployment.profile.params));
  }
  if (all || !deployment.domains.empty()) {
    out.set("executionDomains", encode_domains(deployment.domains, all));
  }
  if (all || deployment.default_domain_workers != 0) {
    out.set("defaultDomainWorkers", JsonValue::unsigned_integer(deployment.default_domain_workers));
  }
  if (all || !deployment.remote_peers.empty()) {
    JsonValue peers = JsonValue::array();
    for (const RemotePeerSpec& peer : deployment.remote_peers) {
      ObjectWriter p(all);
      p.put("endpoint", JsonValue::string(peer.endpoint));
      p.put_if("trustedNetwork", JsonValue::boolean(peer.trusted_network), peer.trusted_network);
      p.put_if("callTimeoutNs", JsonValue::integer(peer.call_timeout_ns),
               peer.call_timeout_ns != 0);
      p.put_if("maxInflightBytes", JsonValue::unsigned_integer(peer.max_inflight_bytes),
               peer.max_inflight_bytes != 0);
      p.put_if("maxBandwidthBytesPerS", JsonValue::unsigned_integer(peer.max_bandwidth_bytes_per_s),
               peer.max_bandwidth_bytes_per_s != 0);
      peers.push_back(p.take());
    }
    out.set("remotePeers", std::move(peers));
  }
  const ResourceBudget& budget = deployment.budget;
  if (all || budget.memory_bytes != 0 || budget.cpu_millicores != 0 || budget.processes != 0 ||
      budget.bandwidth_bytes_per_s != 0) {
    ObjectWriter b(all);
    b.put_if("memoryBytes", JsonValue::unsigned_integer(budget.memory_bytes),
             budget.memory_bytes != 0);
    b.put_if("cpuMillicores", JsonValue::unsigned_integer(budget.cpu_millicores),
             budget.cpu_millicores != 0);
    b.put_if("processes", JsonValue::unsigned_integer(budget.processes), budget.processes != 0);
    b.put_if("bandwidthBytesPerS", JsonValue::unsigned_integer(budget.bandwidth_bytes_per_s),
             budget.bandwidth_bytes_per_s != 0);
    out.set("resourceBudget", b.take());
  }
  return out;
}

void decode_run_config(Decoder& decoder, const JsonValue& document, RunConfigDocument& out) {
  ObjectReader in(decoder, &document, "$");
  expect_kind(decoder, in, DocumentKind::RunConfig);
  out.params = decode_overlay(decoder, in.get("params"), in.path_of("params"));
  const JsonValue* inputs = in.get("inputs");
  ObjectReader phases(decoder, inputs, in.path_of("inputs"));
  if (phases.present()) {
    for (const JsonValue::Member& phase : inputs->members()) {
      const std::string phase_path = phases.path_of(phase.first);
      PhaseKind kind = PhaseKind::Main;
      if (!enum_value(kPhaseKinds, phase.first, kind)) {
        decoder.fail(phase_path, "expected a phase: " + enum_choices(kPhaseKinds));
        return;
      }
      phases.get(phase.first);
      ObjectReader named(decoder, &phase.second, phase_path);
      if (!named.present()) {
        return;
      }
      out.inputs[kind];  // a phase without inputs is kept, so documents round-trip
      for (const JsonValue::Member& input : phase.second.members()) {
        named.get(input.first);
        const std::string input_path = named.path_of(input.first);
        if (!input.second.is_array()) {
          decoder.fail(input_path, "expected an array of packets");
          return;
        }
        std::vector<Packet>& packets = out.inputs[kind][input.first];
        for (std::size_t i = 0; i < input.second.size(); ++i) {
          packets.push_back(
              decode_packet(decoder, input.second.items()[i], index_path(input_path, i)));
        }
      }
    }
  }
  in.finish();
}

JsonValue encode_run_config(const RunConfigDocument& run_config, bool all, Decoder& errors) {
  JsonValue out = header(DocumentKind::RunConfig);
  if (all || !run_config.params.empty()) {
    out.set("params", encode_overlay(run_config.params));
  }
  if (all || !run_config.inputs.empty()) {
    JsonValue inputs = JsonValue::object();
    for (const auto& [phase, named] : run_config.inputs) {
      JsonValue per_phase = JsonValue::object();
      for (const auto& [name, packets] : named) {
        const std::string path = member_path(member_path("$.inputs", phase_name(phase)), name);
        JsonValue array = JsonValue::array();
        for (std::size_t i = 0; i < packets.size(); ++i) {
          array.push_back(encode_packet(packets[i], all, errors, index_path(path, i)));
        }
        per_phase.set(name, std::move(array));
      }
      inputs.set(phase_name(phase), std::move(per_phase));
    }
    out.set("inputs", std::move(inputs));
  }
  return out;
}

std::string port_text(const std::string& node, const std::string& port) {
  return node + "." + port;
}

GraphBuilder make_builder(const GraphBody& graph, const NodeRegistry& registry) {
  GraphBuilder builder(graph.name, registry);
  for (const NodeSpec& node : graph.nodes) {
    builder.add_node(node.id, node.type, node.options);
  }
  for (const EdgeSpec& edge : graph.edges) {
    builder.connect(edge.from, edge.to, edge.options);
  }
  for (const PortBindingSpec& input : graph.inputs) {
    builder.add_input(input.name, InputPortRef{input.node, input.port}, input.options);
  }
  for (const PortBindingSpec& output : graph.outputs) {
    builder.add_output(output.name, OutputPortRef{output.node, output.port}, output.options);
  }
  builder.set_matcher_budget(graph.matcher_budget);
  return builder;
}

std::string issue_path(const GraphBody& graph, const GraphIssue& issue) {
  const auto at = [&](const auto& list, std::string_view member) -> std::string {
    if (issue.index >= list.size()) {
      return graph.path;
    }
    const std::string& base = list[issue.index].path;
    return member.empty() ? base : member_path(base, member);
  };
  switch (issue.element) {
    case GraphElement::Graph:
      switch (issue.check) {
        case GraphCheck::GraphName:
          return member_path(graph.path, "name");
        case GraphCheck::MatcherBudget:
          return member_path(graph.path, "matcherBudget");
        case GraphCheck::Cycle:
          return member_path(graph.path, "edges");
        default:
          return graph.path;
      }
    case GraphElement::Node:
      switch (issue.check) {
        case GraphCheck::NodeId:
          return at(graph.nodes, "id");
        case GraphCheck::NodeType:
          return at(graph.nodes, "type");
        case GraphCheck::Params:
          return at(graph.nodes, "config");
        case GraphCheck::InputGroup:
          return at(graph.nodes, "inputGroups");
        case GraphCheck::MatcherBudget:
          return at(graph.nodes, "matcherBudget");
        default:
          return at(graph.nodes, "");
      }
    case GraphElement::Edge:
      return at(graph.edges, issue.check == GraphCheck::EdgeOptions ? "options" : "");
    case GraphElement::Input:
      return at(graph.inputs, issue.check == GraphCheck::EdgeOptions ? "options" : "");
    case GraphElement::Output:
      return at(graph.outputs, issue.check == GraphCheck::EdgeOptions ? "options" : "");
  }
  return graph.path;
}

Result<GraphRevision> build_graph(const GraphBody& graph, const NodeRegistry& registry) {
  const GraphBuilder builder = make_builder(graph, registry);
  Result<GraphRevision> revision = builder.build();
  if (revision.ok()) {
    return revision;
  }
  const std::vector<GraphIssue> issues = builder.check();
  if (issues.empty()) {
    return revision.status();
  }
  const GraphIssue& first = issues.front();
  return Status(first.status.code(), issue_path(graph, first) + ": " + first.status.message());
}

namespace {

// The transfer node GraphBuilder inserted with ID `node`, if any.
const GraphTransfer* inserted_transfer(const GraphRevision& graph, const std::string& node) {
  for (const GraphTransfer& transfer : graph.transfers()) {
    if (transfer.node == node) {
      return &transfer;
    }
  }
  return nullptr;
}

}  // namespace

GraphSpec spec_from_revision(const GraphRevision& graph) {
  GraphSpec spec;
  // A graph with instances: the document it was loaded from.
  const std::string& source = fe::detail::GraphAccess::data(graph).document;
  if (!source.empty()) {
    const Result<JsonValue> document = parse_json(source);
    Decoder decoder;
    if (document.ok()) {
      decode_graph(decoder, *document, "$", nullptr, spec);
    }
    if (document.ok() && decoder.ok()) {
      return spec;
    }
    spec = GraphSpec();
  }
  spec.path = "$";
  spec.name = graph.name();
  spec.matcher_budget = graph.matcher_budget();
  // Transfer nodes the builder inserted are left out: the document has the edge as connected.
  const auto inserted = [&graph](const std::string& node) {
    return inserted_transfer(graph, node);
  };
  const std::string nodes_path = "$.nodes";
  for (const GraphNode& node : graph.nodes()) {
    if (inserted(node.id) != nullptr) {
      continue;
    }
    NodeSpec spec_node{node.id, node.type_id, node.options,
                       index_path(nodes_path, spec.nodes.size())};
    // Values in the declared type (an integer given for a Double parameter is written as the
    // double it loads as), so saved documents are canonical.
    ParamSet config;
    for (const auto& entry : node.options.config.entries()) {
      const auto declared =
          std::find_if(node.descriptor.params.begin(), node.descriptor.params.end(),
                       [&entry](const ParamSpec& p) { return p.id == entry.first; });
      const auto* integer = std::get_if<std::int64_t>(&entry.second);
      if (declared != node.descriptor.params.end() && declared->type == ParamType::Double &&
          integer != nullptr) {
        config.set(entry.first, ParamValue{static_cast<double>(*integer)});
      } else {
        config.set(entry.first, entry.second);
      }
    }
    spec_node.options.config = std::move(config);
    spec.nodes.push_back(std::move(spec_node));
  }
  const auto output_port = [&graph](const std::string& node,
                                    const std::string& port) -> const PortDescriptor& {
    const NodeDescriptor& d = graph.find_node(node)->descriptor;
    return d.outputs[d.output_index(port)];
  };
  const auto input_port = [&graph](const std::string& node,
                                   const std::string& port) -> const PortDescriptor& {
    const NodeDescriptor& d = graph.find_node(node)->descriptor;
    return d.inputs[d.input_index(port)];
  };
  for (const GraphEdge& edge : graph.edges()) {
    if (inserted(edge.from.node) != nullptr) {
      continue;  // out of an inserted node: written as the edge into it
    }
    const GraphTransfer* transfer = inserted(edge.to.node);
    const OutputPortRef& from = transfer != nullptr ? transfer->from : edge.from;
    const InputPortRef& to = transfer != nullptr ? transfer->to : edge.to;
    const EdgeOptions defaults = fe::detail::default_edge_options(
        graph.find_node(from.node)->type_id, output_port(from.node, from.port),
        input_port(to.node, to.port));
    spec.edges.push_back(EdgeSpec{from, to, explicit_options(edge.options, defaults),
                                  index_path("$.edges", spec.edges.size())});
  }
  for (std::size_t i = 0; i < graph.inputs().size(); ++i) {
    const GraphPortBinding& b = graph.inputs()[i];
    const PortDescriptor& port = input_port(b.node, b.port);
    spec.inputs.push_back(PortBindingSpec{
        b.name, b.node, b.port, explicit_options(b.options, EdgeOptions::defaults_for(port, port)),
        index_path("$.inputs", i)});
  }
  for (std::size_t i = 0; i < graph.outputs().size(); ++i) {
    const GraphPortBinding& b = graph.outputs()[i];
    const PortDescriptor& port = output_port(b.node, b.port);
    const EdgeOptions defaults =
        fe::detail::default_edge_options(graph.find_node(b.node)->type_id, port, port);
    spec.outputs.push_back(PortBindingSpec{
        b.name, b.node, b.port, explicit_options(b.options, defaults), index_path("$.outputs", i)});
  }
  return spec;
}

Result<PlanSpec> spec_from_plan(const RunPlan& plan) {
  PlanSpec spec;
  spec.name = plan.name();
  std::map<std::string, std::uint64_t, std::less<>> revisions;
  for (const PhaseKind kind : plan.phases()) {
    const PhasePlan* phase = plan.phase(kind);
    const GraphRevision& graph = phase->graph;
    const auto known = revisions.find(graph.name());
    if (known == revisions.end()) {
      revisions.emplace(graph.name(), graph.revision());
      GraphSpec graph_spec = spec_from_revision(graph);
      const std::string base = index_path("$.graphs", spec.graphs.size());
      // Element paths are relative to the graph's place in the plan document.
      graph_spec.path = base;
      const auto rebase = [&base](auto& elements) {
        for (auto& element : elements) {
          element.path = base + element.path.substr(1);
        }
      };
      rebase(graph_spec.nodes);
      rebase(graph_spec.edges);
      rebase(graph_spec.inputs);
      rebase(graph_spec.outputs);
      spec.graphs.push_back(GraphEntry{{}, std::move(graph_spec)});
    } else if (known->second != graph.revision()) {
      return invalid_argument_error("run plan '" + plan.name() +
                                    "': two different graphs are named '" + graph.name() +
                                    "'; graph names must identify graphs in text");
    }
    spec.phases.push_back(
        PhaseSpec{kind, graph.name(), phase->options, index_path("$.phases", spec.phases.size())});
  }
  for (std::size_t i = 0; i < plan.bindings().size(); ++i) {
    spec.bindings.push_back(BindingSpec{plan.bindings()[i], index_path("$.bindings", i)});
  }
  return spec;
}

std::vector<std::pair<std::string, Status>> plan_issues(
    const PlanSpec& plan, const std::map<std::string, GraphRevision, std::less<>>& graphs,
    const DeviceTemplateExpander& expander) {
  std::vector<std::pair<std::string, Status>> issues;
  RunPlanBuilder phases_only(plan.name);
  phases_only.set_device_template_expander(expander);
  for (const PhaseSpec& phase : plan.phases) {
    const auto graph = graphs.find(phase.graph);
    if (graph == graphs.end()) {
      issues.emplace_back(member_path(phase.path, "graph"),
                          not_found_error("the plan defines no graph named '" + phase.graph + "'"));
      continue;
    }
    phases_only.set_phase(phase.kind, graph->second, phase.options);
  }
  if (!issues.empty()) {
    return issues;
  }
  Result<RunPlan> base = phases_only.build();
  if (!base.ok()) {
    issues.emplace_back("$.phases", base.status());
    return issues;
  }
  for (const BindingSpec& binding : plan.bindings) {
    RunPlanBuilder single = phases_only;
    single.add_binding(binding.binding);
    Result<RunPlan> built = single.build();
    if (!built.ok()) {
      issues.emplace_back(binding.path, built.status());
    }
  }
  if (issues.empty()) {
    RunPlanBuilder all = phases_only;
    for (const BindingSpec& binding : plan.bindings) {
      all.add_binding(binding.binding);
    }
    Result<RunPlan> built = all.build();
    if (!built.ok()) {
      issues.emplace_back("$.bindings", built.status());
    }
  }
  return issues;
}

Result<std::map<std::string, GraphRevision, std::less<>>> build_plan_graphs(
    PlanSpec& plan, const NodeRegistry& registry, const SubgraphResolver& resolve,
    const JsonParseOptions& json) {
  std::map<std::string, GraphRevision, std::less<>> graphs;
  for (GraphEntry& entry : plan.graphs) {
    FE_ASSIGN_OR_RETURN(GraphRevision graph,
                        build_source_graph(entry.spec, registry, resolve, json));
    if (!graphs.emplace(graph.name(), graph).second) {
      return Status(StatusCode::AlreadyExists, member_path(entry.spec.path, "name") +
                                                   ": duplicate graph name '" + graph.name() + "'");
    }
  }
  return graphs;
}

Result<RunPlan> build_plan(PlanSpec& plan, const NodeRegistry& registry,
                           const SubgraphResolver& resolve, const JsonParseOptions& json) {
  FE_ASSIGN_OR_RETURN(auto graphs, build_plan_graphs(plan, registry, resolve, json));
  LoadOptions load;
  load.registry = &registry;
  load.json = json;
  const DeviceTemplateExpander expander = device_template_expander(load);
  RunPlanBuilder builder(plan.name);
  builder.set_device_template_expander(expander);
  for (const PhaseSpec& phase : plan.phases) {
    const auto graph = graphs.find(phase.graph);
    if (graph == graphs.end()) {
      return not_found_error(member_path(phase.path, "graph") +
                             ": the plan defines no graph named '" + phase.graph + "'");
    }
    builder.set_phase(phase.kind, graph->second, phase.options);
  }
  for (const BindingSpec& binding : plan.bindings) {
    builder.add_binding(binding.binding);
  }
  Result<RunPlan> built = builder.build();
  if (built.ok()) {
    return built;
  }
  const auto issues = plan_issues(plan, graphs, expander);
  if (issues.empty()) {
    return built.status();
  }
  return Status(issues.front().second.code(),
                issues.front().first + ": " + issues.front().second.message());
}

}  // namespace detail

namespace {

const NodeRegistry& registry_of(const LoadOptions& options) {
  return options.registry != nullptr ? *options.registry : NodeRegistry::global();
}

Result<std::string> written(Result<JsonValue> value) {
  if (!value.ok()) {
    return value.status();
  }
  return write_json(*value);
}

}  // namespace

std::string_view document_kind_name(DocumentKind kind) noexcept {
  return detail::enum_name(detail::kDocumentKinds, kind);
}

Result<DocumentKind> document_kind(const JsonValue& document) {
  detail::Decoder decoder;
  detail::ObjectReader in(decoder, &document, "$");
  DocumentKind kind = DocumentKind::Graph;
  if (!detail::decode_header(decoder, in, kind)) {
    return decoder.status();
  }
  return kind;
}

Result<GraphRevision> load_graph(std::string_view json, const LoadOptions& options) {
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(json, options.json));
  return load_graph(document, options);
}

Result<GraphRevision> load_graph(const JsonValue& document, const LoadOptions& options) {
  const NodeRegistry& registry = registry_of(options);
  detail::Decoder decoder;
  detail::GraphSpec spec;
  detail::decode_graph(decoder, document, "$", &registry, spec);
  if (!decoder.ok()) {
    return decoder.status();
  }
  return detail::build_source_graph(spec, registry, options.resolve_subgraph, options.json);
}

Result<RunPlan> load_run_plan(std::string_view json, const LoadOptions& options) {
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(json, options.json));
  return load_run_plan(document, options);
}

Result<RunPlan> load_run_plan(const JsonValue& document, const LoadOptions& options) {
  const NodeRegistry& registry = registry_of(options);
  detail::Decoder decoder;
  detail::PlanSpec spec;
  detail::decode_plan(decoder, document, &registry, options.read_file, options.json, spec);
  if (!decoder.ok()) {
    return decoder.status();
  }
  return detail::build_plan(spec, registry, options.resolve_subgraph, options.json);
}

Result<DeploymentDocument> load_deployment(std::string_view json, const JsonParseOptions& options) {
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(json, options));
  return load_deployment(document);
}

Result<DeploymentDocument> load_deployment(const JsonValue& document) {
  detail::Decoder decoder;
  DeploymentDocument out;
  detail::decode_deployment(decoder, document, out);
  if (!decoder.ok()) {
    return decoder.status();
  }
  return out;
}

Result<RunConfigDocument> load_run_config(std::string_view json, const JsonParseOptions& options) {
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(json, options));
  return load_run_config(document);
}

Result<RunConfigDocument> load_run_config(const JsonValue& document) {
  detail::Decoder decoder;
  RunConfigDocument out;
  detail::decode_run_config(decoder, document, out);
  if (!decoder.ok()) {
    return decoder.status();
  }
  return out;
}

Result<JsonValue> graph_to_json(const GraphRevision& graph) {
  detail::Decoder errors;
  JsonValue out = detail::encode_graph(detail::spec_from_revision(graph), false, errors);
  detail::check_representable(out, "$", errors);
  if (!errors.ok()) {
    return errors.status();
  }
  return out;
}

Result<JsonValue> run_plan_to_json(const RunPlan& plan) {
  FE_ASSIGN_OR_RETURN(detail::PlanSpec spec, detail::spec_from_plan(plan));
  detail::Decoder errors;
  JsonValue out = detail::encode_plan(spec, false, errors);
  detail::check_representable(out, "$", errors);
  if (!errors.ok()) {
    return errors.status();
  }
  return out;
}

Result<JsonValue> deployment_to_json(const DeploymentDocument& deployment) {
  detail::Decoder errors;
  JsonValue out = detail::encode_deployment(deployment, false);
  detail::check_representable(out, "$", errors);
  if (!errors.ok()) {
    return errors.status();
  }
  return out;
}

Result<JsonValue> run_config_to_json(const RunConfigDocument& run_config) {
  detail::Decoder errors;
  JsonValue out = detail::encode_run_config(run_config, false, errors);
  detail::check_representable(out, "$", errors);
  if (!errors.ok()) {
    return errors.status();
  }
  return out;
}

Result<std::string> save_graph(const GraphRevision& graph) {
  return written(graph_to_json(graph));
}

Result<std::string> save_run_plan(const RunPlan& plan) {
  return written(run_plan_to_json(plan));
}

Result<std::string> save_deployment(const DeploymentDocument& deployment) {
  return written(deployment_to_json(deployment));
}

Result<std::string> save_run_config(const RunConfigDocument& run_config) {
  return written(run_config_to_json(run_config));
}

JsonValue param_value_to_json(const ParamValue& value) {
  return detail::encode_param_value(value);
}

Result<ParamValue> param_value_from_json(const JsonValue& value) {
  detail::Decoder decoder;
  std::optional<ParamValue> out = detail::decode_param_value(decoder, value, "$", nullptr);
  if (!decoder.ok() || !out.has_value()) {
    return decoder.status();
  }
  return std::move(*out);
}

}  // namespace fe::text
