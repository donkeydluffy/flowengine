#include "flowengine/node.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/identifiers.h"
#include "internal/input_group.h"
#include "internal/input_group_config.h"
#include "internal/instance.h"
#include "internal/log_context.h"
#include "internal/phase_services.h"

namespace fe {
namespace {

Status validate_ports(const NodeDescriptor& descriptor, const std::vector<PortDescriptor>& ports,
                      std::string_view direction) {
  const std::string where = "node type '" + descriptor.type_id + "': " + std::string(direction);
  for (std::size_t i = 0; i < ports.size(); ++i) {
    const PortDescriptor& port = ports[i];
    if (!detail::is_identifier(port.id)) {
      return invalid_argument_error(where + " port #" + std::to_string(i) + " has invalid id '" +
                                    port.id + "'");
    }
    if (port.data_type.empty()) {
      return invalid_argument_error(where + " port '" + port.id + "' has an empty data type");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (ports[j].id == port.id) {
        return invalid_argument_error(where + " port id '" + port.id + "' is not unique");
      }
    }
  }
  return {};
}

// The tolerance is meaningful for Numeric only; a value elsewhere would be ignored silently.
Status validate_determinism(const NodeDescriptor& descriptor) {
  const std::string where = "node type '" + descriptor.type_id + "': ";
  const ComparisonTolerance& tolerance = descriptor.tolerance;
  if (descriptor.determinism > Determinism::Arbitrary) {
    return invalid_argument_error(where + "unknown determinism");
  }
  for (const double value : {tolerance.abs, tolerance.rel}) {
    if (!std::isfinite(value) || value < 0.0) {
      return invalid_argument_error(where + "a tolerance must be finite and >= 0");
    }
  }
  if (descriptor.determinism != Determinism::Numeric &&
      (tolerance.abs != 0.0 || tolerance.rel != 0.0)) {
    return invalid_argument_error(where +
                                  "a tolerance applies to determinism Numeric only (declared " +
                                  std::string(determinism_name(descriptor.determinism)) + ")");
  }
  return {};
}

// Drop on a source would only skip turns; a source's policy without a budget never applies
// (a type with inputs may get its deadlines from its edges, which GraphBuilder checks).
Status validate_deadline(const NodeDescriptor& descriptor) {
  const std::string where = "node type '" + descriptor.type_id + "': ";
  const DeadlineHint& hint = descriptor.deadline;
  if (hint.on_miss > DeadlineMissPolicy::Fail) {
    return invalid_argument_error(where + "unknown deadline miss policy");
  }
  if (hint.budget_ns < 0) {
    return invalid_argument_error(where + "the deadline budget must not be negative");
  }
  if (hint.on_miss == DeadlineMissPolicy::Drop && descriptor.inputs.empty()) {
    return invalid_argument_error(where + "deadline miss policy Drop needs input ports");
  }
  if (hint.budget_ns == 0 && hint.on_miss != DeadlineMissPolicy::Continue &&
      descriptor.inputs.empty()) {
    return invalid_argument_error(where + "deadline miss policy " +
                                  std::string(deadline_miss_policy_name(hint.on_miss)) +
                                  " needs a deadline budget");
  }
  return {};
}

Status validate_operations(const NodeDescriptor& descriptor, const std::string& where) {
  for (std::size_t i = 0; i < descriptor.operations.size(); ++i) {
    const OperationDescriptor& operation = descriptor.operations[i];
    const bool valid_id =
        !operation.id.empty() && std::all_of(operation.id.begin(), operation.id.end(), [](char c) {
          return detail::is_identifier_char(c) || c == '.';
        });
    if (!valid_id) {
      return invalid_argument_error(where + "invalid operation id '" + operation.id + "'");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (descriptor.operations[j].id == operation.id) {
        return invalid_argument_error(where + "duplicate operation id '" + operation.id + "'");
      }
    }
    const Status args = validate_param_specs(operation.params);
    if (!args.ok()) {
      return {args.code(), where + "operation '" + operation.id + "': " + args.message()};
    }
  }
  return {};
}

Status validate_state_versions(const NodeDescriptor& descriptor, const std::string& where) {
  if (descriptor.state_schema_version == 0) {
    return invalid_argument_error(where + "state_schema_version must be >= 1");
  }
  for (const StateMigrator& migrator : descriptor.state_migrators) {
    if (!migrator.migrate || migrator.from_version == 0 ||
        migrator.from_version >= migrator.to_version ||
        migrator.to_version > descriptor.state_schema_version) {
      return invalid_argument_error(
          where + "state migrator " + std::to_string(migrator.from_version) + " -> " +
          std::to_string(migrator.to_version) +
          " must step forward to at most state_schema_version " +
          std::to_string(descriptor.state_schema_version) + " and have a function");
    }
  }
  return {};
}

// Parameter schema, operations and state versions (validate_descriptor).
Status validate_configuration(const NodeDescriptor& descriptor) {
  const std::string where = "node type '" + descriptor.type_id + "': ";
  const Status params = validate_param_specs(descriptor.params);
  if (!params.ok()) {
    return {params.code(), where + params.message()};
  }
  FE_RETURN_IF_ERROR(validate_operations(descriptor, where));
  return validate_state_versions(descriptor, where);
}

}  // namespace

std::string SemVer::to_string() const {
  return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

PortDescriptor PortDescriptor::of(std::string id, std::string data_type) {
  PortDescriptor port;
  port.id = std::move(id);
  port.data_type = std::move(data_type);
  return port;
}

std::string_view concurrency_model_name(ConcurrencyModel model) noexcept {
  switch (model) {
    case ConcurrencyModel::Reentrant:
      return "Reentrant";
    case ConcurrencyModel::InstanceSerial:
      return "InstanceSerial";
    case ConcurrencyModel::KeySerial:
      return "KeySerial";
    case ConcurrencyModel::MaxConcurrency:
      return "MaxConcurrency";
    case ConcurrencyModel::DedicatedThread:
      return "DedicatedThread";
    case ConcurrencyModel::ExternalAsync:
      return "ExternalAsync";
    case ConcurrencyModel::GpuQueueBound:
      return "GpuQueueBound";
  }
  return "Unknown";
}

std::string_view thread_model_name(ThreadModel model) noexcept {
  switch (model) {
    case ThreadModel::EngineManaged:
      return "EngineManaged";
    case ThreadModel::NodeManaged:
      return "NodeManaged";
    case ThreadModel::ExternalRuntime:
      return "ExternalRuntime";
  }
  return "Unknown";
}

PlacementGuarantee placement_guarantee(ThreadModel model) noexcept {
  return model == ThreadModel::EngineManaged ? PlacementGuarantee::AllThreads
                                             : PlacementGuarantee::EntryThread;
}

std::string_view placement_guarantee_name(PlacementGuarantee guarantee) noexcept {
  switch (guarantee) {
    case PlacementGuarantee::EntryThread:
      return "EntryThread";
    case PlacementGuarantee::AllThreads:
      return "AllThreads";
  }
  return "Unknown";
}

std::string_view determinism_name(Determinism determinism) noexcept {
  switch (determinism) {
    case Determinism::Deterministic:
      return "Deterministic";
    case Determinism::OrderOnly:
      return "OrderOnly";
    case Determinism::Numeric:
      return "Numeric";
    case Determinism::Arbitrary:
      return "Arbitrary";
  }
  return "Unknown";
}

std::string_view deadline_miss_policy_name(DeadlineMissPolicy policy) noexcept {
  switch (policy) {
    case DeadlineMissPolicy::Continue:
      return "Continue";
    case DeadlineMissPolicy::Drop:
      return "Drop";
    case DeadlineMissPolicy::Degrade:
      return "Degrade";
    case DeadlineMissPolicy::Fail:
      return "Fail";
  }
  return "Unknown";
}

std::string tolerance_text(const ComparisonTolerance& tolerance) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out.precision(6);
  out << "abs=" << tolerance.abs << " rel=" << tolerance.rel;
  return out.str();
}

std::string_view side_effect_name(SideEffect effect) noexcept {
  switch (effect) {
    case SideEffect::None:
      return "None";
    case SideEffect::DeviceWrite:
      return "DeviceWrite";
    case SideEffect::ProductionSink:
      return "ProductionSink";
    case SideEffect::Irreversible:
      return "Irreversible";
  }
  return "Unknown";
}

std::string_view source_recovery_name(SourceRecovery recovery) noexcept {
  switch (recovery) {
    case SourceRecovery::NotRecoverable:
      return "NotRecoverable";
    case SourceRecovery::Offset:
      return "Offset";
    case SourceRecovery::FrameRange:
      return "FrameRange";
  }
  return "Unknown";
}

std::string_view stop_mode_name(StopMode mode) noexcept {
  switch (mode) {
    case StopMode::Graceful:
      return "Graceful";
    case StopMode::Immediate:
      return "Immediate";
    case StopMode::Abort:
      return "Abort";
  }
  return "Unknown";
}

std::size_t NodeDescriptor::input_index(std::string_view id) const noexcept {
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (inputs[i].id == id) {
      return i;
    }
  }
  return kNoPort;
}

