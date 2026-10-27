// RunPlan, RunPlanBuilder and plan validation (FR-RUN-001..003, FR-BIND-002).
#include "flowengine/run_plan.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/phase_context.h"
#include "flowengine/status.h"

#include "internal/graph_data.h"
#include "internal/identifiers.h"
#include "internal/run_core.h"

namespace fe {

// ---- Names ----

std::string_view phase_state_name(PhaseState state) noexcept {
  switch (state) {
    case PhaseState::Created:
      return "Created";
    case PhaseState::Preparing:
      return "Preparing";
    case PhaseState::Ready:
      return "Ready";
    case PhaseState::Running:
      return "Running";
    case PhaseState::Draining:
      return "Draining";
    case PhaseState::Succeeded:
      return "Succeeded";
    case PhaseState::Failed:
      return "Failed";
    case PhaseState::Canceled:
      return "Canceled";
    case PhaseState::Skipped:
      return "Skipped";
  }
  return "Unknown";
}

bool is_terminal(PhaseState state) noexcept {
  return state == PhaseState::Succeeded || state == PhaseState::Failed ||
         state == PhaseState::Canceled || state == PhaseState::Skipped;
}

std::string_view run_event_kind_name(RunEventKind kind) noexcept {
  switch (kind) {
    case RunEventKind::RunStarted:
      return "RunStarted";
    case RunEventKind::PhaseEntered:
      return "PhaseEntered";
    case RunEventKind::PhaseStateChanged:
      return "PhaseStateChanged";
    case RunEventKind::PhaseRetry:
      return "PhaseRetry";
    case RunEventKind::PhaseSkipped:
      return "PhaseSkipped";
    case RunEventKind::PhaseCanceled:
      return "PhaseCanceled";
    case RunEventKind::PhaseFailed:
      return "PhaseFailed";
    case RunEventKind::PhaseSucceeded:
      return "PhaseSucceeded";
    case RunEventKind::PrepareCommitted:
      return "PrepareCommitted";
    case RunEventKind::RolledBack:
      return "RolledBack";
    case RunEventKind::RunFinished:
      return "RunFinished";
    case RunEventKind::FreezePrepared:
      return "FreezePrepared";
    case RunEventKind::FreezeCommitted:
      return "FreezeCommitted";
    case RunEventKind::FreezeAborted:
      return "FreezeAborted";
    case RunEventKind::PhaseReused:
      return "PhaseReused";
  }
  return "Unknown";
}

std::string_view run_outcome_name(RunOutcome outcome) noexcept {
  switch (outcome) {
    case RunOutcome::Running:
      return "Running";
    case RunOutcome::Succeeded:
      return "Succeeded";
    case RunOutcome::PrepareFailed:
      return "PrepareFailed";
    case RunOutcome::MainFailed:
      return "MainFailed";
    case RunOutcome::MainSucceededFinalizeFailed:
      return "MainSucceededFinalizeFailed";
    case RunOutcome::FinalizeFailed:
      return "FinalizeFailed";
    case RunOutcome::Canceled:
      return "Canceled";
  }
  return "Unknown";
}

// ---- Factories ----

PhaseCondition PhaseCondition::phase_state_is(PhaseKind phase, PhaseState state) {
  PhaseCondition condition;
  condition.kind = ConditionKind::PhaseStateIs;
  condition.phase = phase;
  condition.state = state;
  return condition;
}

PhaseCondition PhaseCondition::value_equals(PhaseKind phase, std::string key, MetadataValue value) {
  PhaseCondition condition;
  condition.kind = ConditionKind::ValueEquals;
  condition.phase = phase;
  condition.key = std::move(key);
  condition.value = std::move(value);
  return condition;
}

PhaseCondition PhaseCondition::value_missing(PhaseKind phase, std::string key) {
  PhaseCondition condition;
  condition.kind = ConditionKind::ValueMissing;
  condition.phase = phase;
  condition.key = std::move(key);
  return condition;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
PhaseBinding PhaseBinding::value(PhaseKind from, std::string key, PhaseKind to, std::string name,
                                 ValueType type, bool required) {
  PhaseBinding binding;
  binding.kind = BindingKind::Value;
  binding.from = from;
  binding.source = std::move(key);
  binding.to = to;
  binding.target = std::move(name);
  binding.value_type = type;
  binding.required = required;
  return binding;
}

PhaseBinding PhaseBinding::artifact(PhaseKind from, std::string name, PhaseKind to,
                                    std::string target, const ArtifactDecl& expected,
                                    bool required) {
  PhaseBinding binding;
  binding.kind = BindingKind::Artifact;
  binding.from = from;
  binding.source = std::move(name);
  binding.to = to;
  binding.target = std::move(target);
  binding.artifact_type = expected.type;
  binding.schema_version = expected.schema_version;
  binding.storage = expected.storage;
  binding.required = required;
  return binding;
}

PhaseBinding PhaseBinding::previous_run_artifact(PhaseKind from, std::string name, PhaseKind to,
                                                 std::string target, const ArtifactDecl& expected,
                                                 bool required) {
  PhaseBinding binding = artifact(from, std::move(name), to, std::move(target), expected, required);
  binding.cross_run = true;
  return binding;
}

PhaseBinding PhaseBinding::packets(PhaseKind from, std::string output, PhaseKind to,
                                   std::string input, bool required) {
  PhaseBinding binding;
  binding.kind = BindingKind::Packets;
  binding.from = from;
  binding.source = std::move(output);
  binding.to = to;
  binding.target = std::move(input);
  binding.required = required;
  return binding;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

const PhaseResult* PlanRunResult::phase(PhaseKind kind) const noexcept {
  for (const PhaseResult& result : phases) {
    if (result.phase == kind) {
      return &result;
    }
  }
  return nullptr;
}

// ---- RunPlan ----

RunPlan::RunPlan(std::shared_ptr<const detail::RunPlanData> data) noexcept
    : data_(std::move(data)) {}

const std::string& RunPlan::name() const noexcept {
  return data_->name;
}

std::uint64_t RunPlan::revision() const noexcept {
  return data_->revision;
}

const PhasePlan* RunPlan::phase(PhaseKind kind) const noexcept {
  const auto& slot = data_->phases[detail::phase_index(kind)];
  return slot.has_value() ? &*slot : nullptr;
}

std::vector<PhaseKind> RunPlan::phases() const {
  std::vector<PhaseKind> kinds;
  for (const auto& slot : data_->phases) {
    if (slot.has_value()) {
      kinds.push_back(slot->kind);
    }
  }
  return kinds;
}

const std::vector<PhaseBinding>& RunPlan::bindings() const noexcept {
  return data_->bindings;
}

// ---- Validation ----

namespace detail {
namespace {

std::uint64_t next_plan_revision() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

bool is_key(std::string_view text) noexcept {
  return !text.empty() && std::all_of(text.begin(), text.end(),
                                      [](char c) { return is_identifier_char(c) || c == '.'; });
}

std::string phase_text(PhaseKind kind) {
  return "phase " + std::string(phase_kind_name(kind));
}

std::string binding_text(const PhaseBinding& binding) {
  static constexpr std::array<std::string_view, 3> kKinds = {"value", "artifact", "packets"};
  return std::string(kKinds[static_cast<std::size_t>(binding.kind)]) + " binding " +
         std::string(phase_kind_name(binding.from)) + "." + binding.source + " -> " +
         std::string(phase_kind_name(binding.to)) + "." + binding.target;
}

const ValueDecl* find_value(const PhaseOptions& options, std::string_view key) {
  for (const ValueDecl& decl : options.values) {
    if (decl.key == key) {
      return &decl;
    }
  }
  return nullptr;
}

const ArtifactDecl* find_artifact(const PhaseOptions& options, std::string_view name) {
  for (const ArtifactDecl& decl : options.artifacts) {
    if (decl.name == name) {
      return &decl;
    }
  }
  return nullptr;
}

// PhaseOptions::device_template: Main only, naming a device template of its graph.
Status validate_device_template(const PhasePlan& phase) {
  const std::string& name = phase.options.device_template;
  if (name.empty()) {
    return {};
  }
  const std::string where = phase_text(phase.kind);
  if (phase.kind != PhaseKind::Main) {
    return invalid_argument_error(where + ": device_template applies to the Main phase only");
  }
  const std::vector<std::string>& templates = GraphAccess::data(phase.graph).device_templates;
  if (std::find(templates.begin(), templates.end(), name) == templates.end()) {
    return not_found_error(where + ": graph '" + phase.graph.name() + "' has no device template '" +
                           name +
                           "' (an instance with \"items\" of a graph loaded from a document)");
  }
  return {};
}

// The policies of PhaseOptions::artifact_policies name declared artifacts and are valid.
Status validate_artifact_policies(const PhaseOptions& options, const std::string& where) {
  for (const auto& entry : options.artifact_policies) {
    const ArtifactPolicy& policy = entry.second;
    if (find_artifact(options, entry.first) == nullptr) {
      return not_found_error(where + ": policy for undeclared artifact '" + entry.first + "'");
    }
    if (policy.keep_for_ns < 0) {
      return invalid_argument_error(where + ": artifact '" + entry.first +
                                    "': keep_for_ns must not be negative");
    }
    if (policy.encryption != "none") {
      return invalid_argument_error(where + ": artifact '" + entry.first + "': encryption '" +
                                    policy.encryption + "' is not supported (only \"none\")");
    }
  }
  return {};
}

Status validate_options(const PhasePlan& phase) {
  const PhaseOptions& options = phase.options;
  const std::string where = phase_text(phase.kind);
  if (options.max_output_packets == 0) {
    return invalid_argument_error(where + ": max_output_packets must be at least 1");
  }
  if (options.timeout_ns < 0 || options.retry_delay_ns < 0) {
    return invalid_argument_error(where + ": timeout_ns and retry_delay_ns must not be negative");
  }
  if (phase.kind != PhaseKind::Cleanup && options.cleanup_trigger != CleanupTrigger::OnFailure) {
    return invalid_argument_error(where + ": cleanup_trigger applies to the Cleanup phase only");
  }
  if (phase.kind != PhaseKind::Main && options.freeze) {
    return invalid_argument_error(where + ": freeze applies to the Main phase only");
  }
  std::set<std::string, std::less<>> keys;
  for (const ValueDecl& decl : options.values) {
    if (!is_key(decl.key)) {
      return invalid_argument_error(where + ": invalid value key '" + decl.key + "'");
    }
    if (!keys.insert(decl.key).second) {
      return {StatusCode::AlreadyExists, where + ": value '" + decl.key + "' declared twice"};
    }
  }
  std::set<std::string, std::less<>> names;
  for (const ArtifactDecl& decl : options.artifacts) {
    if (!is_identifier(decl.name)) {
      return invalid_argument_error(where + ": invalid artifact name '" + decl.name + "'");
    }
    if (decl.type.empty() || decl.schema_version == 0) {
      return invalid_argument_error(where + ": artifact '" + decl.name +
                                    "' needs a type and a schema version >= 1");
    }
    // Names become file names: compare them case-insensitively, as case-insensitive file
    // systems (APFS, NTFS by default) would map two names differing in case to one file.
    std::string folded = decl.name;
    std::transform(folded.begin(), folded.end(), folded.begin(), [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    if (!names.insert(std::move(folded)).second) {
      return {StatusCode::AlreadyExists,
              where + ": artifact '" + decl.name + "' declared twice (names ignore case)"};
    }
  }
  return validate_artifact_policies(options, where);
}

// The plan of `kind`, or nullptr when the plan omits it.
const PhasePlan* planned(const RunPlanData& data, PhaseKind kind) {
  const auto& slot = data.phases[phase_index(kind)];
  return slot.has_value() ? &*slot : nullptr;
}

// `producer` must be planned and run before `consumer`.
Status check_order(const RunPlanData& data, PhaseKind producer, PhaseKind consumer,
                   const std::string& what) {
  if (!data.phases[phase_index(producer)].has_value()) {
    return not_found_error(what + ": the plan has no " + phase_text(producer));
  }
  if (phase_index(producer) >= phase_index(consumer)) {
    return invalid_argument_error(what + ": " + phase_text(producer) + " does not run before " +
                                  phase_text(consumer));
  }
  return {};
}

Status validate_conditions(const RunPlanData& data, const PhasePlan& phase) {
  for (const PhaseCondition& condition : phase.options.skip_if) {
    const std::string what = phase_text(phase.kind) + " skip condition";
    FE_RETURN_IF_ERROR(check_order(data, condition.phase, phase.kind, what));
    const PhaseOptions& producer = planned(data, condition.phase)->options;
    switch (condition.kind) {
      case ConditionKind::PhaseStateIs:
        if (!is_terminal(condition.state)) {
          return invalid_argument_error(what + ": state " +
                                        std::string(phase_state_name(condition.state)) +
                                        " is not a terminal state");
        }
        break;
      case ConditionKind::ValueEquals:
      case ConditionKind::ValueMissing: {
        const ValueDecl* decl = find_value(producer, condition.key);
        if (decl == nullptr) {
          return not_found_error(what + ": " + phase_text(condition.phase) +
                                 " does not declare value '" + condition.key + "'");
        }
        if (condition.kind == ConditionKind::ValueEquals &&
            value_type_of(condition.value) != decl->type) {
          return invalid_argument_error(
              what + ": value '" + condition.key + "' is " +
              std::string(value_type_name(decl->type)) + ", the condition compares with " +
              std::string(value_type_name(value_type_of(condition.value))));
        }
        break;
      }
    }
  }
  return {};
}

// Descriptor of the port behind graph output / input `name`; nullptr when absent.
const PortDescriptor* graph_port(const GraphRevision& graph, std::string_view name, bool output) {
  const auto& bindings = output ? graph.outputs() : graph.inputs();
  for (const GraphPortBinding& binding : bindings) {
    if (binding.name != name) {
      continue;
    }
    const GraphNode* node = graph.find_node(binding.node);
    if (node == nullptr) {
      return nullptr;
    }
    const std::size_t index = output ? node->descriptor.output_index(binding.port)
                                     : node->descriptor.input_index(binding.port);
    if (index == NodeDescriptor::kNoPort) {
      return nullptr;
    }
    return output ? &node->descriptor.outputs[index] : &node->descriptor.inputs[index];
  }
  return nullptr;
}

Status validate_packet_binding(const RunPlanData& data, const PhaseBinding& binding,
                               const std::string& what) {
  const PhasePlan& producer = *planned(data, binding.from);
  const PhasePlan& consumer = *planned(data, binding.to);
  if (producer.options.mode == RunMode::ContinuousStream) {
    return invalid_argument_error(what +
                                  ": the producer runs ContinuousStream; bind its "
                                  "results as an artifact instead of collected packets");
  }
  const PortDescriptor* out = graph_port(producer.graph, binding.source, true);
  if (out == nullptr) {
    return not_found_error(what + ": graph '" + producer.graph.name() + "' has no output '" +
                           binding.source + "'");
  }
  const PortDescriptor* in = graph_port(consumer.graph, binding.target, false);
  if (in == nullptr) {
    return not_found_error(what + ": graph '" + consumer.graph.name() + "' has no input '" +
                           binding.target + "'");
  }
  const bool types_match = out->data_type == kAnyDataType || in->data_type == kAnyDataType ||
                           out->data_type == in->data_type;
  const bool schemas_match =
      out->schema_id == 0 || in->schema_id == 0 ||
      (out->schema_id == in->schema_id && (out->schema_version == 0 || in->schema_version == 0 ||
                                           out->schema_version == in->schema_version));
  if (!types_match || !schemas_match) {
    return invalid_argument_error(
        what + ": output type '" + out->data_type + "' (schema " + std::to_string(out->schema_id) +
        " v" + std::to_string(out->schema_version) + ") is not compatible with input type '" +
        in->data_type + "' (schema " + std::to_string(in->schema_id) + " v" +
        std::to_string(in->schema_version) + ")");
  }
  if (out->memory_domain != in->memory_domain) {
    return invalid_argument_error(what + ": output and input use different memory domains");
  }
  return {};
}

Status validate_value_binding(const PhaseOptions& producer, const PhaseBinding& binding,
                              const std::string& what) {
  const ValueDecl* decl = find_value(producer, binding.source);
  if (decl == nullptr) {
    return not_found_error(what + ": " + phase_text(binding.from) + " does not declare value '" +
                           binding.source + "'");
  }
  if (decl->type != binding.value_type) {
    return invalid_argument_error(
        what + ": expects " + std::string(value_type_name(binding.value_type)) +
        ", the producer declares " + std::string(value_type_name(decl->type)));
  }
  if (binding.required && !decl->required) {
    return invalid_argument_error(what + ": required binding to an optional value");
  }
  return {};
}

Status validate_artifact_binding(const PhaseOptions& producer, const PhaseBinding& binding,
                                 const std::string& what) {
  const ArtifactDecl* decl = find_artifact(producer, binding.source);
  if (decl == nullptr) {
    return not_found_error(what + ": " + phase_text(binding.from) + " does not declare artifact '" +
                           binding.source + "'");
  }
  if (decl->type != binding.artifact_type || decl->schema_version != binding.schema_version ||
      decl->storage != binding.storage) {
    return invalid_argument_error(what + ": expects " + binding.artifact_type + " v" +
                                  std::to_string(binding.schema_version) + " (" +
                                  std::string(storage_domain_name(binding.storage)) +
                                  "), the producer declares " + decl->type + " v" +
                                  std::to_string(decl->schema_version) + " (" +
                                  std::string(storage_domain_name(decl->storage)) + ")");
  }
  if (binding.required && !decl->required) {
    return invalid_argument_error(what + ": required binding to an optional artifact");
  }
  return {};
}

// A cross-Run binding's handle (PhaseBinding::handle), when it has one.
Status validate_handle(const PhaseBinding& binding, const std::string& what) {
  if (binding.handle.empty()) {
    return {};
  }
  if (!binding.cross_run) {
    return invalid_argument_error(what + ": only cross-Run bindings take a handle");
  }
  const Status parsed = parse_artifact_handle(binding.handle).status();
  if (!parsed.ok()) {
    return invalid_argument_error(what + ": " + parsed.message());
  }
  if (binding.storage != StorageDomain::File) {
    return invalid_argument_error(what + ": an artifact bound by handle must be a File");
  }
  return {};
}

Status validate_binding(const RunPlanData& data, const PhaseBinding& binding) {
  const std::string what = binding_text(binding);
  if (planned(data, binding.to) == nullptr) {
    return not_found_error(what + ": the plan has no " + phase_text(binding.to));
  }
  FE_RETURN_IF_ERROR(validate_handle(binding, what));
  if (binding.cross_run) {
    // Bound from the catalog when the consumer is entered: the producer is another Run's.
    if (binding.kind != BindingKind::Artifact) {
      return invalid_argument_error(what + ": only artifact bindings can be cross-Run");
    }
    if (binding.artifact_type.empty() || binding.schema_version == 0) {
      return invalid_argument_error(what + ": needs an artifact type and a schema version >= 1");
    }
    if (binding.selector != ArtifactSelector::Latest) {
      return invalid_argument_error(what + ": unknown selector");
    }
  } else {
    FE_RETURN_IF_ERROR(check_order(data, binding.from, binding.to, what));
  }
  if (binding.to == PhaseKind::Cleanup && binding.required) {
    return invalid_argument_error(what +
                                  ": bindings into Cleanup must be optional (Cleanup "
                                  "also runs after the producer failed)");
  }
  if (binding.kind != BindingKind::Packets && !is_key(binding.target)) {
    return invalid_argument_error(what + ": invalid target name");
  }
  if (binding.cross_run) {
    return {};
  }
  const PhaseOptions& producer = planned(data, binding.from)->options;
  switch (binding.kind) {
    case BindingKind::Value:
      return validate_value_binding(producer, binding, what);
    case BindingKind::Artifact:
      return validate_artifact_binding(producer, binding, what);
    case BindingKind::Packets:
      return validate_packet_binding(data, binding, what);
  }
  return invalid_argument_error(what + ": unknown binding kind");
}

bool graph_repeatable(const GraphRevision& graph) {
  return std::all_of(graph.nodes().begin(), graph.nodes().end(),
                     [](const GraphNode& node) { return node.descriptor.repeatable; });
}

}  // namespace
}  // namespace detail

// ---- RunPlanBuilder ----

RunPlanBuilder::RunPlanBuilder(std::string name) : name_(std::move(name)) {}

RunPlanBuilder& RunPlanBuilder::set_phase(PhaseKind kind, GraphRevision graph,
                                          PhaseOptions options) {
  const bool exists = std::any_of(phases_.begin(), phases_.end(),
                                  [kind](const PhasePlan& phase) { return phase.kind == kind; });
  if (exists) {
    duplicate_ = kind;
    return *this;
  }
  const bool repeatable = options.repeatable && detail::graph_repeatable(graph);
  phases_.push_back(PhasePlan{kind, std::move(graph), std::move(options), repeatable});
  return *this;
}

RunPlanBuilder& RunPlanBuilder::add_binding(PhaseBinding binding) {
  bindings_.push_back(std::move(binding));
  return *this;
}

RunPlanBuilder& RunPlanBuilder::set_device_template_expander(DeviceTemplateExpander expander) {
  device_template_expander_ = std::move(expander);
  return *this;
}

Result<RunPlan> RunPlanBuilder::build() const {
  if (name_.empty()) {
    return invalid_argument_error("run plan name must not be empty");
  }
  const std::string where = "run plan '" + name_ + "': ";
  if (duplicate_.has_value()) {
    return Status(StatusCode::AlreadyExists,
                  where + detail::phase_text(*duplicate_) + " is set twice");
  }
  auto data = std::make_shared<detail::RunPlanData>();
  data->name = name_;
  for (const PhasePlan& phase : phases_) {
    data->phases[detail::phase_index(phase.kind)] = phase;
  }
  const bool has_work = std::any_of(phases_.begin(), phases_.end(), [](const PhasePlan& phase) {
    return phase.kind != PhaseKind::Cleanup;
  });
  if (!has_work) {
    return invalid_argument_error(where + "needs a phase other than Cleanup");
  }
  const auto prefixed = [&where](const Status& status) {
    return Status(status.code(), where + status.message());
  };
  for (const auto& slot : data->phases) {
    if (!slot.has_value()) {
      continue;
    }
    Status status = detail::validate_options(*slot);
    if (status.ok()) {
      status = detail::validate_device_template(*slot);
    }
    if (status.ok() && !slot->options.device_template.empty() && !device_template_expander_) {
      status = invalid_argument_error(detail::phase_text(slot->kind) +
                                      ": device_template needs a device template expander "
                                      "(RunPlanBuilder::set_device_template_expander)");
    }
    if (status.ok()) {
      status = detail::validate_conditions(*data, *slot);
    }
    if (!status.ok()) {
      return prefixed(status);
    }
  }
  std::set<std::tuple<PhaseKind, bool, std::string>> targets;
  for (const PhaseBinding& binding : bindings_) {
    const Status status = detail::validate_binding(*data, binding);
    if (!status.ok()) {
      return prefixed(status);
    }
    // Values and artifacts share the consumer's input namespace per kind; packets name a
    // graph input.
    const bool packets = binding.kind == BindingKind::Packets;
    const std::string key =
        (binding.kind == BindingKind::Artifact ? "artifact:" : "") + binding.target;
    if (!targets.emplace(binding.to, packets, key).second) {
      return Status(StatusCode::AlreadyExists,
                    where + detail::binding_text(binding) + ": the target is bound twice");
    }
  }
  data->bindings = bindings_;
  data->device_template_expander = device_template_expander_;
  data->revision = detail::next_plan_revision();
  return detail::RunPlanAccess::make(std::move(data));
}

}  // namespace fe
