// Input Group configuration: names, factories and validation (PRD §10.2, §10.4).
#include "flowengine/input_group.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/custom_matcher.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

#include "internal/identifiers.h"
#include "internal/input_group.h"
#include "internal/input_group_config.h"

namespace fe {

std::string_view matcher_kind_name(MatcherKind kind) noexcept {
  switch (kind) {
    case MatcherKind::ZipByOrder:
      return "ZipByOrder";
    case MatcherKind::ExactKey:
      return "ExactKey";
    case MatcherKind::NearestTimestamp:
      return "NearestTimestamp";
    case MatcherKind::LatestValue:
      return "LatestValue";
    case MatcherKind::LatestBefore:
      return "LatestBefore";
    case MatcherKind::WindowJoin:
      return "WindowJoin";
    case MatcherKind::AnyInput:
      return "AnyInput";
    case MatcherKind::BarrierAll:
      return "BarrierAll";
    case MatcherKind::Custom:
      return "Custom";
  }
  return "Unknown";
}

std::string_view port_role_name(PortRole role) noexcept {
  switch (role) {
    case PortRole::Required:
      return "Required";
    case PortRole::Optional:
      return "Optional";
    case PortRole::Side:
      return "Side";
    case PortRole::Event:
      return "Event";
  }
  return "Unknown";
}

std::string_view missing_policy_name(MissingPolicy policy) noexcept {
  switch (policy) {
    case MissingPolicy::Wait:
      return "Wait";
    case MissingPolicy::DropIncomplete:
      return "DropIncomplete";
    case MissingPolicy::EmitPartial:
      return "EmitPartial";
    case MissingPolicy::UseDefault:
      return "UseDefault";
    case MissingPolicy::FailRun:
      return "FailRun";
  }
  return "Unknown";
}

std::string_view late_policy_name(LatePolicy policy) noexcept {
  switch (policy) {
    case LatePolicy::Drop:
      return "Drop";
    case LatePolicy::SideOutput:
      return "SideOutput";
    case LatePolicy::ReopenWindow:
      return "ReopenWindow";
    case LatePolicy::Fail:
      return "Fail";
  }
  return "Unknown";
}

std::string_view duplicate_policy_name(DuplicatePolicy policy) noexcept {
  switch (policy) {
    case DuplicatePolicy::KeepAll:
      return "KeepAll";
    case DuplicatePolicy::KeepFirst:
      return "KeepFirst";
    case DuplicatePolicy::KeepLast:
      return "KeepLast";
    case DuplicatePolicy::Fail:
      return "Fail";
  }
  return "Unknown";
}

std::string_view overflow_policy_name(OverflowPolicy policy) noexcept {
  switch (policy) {
    case OverflowPolicy::Block:
      return "Block";
    case OverflowPolicy::DropOldest:
      return "DropOldest";
    case OverflowPolicy::DropNewest:
      return "DropNewest";
    case OverflowPolicy::Fail:
      return "Fail";
  }
  return "Unknown";
}

std::string_view match_reason_name(MatchReason reason) noexcept {
  switch (reason) {
    case MatchReason::Complete:
      return "Complete";
    case MatchReason::Timeout:
      return "Timeout";
    case MatchReason::Watermark:
      return "Watermark";
    case MatchReason::EndOfInput:
      return "EndOfInput";
    case MatchReason::EpochChange:
      return "EpochChange";
    case MatchReason::Event:
      return "Event";
    case MatchReason::Passthrough:
      return "Passthrough";
    case MatchReason::Late:
      return "Late";
  }
  return "Unknown";
}

PacketField PacketField::metadata(std::string key) {
  return PacketField{Source::Metadata, std::move(key)};
}

std::string PacketField::to_string() const {
  switch (source) {
    case Source::Metadata:
      return "metadata:" + key;
    case Source::Sequence:
      return "header.sequence";
    case Source::StreamKey:
      return "header.stream_key";
    case Source::EventTime:
      return "header.event_time_ns";
    case Source::IngestTime:
      return "header.ingest_time_ns";
    case Source::PacketId:
      return "header.packet_id";
  }
  return "unknown";
}

PortRole InputGroupConfig::role_of(std::string_view port) const noexcept {
  for (const PortRoleBinding& binding : roles) {
    if (binding.port == port) {
      return binding.role;
    }
  }
  return PortRole::Required;
}

InputGroupConfig InputGroupConfig::zip_by_order() {
  InputGroupConfig config;
  config.matcher = MatcherKind::ZipByOrder;
  config.watermark = WatermarkSource::None;
  return config;
}

InputGroupConfig InputGroupConfig::exact_key(std::vector<PacketField> fields) {
  InputGroupConfig config;
  config.matcher = MatcherKind::ExactKey;
  config.key_fields = std::move(fields);
  config.watermark = WatermarkSource::None;
  return config;
}

InputGroupConfig InputGroupConfig::nearest_timestamp(std::string primary_port,
                                                     std::int64_t tolerance_ns) {
  InputGroupConfig config;
  config.matcher = MatcherKind::NearestTimestamp;
  config.primary_port = std::move(primary_port);
  config.tolerance_ns = tolerance_ns;
  return config;
}

InputGroupConfig InputGroupConfig::latest_value(std::string primary_port) {
  InputGroupConfig config;
  config.matcher = MatcherKind::LatestValue;
  config.primary_port = std::move(primary_port);
  config.watermark = WatermarkSource::None;
  return config;
}

InputGroupConfig InputGroupConfig::latest_before(std::string primary_port) {
  InputGroupConfig config;
  config.matcher = MatcherKind::LatestBefore;
  config.primary_port = std::move(primary_port);
  return config;
}

InputGroupConfig InputGroupConfig::window_join(WindowSpec window) {
  InputGroupConfig config;
  config.matcher = MatcherKind::WindowJoin;
  config.window = window;
  config.missing = MissingPolicy::EmitPartial;
  return config;
}

InputGroupConfig InputGroupConfig::any_input() {
  InputGroupConfig config;
  config.matcher = MatcherKind::AnyInput;
  config.watermark = WatermarkSource::None;
  return config;
}

InputGroupConfig InputGroupConfig::barrier_all() {
  InputGroupConfig config;
  config.matcher = MatcherKind::BarrierAll;
  config.watermark = WatermarkSource::None;
  config.epoch_rule = EpochRule::Ignore;
  return config;
}

InputGroupConfig InputGroupConfig::custom(std::string matcher_id) {
  InputGroupConfig config;
  config.matcher = MatcherKind::Custom;
  config.custom_matcher = std::move(matcher_id);
  config.watermark = WatermarkSource::None;
  return config;
}

const MatchCandidate* CandidateView::find(std::uint64_t id) const noexcept {
  for (const CandidatePort& port : ports) {
    // Ids increase in admission order within a port.
    const auto it = std::lower_bound(
        port.candidates.begin(), port.candidates.end(), id,
        [](const MatchCandidate& candidate, std::uint64_t value) { return candidate.id < value; });
    if (it != port.candidates.end() && it->id == id) {
      return &*it;
    }
  }
  return nullptr;
}

namespace detail {
namespace {

bool uses_primary(MatcherKind kind) noexcept {
  return kind == MatcherKind::NearestTimestamp || kind == MatcherKind::LatestValue ||
         kind == MatcherKind::LatestBefore;
}

bool contains(const std::vector<std::string>& ports, std::string_view port) {
  return std::find(ports.begin(), ports.end(), port) != ports.end();
}

std::string ns_text(std::int64_t value) {
  return std::to_string(value) + " ns";
}

Status check_range(std::string_view name, std::int64_t value, std::int64_t limit) {
  if (value < 0) {
    return invalid_argument_error(std::string(name) + " must be >= 0");
  }
  if (value > limit) {
    return invalid_argument_error(std::string(name) + " " + ns_text(value) +
                                  " exceeds the type's limit of " + ns_text(limit));
  }
  return {};
}

Status check_field(std::string_view what, const PacketField& field) {
  const bool metadata = field.source == PacketField::Source::Metadata;
  if (metadata && field.key.empty()) {
    return invalid_argument_error(std::string(what) + ": metadata field needs a key");
  }
  if (!metadata && !field.key.empty()) {
    return invalid_argument_error(std::string(what) + ": header field " + field.to_string() +
                                  " takes no key");
  }
  return {};
}

Status check_fields(const InputGroupConfig& config) {
  if (config.matcher == MatcherKind::ExactKey && config.key_fields.empty()) {
    return invalid_argument_error("ExactKey needs at least one key field");
  }
  if (config.matcher != MatcherKind::ExactKey && !config.key_fields.empty()) {
    return invalid_argument_error("key_fields apply to ExactKey only");
  }
  for (const PacketField& field : config.key_fields) {
    FE_RETURN_IF_ERROR(check_field("key field", field));
  }
  FE_RETURN_IF_ERROR(check_field("timestamp_field", config.timestamp_field));
  return check_field("barrier_field", config.barrier_field);
}

Status check_roles(const NodeDescriptor& descriptor, const std::vector<std::string>& ports,
                   const InputGroupConfig& config) {
  for (std::size_t i = 0; i < config.roles.size(); ++i) {
    const std::string& port = config.roles[i].port;
    if (!contains(ports, port)) {
      return invalid_argument_error("role for port '" + port + "', which is not in the group");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (config.roles[j].port == port) {
        return invalid_argument_error("port '" + port + "' has more than one role");
      }
    }
  }
  bool triggers = false;
  for (const std::string& port : ports) {
    const PortRole role = config.role_of(port);
    triggers = triggers || role != PortRole::Side;
    const std::size_t index = descriptor.input_index(port);
    const bool droppable_overflow = config.overflow == OverflowPolicy::DropOldest ||
                                    config.overflow == OverflowPolicy::DropNewest;
    const TrafficClass traffic = index != NodeDescriptor::kNoPort
                                     ? descriptor.inputs[index].traffic_class
                                     : TrafficClass::Data;
    if (droppable_overflow &&
        (traffic == TrafficClass::Control || traffic == TrafficClass::State)) {
      return invalid_argument_error("overflow policy " +
                                    std::string(overflow_policy_name(config.overflow)) +
                                    " may drop packets of Control/State port '" + port + "'");
    }
  }
  if (!triggers) {
    return invalid_argument_error("the group has only Side ports, so nothing can trigger it");
  }
  return {};
}

Status check_primary(const std::vector<std::string>& ports, const InputGroupConfig& config) {
  const std::string_view matcher = matcher_kind_name(config.matcher);
  if (!uses_primary(config.matcher)) {
    if (!config.primary_port.empty()) {
      return invalid_argument_error(
          "primary_port applies to NearestTimestamp, LatestValue and "
          "LatestBefore, not " +
          std::string(matcher));
    }
    return {};
  }
  if (config.primary_port.empty()) {
    return invalid_argument_error(std::string(matcher) + " needs a primary_port");
  }
  if (!contains(ports, config.primary_port)) {
    return invalid_argument_error("primary_port '" + config.primary_port + "' is not in the group");
  }
  if (config.role_of(config.primary_port) != PortRole::Required) {
    return invalid_argument_error("primary_port '" + config.primary_port + "' must be Required");
  }
  return {};
}

// OnCount fires early only with every Required port, so the batch must be able to hold them.
Status check_count_trigger(const std::vector<std::string>& ports, const InputGroupConfig& config) {
  if (config.window.trigger != WindowTrigger::OnCount) {
    return {};
  }
  if (config.window.kind != WindowKind::Tumbling || config.window.trigger_count == 0) {
    return invalid_argument_error(
        "WindowTrigger::OnCount needs a tumbling window and trigger_count >= 1");
  }
  const auto required = static_cast<std::size_t>(std::count_if(
      ports.begin(), ports.end(),
      [&](const std::string& port) { return config.role_of(port) == PortRole::Required; }));
  if (config.window.trigger_count < required) {
    return invalid_argument_error("window.trigger_count must be >= the number of Required ports (" +
                                  std::to_string(required) + ")");
  }
  return {};
}

Status check_window(const std::vector<std::string>& ports, const InputGroupConfig& config,
                    const InputGroupLimits& limits) {
  const WindowSpec& window = config.window;
  if (config.matcher != MatcherKind::WindowJoin) {
    return {};
  }
  // Keeps time - origin representable for packet times within +-2^62 ns (~146 years).
  constexpr std::int64_t kOriginLimit = std::int64_t{1} << 62U;
  if (window.origin_ns < -kOriginLimit || window.origin_ns > kOriginLimit) {
    return invalid_argument_error("window.origin_ns must be within +-2^62 ns");
  }
  switch (window.kind) {
    case WindowKind::Tumbling:
    case WindowKind::Sliding:
      if (window.size_ns <= 0) {
        return invalid_argument_error("window.size_ns must be > 0");
      }
      FE_RETURN_IF_ERROR(check_range("window.size_ns", window.size_ns, limits.max_window_ns));
      if (window.kind == WindowKind::Sliding &&
          (window.slide_ns <= 0 || window.slide_ns > window.size_ns)) {
        return invalid_argument_error("window.slide_ns must be in (0, size_ns]");
      }
      break;
    case WindowKind::Session:
      if (window.gap_ns <= 0) {
        return invalid_argument_error("window.gap_ns must be > 0");
      }
      FE_RETURN_IF_ERROR(check_range("window.gap_ns", window.gap_ns, limits.max_window_ns));
      break;
  }
  FE_RETURN_IF_ERROR(check_count_trigger(ports, config));
  return check_range("window.allowed_lateness_ns", window.allowed_lateness_ns, kUnlimitedNs);
}

Status check_policies(const NodeDescriptor& descriptor, const InputGroupConfig& config) {
  if (config.timeout_ns > 0 && config.missing == MissingPolicy::Wait) {
    return invalid_argument_error(
        "timeout_ns needs a missing policy other than Wait (Wait never gives up)");
  }
  if (config.late == LatePolicy::ReopenWindow && config.matcher != MatcherKind::WindowJoin) {
    return invalid_argument_error("late policy ReopenWindow applies to WindowJoin only");
  }
  if (config.late == LatePolicy::SideOutput) {
    if (descriptor.output_index(config.late_output_port) == NodeDescriptor::kNoPort) {
      return invalid_argument_error(
          "late policy SideOutput needs late_output_port to name an "
          "output port (got '" +
          config.late_output_port + "')");
    }
  } else if (!config.late_output_port.empty()) {
    return invalid_argument_error("late_output_port is set but the late policy is " +
                                  std::string(late_policy_name(config.late)));
  }
  if (config.allow_reuse && config.matcher != MatcherKind::NearestTimestamp) {
    return invalid_argument_error("allow_reuse applies to NearestTimestamp only");
  }
  return {};
}

// The selected custom matcher must be one the declared group provides.
Status check_custom(const InputGroupDescriptor* declared, const InputGroupConfig& config) {
  if (config.matcher != MatcherKind::Custom) {
    if (!config.custom_matcher.empty() || !config.custom_params.empty()) {
      return invalid_argument_error("custom_matcher and custom_params apply to Custom only");
    }
    return {};
  }
  if (declared == nullptr || declared->custom_matchers.empty()) {
    return invalid_argument_error(
        "matcher Custom needs a declared Input Group that provides custom matchers");
  }
  if (config.custom_matcher.empty()) {
    return invalid_argument_error("matcher Custom needs custom_matcher");
  }
  const bool found =
      std::any_of(declared->custom_matchers.begin(), declared->custom_matchers.end(),
                  [&](const CustomMatcherType& type) { return type.id == config.custom_matcher; });
  if (!found) {
    return invalid_argument_error("custom matcher '" + config.custom_matcher +
                                  "' is not provided by the node type for this group");
  }
  return {};
}

// Custom matchers a group declares: well-formed unique IDs with a factory.
Status check_custom_declarations(const InputGroupDescriptor& group) {
  for (std::size_t i = 0; i < group.custom_matchers.size(); ++i) {
    const CustomMatcherType& type = group.custom_matchers[i];
    if (!is_identifier(type.id)) {
      return invalid_argument_error("custom matcher #" + std::to_string(i) + " has invalid id '" +
                                    type.id + "'");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (group.custom_matchers[j].id == type.id) {
        return invalid_argument_error("custom matcher id '" + type.id + "' is not unique");
      }
    }
    if (!type.factory) {
      return invalid_argument_error("custom matcher '" + type.id + "' has no factory");
    }
  }
  const bool allows_custom = std::find(group.matchers.begin(), group.matchers.end(),
                                       MatcherKind::Custom) != group.matchers.end() ||
                             group.defaults.matcher == MatcherKind::Custom;
  if (allows_custom && group.custom_matchers.empty()) {
    return invalid_argument_error("supports matcher Custom but declares no custom matcher");
  }
  return {};
}

Status check_defaults(const std::vector<std::string>& ports, const InputGroupConfig& config) {
  for (std::size_t i = 0; i < config.defaults.size(); ++i) {
    const std::string& port = config.defaults[i].port;
    if (!contains(ports, port)) {
      return invalid_argument_error("default for port '" + port + "', which is not in the group");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (config.defaults[j].port == port) {
        return invalid_argument_error("port '" + port + "' has more than one default");
      }
    }
  }
  if (config.missing != MissingPolicy::UseDefault) {
    return {};
  }
  for (const std::string& port : ports) {
    if (config.role_of(port) != PortRole::Required || port == config.primary_port) {
      continue;
    }
    const bool found = std::any_of(config.defaults.begin(), config.defaults.end(),
                                   [&](const DefaultInput& entry) { return entry.port == port; });
    if (!found) {
      return invalid_argument_error(
          "missing policy UseDefault needs a default for Required port '" + port + "'");
    }
  }
  return {};
}

Status check_bounds(const std::vector<std::string>& ports, const InputGroupConfig& config,
                    const InputGroupLimits& limits) {
  if (config.max_packets < ports.size()) {
    return invalid_argument_error("max_packets " + std::to_string(config.max_packets) +
                                  " must be >= the number of ports in the group (" +
                                  std::to_string(ports.size()) + ")");
  }
  if (config.max_packets > limits.max_packets) {
    return invalid_argument_error("max_packets " + std::to_string(config.max_packets) +
                                  " exceeds the type's limit of " +
                                  std::to_string(limits.max_packets));
  }
  if (config.max_bytes == 0 && config.matcher != MatcherKind::ZipByOrder &&
      config.matcher != MatcherKind::AnyInput) {
    return invalid_argument_error(
        "max_bytes must be >= 1 (0 is allowed for ZipByOrder and "
        "AnyInput only)");
  }
  if (config.max_bytes > limits.max_bytes) {
    return invalid_argument_error("max_bytes " + std::to_string(config.max_bytes) +
                                  " exceeds the type's limit of " +
                                  std::to_string(limits.max_bytes));
  }
  FE_RETURN_IF_ERROR(check_range("tolerance_ns", config.tolerance_ns, limits.max_tolerance_ns));
  FE_RETURN_IF_ERROR(check_range("timeout_ns", config.timeout_ns, limits.max_timeout_ns));
  FE_RETURN_IF_ERROR(
      check_range("max_out_of_order_ns", config.max_out_of_order_ns, limits.max_out_of_order_ns));
  return check_range("max_time_span_ns", config.max_time_span_ns, limits.max_time_span_ns);
}

bool matcher_supported(const InputGroupDescriptor& declared, MatcherKind kind) {
  if (declared.matchers.empty()) {
    return kind == declared.defaults.matcher;
  }
  return std::find(declared.matchers.begin(), declared.matchers.end(), kind) !=
         declared.matchers.end();
}

Status prefixed(const Status& status, const std::string& prefix) {
  return {status.code(), prefix + status.message()};
}

// Records that group `g` owns `port`.
Status claim_port(const NodeDescriptor& descriptor, std::size_t g, const std::string& port,
                  std::vector<std::size_t>& owner, const std::string& where) {
  const std::size_t index = descriptor.input_index(port);
  if (index == NodeDescriptor::kNoPort) {
    return invalid_argument_error(where + "unknown input port '" + port + "'");
  }
  if (owner[index] != kNoIndex) {
    return invalid_argument_error(where + "input port '" + port + "' already belongs to group '" +
                                  descriptor.input_groups[owner[index]].id + "'");
  }
  owner[index] = g;
  return {};
}

// Checks declared group `g` and records the ports it owns in `owner`.
Status check_declared_group(const NodeDescriptor& descriptor, std::size_t g,
                            std::vector<std::size_t>& owner, const std::string& where) {
  const std::vector<InputGroupDescriptor>& groups = descriptor.input_groups;
  const InputGroupDescriptor& group = groups[g];
  if (!is_identifier(group.id)) {
    return invalid_argument_error(where + "input group #" + std::to_string(g) +
                                  " has invalid id '" + group.id + "'");
  }
  for (std::size_t h = 0; h < g; ++h) {
    if (groups[h].id == group.id) {
      return invalid_argument_error(where + "input group id '" + group.id + "' is not unique");
    }
  }
  std::string group_where = where;
  group_where += "input group '";
  group_where += group.id;
  group_where += "': ";
  if (group.ports.empty()) {
    return invalid_argument_error(group_where + "has no ports");
  }
  for (const std::string& port : group.ports) {
    FE_RETURN_IF_ERROR(claim_port(descriptor, g, port, owner, group_where));
  }
  const Status custom = check_custom_declarations(group);
  if (!custom.ok()) {
    return prefixed(custom, group_where);
  }
  if (!group.matchers.empty() && !matcher_supported(group, group.defaults.matcher)) {
    return invalid_argument_error(group_where + "the default matcher " +
                                  std::string(matcher_kind_name(group.defaults.matcher)) +
                                  " is not among the supported matchers");
  }
  const Status valid = validate_group_config(descriptor, &group, group.ports, group.defaults);
  if (!valid.ok()) {
    return prefixed(valid, group_where + "default configuration: ");
  }
  return {};
}

}  // namespace

InputGroupSpec implicit_input_group(const NodeDescriptor& descriptor) {
  InputGroupSpec spec;
  spec.id = std::string(kDefaultInputGroup);
  spec.config = InputGroupConfig::zip_by_order();
  // FR-MATCH-022: normal inputs require the same Config Epoch by default.
  spec.config.epoch_rule = EpochRule::SameConfigEpoch;
  spec.config.max_bytes = 0;
  spec.config.max_packets = std::max<std::size_t>(1, descriptor.inputs.size());
  for (const PortDescriptor& port : descriptor.inputs) {
    spec.ports.push_back(port.id);
    if (!port.required) {
      spec.config.roles.push_back(PortRoleBinding{port.id, PortRole::Optional});
    }
  }
  return spec;
}

Status validate_group_config(const NodeDescriptor& descriptor, const InputGroupDescriptor* declared,
                             const std::vector<std::string>& ports,
                             const InputGroupConfig& config) {
  const InputGroupLimits limits = declared != nullptr ? declared->limits : InputGroupLimits{};
  if (declared != nullptr && !matcher_supported(*declared, config.matcher)) {
    return invalid_argument_error("matcher " + std::string(matcher_kind_name(config.matcher)) +
                                  " is not supported by the node type for this group");
  }
  FE_RETURN_IF_ERROR(check_roles(descriptor, ports, config));
  FE_RETURN_IF_ERROR(check_primary(ports, config));
  FE_RETURN_IF_ERROR(check_fields(config));
  FE_RETURN_IF_ERROR(check_window(ports, config, limits));
  FE_RETURN_IF_ERROR(check_policies(descriptor, config));
  FE_RETURN_IF_ERROR(check_custom(declared, config));
  FE_RETURN_IF_ERROR(check_defaults(ports, config));
  return check_bounds(ports, config, limits);
}

Status validate_input_group_declarations(const NodeDescriptor& descriptor) {
  const std::vector<InputGroupDescriptor>& groups = descriptor.input_groups;
  if (groups.empty()) {
    return {};
  }
  const std::string where = "node type '" + descriptor.type_id + "': ";
  std::vector<std::size_t> owner(descriptor.inputs.size(), kNoIndex);
  for (std::size_t g = 0; g < groups.size(); ++g) {
    FE_RETURN_IF_ERROR(check_declared_group(descriptor, g, owner, where));
  }
  for (std::size_t p = 0; p < owner.size(); ++p) {
    if (owner[p] == kNoIndex) {
      return invalid_argument_error(where + "input port '" + descriptor.inputs[p].id +
                                    "' belongs to no input group");
    }
  }
  return {};
}

Result<std::vector<InputGroupSpec>> resolve_input_groups(const NodeDescriptor& descriptor,
                                                         const NodeOptions& options) {
  std::vector<InputGroupSpec> specs;
  if (descriptor.input_groups.empty()) {
    if (!descriptor.inputs.empty()) {
      specs.push_back(implicit_input_group(descriptor));
    }
  } else {
    for (const InputGroupDescriptor& group : descriptor.input_groups) {
      specs.push_back(InputGroupSpec{group.id, group.ports, group.defaults});
    }
  }
  for (const auto& entry : options.input_groups) {
    const auto it = std::find_if(specs.begin(), specs.end(), [&](const InputGroupSpec& spec) {
      return spec.id == entry.first;
    });
    if (it == specs.end()) {
      return not_found_error("unknown input group '" + entry.first + "'");
    }
    it->config = entry.second;
  }
  for (std::size_t g = 0; g < specs.size(); ++g) {
    const InputGroupDescriptor* declared =
        descriptor.input_groups.empty() ? nullptr : &descriptor.input_groups[g];
    const Status valid =
        validate_group_config(descriptor, declared, specs[g].ports, specs[g].config);
    if (!valid.ok()) {
      return prefixed(valid, "input group '" + specs[g].id + "': ");
    }
  }
  return specs;
}

MatcherBudget group_demand(const InputGroupSpec& spec) noexcept {
  return MatcherBudget{spec.config.max_packets, spec.config.max_bytes};
}

MatcherBudget add_demand(const MatcherBudget& a, const MatcherBudget& b) noexcept {
  constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
  MatcherBudget sum;
  sum.max_packets = a.max_packets > kMax - b.max_packets ? kMax : a.max_packets + b.max_packets;
  sum.max_bytes = a.max_bytes > kMax - b.max_bytes ? kMax : a.max_bytes + b.max_bytes;
  return sum;
}

std::string budget_excess(const MatcherBudget& demand, const MatcherBudget& budget) {
  if (budget.max_packets != 0 && demand.max_packets > budget.max_packets) {
    return "group buffers need " + std::to_string(demand.max_packets) +
           " packets, more than the budget of " + std::to_string(budget.max_packets);
  }
  if (budget.max_bytes != 0 && demand.max_bytes > budget.max_bytes) {
    return "group buffers need " + std::to_string(demand.max_bytes) +
           " bytes, more than the budget of " + std::to_string(budget.max_bytes);
  }
  return {};
}

}  // namespace detail
}  // namespace fe