std::size_t NodeDescriptor::output_index(std::string_view id) const noexcept {
  for (std::size_t i = 0; i < outputs.size(); ++i) {
    if (outputs[i].id == id) {
      return i;
    }
  }
  return kNoPort;
}

Status validate_descriptor(const NodeDescriptor& descriptor) {
  if (!detail::is_type_identifier(descriptor.type_id)) {
    return invalid_argument_error("invalid node type id '" + descriptor.type_id + "'");
  }
  FE_RETURN_IF_ERROR(validate_ports(descriptor, descriptor.inputs, "input"));
  FE_RETURN_IF_ERROR(validate_ports(descriptor, descriptor.outputs, "output"));
  for (const PortDescriptor& port : descriptor.outputs) {
    if (port.fan_in != FanIn::Single) {
      return invalid_argument_error("node type '" + descriptor.type_id + "': output port '" +
                                    port.id + "' declares fan-in, which applies to inputs only");
    }
  }
  const ConcurrencyModel model = descriptor.concurrency.model;
  if ((model == ConcurrencyModel::MaxConcurrency || model == ConcurrencyModel::ExternalAsync) &&
      descriptor.concurrency.limit == 0) {
    return invalid_argument_error("node type '" + descriptor.type_id +
                                  "': " + std::string(concurrency_model_name(model)) +
                                  " needs a limit >= 1");
  }
  FE_RETURN_IF_ERROR(validate_determinism(descriptor));
  FE_RETURN_IF_ERROR(validate_deadline(descriptor));
  FE_RETURN_IF_ERROR(detail::validate_input_group_declarations(descriptor));
  return validate_configuration(descriptor);
}

