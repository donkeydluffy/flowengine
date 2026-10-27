// Translation of plugin node descriptors (the desc_* functions of the host table) into
// fe::NodeDescriptor, and negotiation of a node type's extensions (FR-PLUGIN-001/002).
// Enumerated values are range-checked here; the complete descriptor is then checked by
// validate_descriptor() exactly like a local node type's.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "plugin/host.h"
#include "plugin/module.h"

// The desc_* functions are noexcept because they are called from C; the only exceptions
// their bodies can raise are allocation failures, which terminate.
// NOLINTBEGIN(bugprone-exception-escape)

namespace fe::plugin_host {
namespace {

constexpr std::uint32_t kMaxConcurrencyModel = 6;
constexpr std::uint32_t kMaxThreadModel = 2;
constexpr std::uint32_t kMaxStateKind = 5;
constexpr std::uint32_t kMaxRecovery = 3;
constexpr std::uint32_t kMaxSourceRecovery = 2;
constexpr std::uint32_t kMaxDeterminism = 3;
constexpr std::uint32_t kMaxDeadlineMissPolicy = 3;
// RemoteBlob: plugin ports cannot declare GpuDevice; the ABI hands payloads out as host bytes.
constexpr std::uint32_t kMaxMemoryDomain = 5;
constexpr std::uint32_t kMaxTrafficClass = 3;
constexpr std::uint32_t kMaxFanIn = 1;
constexpr std::uint32_t kMaxParamType = 7;
constexpr std::uint32_t kMaxUpdateMode = 2;
constexpr std::uint32_t kMaxParamCategory = 5;
constexpr std::uint32_t kMaxOperationMode = 1;
constexpr std::uint32_t kMaxPortRole = 3;
constexpr std::uint32_t kMaxMissingPolicy = 4;
constexpr std::uint32_t kMaxDuplicatePolicy = 3;
constexpr std::uint32_t kMaxLatePolicy = 3;
constexpr std::uint32_t kMaxOverflowPolicy = 3;
constexpr std::uint32_t kMaxEpochRule = 2;
constexpr std::uint32_t kMaxWatermarkSource = 1;
constexpr std::uint32_t kMaxFieldSource = 5;

std::uint32_t fail(fe_error* error, const std::string& message) noexcept {
  write_error(error, message);
  return FE_STATUS_INVALID_ARGUMENT;
}

std::string text(const char* value) {
  return value != nullptr ? std::string(value) : std::string();
}

// Checks that `value` is a valid enumerator (0..max) of the named field.
bool in_range(std::uint32_t value, std::uint32_t max, const char* field, std::string& problem) {
  if (value <= max) {
    return true;
  }
  problem = std::string(field) + " " + std::to_string(value) + " is out of range";
  return false;
}

std::optional<ParamSpec> convert_param(const fe_param_desc& c, std::string& problem) {
  if (c.struct_size < kAbiV1Size<fe_param_desc>) {
    problem = "fe_param_desc.struct_size too small";
    return std::nullopt;
  }
  if (!in_range(c.type, kMaxParamType, "param type", problem) ||
      !in_range(c.update_mode, kMaxUpdateMode, "param update_mode", problem) ||
      !in_range(c.category, kMaxParamCategory, "param category", problem)) {
    return std::nullopt;
  }
  if (c.enum_values == nullptr && c.enum_count != 0) {
    problem = "param enum_values is null";
    return std::nullopt;
  }
  ParamSpec spec;
  spec.id = text(c.id);
  spec.display_name = text(c.display_name);
  spec.type = static_cast<ParamType>(c.type);
  if (c.default_value != nullptr) {
    Result<ParamValue> value = from_c_value(*c.default_value);
    if (!value.ok()) {
      problem = "param '" + spec.id + "' default: " + value.status().message();
      return std::nullopt;
    }
    spec.default_value = std::move(value).value();
  }
  if (c.has_min != 0) {
    spec.min = c.min;
  }
  if (c.has_max != 0) {
    spec.max = c.max;
  }
  spec.max_items = c.max_items;
  spec.unit = text(c.unit);
  for (std::size_t i = 0; i < c.enum_count; ++i) {
    spec.enum_values.push_back(text(c.enum_values[i]));
  }
  spec.help = text(c.help);
  spec.sensitive = c.sensitive != 0;
  spec.update_mode = static_cast<UpdateMode>(c.update_mode);
  spec.category = static_cast<ParamCategory>(c.category);
  spec.immediate_safe = c.immediate_safe != 0;
  return spec;
}

std::optional<PacketField> convert_field(const fe_packet_field& c, std::string& problem) {
  if (!in_range(c.source, kMaxFieldSource, "packet field source", problem)) {
    return std::nullopt;
  }
  PacketField field;
  field.source = static_cast<PacketField::Source>(c.source);
  if (field.source == PacketField::Source::Metadata) {
    if (c.key == nullptr) {
      problem = "metadata packet field without a key";
      return std::nullopt;
    }
    field.key = c.key;
  }
  return field;
}

// The default configuration of a declared group (everything but ports and matchers).
bool convert_group_config(const fe_input_group_desc& group, InputGroupConfig& config,
                          std::string& problem) {
  config.matcher = static_cast<MatcherKind>(group.matcher);
  for (std::size_t i = 0; i < group.role_count; ++i) {
    if (!in_range(group.roles[i].role, kMaxPortRole, "port role", problem)) {
      return false;
    }
    config.roles.push_back({text(group.roles[i].port), static_cast<PortRole>(group.roles[i].role)});
  }
  for (std::size_t i = 0; i < group.key_field_count; ++i) {
    std::optional<PacketField> field = convert_field(group.key_fields[i], problem);
    if (!field.has_value()) {
      return false;
    }
    config.key_fields.push_back(std::move(*field));
  }
  // A metadata source without a key keeps the default (event time).
  if (group.timestamp_field.source != FE_FIELD_METADATA || group.timestamp_field.key != nullptr) {
    std::optional<PacketField> field = convert_field(group.timestamp_field, problem);
    if (!field.has_value()) {
      return false;
    }
    config.timestamp_field = std::move(*field);
  }
  config.primary_port = text(group.primary_port);
  config.tolerance_ns = group.tolerance_ns;
  config.timeout_ns = group.timeout_ns;
  config.max_out_of_order_ns = group.max_out_of_order_ns;
  config.missing = static_cast<MissingPolicy>(group.missing);
  config.duplicate = static_cast<DuplicatePolicy>(group.duplicate);
  config.late = static_cast<LatePolicy>(group.late);
  config.overflow = static_cast<OverflowPolicy>(group.overflow);
  config.epoch_rule = static_cast<EpochRule>(group.epoch_rule);
  config.watermark = static_cast<WatermarkSource>(group.watermark);
  if (group.max_packets != 0) {
    config.max_packets = group.max_packets;
  }
  if (group.max_bytes != 0) {
    config.max_bytes = group.max_bytes;
  }
  config.allow_reuse = group.allow_reuse != 0;
  return true;
}

// Extension `id` of `type` (FR-PLUGIN-002). Every extension struct starts with its
// struct_size; one older than this host's is refused rather than read past its end.
Result<const void*> query_extension(const fe_plugin_node_type* type, const char* id,
                                    std::size_t size, const std::string& where) {
  const void* raw = type->get_extension != nullptr ? type->get_extension(id) : nullptr;
  if (raw != nullptr && *static_cast<const std::uint32_t*>(raw) < size) {
    return invalid_argument_error(where + "extension " + id + " is truncated");
  }
  return raw;
}

Status negotiate_extensions(const fe_plugin_node_type* type, const std::string& where,
                            NodeTypeEntry& entry) {
  FE_ASSIGN_OR_RETURN(const void* state, query_extension(type, FE_NODE_EXT_STATE,
                                                         kAbiV1Size<fe_node_state_ext>, where));
  FE_ASSIGN_OR_RETURN(const void* freeze, query_extension(type, FE_NODE_EXT_FREEZE,
                                                          kAbiV1Size<fe_node_freeze_ext>, where));
  FE_ASSIGN_OR_RETURN(const void* update,
                      query_extension(type, FE_NODE_EXT_CONFIG_UPDATE,
                                      kAbiV1Size<fe_node_config_update_ext>, where));
  FE_ASSIGN_OR_RETURN(
      const void* operations,
      query_extension(type, FE_NODE_EXT_OPERATIONS, kAbiV1Size<fe_node_operations_ext>, where));
  FE_ASSIGN_OR_RETURN(const void* validator,
                      query_extension(type, FE_NODE_EXT_PARAM_VALIDATOR,
                                      kAbiV1Size<fe_node_param_validator_ext>, where));
  entry.state = static_cast<const fe_node_state_ext*>(state);
  entry.freeze = static_cast<const fe_node_freeze_ext*>(freeze);
  entry.update = static_cast<const fe_node_config_update_ext*>(update);
  entry.operations = static_cast<const fe_node_operations_ext*>(operations);
  entry.validator = static_cast<const fe_node_param_validator_ext*>(validator);
  if (entry.validator != nullptr && entry.validator->validate == nullptr) {
    return invalid_argument_error(where + "extension " FE_NODE_EXT_PARAM_VALIDATOR
                                          " has no validate function");
  }
  if (entry.operations != nullptr && entry.operations->invoke == nullptr) {
    return invalid_argument_error(where + "extension " FE_NODE_EXT_OPERATIONS
                                          " has no invoke function");
  }
  return {};
}

std::uint32_t require_info(const fe_descriptor_builder* builder, fe_error* error) {
  if (builder == nullptr) {
    return fail(error, "null descriptor builder");
  }
  return FE_STATUS_OK;
}

}  // namespace

std::uint32_t desc_set_info(fe_descriptor_builder* builder, const fe_node_info* info,
                            fe_error* error) noexcept {
  if (require_info(builder, error) != FE_STATUS_OK || info == nullptr ||
      info->struct_size < kAbiV1Size<fe_node_info>) {
    return fail(error, "desc_set_info: null or truncated fe_node_info");
  }
  std::string problem;
  if (!in_range(info->concurrency_model, kMaxConcurrencyModel, "concurrency_model", problem) ||
      !in_range(info->thread_model, kMaxThreadModel, "thread_model", problem) ||
      !in_range(info->state_kind, kMaxStateKind, "state_kind", problem) ||
      !in_range(info->recovery, kMaxRecovery, "recovery", problem) ||
      !in_range(info->source_recovery, kMaxSourceRecovery, "source_recovery", problem)) {
    return fail(error, "desc_set_info: " + problem);
  }
  NodeDescriptor& d = builder->descriptor;
  d.type_id = text(info->type_id);
  d.display_name = text(info->display_name);
  d.version = {info->version_major, info->version_minor, info->version_patch};
  d.implementation_version = text(info->implementation_version);
  d.concurrency = {static_cast<ConcurrencyModel>(info->concurrency_model), info->concurrency_limit};
  d.thread_model = static_cast<ThreadModel>(info->thread_model);
  d.state = static_cast<StateKind>(info->state_kind);
  d.state_schema_version = info->state_schema_version;
  d.may_block = info->may_block != 0;
  d.repeatable = info->repeatable != 0;
  d.recovery = static_cast<RecoveryCapability>(info->recovery);
  d.source_recovery = static_cast<SourceRecovery>(info->source_recovery);
  // A plugin built against the version 1 header ends before the determinism members: it
  // declares a deterministic node.
  if (info->struct_size >= kNodeInfoDeterminismSize) {
    if (!in_range(info->determinism, kMaxDeterminism, "determinism", problem)) {
      return fail(error, "desc_set_info: " + problem);
    }
    d.determinism = static_cast<Determinism>(info->determinism);
    d.tolerance = {info->abs_tolerance, info->rel_tolerance};
  }
  // One built before the Deadline Hint ends before its members: it declares no deadline.
  if (info->struct_size >= kNodeInfoDeadlineSize) {
    if (!in_range(info->deadline_miss_policy, kMaxDeadlineMissPolicy, "deadline_miss_policy",
                  problem)) {
      return fail(error, "desc_set_info: " + problem);
    }
    d.deadline = {info->deadline_budget_ns,
                  static_cast<DeadlineMissPolicy>(info->deadline_miss_policy)};
  }
  builder->has_info = true;
  return FE_STATUS_OK;
}

std::uint32_t desc_add_port(fe_descriptor_builder* builder, std::uint32_t direction,
                            const fe_port_desc* port, fe_error* error) noexcept {
  if (require_info(builder, error) != FE_STATUS_OK || port == nullptr ||
      port->struct_size < kAbiV1Size<fe_port_desc>) {
    return fail(error, "desc_add_port: null or truncated fe_port_desc");
  }
  if (direction != FE_PORT_INPUT && direction != FE_PORT_OUTPUT) {
    return fail(error, "desc_add_port: direction must be FE_PORT_INPUT or FE_PORT_OUTPUT");
  }
  if (port->memory_domain == static_cast<std::uint32_t>(MemoryDomain::GpuDevice)) {
    return fail(error, "desc_add_port: node type '" + builder->descriptor.type_id + "' port '" +
                           text(port->id) +
                           "' is in memory domain GpuDevice: GpuDevice payloads cannot cross the "
                           "plugin, process or remote boundary (plugin ports end at RemoteBlob)");
  }
  std::string problem;
  if (!in_range(port->memory_domain, kMaxMemoryDomain, "memory_domain", problem) ||
      !in_range(port->traffic_class, kMaxTrafficClass, "traffic_class", problem) ||
      !in_range(port->fan_in, kMaxFanIn, "fan_in", problem)) {
    return fail(error, "desc_add_port: " + problem);
  }
  PortDescriptor converted;
  converted.id = text(port->id);
  converted.display_name = text(port->display_name);
  converted.data_type = port->data_type != nullptr ? port->data_type : std::string(kAnyDataType);
  converted.schema_id = port->schema_id;
  converted.schema_version = port->schema_version;
  converted.memory_domain = static_cast<MemoryDomain>(port->memory_domain);
  converted.traffic_class = static_cast<TrafficClass>(port->traffic_class);
  converted.required = port->required != 0;
  converted.fan_in = static_cast<FanIn>(port->fan_in);
  (direction == FE_PORT_INPUT ? builder->descriptor.inputs : builder->descriptor.outputs)
      .push_back(std::move(converted));
  return FE_STATUS_OK;
}

std::uint32_t desc_add_param(fe_descriptor_builder* builder, const fe_param_desc* param,
                             fe_error* error) noexcept {
  if (require_info(builder, error) != FE_STATUS_OK || param == nullptr) {
    return fail(error, "desc_add_param: null fe_param_desc");
  }
  std::string problem;
  std::optional<ParamSpec> spec = convert_param(*param, problem);
  if (!spec.has_value()) {
    return fail(error, "desc_add_param: " + problem);
  }
  builder->descriptor.params.push_back(std::move(*spec));
  return FE_STATUS_OK;
}

std::uint32_t desc_add_operation(fe_descriptor_builder* builder, const fe_operation_desc* operation,
                                 fe_error* error) noexcept {
  if (require_info(builder, error) != FE_STATUS_OK || operation == nullptr ||
      operation->struct_size < kAbiV1Size<fe_operation_desc> ||
      (operation->params == nullptr && operation->param_count != 0)) {
    return fail(error, "desc_add_operation: null or truncated fe_operation_desc");
  }
  std::string problem;
  if (!in_range(operation->mode, kMaxOperationMode, "operation mode", problem)) {
    return fail(error, "desc_add_operation: " + problem);
  }
  OperationDescriptor converted;
  converted.id = text(operation->id);
  converted.display_name = text(operation->display_name);
  converted.help = text(operation->help);
  for (std::size_t i = 0; i < operation->param_count; ++i) {
    std::optional<ParamSpec> spec = convert_param(operation->params[i], problem);
    if (!spec.has_value()) {
      return fail(error, "desc_add_operation '" + converted.id + "': " + problem);
    }
    converted.params.push_back(std::move(*spec));
  }
  converted.permission = text(operation->permission);
  converted.idempotent = operation->idempotent != 0;
  converted.mode = static_cast<OperationMode>(operation->mode);
  converted.result_type = text(operation->result_type);
  builder->descriptor.operations.push_back(std::move(converted));
  return FE_STATUS_OK;
}

std::uint32_t desc_add_input_group(fe_descriptor_builder* builder, const fe_input_group_desc* group,
                                   fe_error* error) noexcept {
  if (require_info(builder, error) != FE_STATUS_OK || group == nullptr ||
      group->struct_size < kAbiV1Size<fe_input_group_desc> ||
      (group->ports == nullptr && group->port_count != 0) ||
      (group->matchers == nullptr && group->matcher_count != 0) ||
      (group->roles == nullptr && group->role_count != 0) ||
      (group->key_fields == nullptr && group->key_field_count != 0)) {
    return fail(error, "desc_add_input_group: null or truncated fe_input_group_desc");
  }
  const auto custom = static_cast<std::uint32_t>(MatcherKind::Custom);
  std::string problem;
  const auto check_matcher = [&](std::uint32_t kind) {
    if (kind >= custom) {
      problem = "matcher " + std::to_string(kind) +
                " is not available to plugins (built-in matchers only in ABI version 1)";
      return false;
    }
    return true;
  };
  if (!check_matcher(group->matcher) ||
      !in_range(group->missing, kMaxMissingPolicy, "missing", problem) ||
      !in_range(group->duplicate, kMaxDuplicatePolicy, "duplicate", problem) ||
      !in_range(group->late, kMaxLatePolicy, "late", problem) ||
      !in_range(group->overflow, kMaxOverflowPolicy, "overflow", problem) ||
      !in_range(group->epoch_rule, kMaxEpochRule, "epoch_rule", problem) ||
      !in_range(group->watermark, kMaxWatermarkSource, "watermark", problem)) {
    return fail(error, "desc_add_input_group: " + problem);
  }
  InputGroupDescriptor converted;
  converted.id = text(group->id);
  for (std::size_t i = 0; i < group->port_count; ++i) {
    converted.ports.push_back(text(group->ports[i]));
  }
  for (std::size_t i = 0; i < group->matcher_count; ++i) {
    if (!check_matcher(group->matchers[i])) {
      return fail(error, "desc_add_input_group: " + problem);
    }
    converted.matchers.push_back(static_cast<MatcherKind>(group->matchers[i]));
  }
  if (!convert_group_config(*group, converted.defaults, problem)) {
    return fail(error, "desc_add_input_group: " + problem);
  }
  if (group->limit_max_packets != 0) {
    converted.limits.max_packets = group->limit_max_packets;
  }
  if (group->limit_max_bytes != 0) {
    converted.limits.max_bytes = group->limit_max_bytes;
  }
  builder->descriptor.input_groups.push_back(std::move(converted));
  return FE_STATUS_OK;
}

Result<NodeTypeEntry> describe_node_type(const fe_plugin_node_type* type) {
  if (type == nullptr || type->struct_size < kAbiV1Size<fe_plugin_node_type>) {
    return invalid_argument_error("null or truncated fe_plugin_node_type");
  }
  if (type->describe == nullptr || type->create == nullptr || type->destroy == nullptr ||
      type->process == nullptr) {
    return invalid_argument_error("node type without describe, create, destroy or process");
  }
  fe_descriptor_builder builder;
  fe_error error{};
  FE_RETURN_IF_ERROR(
      plugin_status(type->describe(&host_api(), &builder, &error), error, "describe failed"));
  NodeDescriptor& descriptor = builder.descriptor;
  if (!builder.has_info) {
    return invalid_argument_error("describe did not call desc_set_info");
  }
  const std::string where = "node type '" + descriptor.type_id + "': ";

  NodeTypeEntry entry;
  entry.type = type;
  FE_RETURN_IF_ERROR(negotiate_extensions(type, where, entry));

  // The descriptor and the negotiated capabilities must agree: never default silently.
  if (descriptor.state != StateKind::Stateless && descriptor.state != StateKind::RunScoped &&
      entry.state == nullptr) {
    return invalid_argument_error(where + "a stateful node type needs extension " +
                                  FE_NODE_EXT_STATE);
  }
  if (!descriptor.operations.empty() && entry.operations == nullptr) {
    return invalid_argument_error(where + "declares operations without extension " +
                                  FE_NODE_EXT_OPERATIONS);
  }
  if (descriptor.concurrency.model == ConcurrencyModel::ExternalAsync) {
    return Status(StatusCode::Unimplemented,
                  where +
                      "ExternalAsync (deferred activations) is not available to plugins "
                      "in ABI version 1");
  }
  FE_RETURN_IF_ERROR(validate_descriptor(descriptor));
  entry.descriptor = std::move(descriptor);
  return entry;
}

NodeDescriptor make_descriptor(const std::shared_ptr<Module>& module, const NodeTypeEntry* entry) {
  NodeDescriptor descriptor = entry->descriptor;
  if (entry->validator != nullptr) {
    // The validator keeps the library loaded wherever the descriptor is copied.
    descriptor.validate_params = [module, entry](const ParamSet& values) -> Status {
      fe_params params;
      params.set = &values;
      fe_error error{};
      return plugin_status(entry->validator->validate(&params, &error), error,
                           "parameter validation failed");
    };
  }
  return descriptor;
}

}  // namespace fe::plugin_host

// NOLINTEND(bugprone-exception-escape)