DeviceBackend* LifecycleContext::device_backend() const noexcept {
  const detail::NodeRuntime* node =
      instance_ != nullptr ? instance_->node_runtime(instance_id_) : nullptr;
  return node != nullptr ? node->device_backend.get() : nullptr;
}

DeviceQueue LifecycleContext::device_queue() const noexcept {
  const detail::NodeRuntime* node =
      instance_ != nullptr ? instance_->node_runtime(instance_id_) : nullptr;
  return node != nullptr ? node->device_queue : DeviceQueue{};
}

Status LifecycleContext::start_thread(NodeThreadOptions options,
                                      std::function<void(ThreadContext&)> body) const {
  const detail::NodeRuntime* node =
      instance_ != nullptr ? instance_->node_runtime(instance_id_) : nullptr;
  if (node == nullptr || node->threads == nullptr) {
    return failed_precondition_error("node '" + std::string(instance_id_) +
                                     "': no Thread Service outside an engine");
  }
  return node->threads->start(std::move(options), std::move(body));
}

Status LifecycleContext::report_warmup_estimate(std::int64_t estimated_ns) const {
  if (instance_ == nullptr) {
    return failed_precondition_error("node '" + std::string(instance_id_) +
                                     "': no warmup reporting outside an engine");
  }
  return instance_->report_warmup(instance_id_, estimated_ns, false, 0, 0);
}

Status LifecycleContext::report_warmup_progress(std::uint64_t done, std::uint64_t total) const {
  if (instance_ == nullptr) {
    return failed_precondition_error("node '" + std::string(instance_id_) +
                                     "': no warmup reporting outside an engine");
  }
  return instance_->report_warmup(instance_id_, -1, true, done, total);
}

NumaPlacement LifecycleContext::numa_placement() const {
  return instance_ != nullptr ? instance_->numa_placement(instance_id_) : NumaPlacement{};
}

void LifecycleContext::log(LogLevel level, std::string_view message) const noexcept {
  LogRecord record;
  record.level = level;
  record.component = instance_id_;
  record.message = message;
  detail::LogContext context;
  if (instance_ != nullptr) {
    context = instance_->log_context(detail::kNoIndex, 0);
  }
  context.node = instance_id_;
  if (phase_ != nullptr) {
    context.plan_run_id = phase_->run_id();
    context.phase = phase_->phase();
  }
  context.config_epoch = config_ != nullptr ? config_->epoch : 0;
  if (instance_ != nullptr) {
    instance_->report(record, context);
  } else {
    context.apply(record);
    hooks_->log_sink_or_default().write(record);
  }
}

}  // namespace fe
